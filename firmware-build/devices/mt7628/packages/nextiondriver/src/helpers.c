/*
 *   Copyright (C) 2017...2021 by Lieven De Samblanx ON7LDS
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/types.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <syslog.h>
#include <sys/vfs.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <strings.h>

#include "NextionDriver.h"
#include "helpers.h"


/* ------------------------------------------------------------------
 * 呼号库：只读 mmap + 二分，不再整份读进内存
 *
 * 上游把 users.csv（32 万行）逐条 malloc 成 users[]，再加一份排序索引
 * usersCALL_IDX[]，光指针与字符串就吃掉 40MB 以上，还要在栈上开
 * 1.2MB 的 userindexes[]。7628 只有 128MB 内存，这套结构一加载就换页。
 *
 * 现在：
 *   - 两份库都按 RADIO_ID 升序，直接 mmap，页面由 page cache 与
 *     MMDVMHost、仪表盘共享同一份物理内存，本进程不再复制一份；
 *   - 查询走零索引二分（字节偏移取中点再回溯到行首），不建索引数组；
 *   - 只在 users[] 里保留最近用到的 USER_CACHE 条，供界面直接引用；
 *   - 加载时校验有序性，乱序则告警并退化为线性查找。
 *
 * 两份库：
 *   ids-world.csv        ID,呼号,名,姓,城市,省,国家，全球，有表头，按 ID 升序
 *   ids-cn.csv           ID,呼号,名,姓,城市,省,国家，中文区，有表头
 * 中文区 ID 先查中文库拿详情，没有再落到全球库。
 * ------------------------------------------------------------------ */

typedef struct udb_map {
    char*  data;
    size_t size;
    int    keyOf[16];   /* 第 n 列对应哪个字段（0..6），-1 表示该列不用 */
    int    hasHeader;
    int    sorted;
    unsigned int rows;
} udb_map_t;

static udb_map_t userdb_main;
static udb_map_t userdb_cn;

/* users[] 轮转写入位置：每条查询占用一个槽，槽满后覆盖最旧的 */
static int userdb_slot = 0;

static void udb_map_clear(udb_map_t* m)
{
    if (m->data != NULL) munmap(m->data, m->size);
    m->data = NULL;
    m->size = 0;
    m->hasHeader = 0;
    m->sorted = 0;
    m->rows = 0;
}

static void userdb_unmap(void)
{
    udb_map_clear(&userdb_main);
    udb_map_clear(&userdb_cn);
}

static size_t udb_line_start(const udb_map_t* m, size_t pos)
{
    if (pos > m->size) pos = m->size;
    while (pos > 0 && m->data[pos - 1] != '\n') pos--;
    return pos;
}

static size_t udb_line_end(const udb_map_t* m, size_t pos)
{
    while (pos < m->size && m->data[pos] != '\n') pos++;
    return pos;
}

/* 行首数字字段；首字符不是数字（表头/空行）返回 0xFFFFFFFF */
static unsigned int udb_parse_id(const udb_map_t* m, size_t begin, size_t end)
{
    unsigned int v = 0;
    size_t i = begin;

    while (i < end) {
        char c = m->data[i];
        if (c < '0' || c > '9') break;
        v = v * 10 + (unsigned int)(c - '0');
        i++;
    }

    return (i == begin) ? 0xFFFFFFFFU : v;
}

/* 首行首字符不是数字即视为表头，按列名决定每列含义 */
static void udb_parse_header(udb_map_t* m)
{
    static const char* names[7] = {
        "RADIO_ID", "CALLSIGN", "FIRST_NAME", "LAST_NAME", "CITY", "STATE", "COUNTRY"
    };
    size_t end, i;
    int c;

    for (c = 0; c < 16; c++) m->keyOf[c] = (c < 7) ? c : -1;

    if (m->size == 0) return;
    end = udb_line_end(m, 0);
    if (udb_parse_id(m, 0, end) != 0xFFFFFFFFU) return;

    m->hasHeader = 1;
    for (c = 0; c < 16; c++) m->keyOf[c] = -1;

    i = 0;
    c = 0;
    while (i <= end && c < 16) {
        size_t j = i;
        while (j < end && m->data[j] != ',' && m->data[j] != '\t') j++;
        size_t n = j - i;
        while (n > 0 && (m->data[i + n - 1] == '\r' || m->data[i + n - 1] == ' ')) n--;
        for (int k = 0; k < 7; k++) {
            if (strlen(names[k]) == n && strncasecmp(m->data + i, names[k], n) == 0) {
                m->keyOf[c] = k;
                break;
            }
        }
        c++;
        i = j + 1;
    }
}

static int udb_map_file(udb_map_t* m, const char* fname)
{
    struct stat st;
    int fd;

    udb_map_clear(m);
    m->keyOf[0] = 0;
    for (int c = 1; c < 16; c++) m->keyOf[c] = (c < 7) ? c : -1;

    fd = open(fname, O_RDONLY);
    if (fd < 0) return 0;

    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return 0;
    }

    void* p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return 0;

    m->data = (char*)p;
    m->size = (size_t)st.st_size;
    udb_parse_header(m);

    /* 校验有序性：顺序扫一遍，统计有效行并确认 ID 升序。
       乱序时告警并退化为线性查找，避免二分返回错误结果。 */
    size_t pos = m->hasHeader ? (udb_line_end(m, 0) + 1) : 0;
    unsigned int prev = 0;
    int first = 1;

    m->sorted = 1;
    m->rows = 0;

    while (pos < m->size) {
        size_t e = udb_line_end(m, pos);
        unsigned int id = udb_parse_id(m, pos, e);

        if (id != 0xFFFFFFFFU) {
            if (!first && id < prev) m->sorted = 0;
            prev = id;
            first = 0;
            m->rows++;
        }

        pos = e + 1;
    }

    return 1;
}

/* 按 ID 升序的库做零索引二分 */
static int udb_find_id(const udb_map_t* m, unsigned int id, size_t* begin, size_t* end)
{
    size_t lo = 0, hi = m->size;

    if (m->data == NULL || m->size == 0) return 0;

    if (m->hasHeader) lo = udb_line_end(m, 0) + 1;

    if (!m->sorted) {
        while (lo < m->size) {
            size_t e = udb_line_end(m, lo);
            if (udb_parse_id(m, lo, e) == id) { *begin = lo; *end = e; return 1; }
            lo = e + 1;
        }
        return 0;
    }

    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        size_t b = udb_line_start(m, mid);
        size_t e = udb_line_end(m, b);
        unsigned int v = udb_parse_id(m, b, e);

        if (v == 0xFFFFFFFFU) { lo = e + 1; continue; }
        if (v == id) { *begin = b; *end = e; return 1; }
        if (v < id) lo = e + 1;
        else {
            if (b <= lo) return 0;
            hi = b;
        }
    }

    return 0;
}

/* 取一行里属于字段 key 的那一列到 dst，最多 cap-1 字节 */
static void udb_field(const udb_map_t* m, size_t begin, size_t end, int key, char* dst, size_t cap)
{
    int c = 0;
    size_t i = begin;

    dst[0] = 0;

    while (i <= end) {
        size_t j = i;
        while (j < end && m->data[j] != ',' && m->data[j] != '\t') j++;

        if (m->keyOf[c] == key) {
            size_t n = j - i;
            if (n >= cap) n = cap - 1;
            while (n > 0 && (m->data[i + n - 1] == '\r' || m->data[i + n - 1] == ' ')) n--;
            memcpy(dst, m->data + i, n);
            dst[n] = 0;
            return;
        }

        c++;
        i = j + 1;
    }
}

/* 把一行填进 users[] 的下一个槽，返回槽号 */
static int udb_fill(const udb_map_t* m, size_t begin, size_t end)
{
    char buf[128];
    int slot = userdb_slot;
    user_t* u = &users[slot];

    userdb_slot = (userdb_slot + 1) % USER_CACHE;

    free(u->data1); free(u->data2); free(u->data3); free(u->data4); free(u->data5);
    u->data1 = u->data2 = u->data3 = u->data4 = u->data5 = NULL;

    udb_field(m, begin, end, 0, buf, sizeof(buf));
    u->nr = (int)strtoul(buf, NULL, 10);

    udb_field(m, begin, end, 1, buf, sizeof(buf));
    u->data1 = strdup(buf);

    /* 姓名由 FIRST_NAME + LAST_NAME 合成，与 MMDVMHost 的显示口径一致 */
    char first[64], last[64], name[128];
    udb_field(m, begin, end, 2, first, sizeof(first));
    udb_field(m, begin, end, 3, last, sizeof(last));
    if (strlen(last) > 0 && strlen(first) > 0)
        snprintf(name, sizeof(name), "%s %s", first, last);
    else if (strlen(first) > 0)
        snprintf(name, sizeof(name), "%s", first);
    else
        snprintf(name, sizeof(name), "%s", last);
    u->data2 = strdup(name);

    udb_field(m, begin, end, 4, buf, sizeof(buf)); u->data3 = strdup(buf);
    udb_field(m, begin, end, 5, buf, sizeof(buf)); u->data4 = strdup(buf);
    udb_field(m, begin, end, 6, buf, sizeof(buf)); u->data5 = strdup(buf);

    return slot;
}

/* 中文区号段：与 MMDVMHost 的 isCnId 保持一致 */
static int udb_is_cn_id(unsigned int id)
{
    if (id >= 4600000U && id <= 4699999U) return 1;
    if (id >= 8600000U && id <= 8699999U) return 1;
    if (id >= 4540000U && id <= 4559999U) return 1;
    if (id >= 1000000U && id <= 1009999U) return 1;
    return 0;
}

/* 按 ID 查一条，命中返回 users[] 槽号，未命中 -1 */
int userdb_lookup_id(unsigned int id)
{
    size_t b, e;

    if (id == 0) return -1;

    if (udb_is_cn_id(id) && userdb_cn.data != NULL) {
        if (udb_find_id(&userdb_cn, id, &b, &e)) return udb_fill(&userdb_cn, b, e);
    }

    if (udb_find_id(&userdb_main, id, &b, &e)) return udb_fill(&userdb_main, b, e);

    return -1;
}

/* 按呼号查一条：库按 ID 排序，呼号只能线性扫。
   先查最近 32 条缓存，避免重复扫全库；再查中文库（详情更全），最后全球库。 */
int userdb_lookup_call(const char* call)
{
    char buf[64];
    int i;
    size_t pos, e;

    if (call == NULL || strlen(call) == 0) return -1;

    for (i = 0; i < USER_CACHE; i++) {
        if (users[i].data1 != NULL && strcasecmp(users[i].data1, call) == 0)
            return i;
    }

    if (userdb_cn.data != NULL) {
        pos = userdb_cn.hasHeader ? (udb_line_end(&userdb_cn, 0) + 1) : 0;
        while (pos < userdb_cn.size) {
            e = udb_line_end(&userdb_cn, pos);
            udb_field(&userdb_cn, pos, e, 1, buf, sizeof(buf));
            if (strcasecmp(buf, call) == 0) return udb_fill(&userdb_cn, pos, e);
            pos = e + 1;
        }
    }

    if (userdb_main.data != NULL) {
        pos = 0;
        while (pos < userdb_main.size) {
            e = udb_line_end(&userdb_main, pos);
            udb_field(&userdb_main, pos, e, 1, buf, sizeof(buf));
            if (strcasecmp(buf, call) == 0) return udb_fill(&userdb_main, pos, e);
            pos = e + 1;
        }
    }

    return -1;
}


void getNetworkInterface(char* info) {
    const unsigned int IFLISTSIZ = 25U;
    int n;

    FILE* fp = fopen("/proc/net/route" , "r");
    if (fp == NULL) {
        writelog(LOG_ERR,"Unabled to open /proc/route");
        return;
    }

    char* dflt = NULL;

    char line[100U];
    while (fgets(line, 100U, fp)) {
        char* p1 = strtok(line , " \t");
        char* p2 = strtok(NULL , " \t");

        if (p1 != NULL && p2 != NULL) {
            if (strcmp(p2, "00000000") == 0) {
            dflt = p1;
            break;
            }
        }
    }

    fclose(fp);

    if (dflt == NULL) {
        writelog(LOG_ERR,"Unable to find the default route");
        return;
    }

    char interfacelist[IFLISTSIZ][50+INET6_ADDRSTRLEN];
    for (n = 0U; n < IFLISTSIZ; n++) {
        interfacelist[n][0] = 0;
    }

    struct ifaddrs* ifaddr;
    if (getifaddrs(&ifaddr) == -1) {
        writelog(LOG_ERR,"getifaddrs failure");
        return;
    }

    unsigned int ifnr = 0U;
    struct ifaddrs* ifa;
    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL)
        continue;

        int family = ifa->ifa_addr->sa_family;
        if (family == AF_INET || family == AF_INET6) {
            char host[NI_MAXHOST];
            int s = getnameinfo(ifa->ifa_addr, family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6), host, NI_MAXHOST, NULL, 0, NI_NUMERICHOST);
            if (s != 0) {
                writelog(LOG_ERR,"getnameinfo() failed: %s\n", gai_strerror(s));
                continue;
            }
            if (family == AF_INET) {
                sprintf(interfacelist[ifnr], "%s:%s", ifa->ifa_name, host);
                writelog(LOG_INFO," IPv4: %s", interfacelist[ifnr]);
            } else {
                sprintf(interfacelist[ifnr], "%s:%s", ifa->ifa_name, host);
                writelog(LOG_INFO," IPv6: %s", interfacelist[ifnr]);
            }
            ifnr++;
        }
    }

    freeifaddrs(ifaddr);

    writelog(LOG_INFO," Default interface is : %s" , dflt);

    for (n = 0U; n < ifnr; n++) {
        char* p = strchr(interfacelist[n], '%');
        if (p != NULL)
          *p = 0;
        if (strstr(interfacelist[n], dflt) != 0) {
            strcpy((char*)info, interfacelist[n]);
            break;
        }
    }
}


int getInternetStatus(int i){
    char *hostname;
    struct hostent *hostinfo;

    hostname = "brandmeister.network";
    if (i%4 == 1) hostname = "news.brandmeister.network";
    if (i%4 == 2) hostname = "ask.brandmeister.network";
    if (i%4 == 3) hostname = "wiki.brandmeister.network";

    hostinfo = gethostbyname (hostname);

    if (hostinfo == NULL) return 0; else return 1;
}


void remove_all_chars(char* str, char c) {
    char *pr = str, *pw = str;
    while (*pr) {
        *pw = *pr++;
        pw += (*pw != c);
    }
    *pw = '\0';
}



void sanitize(char *line) {
    char *new;
    int index,indexN;

    new=strdup(line);
    if (new==NULL) printf("ERROR");

    index=0;
    indexN=0;

    while (line[index]) {
        if ((line[index]!='\'')&&(line[index]!='"')&&(line[index]!=0x0D)&&(line[index]!=0x0A)
            &&(!((line[index]==' ')&&(line[index+1]=='=')))&&(!((index>1)&&(line[index]==' ')&&(line[index-1]=='='))) ) {
            new[indexN++]=line[index];
        }
        index++;
    }
    new[indexN]=0;

    strcpy(line,new);
    free(new);
}



void initConfig(void) {
    int i;

    strcpy(nextionDriverLink,NEXTIONDRIVERLINK);
    /* 第二个虚拟串口默认不启用，保持原版行为；配置文件里写了 DashboardLink 才创建 */
    dashboardLink[0]=0;
    strcpy(nextionPort,NEXTIONPORT);
    strcpy(configFile1,CONFIGFILE);
    strcpy(configFile2,"");
    strcpy(groupsFile,GROUPSFILE);
    strcpy(usersFile,USERSFILE);
    strcpy(cnFile,CNFILE);
    strcpy(groupsFileSrc,GROUPSFILESRC);
    strcpy(usersFileSrc,USERSFILESRC);

    screenLayout=2;

    userDBDelimiter=',';
    userDBId=0;
    userDBCall=1;
    userDBName=34;  // fields 2 and 3
    userDBX1=4;
    userDBX2=5;
    userDBX3=6;

    RXfrequency=0;
    TXfrequency=0;
    location[0]=0;
    tempInF=0;

    for(i=0; i<14; i++) modeIsEnabled[i]=0;
    remotePort[0]=0;
    localPort[0]=0;
    transparentIsEnabled=0;
    sendFrameType=0;
    datafiledir[0]=0;
    groupsFile[0]=0;
    usersFile[0]=0;
    changepages=0;

    for (i=0; i<7; i++) modeIsEnabled[i]=0;
}



int readConfig(int filenr) {
    #define BUFFER_SIZE 200
    int found,ok;
    char configFile[200];

    ok=0;
    found=0;

    strcpy(configFile,"");
    if (filenr==1) strcpy(configFile,configFile1);
    if (filenr==2) strcpy(configFile,configFile2);

    if (strlen(configFile)==0) return 1;
    writelog(LOG_NOTICE,"Reading configuration file %s",configFile);

    FILE* fp = fopen(configFile, "rt");
    if (fp == NULL) {
        return -100-filenr;
    }

    changepages=0;
    removeDim=0;
    sleepWhenInactive=60;
    waitForLan=1;
    sendUserDataMask=0b00000010;

    char buffer[BUFFER_SIZE];
    while (fgets(buffer, BUFFER_SIZE, fp) != NULL) {
        sanitize(buffer);
        // since this is for Nextion displays, we assume Nextion is enabled,
        //  so we do not check this and only search for the screenLayout variable
        if (buffer[0] == '#') {
            continue;
        }
        if (buffer[0] == '[') {
            ok=0;
            if (strncmp(buffer, "[D-Star]", 8) == 0)             ok=C_DSTAR;
            if (strncmp(buffer, "[DMR]", 5) == 0)                ok=C_DMR;
            if (strncmp(buffer, "[System Fusion]", 15) == 0)     ok=C_YSF;
            if (strncmp(buffer, "[P25]", 5) == 0)                ok=C_P25;
            if (strncmp(buffer, "[NXDN]", 6) == 0)               ok=C_NXDN;
            if (strncmp(buffer, "[POCSAG]", 6) == 0)             ok=C_POCSAG;
            if (strncmp(buffer, "[M17]", 6) == 0)             	 ok=C_M17;
            if (strncmp(buffer, "[M17 Network]", 13) == 0)       ok=C_M17NET;
            if (strncmp(buffer, "[D-Star Network]", 16) == 0)    ok=C_DSTARNET;
            if (strncmp(buffer, "[DMR Network]", 13) == 0)       ok=C_DMRNET;
            if (strncmp(buffer, "[System Fusion Network]", 23) == 0) ok=C_YSFNET;
            if (strncmp(buffer, "[P25 Network]", 13) == 0)       ok=C_P25NET;
            if (strncmp(buffer, "[NXDN Network]", 14) == 0)      ok=C_NXDNNET;
            if (strncmp(buffer, "[Info]", 6) == 0)               ok=C_INFO;
            if (strncmp(buffer, "[Nextion]", 9) == 0)            ok=C_NEXTION;
            if (strncmp(buffer, "[Log]", 5) == 0)                ok=C_LOG;
            if (strncmp(buffer, "[Transparent Data]", 18) == 0)  ok=C_TRANSPARENT;
            if (strncmp(buffer, "[NextionDriver]", 15) == 0)     ok=C_NEXTIONDRIVER;
        }
        char* key   = strtok(buffer, " \t=\r\n");
        if (key == NULL)
            continue;

        char* value = strtok(NULL, "\r\n");
        if (value == NULL)
            continue;

        //1-20 = modes enabled/disabled
        if (ok<21) {
            if (strcmp(key, "Enable") == 0) {
                modeIsEnabled[ok] = (unsigned int)atoi(value);
                found++;
            }
        }

        if (ok==C_INFO) {
            if (strcmp(key, "RXFrequency") == 0) {
                RXfrequency = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"Found RX Frequency %d",RXfrequency);
                found++;
            }
            if (strcmp(key, "TXFrequency") == 0) {
                TXfrequency = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"Found TX Frequency %d",TXfrequency);
                found++;
            }
            if (strcmp(key, "Location") == 0) {
                remove_all_chars(value,'"');
                strcpy(location,value);
                writelog(LOG_NOTICE,"Found Location [%s]",location);
                found++;
            }
        }
        if (ok==C_NEXTION) {
            if (strcmp(key, "Port") == 0) {
                strcpy(nextionDriverLink,value);
                writelog(LOG_NOTICE,"Found Virtual Port [%s]",nextionDriverLink);
                found++;
            }
            /* 第二个虚拟串口，给仪表盘用。留空表示不创建。 */
            if (strcmp(key, "DashboardLink") == 0) {
                strcpy(dashboardLink,value);
                writelog(LOG_NOTICE,"Found Dashboard Virtual Port [%s]",dashboardLink);
                found++;
            }
            if (strcmp(key, "ScreenLayout") == 0) {
                screenLayout = (unsigned int)atoi(value);
                found++;
            }
            if (strcmp(key, "DisplayTempInFahrenheit") == 0) {
                tempInF = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"Showing temperature in %s", (tempInF==0) ? "Celsius" : "Farenheit" );
                found++;
            }
        }
/*
        if (ok==C_LOG) {
            if (strcmp(key, "FileLevel") == 0)
                loglevel = (unsigned int)atoi(value);
        }
*/

        if (ok==C_TRANSPARENT) {
            if (strcmp(key, "Enable") == 0) {
                transparentIsEnabled = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"Use Transparent Connection: %s", (transparentIsEnabled==0) ? "NO" : "YES");
                found++;
            }
            if (strcmp(key, "LocalPort") == 0) {
                strcpy(remotePort,value);    //yes! the local port from MMDVMHost is our remote port !
                writelog(LOG_NOTICE,"  Remote port: %s", remotePort);
                found++;
            }
            if (strcmp(key, "RemotePort") == 0) {
                strcpy(localPort,value);    //yes! the remote port from MMDVMHost is our local port !
                writelog(LOG_NOTICE,"  Local port: %s", localPort);
                found++;
            }
            if (strcmp(key, "SendFrameType") == 0) {
                sendFrameType = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"  Send Frame Type: %s", (sendFrameType==0) ? "NO" : "YES");
                found++;
            }
        }

        if (ok==C_NEXTIONDRIVER) {
            if (strcmp(key, "Port") == 0) {
                strcpy(nextionPort,value);
                writelog(LOG_NOTICE,"Found Nextion Port [%s]",nextionPort);
                found++;
            }
            if (strcmp(key, "LogLevel") == 0) {
                verbose=(unsigned int)atoi(value);
                if (verbose<0) verbose=0;
                if (verbose>4) verbose=4;
                found++;
            }
            if (strcmp(key, "DataFilesPath") == 0) {
                strcpy(datafiledir,value);
                if (datafiledir[strlen(datafiledir)-1]!='/') {
                    strcat(datafiledir,"/");
                }
                found++;
            }
            if (strcmp(key, "GroupsFile") == 0) {
                strcpy(groupsFile,value);
                found++;
            }
            if (strcmp(key, "GroupsFileSrc") == 0) {
                strncpy(groupsFileSrc,value,sizeof(groupsFileSrc)-1);
                groupsFileSrc[sizeof(groupsFileSrc)-1]=0;
                writelog(LOG_NOTICE,"Groups file will be fetched from [%s]",groupsFileSrc);
                found++;
            }
            if (strcmp(key, "DMRidFile") == 0) {
                strcpy(usersFile,value);
                found++;
            }
            if (strcmp(key, "DMRidFileCN") == 0) {
                strcpy(cnFile,value);
                found++;
            }
            if (strcmp(key, "DMRidFileSrc") == 0) {
                strncpy(usersFileSrc,value,sizeof(usersFileSrc)-1);
                usersFileSrc[sizeof(usersFileSrc)-1]=0;
                writelog(LOG_NOTICE,"Users file will be fetched from [%s]",usersFileSrc);
                found++;
            }
            //----- Users -----
            if (strcmp(key, "DMRidDelimiter") == 0) {
                userDBDelimiter=value[0];
                found++;
            }
            if (strcmp(key, "DMRidId") == 0) {
                userDBId=(unsigned int)atoi(value);
                if ((userDBId<1)||(userDBId>10))userDBId=1;
                userDBId--;
                found++;
            }
            if (strcmp(key, "DMRidCall") == 0) {
                userDBCall=(unsigned int)atoi(value);
                if ((userDBCall<1)||(userDBCall>10))userDBCall=2;
                userDBCall--;
                found++;
            }
            if (strcmp(key, "DMRidName") == 0) {
                if (value[1]==',') { value[1]=value[2]; value[2]=0; }
                userDBName=(unsigned int)atoi(value);
                if ((userDBName<1)||(userDBName>99))userDBName=34;
                found++;
            }
            if (strcmp(key, "DMRidX1") == 0) {
                userDBX1=(unsigned int)atoi(value);
                if ((userDBX1<1)||(userDBX1>10))userDBX1=5;
                userDBX1--;
                found++;
            }
            if (strcmp(key, "DMRidX2") == 0) {
                userDBX2=(unsigned int)atoi(value);
                if ((userDBX2<1)||(userDBX2>10))userDBX2=6;
                userDBX2--;
                found++;
            }
            if (strcmp(key, "DMRidX3") == 0) {
                userDBX3=(unsigned int)atoi(value);
                if ((userDBX3<1)||(userDBX3>10))userDBX3=7;
                userDBX3--;
                found++;
            }
            //----- ----- -----
            if (strcmp(key, "ChangePagesMode") == 0) {
                changepages = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"ChangePagesMode: %s", changepages ? "ON" : "OFF");
                found++;
            }
            if (strcmp(key, "RemoveDim") == 0) {
                removeDim = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"RemoveDim: %s", removeDim ? "ON" : "OFF");
                found++;
            }
            if (strcmp(key, "SleepWhenInactive") == 0) {
                sleepWhenInactive = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"SleepWhenInactive: %s", sleepWhenInactive ? "ON" : "OFF");
                found++;
            }

            if (strcmp(key, "ShowModesStatus") == 0) {
                showModesStatus = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"ShowModesStatus: %s", showModesStatus ? "ON" : "OFF");
                found++;
            }
            if (strcmp(key, "SendUserDataMask") == 0) {
                int base; if ((value[1]!=0)&&(value[1]=='b')) { base=2; value[0]=' ', value[1]=' '; } else { base=0; }
                sendUserDataMask = (unsigned int)strtol(value, NULL, base);
                writelog(LOG_NOTICE,"SendUserDataMask: %d %s | 0x%X", base, value, sendUserDataMask);
                found++;
            }
            if (strcmp(key, "WaitForLan") == 0) {
                waitForLan = (unsigned int)atoi(value);
                writelog(LOG_NOTICE,"WaitForLan: %s", waitForLan ? "ON" : "OFF");
                found++;
            }
        }
    }
    fclose(fp);

    if (found == 0) {
        writelog(LOG_ERR,"Found no data in config file %s.\n", configFile);
    }
    return found;
}


void readVersions(char *filename) {
  char buffer[102], *val;

//  printf("--- File  [%s]\n",filename);
  FILE* fp = fopen(filename, "rt");
  if (fp != NULL) {
    while (fgets(buffer, 100, fp) != NULL) {
        sanitize(buffer);
        val=strstr(buffer,"=");
        if (val==NULL) continue;
        val[0]=0; val++;
//        printf("Key [%s]\n",buffer);
//        printf("Val [%s]\n\n",val);
        if (strcmp(buffer,"PRETTY_NAME")==0) { strcpy(OSname,val); }
        if (strcmp(buffer,"Version")==0)     { strcpy(PIname,val); }
    }
    fclose(fp);
  }
}


int getDiskFree(int log){
  struct statfs sStats;
  char fname[250];
  int ok;

  strcpy(fname,datafiledir);
  strcat(fname,groupsFile);

  ok = statfs( fname, &sStats );
  if (ok==-1) {
    writelog(LOG_ERR,"No groups file found (%s), trying config file to calculate disk size",fname);
    ok = statfs( configFile1 , &sStats );
  }

  if( ok == -1 ) {
      writelog(LOG_ERR,"Unable to find any file to calculate disk size");
      return -1;
  } else {
    int size,free;
    //sizes in MB;
    size=((sStats.f_blocks/1024)*sStats.f_bsize)/1024;
    free=((sStats.f_bavail/1024)*sStats.f_bsize)/1024;
    if (log) {
        writelog(LOG_NOTICE,"Disk size : %d MB (%d free)",size,free);
    }
    // in PCT
    return (100*free)/size;
  }
}


int getHWinfo(char* info) {
    size_t n = 0;
    char *line = NULL;

    strcpy(info,"");
    FILE *fp = fopen("/proc/cpuinfo", "r");
    if (fp==NULL) return ENOENT;

    while (getline(&line, &n, fp) > 0) {
            if (strstr(line, "model name")) { sprintf(info,"%s",line); }
            if (strstr(line, "Model")) { sprintf(info,"%s",line); }
    }
    char *token;
    const char s[3] = ":\n";
    token = strtok(info, s);
    if ( token != NULL ) {
      token = strtok(NULL, s);
    }
    sprintf(info, "%s", token+1 );
    free(line);
    fclose(fp);
    return 0;
}

/* CPU 占用率（整机口径）：读 /proc/stat 首行，两次采样做差后再做指数平滑
   （等效最近约 30 秒平均，避免单核机器瞬时尖刺跳到 100%）。
   返回 0..100，读失败返回 -1。 */
int getCpuUsagePct(void) {
    static long long lastTotal = 0, lastIdle = 0;
    static int smooth = -1;
    FILE *fp = fopen("/proc/stat", "r");
    char line[256];
    if (fp == NULL) return -1;
    if (fgets(line, sizeof(line), fp) == NULL) { fclose(fp); return -1; }
    fclose(fp);

    long long v[10];
    int n = 0;
    char *p = line;
    while (*p && *p != ' ') p++;
    while (*p && n < 10) {
        while (*p == ' ') p++;
        if (*p < '0' || *p > '9') break;
        v[n++] = strtoll(p, &p, 10);
    }
    long long total = 0, idle = 0;
    int i;
    for (i = 0; i < n; i++) {
        total += v[i];
        if (i == 3 || i == 4) idle += v[i];
    }
    if (total <= 0) return -1;

    int pct;
    if (lastTotal > 0 && total > lastTotal) {
        long long dt = total - lastTotal;
        long long di = idle - lastIdle;
        if (di < 0) di = 0;
        int inst = (int)((dt - di) * 100.0 / dt + 0.5);
        if (inst < 0) inst = 0;
        if (inst > 100) inst = 100;
        pct = (smooth >= 0) ? (int)(inst * 0.3 + smooth * 0.7 + 0.5) : inst;
    } else if (smooth >= 0) {
        pct = smooth;
    } else {
        pct = (int)((total - idle) * 100.0 / total + 0.5);
    }
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    lastTotal = total;
    lastIdle = idle;
    smooth = pct;
    return pct;
}


int getMeminfo(char* info) {
    size_t n = 0;
    char *line = NULL;
    int i;

    strcpy(info,"");
    FILE *fp = fopen("/proc/meminfo", "r");
    if (fp==NULL) return ENOENT;

    while (getline(&line, &n, fp) > 0) {
            if (strstr(line, "MemTotal")) { sprintf(info,"%s",line); }
    }
    char *token;
    const char s[3] = ":\n";
    token = strtok(info, s);
    if ( token != NULL ) {
      token = strtok(NULL, s);
    }
    for(i=0; i<20; i++) { if (token[0]==0x20) token++; else break; }
    sprintf(info, "%s", token );
    free(line);
    fclose(fp);
    return 0;
}



#define LH_PAGES 	8
#define LH_INDEXES 	20
#define LH_FIELDS 	40


char data[LH_PAGES][LH_FIELDS][LH_INDEXES][100];
unsigned char startdata[LH_PAGES];
unsigned char LHinhibit;

void addLH(char* displaydatabuf ) {
    int i,f,field, test1, test2;
    char* split;
    char displaydata[1024];

    if (displaydatabuf==NULL) return;
    if ((displaydatabuf[0]=='L')&&(displaydatabuf[1]=='H'))return;
    strcpy(displaydata,displaydatabuf);
    displaydata[99]=0;
    writelog(LOG_DEBUG,"  LH: check [%s] on page %d",displaydata,page);
    if ((page<0)||(page>=LH_PAGES)) { writelog(LOG_ERR,"LH: nonexistent page"); return; }

    split=strstr(displaydata,"=");
    if ((split!=NULL)&&(strstr(displaydata,"MMDVM.status.val")!=NULL)) {
        split[0]=' ';
        statusval=atoi(split);
        return;
    }

    split=strstr(displaydata,".txt=");
    if (split==NULL) { return; }
    split[0]=0;
    i=strlen(displaydata);
    while(i>0) {i--; if ((displaydata[i]<'0')||(displaydata[i]>'9'))displaydata[i]=' '; }
    field=atoi(displaydata);
    split++;
    strncpy(data[page][field][0],split,99);
    writelog(LOG_DEBUG,"  LH: page %d field %d is [%s]",page,field,split);
    writelog(LOG_DEBUG,"  LH: statusval %d",statusval);

/*
     42 : Dstar type/my1/my2
     62 : DMR ID1
     70 : DMR ID2
     82 : YSF src
    102 : P25 source
    122 : NXDN source
    132 : POCSAG RIC
*/

    test1=((statusval==42)||(statusval==62)||(statusval==70)||(statusval==82)||(statusval==102)||(statusval==122)||(statusval==132));
    if (test1) { writelog(LOG_DEBUG,"NO LH Inhibit\n "); LHinhibit=0; }
/*
     41 : D-Star listening
     61 : DMR listening1
     64 : DMR Call end1
     69 : DMR listening2
     72 : DMR Call end2
     81 : YSF listening
    101 : P25 listening
    121 : NXDN listening
*/
    test2=((statusval==41)||(statusval==61)||(statusval==69)||(statusval==81)||(statusval==101)||(statusval==121)||(statusval==131)
            ||(statusval==64)||(statusval==72)
            );
    if (test2||LHinhibit) { writelog(LOG_DEBUG,"LH Inhibit\n "); LHinhibit=1; return; }

    if (startdata[page]==0) startdata[page]=1;
//printf("===page %d field %d index %d current[%s] split[%s] test[%c]\n",page,field,startdata[page],data[page][field][startdata[page]],split,test1?'Y':'N');
    if ( (page==0)||(test1) ) {
        startdata[page]++;
//												if (page>0)printf("-----------New index !-----------\n");
    }

    if (startdata[page]>=LH_INDEXES) startdata[page]=1;
    i=startdata[page];
    if ((page==0)||(test1)){
        for (f=0; f<LH_FIELDS; f++) { 
            strncpy(data[page][f][i],data[page][f][0],99); 
            strcpy(data[page][f][0],"");  // Clear each field right after copying
        }
        statusval=0;
    }
    strncpy(data[page][field][i],split,99);
    //printf("===write page%d field %d index %d split[%s] \n",page,field,i,split);
    //for (f=0;f<LH_FIELDS;f++) if (strlen(data[page][f][i])>0)printf("page %d index %d veld %d [%s]\n",page,i,f,data[page][f][i]);
}


void LHlist(int page,int aant) {
    int i,f,s;
    char text[100],tmp[50];

//nog niet OK
    if (aant>=LH_INDEXES)aant=LH_INDEXES;
    writelog(LOG_DEBUG,"Last Heard: page %d, %d lines",page,aant);

    for (i=0;i<aant;i++){
        s=startdata[page]-i; if (s<1) s+=LH_INDEXES;
//printf("--> %d --> %d  \n",i,s);
        for (f=0;f<LH_FIELDS;f++) {
            if (strlen(data[page][f][s])>1) {
                strncpy(tmp,data[page][f][s],48); tmp[49]=0;
                sprintf(text,"LH%dt%d.%s",i,f,tmp);
                sendCommand(text); usleep(50);
            }
        }
    }
}



void dumpLHlist(void) {
    int p,i,f;

//    for (p=0;p<LH_PAGES;p++) {
p=2;{
        printf("---------------------PAGE %d--(start %d)-------------------\n",p,startdata[p]);
        for (i=0;i<LH_INDEXES;i++){
            printf("Index %d : ",i);
            for (f=0;f<LH_FIELDS;f++) {
                if (strlen(data[p][f][i])>6) printf("(%d)t%d [%s]  ",startdata[p],f,data[p][f][i]);
            }
            printf("\n");
        }
    }
}


void sendScreenData(unsigned int pagenr) {
    int field;
    char text[100];

    if (pagenr==0xFE) pagenr=0;
    if (pagenr>LH_PAGES) { writelog(LOG_ERR,"Refresh Screen: nonexistent page"); return; }

    writelog(LOG_DEBUG,"Refresh Screen: sending fields for page %d",pagenr);
    for (field=0; field<LH_FIELDS; field++){
        sprintf(text,"t%d.%s",field,data[pagenr][field][startdata[page]]);
        if (strlen(data[pagenr][field][startdata[page]])>0) {
            writelog(LOG_DEBUG," LH: sending %s",text);
            sendCommand(text);
        }
    }
    writelog(LOG_DEBUG,"Refresh Screen: sending fields done");
}



int search_group(int nr, group_t a[], int m, int n)
{
    writelog(LOG_DEBUG,"--- Group search for ID %d (%d - %d)",nr,m,n);
    if (nr==0) return -1;
    if (m>n) return -1;

    if(m == n) {
        if(a[n].nr == nr) { return n; } else  return -1;
    }

    if((n-m)<2) {
        if(a[n].nr == nr) { return n; } else  return -1;
    }

    int middle=(m+n)/2;
    if(a[middle].nr==nr)  return middle;
    else
    if(nr > a[middle].nr) return search_group(nr, a, middle, n);
    else
    if(nr < a[middle].nr) return search_group(nr, a, m, middle);

    return -1;
}


/* 兼容上游调用签名：users/起始/结束参数已无用，实际查询走 mmap 二分 */
int search_user_index_for_ID(int nr, user_t a[], int m, int n)
{
    (void)a; (void)m; (void)n;
    return userdb_lookup_id((unsigned int)nr);
}


int search_user_array_for_CALL(char* call, user_call_idx_t a[], int m, int n)
{
    (void)a; (void)m; (void)n;
    return userdb_lookup_call(call);
}


int search_user_index_for_CALL(char* call, user_call_idx_t a[], int m, int n){
    (void)a; (void)m; (void)n;
    return userdb_lookup_call(call);
}


void print_groups() {
    int i;

    for (i=0; i<nmbr_groups;i++)
        printf("Group %5d: %d = [%s]\n", i, groups[i].nr, groups[i].name);
}

void print_users() {
    int i;

    for (i=0; i<USER_CACHE; i++) {
        if (users[i].data1 == NULL) continue;
        printf("User %5d: %d = [%s][%s][%s][%s][%s]\n", i, users[i].nr, users[i].data1, users[i].data2, users[i].data3, users[i].data4, users[i].data5);
    }
}

void print_call_id() {
    int i;

    for (i=0; i<USER_CACHE; i++) {
        if (users[i].data1 == NULL) continue;
        printf("User %15s: %d\n", users[i].data1, users[i].nr);
    }
}



int insert_user_call_idx(user_call_idx_t table[], int index, void *call, int nr){
    (void)table; (void)index; (void)call; (void)nr;
    return 1;
}


int insert_user(user_t table[], int nr, void *new_data1, void *new_data2, void *new_data3, void *new_data4, void *new_data5)
{
    (void)table; (void)nr; (void)new_data1; (void)new_data2;
    (void)new_data3; (void)new_data4; (void)new_data5;
    return 1;
}



int insert_group(group_t table[], int nr, void *new_data){
    char *m;

    if (nmbr_groups>=MAXGROUPS) {
        writelog(LOG_ERR,"  Maximum of %d groups reached. Not adding more groups.",nmbr_groups);
        return 0;
    }

    m = malloc(256);
    if (m==NULL) return 0;
    free(m);

    table[nmbr_groups].nr = nr;

    int size;
    size=strlen(new_data)+1;
    table[nmbr_groups].name = malloc(size);
    memcpy(table[nmbr_groups].name,new_data,size);
    nmbr_groups++;

    return 1;
}



int cmpstringp( const void* a, const void* b)
{
    (void)a; (void)b;
    return 0;
}


void readGroups(void){
#define BUFFER_SZ 100
    char fname[250];

    strcpy(fname,datafiledir);
    strcat(fname,groupsFile);

    writelog(LOG_NOTICE,"  Reading groups from %s",fname);

    nmbr_groups=0;

    FILE* fp = fopen(fname, "rt");
    if (fp == NULL) {
        writelog(LOG_WARNING, " ERROR: Couldn't open the groups file %s.",fname);
        return;
    }

    char buffer[BUFFER_SZ];
    int nr;
    insert_group(groups, 0, "");
    while (fgets(buffer, BUFFER_SZ, fp) != NULL) {
        nr=0;
        char* key   = strtok(buffer, " \":");
        if (key == NULL) continue;
        nr=atoi(key);

        key   = strtok(NULL, ":\"");
        if (key == NULL)
            continue;

        key   = strtok(NULL, ":\"");
        if (key == NULL) continue;

//        printf("Pushing %d %s \n",nr, key);fflush(NULL);
        if (insert_group(groups, nr, key)==0) break;
    }
    fclose(fp);
    writelog(LOG_NOTICE,"  Read %d groups.",nmbr_groups);
}


void convertStoDHMS(long int age,char * DHMS) {
    int temp;

    if (age>INT_MAX) age=INT_MAX;
    temp=age/86400;
    sprintf(DHMS,"%d days",temp);
    if (temp>2) return;
    temp=age/3600;
    sprintf(DHMS,"%d hour",temp);
    if (temp>2) return;
    temp=age/60;
    sprintf(DHMS,"%d min",temp);
    if (temp>2) return;
    sprintf(DHMS,"%d s",temp);
}



void updateDB(int age) {
    struct stat attr;
    char fname[250], cmd[550],text[120],tmp[100],dt[50],unit[20];
    int ok;

    time_t nu = time(NULL);
    tmp[0]=0;

    strcpy(fname,datafiledir);
    strcat(fname,groupsFile);
    ok=stat(fname, &attr);
    if (ok!=0) {
        sprintf(tmp," No Groups file found");
        writelog(LOG_ERR,tmp);
    } else {
        strftime(dt, 50, "%Y-%m-%d %H:%M:%S", localtime(&attr.st_mtime));
        convertStoDHMS(nu-attr.st_mtime,unit);
        sprintf(tmp," Groups file : %s (%s old)",dt,unit);
        writelog(LOG_NOTICE,tmp);
    }
    if (age>0) {
      if ((ok!=0)||(nu-attr.st_mtime>age)) {
        sprintf(text, "msg1.txt=\"Updating ...\"");
        sendCommand(text);
        if (strcmp(groupsFileSrc,GROUPSFILESRC)!=0) writelog(LOG_NOTICE," Fetching groups from %s",groupsFileSrc);
        sprintf(cmd, "wget %s -O /tmp/groups >/dev/null 2>&1 && touch /tmp/groups && mv /tmp/groups %s",groupsFileSrc,fname);
        ok=system(cmd);
        if (ok!=0) {
            sprintf(text, "msg.txt=\"Groups file update failed.\"");
            sendCommand(text);
            sprintf(tmp," ERROR: Groups file update failed (%d)",ok);
            writelog(LOG_ERR,tmp);
        } else {
            sprintf(tmp," Groups file downloaded");
            writelog(LOG_NOTICE,tmp);
        }
      } else {
        sprintf(text, "msg.txt=\"Files too young. Not updating.\"");
        sendCommand(text);
      }
    }
    sprintf(text, "msg1.txt=\"%s\"",tmp);
    if (age<3000000) sendCommand(text);

    if (usersFile[0]=='/') strcpy(fname,usersFile);
    else { strcpy(fname,datafiledir); strcat(fname,usersFile); }
    ok=stat(fname, &attr);
    if (ok!=0) {
        sprintf(tmp," No Users file found");
        writelog(LOG_ERR,tmp);
    } else {
        strftime(dt, 50, "%Y-%m-%d %H:%M:%S", localtime(&attr.st_mtime));
        convertStoDHMS(nu-attr.st_mtime,unit);
        sprintf(tmp," Users file : %s (%s old)",dt,unit);
        writelog(LOG_NOTICE,tmp);
    }
    /* 呼号库由仪表盘的 mmdvm-ids-github-sync 统一维护（云端预合并、按 sha256
       增量下载）。这里不再自行 wget radioid.net 的 17MB 原始库，否则会把
       ids-world.csv 覆盖成另一套格式，MMDVMHost 与本程序都读错。 */
    sprintf(text, "msg2.txt=\"%s\"",tmp);
    if (age<3000000) sendCommand(text);
}


void readUserDB(void){
    char fname[250];
    int i;
    struct timespec start, stop;

    userdb_unmap();
    nmbr_users = 0;
    userdb_slot = 0;

    for (i=0; i<USER_CACHE; i++) {
        free(users[i].data1);
        free(users[i].data2);
        free(users[i].data3);
        free(users[i].data4);
        free(users[i].data5);
        users[i].nr = 0;
        users[i].data1 = users[i].data2 = users[i].data3 = users[i].data4 = users[i].data5 = NULL;
    }

    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &start);

    /* DMRidFile / DMRidFileCN 可以是绝对路径（默认指向 /etc/mmdvm/ 下的
       共享库），也可以只写文件名，此时相对 DataFilesPath */
    if (usersFile[0]=='/') strcpy(fname,usersFile);
    else { strcpy(fname,datafiledir); strcat(fname,usersFile); }
    if (udb_map_file(&userdb_main, fname)) {
        writelog(LOG_NOTICE,"  Mapped %u global IDs from %s (sorted=%d)",userdb_main.rows,fname,userdb_main.sorted);
        if (!userdb_main.sorted)
            writelog(LOG_WARNING,"  %s is not sorted by RADIO_ID, using linear search.",fname);
        nmbr_users += (int)userdb_main.rows;
    } else {
        writelog(LOG_WARNING,"  ERROR: Couldn't map the global ID file %s.",fname);
    }

    /* 中文库缺失不影响全球库使用，只丢掉姓名/城市/省份/国家 */
    if (cnFile[0]=='/') strcpy(fname,cnFile);
    else { strcpy(fname,datafiledir); strcat(fname,cnFile); }
    if (udb_map_file(&userdb_cn, fname)) {
        writelog(LOG_NOTICE,"  Mapped %u CN IDs from %s (sorted=%d)",userdb_cn.rows,fname,userdb_cn.sorted);
        if (!userdb_cn.sorted)
            writelog(LOG_WARNING,"  %s is not sorted by RADIO_ID, using linear search.",fname);
        nmbr_users += (int)userdb_cn.rows;
    } else {
        writelog(LOG_NOTICE,"  No CN ID file %s, only global IDs available.",fname);
    }

    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &stop);
    double result = (stop.tv_sec - start.tv_sec) * 1e3 + (stop.tv_nsec - start.tv_nsec) / 1e6;

    writelog(LOG_NOTICE,"  Mapped %d users in %0.0f ms (no heap copy).",nmbr_users,result);
}


void readUsersGroups(void) {
    writelog(LOG_NOTICE,"Clearing users and groups ...");
    int i;

    for (i=nmbr_groups-1;i>=0;i--) {
        free(groups[i].name);
    }
    for (i=0; i<USER_CACHE; i++) {
        free(users[i].data1);
        free(users[i].data2);
        free(users[i].data3);
        free(users[i].data4);
        free(users[i].data5);
        users[i].data1 = users[i].data2 = users[i].data3 = users[i].data4 = users[i].data5 = NULL;
    }

    writelog(LOG_NOTICE,"Re-reading users and groups ...");
    readGroups();
    readUserDB();
}


pid_t proc_find(const char* name)
{
    DIR* dir;
    struct dirent* ent;
    char buf[512];

    long  pid,mypid;
    char pname[100] = {0,};
    char state;
    FILE *fp=NULL; 

    if (!(dir = opendir("/proc"))) {
//        perror("can't open /proc");
        return -1;
    }
    mypid=getpid();

    while((ent = readdir(dir)) != NULL) {
        long lpid = atol(ent->d_name);
        if ((lpid < 0)||(lpid == mypid))
            continue;
        snprintf(buf, sizeof(buf), "/proc/%ld/stat", lpid);
        fp = fopen(buf, "r");

        if (fp) {
            if ( (fscanf(fp, "%ld (%[^)]) %c", &pid, pname, &state)) != 3 ){
                writelog(LOG_DEBUG,"fscanf failed");
                fclose(fp);
                closedir(dir);
                return -1; 
            }
            if (!strcmp(pname, name)) {
                fclose(fp);
                closedir(dir);
                return (pid_t)lpid;
            }
            fclose(fp);
        }
    }
closedir(dir);
return -1;
}



int openTalkingSocket(void) {
    const char* hostname="127.0.0.1"; /* localhost */
    struct addrinfo hints;

    if (transparentIsEnabled==0) return 0;

    memset(&hints,0,sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = 0;
    hints.ai_flags    = AI_ADDRCONFIG;

    writelog(LOG_DEBUG,"Try to open socket to %s:%s", hostname,remotePort);
    int err=getaddrinfo(hostname,remotePort,&hints,&display_addr);
    if (err!=0) {
        writelog(LOG_ERR,"Transparent Connection: failed to resolve remote socket address (err=%d)",err);
        writelog(LOG_ERR,"  getaddrinfo: %s\n", gai_strerror(err));
        return 0;
    }

    display_TXsock=socket(display_addr->ai_family,display_addr->ai_socktype,display_addr->ai_protocol);
    if (display_TXsock==-1) {
        writelog(LOG_ERR,"Transparent Connection: %s",strerror(errno));
        return 0;
    }

    writelog(LOG_NOTICE,"Transparent Connection: talking socket open, fd=%d",display_TXsock);

    return 1;
}


int sendTransparentData(int display,char* msg) {
    return sendScreenRaw((const unsigned char*)msg, strlen(msg));
}


/* 把任意长度的屏幕数据切成 MMDVM 透传帧发出去。
   原来 sendTransparentData 用 strncpy 拷 95 字节，一帧只能带不到 95 字节，
   刷 .tft 时一个 4096 字节的数据块要拆 44 帧，且超过 95 字节的部分直接被丢掉。
   这里按 128 字节（STM32 m_serial_buffer 上限）分片，每片单独成帧。

   ch 决定走哪条通道：
     0x80 = 业务数据。MMDVMHost 的显示数据与刷屏数据都走它，STM32 常态原样写 UART2，
            刷机态静默丢弃。
     0x82 = 仪表盘通道。仪表盘推给屏幕的文本/指令走它，STM32 单独暂存，
            按整条 Nextion 指令边界搬进 UART2，与 0x80 的数据互不覆盖。

   两条通道都不在尾部补 FF FF FF：FF FF FF 是 Nextion 指令结束符，
   由调用方自己带（sendCommand 会补），刷屏时每一块 4096 字节数据里更不能夹带它。 */
int sendScreenRawCh(const unsigned char* data, int len, unsigned char ch) {
    int off = 0, chunk;

    if ((transparentIsEnabled == 0) || (display_TXsock < 1)) return 0;
    if (len <= 0) return 1;

    while (off < len) {
        unsigned char frame[131];
        chunk = len - off;
        if (chunk > 128) chunk = 128;
        frame[0] = ch;
        memcpy(&frame[1], data + off, chunk);

        if (sendto(display_TXsock, frame, chunk + 1, 0,
                   display_addr->ai_addr, display_addr->ai_addrlen) == -1) {
            writelog(LOG_ERR, "Transparent Send: %s", strerror(errno));
            return 0;
        }
        off += chunk;
    }
    return 1;
}


int sendScreenRaw(const unsigned char* data, int len) {
    return sendScreenRawCh(data, len, 0x80);
}


int openListeningSocket(void) {
    int rv;
    struct addrinfo hints, *servinfo, *p;
    struct sockaddr_in *addr;

    writelog(LOG_DEBUG,"Try to open listening socket %s", localPort);

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC; // set to AF_INET to force IPv4
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE; // use my IP

    if ((rv = getaddrinfo(NULL, localPort, &hints, &servinfo)) != 0) {
        writelog(LOG_ERR, "getaddrinfo: %s", gai_strerror(rv));
        return 0;
    }
    for(p = servinfo; p != NULL; p = p->ai_next) {
        addr = (struct sockaddr_in *)p->ai_addr; 
        writelog(LOG_NOTICE,"Try to bind %s ...",inet_ntoa((struct in_addr)addr->sin_addr));

        if ((display_RXsock = socket(p->ai_family, p->ai_socktype,
                p->ai_protocol)) == -1) {
            writelog(LOG_ERR,"listener: socket");
            continue;
        }
        if (bind(display_RXsock, p->ai_addr, p->ai_addrlen) == -1) {
            close(display_RXsock);
            writelog(LOG_ERR,"listener: bind");
            continue;
        }
        break;
    }
    if (p == NULL) {
        writelog(LOG_ERR, "listener: failed to bind socket");
        return 0;
    }
    fcntl(display_RXsock, F_SETFL, O_NONBLOCK);
    freeaddrinfo(servinfo);
    writelog(LOG_NOTICE,"Transparent Connection: listening socket open, fd=%d",display_RXsock);
    return 1;
}
