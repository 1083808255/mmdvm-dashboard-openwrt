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
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <syslog.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <time.h>

#include "NextionDriver.h"
#include "basicFunctions.h"
#include "processCommands.h"
#include "processButtons.h"
#include "helpers.h"

const char *signame[]={"INVALID", "SIGHUP", "SIGINT", "SIGQUIT", "SIGILL", "SIGTRAP", "SIGABRT", "SIGBUS", "SIGFPE", "SIGKILL", "SIGUSR1", "SIGSEGV", "SIGUSR2", "SIGPIPE", "SIGALRM", "SIGTERM", "SIGSTKFLT", "SIGCHLD", "SIGCONT", "SIGSTOP", "SIGTSTP", "SIGTTIN", "SIGTTOU", "SIGURG", "SIGXCPU", "SIGXFSZ", "SIGVTALRM", "SIGPROF", "SIGWINCH", "SIGPOLL", "SIGPWR", "SIGSYS", NULL};

char mux[100];
char mmdvmPort[100];
char nextionPort[100];
char nextionDriverLink[100];

/* 第二个虚拟串口：给仪表盘用。
   两个虚拟串口写进来的 Nextion 指令都由本程序转给屏幕，
   屏幕回传的按键事件只回给 MMDVMHost 那一路（fd1），仪表盘那一路只写不读。 */
char muxB[100];
char dashPort[100];
char dashboardLink[100];
char configFile1[200],configFile2[200];
char datafiledir[500];
char groupsFile[100],usersFile[100],cnFile[100];
char groupsFileSrc[200],usersFileSrc[200];
int verbose, screenLayout;
char OSname[100],PIname[100];

int gelezen,check;
unsigned char inhibit;
int page,statusval,changepages,removeDim,sleepWhenInactive,showModesStatus,waitForLan,alwasSendUserData,sendUserDataMask;
char userDBDelimiter;
int userDBId,userDBCall,userDBName,userDBX1,userDBX2,userDBX3;
long sleepTimeOut;
char ipaddr[100];
unsigned int RXfrequency,TXfrequency;
char location[90];
unsigned char tempInF;
group_t groups[MAXGROUPS];
/* 只保留最近查到的 USER_CACHE 条，库本体 mmap 共享，不再整份驻留堆 */
user_t users[USER_CACHE];
int nmbr_groups, nmbr_users;

int signal_action = 0;
int fd1,fd2;
/* 仪表盘虚拟串口的主端 fd，-1 表示没有启用 */
int fd1b=-1;
int display_TXsock;
int display_RXsock;
struct addrinfo* display_addr;

char DisplayInfo[8][30];

int become_daemon,ignore_other;
int modeIsEnabled[20];
int netIsActive[10];

int transparentIsEnabled,sendFrameType;
char remotePort[10],localPort[10];

char TXbuffer[1024],RXbuffer[1024];

char* RGBtoNextionColor(int RGB);
void sendCommand(char *cmd);
void writelog(int level, char *fmt, ...);

const char ENDMRKR[4]="\xFF\xFF\xFF\x00";
int RXtail=0;
char RXbuffertemp[1024];
int sockRXtail=0;
char sockRXbuffertemp[1024];

/* modem 模式下屏幕的原始回传字节队列。
   屏幕普通应答以 FF FF FF 结尾，会被 checkListeningSocket() 切包交给 handleButton()；
   但刷 .tft 时屏幕只回单个 0x05、没有结束符，必须单独存一份裸字节，
   否则分块握手永远等不到应答。 */
unsigned char RAWRXbuffer[2048];
int RAWRXtail=0;

int open_nextion_serial_port(char* devicename, long BAUD);
void checkListeningSocket(void);



// this function tranforms RGB to nextion 5/6/5 bit
char* RGBtoNextionColor(int RGB){
    static char color[10];
    unsigned int R=(RGB>>16)&0x0000FF;
    unsigned int G=(RGB>> 8)&0x0000FF;
    unsigned int B=(RGB>> 0)&0x0000FF;
    int n=(((R>>3)<<11) + ((G>>2)<<5) + ((B>>3)));
    sprintf(color,"%d",n);
    return color;
}


void writelog(int level, char *fmt, ...)
{
    va_list args;
    char str[1024];

    va_start(args, fmt);
    vsnprintf(str, 1024, fmt, args);
    va_end(args);

    if (verbose>(level-4)) {
        if ( (become_daemon==TRUE) ) {
            str[98]='.';str[99]='.';str[100]='.'; str[101]=0; 
                if (!((str[5]=='2')&&(str[20]==' ')&&(strlen(str)==30))) syslog(level, "%s", str);
        } else {
            printf("%s\n",str);
        }
    }
}


/* 统一的屏幕写入：串口直连走 fd2，modem 模式走 MMDVM 透传帧。
   modem 模式下 MMDVM.ini 必须有 [Transparent Data] Enable=1 且 sendFrameType=1，
   MMDVMHost 才会把透传帧原样转给 STM32（CTA 全透传，无长度截断）。
   ch 是 MMDVM 帧类型：
     0x80 = 业务数据（MMDVMHost 与屏幕的显示数据，STM32 常态写 UART2）
     0x82 = 仪表盘通道（仪表盘推给屏幕的文本，STM32 单独暂存后按整条指令搬出）
   两条流在 STM32 内各走各的缓冲，互不覆盖。 */
static int screen_write_ch(const unsigned char *buf, int len, unsigned char ch) {
    if (fd2 > 0)
        return write(fd2, buf, len);
    return sendScreenRawCh(buf, len, ch) ? len : -1;
}

static int screen_write(const unsigned char *buf, int len) {
    return screen_write_ch(buf, len, 0x80);
}

/* 统一的屏幕读取：串口直连读 fd2；modem 模式从 RAWRXbuffer 取
   （checkListeningSocket() 已把上行帧的 payload 追加进去）。
   上行帧的三种前缀（0x82 仪表盘通道、0x80 串口直通、0x90 透传）都在那里剥掉。 */
static int screen_read(unsigned char *buf, int len) {
    int n, i;
    if (fd2 > 0)
        return read(fd2, buf, len);
    if (RAWRXtail <= 0 || len <= 0)
        return 0;
    n = (RAWRXtail < len) ? RAWRXtail : len;
    for (i = 0; i < n; i++) buf[i] = RAWRXbuffer[i];
    RAWRXtail -= n;
    if (RAWRXtail > 0) memmove(RAWRXbuffer, RAWRXbuffer + n, RAWRXtail);
    return n;
}

/* ch 选择下发通道：
     0x80 = 业务数据（NextionDriver 自己生成的显示内容、刷屏数据块）
     0x82 = 仪表盘通道（dashFeed 转来的仪表盘指令）
   STM32 把 0x82 单独暂存，按整条指令边界搬进 UART2，不会和 0x80 的数据交错。 */
static void sendCommandCh(char *cmd, unsigned char ch){
    if (strlen(cmd)>0) {
        char tmp[1000];
        snprintf(tmp, sizeof(tmp), "%s", cmd);
        int n = strlen(tmp);
        tmp[n++] = (char)0xFF; tmp[n++] = (char)0xFF; tmp[n++] = (char)0xFF;
        if (screen_write_ch((const unsigned char*)tmp, n, ch) > 0) {
            writelog(LOG_DEBUG," TX(%02X):  %s",ch,cmd);
            if (fd2 > 0) {
                if (screenLayout==4)
                    usleep(87*(strlen(cmd)+1));     // High speed, should be the low number
                else
                    usleep(1042*(strlen(cmd)+1));   // 9600, needs longer usleep
            }
        }
        addLH(cmd);
    }
    if (!become_daemon)fflush(NULL);
}

void sendCommand(char *cmd){
    sendCommandCh(cmd, 0x80);
}


/* 把屏幕型号/固件写到共享文件（tmpfs，重启自然失效），
   仪表盘每次进电台信息页面直接读，不用自己探测屏幕。 */
static void writeDisplayInfoFile(int flash) {
    FILE *df = fopen("/tmp/nextion-display-info.json", "w");
    if (df == NULL) return;
    char m[40]={0};
    strncpy(m, DisplayInfo[3], sizeof(m)-1);
    char *us = strchr(m, '_'); if (us) *us=0;
    fprintf(df, "{\"screen\":\"%s\",\"screenfw\":\"%s\",\"flashKb\":%d,\"t\":%ld}\n",
            m, DisplayInfo[4], flash/1024, (long)time(NULL));
    fclose(df);
}

int checkDisplay(char *model) {
    /* 缓冲区要能放下「已收字节 + 终止符」。
       终止符写在 buffer[d]（d 为累计收到的字节数），所以数组长度必须
       严格大于一次能收的最大字节数。原来写 buffer[200] 而读取上限也是
       200 字节，d 一旦到 200 就会写 buffer[200]，正好压在栈保护 canary
       上，函数返回时 __stack_chk_fail 直接 SIGSEGV。 */
    char buffer[256];
    char* p;
    int i,r,d;
    int flashsize=0;
    r = 0;
    d=0;

    for (i=0;i<8;i++)DisplayInfo[i][0]=0;

    strcpy(model,"");
    for (i=0; i<3; i++) {
        writelog(LOG_DEBUG,"Checking display ...");
        screen_write((const unsigned char*)"\xFF\xFF\xFF",3);
        screen_write((const unsigned char*)"connect",7);
        screen_write((const unsigned char*)"\xFF\xFF\xFF",3);

        /* 等应答的同时必须主动泵收包。
           modem 模式下屏幕字节经 MMDVMHost 的透传通道从 UDP 回来，
           只有 checkListeningSocket() 会把它追加进 RAWRXbuffer。
           本函数在主循环之前调用，若不在这里轮询，
           screen_read() 永远读到空队列，三次 connect 全部超时，
           日志就会稳定报 "No Nextion display found."。 */
        r = 0;
        d = 0;  /* 每轮 connect 都从缓冲区起点重收，上一轮的残留字节不再参与拼接 */
        {
            int w, n;
            for (w = 0; w < 25; w++) {
                checkListeningSocket();
                if (d > (int)sizeof(buffer) - 2) break;
                n = screen_read((unsigned char*)&buffer[d], (int)sizeof(buffer) - 1 - d);
                if (n > 0) {
                    d += n;
                    buffer[d]=0;
                    /* 屏幕回包可能分几片到达，攒到出现 ENDMRKR 才算收完整 */
                    if (strstr(buffer,ENDMRKR)!=NULL) { r=d; break; }
                } else {
                    usleep(20000);
                }
            }
        }
        /* 应答已在本轮收完并写好终止符（下标 d 恒在 buffer 内），
           不能再按 r 二次拼接，否则 d 会重复累加、终止符被顶出数组。 */
        //comok <touch(1)/notouch(0)>,reserved,model,fw ver,mcu,s/n,flash size
        if (r>0) {
            //writelog(LOG_DEBUG,"Received %d bytes",r);
            p=strstr(buffer,ENDMRKR);
            if (p==NULL) { usleep (200000); continue; } else { p[0]=0; }
            p=strstr(buffer,"comok");
            r=0;
            if (p!=NULL) {
                /* DisplayInfo 每行只有 30 字节，屏幕回来的整条 comok 可能更长，
                   按行截断，避免越过数组写到相邻全局变量。 */
                strncpy(DisplayInfo[r],p,sizeof(DisplayInfo[r])-1);
                DisplayInfo[r][sizeof(DisplayInfo[r])-1]=0;
                p = strtok (buffer,",");
                while (p != NULL) {
                    if (r<7) r++; else break;
                    strncpy(DisplayInfo[r],p,sizeof(DisplayInfo[r])-1);
                    DisplayInfo[r][sizeof(DisplayInfo[r])-1]=0;
                    //printf ("%d: %s\n",r,p);
                    p = strtok (NULL, ",");
                }
                if (r==7) {
                    writelog(2,"Found Nextion display");
                    writelog(2," %s display model %s",DisplayInfo[1][6]=='1' ? "Touch" : "No touch",DisplayInfo[3]);
                    writelog(2," FW %s, MCU %s",DisplayInfo[4],DisplayInfo[5]);
                    writelog(2," Serial %s",DisplayInfo[6]);
                    writelog(2," Flash size %s",DisplayInfo[7]);

                    flashsize=atoi(DisplayInfo[7]);
                    p=strstr(DisplayInfo[3],"_"); if (p!=NULL) p[0]=0;
                    strcpy(model,DisplayInfo[3]);

                    break;
                }
            }
        }
        sleep(1);
    }
    return flashsize;
}


void updateDisplay(void) {
    int flashsize,filesize,ok,i,r,baudrate,blocks;
    char model[50],text[150];
    char buffer[4096],bestand[1024];
    struct dirent *de;
    time_t tijd;
    FILE *ptr;

    if (screenLayout==4) {
            baudrate=115200;
        } else {
            baudrate=9600;
        }

    writelog(2,"Trying to update display ...");
    sprintf(text, "msg1.txt=\"Trying to update display ...\"");
    sendCommand(text);
    flashsize=checkDisplay(model);
    strcat(model,".tft");
    if (flashsize==0) {
        sprintf(text, "msg.txt=\"Could not communicate with display.\"");
        sendCommand(text);
        writelog(LOG_ERR,"Could not communicate with display. Cannot update ..."); return; 
    }
    //search model file
    ok=0;
    DIR *dr = opendir(datafiledir);
    if (dr == NULL)  // opendir returns NULL if couldn't open directory 
    {
        sprintf(text, "msg.txt=\"Could not open DataFilesPath directory.\"");
        sendCommand(text);
        writelog(LOG_ERR,"Could not open DataFilesPath directory" );
        return;
    }
    while (((de = readdir(dr)) != NULL)&&(!ok))
        if (strcasecmp(de->d_name,model)==0) {
            writelog(LOG_DEBUG,"FOUND %s", de->d_name);
            strcpy(model,de->d_name);
            ok=1;
        }
    closedir(dr);
    if (ok==0) {
        sprintf(text, "msg.txt=\"Could not find display update file (%s).\"",model);
        sendCommand(text);
        writelog(LOG_ERR,"Could not find display update file (%s)",model ); 
        return;
        }
    sprintf(bestand,"%s/%s",datafiledir,model);
    ptr = fopen(bestand,"rb");
    if (ptr==NULL) {
        sprintf(text, "msg.txt=\"Could not open file %s\"",model);
        sendCommand(text);
        writelog(LOG_ERR,"Could not open file %s",model); 
        return; 
    }
    //file size ? 
    fseek(ptr, 0L, SEEK_END);
    filesize = ftell(ptr);
    if (filesize<1) {
        sprintf(text, "msg.txt=\"Unable to get TFT file size\"");
        sendCommand(text);
        writelog(LOG_ERR,"Unable to get TFT file size"); 
        return;
    }
    //not to big for display flash ?
    if (filesize>flashsize) {
        sprintf(text, "msg.txt=\"TFT file to big for flash\"");
        sendCommand(text);
        writelog(LOG_ERR,"TFT file to big for flash");
        return;
    }
    blocks=filesize/4096;
    sprintf(text, "msg1.txt=\"I will write %d blocks\"",blocks);
    sendCommand(text);
    writelog(LOG_DEBUG,"I will write %d blocks",blocks);
    //start update
    //https://www.itead.cc/blog/nextion-hmi-upload-protocol
    sprintf(buffer,"whmi-wri %d,%d,0",filesize,baudrate);

    write(fd2,buffer,strlen(buffer));write(fd2,"\xFF\xFF\xFF",3);
    usleep(500000);
    r = read (fd2,&buffer,500);
    //display ready ?
    if (strstr(buffer,"\0x05")==NULL)
        { writelog(LOG_ERR,"No response from display to start  update"); return; }
    //Go !
    writelog(2,"Start update ...");
    writelog(2," %s will use %d%%%% of the flash",model,((filesize*100)/flashsize));

    tijd=time(NULL);
    rewind(ptr);
    r=fread(buffer,1,4096,ptr);
    while (r>0) {
        ok=write(fd2,buffer,r);
        i=50;
        ok=0;
        while (!ok && i) {
            usleep(100000);
            r=read(fd2,buffer,500);
            if ((r>0)&&(strstr(buffer,"\0x05")!=NULL)) ok=1; else i--;
        }
        if (ok==0)
            { writelog(LOG_ERR,"No response from display"); fclose(ptr); return; }
        r=fread(buffer,1,4096,ptr);
    }
    fclose(ptr);
    tijd=time(NULL)-tijd;
    writelog(2,"Update done in %d secs.",tijd);

}


/* 处理从仪表盘虚拟串口读到的数据。
   按 FF FF FF 结尾切出完整指令，逐条转给屏幕。
   不加任何私有协议：仪表盘写什么就是什么，这里只做切包和补 FF FF FF，
   发下去时统一封成 0x82 通道，STM32 单独暂存后按整条指令搬进 UART2。
   不完整的尾巴丢弃：仪表盘每次写入都是完整指令，跨读取的碎片没有意义。 */
static void dashFeed(char *buf, int len)
{
    int pos=0;

    while (pos<len) {
        int i, end=-1;
        char *cmd;

        for (i=pos; i+2<len; i++) {
            if ((unsigned char)buf[i]==0xFF && (unsigned char)buf[i+1]==0xFF && (unsigned char)buf[i+2]==0xFF) {
                end=i;
                break;
            }
        }
        if (end<0) {
            writelog(LOG_DEBUG,"Dashboard: incomplete command, %d bytes dropped",len-pos);
            return;
        }

        buf[end]=0;
        cmd=buf+pos;
        if (*cmd) sendCommandCh(cmd, 0x82);
        pos=end+3;
        /* Nextion 指令通常跟一个 0xFF 结尾字节，跳过它 */
        if (pos<len && (unsigned char)buf[pos]==0xFF) pos++;
    }
}


void handleButton(int received) {
    char code, text[150],info[100], *cmd;
    int response,resNmbr, ok;
    FILE *ls;

    /* 屏幕回传的数据全部直发给仪表盘，不加任何私有前缀。
       MMDVMHost 的 Nextion 驱动是只写不读的（Nextion.cpp 没有任何 read()），
       所以屏幕回传对 MMDVMHost 没有任何用处，转发给仪表盘不会影响它。
       屏幕上的按键、触摸、配置页变更都从这里出去，字节内容与屏幕串口上完全一致。
       注意：MMDVMHost 启动时会发 bkcmd=0 关掉屏幕主动上报，
       main() 在开了仪表盘串口时会补发 bkcmd=3 重新打开。
       这里不 return，原版按键处理照常执行。 */
    if ((fd1b>=0) && (received>0)) {
        unsigned char out[160];
        int n=0, i, wr;

        for (i=0; (i<received) && (n<156); i++)
            out[n++]=RXbuffer[i];
        out[n++]=0xFF; out[n++]=0xFF; out[n++]=0xFF;

        wr=write(fd1b,out,n);
        if (wr<0) {
            /* pty 写满时是非阻塞的，EAGAIN 只是仪表盘没来得及读，不算错误 */
            if (errno!=EAGAIN)
                writelog(LOG_ERR,"Cannot write to dashboard pty (%s)",strerror(errno));
        }
    }

    response=0;
    if (received>1) {
        {
            /* received 最大可到 511（recvfrom 一次 512 字节），
               原来无长度限制地往 text[150] 里 sprintf 十六进制串，
               超过约 46 字节就会踩坏栈、直接 SIGBUS/SIGSEGV。
               这里按剩余空间截断，超出部分用 ".." 表示。 */
            size_t tl;
            int i;
            snprintf(text, sizeof(text), "RX: %d (", received);
            for (i=0; i<received; i++) {
                tl = strlen(text);
                if (tl + 4 >= sizeof(text)) { strcat(text, ".."); break; }
                snprintf(&text[tl], sizeof(text)-tl, "%02X ", RXbuffer[i]);
            }
            tl = strlen(text);
            if (tl + 2 < sizeof(text)) strcat(text, ")");
            writelog(LOG_DEBUG, "%s", text);
        }
        if (RXbuffer[0]==42) {
            if (received==3) writelog(LOG_NOTICE,"Received command 0x%02X/%d",RXbuffer[1],RXbuffer[2]);
                else writelog(LOG_NOTICE,"Received command 0x%02X",RXbuffer[1]);
            if (RXbuffer[1]>0xEF) {
                if ((RXbuffer[1]==0xFE)&&(received==3)){
                    sendScreenData(RXbuffer[2]);
                } else 
                if ((RXbuffer[1]==0xFD)&&(received==4)){
                    LHlist(RXbuffer[2],RXbuffer[3]);
                } else
                if ((RXbuffer[1]==0xFC)&&(received==3)){
                    if (RXbuffer[2]==2) {
                        if (DisplayInfo[3][0]==0) {
                            sprintf(text, "msg1.txt=\"Model Unknown\"");
                            sendCommand(text);
                            sprintf(text, "msg2.txt=\"\"");
                            sendCommand(text);
                        } else {
                            sprintf(text, "msg1.txt=\"%s\"",DisplayInfo[3]);
                            sendCommand(text);
                            sprintf(text, "msg2.txt=\"%s\"",DisplayInfo[6]);
                            sendCommand(text);
                        }
                    } else {
                        inhibit=RXbuffer[2];
                        if (inhibit==0xFE) inhibit=0;
                        writelog(LOG_DEBUG,"Inhibit=%d",inhibit);
                    }
                    response=RXbuffer[1];
                } else
                if (RXbuffer[1]==0xFB){
                    if (received==2) updateDisplay(); // else writelog(LOG_NOTICE," index %d",RXbuffer[2]);
                    if (received==3) {
                        if (RXbuffer[2]==1) { writelog(LOG_NOTICE,"Updating users/Groups ..."); updateDB(86400); }
                        if (RXbuffer[2]==2) { updateDB(0); }
                        if (RXbuffer[2]==3) {   writelog(LOG_NOTICE,"Updating System ..."); 
                                                sprintf(text, "msg.txt=\"Not yet implemented\""); sendCommand(text);
                                                sprintf(text, "msg1.txt=\"Not yet implemented\""); sendCommand(text);
                                                writelog(LOG_NOTICE,"Not yet implemented"); }
                        if (RXbuffer[2]==4) {   writelog(LOG_NOTICE,"Sending OS info");
                                                sprintf(text, "msg1.txt=\"%s\"",OSname); sendCommand(text);
                                                sprintf(text, "msg2.txt=\"%s\"",PIname); sendCommand(text);
                                            }
                        if (RXbuffer[2]==5) {   writelog(LOG_NOTICE,"Sending HW info");
                                                ok=getHWinfo(info);
                                                if (ok==0) {
                                                    sprintf(text, "msg1.txt=\"%s\"",info);
                                                    writelog(LOG_NOTICE,"Hardware info: %s",info);
                                                } else {
                                                    sprintf(text, "msg1.txt=\"no info (%d)\"",ok);
                                                    writelog(LOG_NOTICE,"Hardware info: none found (%d).",ok);
                                                }
                                                sendCommand(text);

                                                ok=getMeminfo(info);
                                                if (ok==0) {
                                                    sprintf(text, "msg2.txt=\"Total Memory %s\"",info);
                                                    writelog(LOG_NOTICE,"Memory info: %s",info);
                                                } else {
                                                    sprintf(text, "msg2.txt=\"no info (%d)\"",ok);
                                                    writelog(LOG_NOTICE,"Memory info: none found (%d).",ok);
                                                }
                                                sendCommand(text);
                        }
                        if (RXbuffer[2]==6) { writelog(LOG_NOTICE,"Updating Display ..."); updateDisplay(); }
                    }
                } else
                if (RXbuffer[1]==0xF2){
                    dumpLHlist();
                } else {
                if ((RXbuffer[1]<0xF2)&&(received>2)&&(received<200)) {
                        cmd=&RXbuffer[2];
                        resNmbr=RXbuffer[2];
                        if (resNmbr<32) {
                            cmd++;
                            writelog(LOG_DEBUG," Command return field will be %d",resNmbr);
                        }
                        writelog(LOG_NOTICE," Execute command \"%s\"",cmd);
                        snprintf(TXbuffer, sizeof(TXbuffer), "msg.txt=\"Execute %.1000s\"", cmd); // Fix potential buffer overflow
                        sendCommand(TXbuffer);
                        if (RXbuffer[1]==0xF1) {
                            strcat(cmd," 2>&1");
                            ls = popen(cmd, "r");
                            char buf[256];
                            if (fgets(buf, sizeof(buf), ls) != 0) {
                                buf[sizeof(buf)-1]=0;
                                strtok(buf, "\n");
                                writelog(LOG_NOTICE," Command response \"%s\"",buf);
                                if (resNmbr>=32) {
                                    sprintf(TXbuffer, "msg.txt=\"%s\"", buf);
                                } else {
                                    sprintf(TXbuffer, "result%02d.txt=\"%s\"",resNmbr, buf);
                                }
                                sendCommand(TXbuffer);
                            }
                            pclose(ls);
                        } else {
                            system(&RXbuffer[2]);
                        }
                        response=RXbuffer[1];
                    }
                }
            } else {
                code=RXbuffer[1];
                memmove(&RXbuffer,&RXbuffer[2],512);
                writelog(LOG_NOTICE," Command parameter \"%s\"",RXbuffer);
                processButtons(code);
            }
        }
        if (response>0) {
            sprintf(text, "MMDVM.status.val=25");
            sendCommand(text);
            sendCommand("click S0,1");
        };

    }
}



void checkSerial(void) {
    /* modem 模式下 fd2=-1（屏幕走 MMDVM 透传，不直连串口）。
       FD_SET(-1) 会写到 fd_set 数组的 -1 位，越界破坏栈，进程随即 SIGBUS；
       这条路径在进入主循环后每轮都会走到，所以必须在这里挡住。 */
    if (fd2 < 0) return;

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd2, &fds);

    struct timeval t = {0, 100000};
    int sel=select(fd2 + 1, &fds, NULL, NULL, &t);
    if (sel<=0) return;

    char* s;
    int i;

    int r = read (fd2,&RXbuffertemp[RXtail],512);
    if (r>0) {
        // writelog(LOG_DEBUG,"Receive %d bytes from serial",r);
        for(i=0;i<r;i++) if (RXbuffertemp[RXtail+i]==0) RXbuffertemp[RXtail+i]=0xFE;

        RXtail+=r;
        RXbuffertemp[RXtail]=0;

        s=strstr(RXbuffertemp,ENDMRKR);
        while (s!=NULL) {
            // writelog(LOG_DEBUG,"Endmarker found");
            s[0]=0;
            memcpy(RXbuffer,RXbuffertemp,strlen(RXbuffertemp)+1);
            handleButton(strlen(RXbuffertemp));
            RXtail-=(strlen(RXbuffertemp)+3);
            memmove(&RXbuffertemp,&s[3],512);
            s=strstr(RXbuffertemp,ENDMRKR);
        }
    }
    if (RXtail>100) RXtail=0;
}



void *get_in_addr(struct sockaddr *sa)
{
    if (sa->sa_family == AF_INET) {
        return &(((struct sockaddr_in*)sa)->sin_addr);
    }
    return &(((struct sockaddr_in6*)sa)->sin6_addr);
}


void checkListeningSocket(void) {
    int numbytes;
    struct sockaddr_storage their_addr;
    char buf[1000];
    socklen_t addr_len;
    char a[INET6_ADDRSTRLEN];
    char* s;

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(display_RXsock, &fds);

    struct timeval t = {0, 1000};
    int sel=select(display_RXsock + 1, &fds, NULL, NULL, &t);
    if (sel<=0) return;

    addr_len = sizeof their_addr;
    if ((numbytes = recvfrom(display_RXsock, &sockRXbuffertemp[sockRXtail],512 , 0,
        (struct sockaddr *)&their_addr, &addr_len)) == -1) {
        perror("recvfrom");
        exit(1);
    }
    writelog(LOG_DEBUG,"Got %d bytes from %s",numbytes, inet_ntop(their_addr.ss_family, get_in_addr((struct sockaddr *)&their_addr), a, sizeof a));
    switch ((unsigned int)sockRXbuffertemp[0]) {
        case 0x80:    writelog(LOG_DEBUG,"Origin : serial passthrough"); break;
        case 0x82:    writelog(LOG_DEBUG,"Origin : dashboard channel"); break;
        case 0x90:    writelog(LOG_DEBUG,"Origin : transparent data"); break;
        default : writelog(LOG_DEBUG,"Origin unknown (%02X)",sockRXbuffertemp[0]); break;
    }
    buf[0]=0;
    unsigned int i;
    for (i=sockRXtail;i<(sockRXtail+numbytes);i++) {
        if (strlen(buf)<sizeof(buf)-10) {
            if ((sockRXbuffertemp[i]<32)||(sockRXbuffertemp[i]>126)) 
                sprintf(buf+strlen(buf),"[%02X]",sockRXbuffertemp[i]);
                else sprintf(buf+strlen(buf),"%c",sockRXbuffertemp[i]);
            } else {
                strcat(buf," ...");
                break;
            }
    }
    writelog(LOG_DEBUG," data=%s",buf);

    /* payload 就是屏幕串口上的原始字节，先原样存一份到裸队列：
       刷 .tft 时屏幕只回单个 0x05，没有 FF FF FF 结束符，
       下面的 ENDMRKR 切包逻辑收不到它，必须由 screen_read() 从这里取。

       首字节是帧类型，三种都要认（都是 1 字节前缀 + 裸 payload）：
         0x82 = 仪表盘通道上行。STM32 常态把屏幕所有主动上报封成 0x82，
                这是当前的主通路（触摸事件、配置页回传、get 应答）。
         0x80 = 串口直通帧。MMDVMHost 的 Nextion 显示数据下行用 0x80，
                上行方向在刷机态以外的极端情况下也可能出现，保留兼容。
         0x90 = MMDVMHost 转发帧。MMDVMHost 收到 STM32 上行的 0x80 SERIAL_DATA
                后，会重新打包成 0x90 前缀再发到本端口（见 Modem.cpp 的
                "bring the Nextion Button Pushes back to life" 分支）。
                漏认任何一种，checkDisplay() 三次 connect 都会超时，
                稳定报 "No Nextion display found."。 */
    /* 逐条剥掉帧类型字节。一条屏幕回包（如 comok）可能被 STM32 拆成多个
       0x82 帧上传，MMDVMHost 逐帧转发成多个 UDP 包；如果只在 handleButton
       里剥首字节，后续帧的类型字节会混进回包文本，仪表盘收到的是
       "c 82 omo 82 k ..." 这种夹字节内容，screen-info 匹配不到 comok。
       每条 datagram 的裸 payload 同时存入 RAWRXbuffer（刷机 0x05 等无结尾符）。 */
    if (numbytes > 0) {
        unsigned char frameType = (unsigned char)sockRXbuffertemp[sockRXtail];
        if ((frameType == 0x82) || (frameType == 0x80) || (frameType == 0x90)) {
            int pn = numbytes - 1;
            if (pn > 0) {
                if (RAWRXtail + pn > (int)sizeof(RAWRXbuffer)) RAWRXtail = 0;
                memcpy(RAWRXbuffer + RAWRXtail, &sockRXbuffertemp[sockRXtail + 1], pn);
                RAWRXtail += pn;
                memmove(&sockRXbuffertemp[sockRXtail], &sockRXbuffertemp[sockRXtail + 1], pn);
            }
            numbytes = pn;
        }
    }

    if (numbytes>0) {
        sockRXtail+=numbytes;
        sockRXbuffertemp[sockRXtail]=0;

        s=strstr(sockRXbuffertemp,ENDMRKR);
        while (s!=NULL) {
            s[0]=0;
            memcpy(RXbuffer,sockRXbuffertemp,strlen(sockRXbuffertemp));
            handleButton(strlen(sockRXbuffertemp));
            sockRXtail-=(strlen(sockRXbuffertemp)+3);
            memmove(&sockRXbuffertemp,&s[3],512);
            s=strstr(sockRXbuffertemp,ENDMRKR);
        }
    }
    if (sockRXtail>100) sockRXtail=0;
}


void talkToNextion(void) {
    if (strlen(TXbuffer)>0) writelog(LOG_DEBUG,"RX:   %s",TXbuffer);
    basicFunctions();
    processCommands();
    sendCommand(TXbuffer);
    TXbuffer[0]=0;
    checkSerial();
    checkListeningSocket();
    if (!become_daemon) fflush(NULL);
}


void showRXbuffer(int buflen) {
    int z;
    if (!become_daemon) printf("RX:   ");
    for (z=0; z<buflen;z++) {
        if ((RXbuffer[z]<' ')||(RXbuffer[z]>254)) {
            if (!become_daemon) printf("0x%02X ",RXbuffer[z]); 
        } else {
            if (!become_daemon) printf("%c ",RXbuffer[z]);
        }
    }
    if (!become_daemon)  {printf("\n");fflush(NULL);}
}


int open_nextion_serial_port(char* devicename, long BAUD)
{
    int fd,errnr;
    struct termios newtio;


    fd = open(devicename,O_RDWR | O_NOCTTY | O_NONBLOCK);
    errnr=errno;
    if (fd < 0) {
        writelog(LOG_ERR,"Cannot open %s (%s). Exiting.",devicename,strerror(errnr));
        exit(EXIT_FAILURE);
    }

    tcgetattr(fd, &newtio);

    cfsetispeed(&newtio,BAUD);
    cfsetospeed(&newtio,BAUD);

    newtio.c_cflag &= ~PARENB;   // geen pariteit
    newtio.c_cflag &= ~CSTOPB;   // 1 stopbit
    newtio.c_cflag &= ~CSIZE;    // wis databitsize
    newtio.c_cflag |=  CS8;      // 8 databits

    newtio.c_cflag &= ~CRTSCTS;  // geen HW flow Control
    newtio.c_cflag |= CREAD | CLOCAL;

    newtio.c_iflag = 0;
    newtio.c_oflag = 0;
    newtio.c_lflag = 0;


    tcflush(fd, TCIOFLUSH);
    if((tcsetattr(fd,TCSANOW,&newtio)) != 0) {
        writelog(LOG_ERR,"Error in setting serial port attributes");
        exit(EXIT_FAILURE);
    }

//  printf("port %s (fd %i)\n",devicename,fd);

    return fd;
}


/* ptym_open 顺带打开的从端 fd，全部保留不关闭。
   主端写数据时如果从端没有任何进程打开，内核会返回 EIO 把数据丢掉，
   所以自己一直持有一个从端句柄，仪表盘/MMDVMHost 还没连上来时也不会丢包。 */
static int slave_fds[4];
static int slave_fd_count = 0;

int ptym_open(char *pts_name, char *pts_name_s , int pts_namesz)
{
    char *ptr;
    int fdm;

    strncpy(pts_name, "/dev/ptmx", pts_namesz);
    pts_name[pts_namesz - 1] = '\0';

    fdm = posix_openpt(O_RDWR | O_NONBLOCK);
    if (fdm < 0)
        return(-1);
    if (grantpt(fdm) < 0) {
        close(fdm);
        return(-2);
    }
    if (unlockpt(fdm) < 0) {
        close(fdm);
        return(-3);
    }
    if ((ptr = ptsname(fdm)) == NULL) {
        close(fdm);
        return(-4);
    }
    strncpy(pts_name_s, ptr, pts_namesz);
    pts_name_s[pts_namesz - 1] = '\0';

    /* 关键：把从端设成 raw 模式。
       Linux 的 pty 从端默认是 canonical 模式（ICANON 打开、ECHO 打开），
       而屏幕指令（connect）和回包（comok,...）都是二进制、不带换行符，
       在 canonical 模式下会一直压在行规程缓冲里等换行，
       永远不交付给读端 —— 表现为 read()/poll() 一直超时、一个字节都拿不到。
       行规程挂在从端上，所以必须打开从端后对从端 tcsetattr，
       对主端设置是无效的。 */
    {
        int sfd = open(pts_name_s, O_RDWR | O_NOCTTY);
        if (sfd >= 0) {
            struct termios tio;
            if (tcgetattr(sfd, &tio) == 0) {
                cfmakeraw(&tio);
                tio.c_cc[VMIN] = 0;
                tio.c_cc[VTIME] = 0;
                tcsetattr(sfd, TCSANOW, &tio);
            }
            if (slave_fd_count < (int)(sizeof(slave_fds)/sizeof(slave_fds[0])))
                slave_fds[slave_fd_count++] = sfd;   /* 故意不关闭 */
            else
                close(sfd);
        }
    }

    return(fdm);
}


static void go_daemon() {
    pid_t pid = 0;
    pid_t sid = 0;

    pid = fork();
    if (pid < 0)
    {  writelog(LOG_ERR,"fork failed! Exiting."); exit(EXIT_FAILURE); }
    if (pid > 0)
    {  // printf("process_id of child process %d \n", pid); 
        exit(EXIT_SUCCESS); }
    umask(0);
    sid = setsid();
    if(sid < 0)
    { exit(EXIT_FAILURE); }
    chdir("/tmp");
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);
}


static void terminate(int sig)
{
    inhibit=0;
    sendCommand("sleep=0");
    sendCommand("ussp=0");
    sendCommand("page 0");
    sendCommand("cls 0");
    sendCommand("dim=50");
    sendCommand("t0.txt=\"NextionDriver\"");
    sprintf(TXbuffer,"t1.txt=\"%s\"",NextionDriver_VERSION);
    sendCommand(TXbuffer);
    sendCommand("t2.txt=\"Stopped\"");
    usleep(5000);

    writelog(LOG_ERR, "NextionDriver V%s terminated on signal %s (%s)",NextionDriver_VERSION,signame[sig],strsignal(sig));
    close(fd1);
    close(fd2);
    unlink(nextionDriverLink);
    if (fd1b>=0) {
        close(fd1b);
        unlink(dashboardLink);
    }
    exit(0);
}


int openTransparentDataPorts(void) {
    int ok;

    writelog(LOG_NOTICE,"Opening sockets ...");
    ok=openTalkingSocket();
    if (ok==1) ok=openListeningSocket();
    writelog(2,"Transparent data sockets%s active", transparentIsEnabled ? "":" NOT");
    return ok;
}


static void signal_action_proc(int sig)
{
    writelog(0, "Got signal %s",signame[sig]);
    signal_action = sig;
}


int main(int argc, char *argv[])
{
    int t,ok,wait;
    sigset_t blockset;

    display_addr=0;
    check=0;
    gelezen=0;
    inhibit=0;

    initConfig();

    become_daemon=TRUE;
    ignore_other=FALSE;
    ok=0;
    verbose=2;

    signal(SIGPIPE, SIG_IGN);
    // terminate on these signals
    signal(SIGINT, terminate);            // 'Ctrl-C'
    signal(SIGQUIT, terminate);           // 'Ctrl-\'
    signal(SIGHUP, terminate);
    signal(SIGTERM, terminate);
    signal(SIGUSR1, signal_action_proc);
    signal(SIGUSR2, signal_action_proc);

    sigemptyset(&blockset);
    sigaddset(&blockset,SIGUSR1);
    sigaddset(&blockset,SIGUSR2);

    datafiledir[0]=0;
    for (t=1;t<8;t++)DisplayInfo[t][0]=0;

    while ((t = getopt(argc, argv, "dVvm:n:c:C:f:hi")) != -1) {
        switch (t) {
            case 'd':
                become_daemon = FALSE;
                break;
            case 'V':
                printf("\nNextionDriver version %s\n", NextionDriver_VERSION);
                printf("Copyright (C) 2017...2021 ON7LDS. All rights reserved.\n\n");
                return 0;
                break;
            case 'v':
                if (verbose<4) verbose++;
                break;
            case 'm':
                strncpy(nextionDriverLink,optarg,sizeof(nextionDriverLink)-2);
                ok++;
                break;
            case 'n':
                strncpy(nextionPort,optarg,sizeof(nextionPort)-2);
                ok++;
                break;
            case 'c':
                strncpy(configFile1,optarg,sizeof(configFile1)-2);
                break;
            case 'C':
                strncpy(configFile2,optarg,sizeof(configFile2)-2);
                break;
            case 'f':
                strncpy(datafiledir,optarg,sizeof(datafiledir)-2);
                break;
            case 'i':
                ignore_other = TRUE;
                break;
            case 'h':
            case ':':
                printf("\nNextionDriver version %s\n", NextionDriver_VERSION);
                printf("Copyright (C) 2017...2021 ON7LDS. All rights reserved.\n");
                printf("\nUsage: %s -c <MMDVM config file> [-f] [-d] [-h]\n\n", argv[0]);
                printf("  -c\tspecify the MMDVM config file, which might be extended with the NetxtionDriver config\n");
                printf("  -C\tspecify a second config file, which might have the NetxtionDriver config\n");
                printf("  -f\tspecify the directory with data files (groups, users)\n");
                printf("  -d\tstart in debug mode (do not go to backgroud and print communication data)\n");
                printf("  -i\tignore other instances and run anyway\n");
                printf("  -v\tverbose (when running in daemon mode, dumps logging to syslog)\n");
                printf("  -V\tdisplay version and exit\n");
                printf("  -h\tthis help.\n\n");
                printf("Note: more options are possible by just specifying the configuration file.\n");
                printf(" All settings in the configuration file take priority over the options on the commandline.\n\n\n");
                exit(EXIT_SUCCESS);
                break;
        }
    }

    if (become_daemon) {
        go_daemon();
    } else printf("Starting in console mode...\n");

    writelog(2,"NextionDriver version %s", NextionDriver_VERSION);
    writelog(2,"Copyright (C) 2017...2021 ON7LDS. All rights reserved.");

    writelog(2,"Starting with verbose level %d", verbose);

    ok=proc_find("NextionDriver");
    if (ok>0) {
        if (ignore_other) {
            writelog(2,"Warning: NextionDriver with PID %d already running !",ok);
        } else {
            writelog(LOG_ERR,"ERROR: NextionDriver with PID %d already running, I'm quitting !",ok);
            exit(EXIT_FAILURE);
        }
    }

    t=verbose;
    ok=readConfig(1);
    if (ok<0) { 
        writelog(LOG_ERR, "Couldn't open the MMDVM config file (%s)", configFile1);
        exit(EXIT_FAILURE); 
    }
    ok+=readConfig(2);
    if (ok<0) { 
        writelog(LOG_ERR, "Couldn't open the NextionDriver config file (%s)", configFile2); 
        exit(EXIT_FAILURE);
    }
//    writelog(LOG_NOTICE, "Found %d options for me",ok);
    if (ok<11) { 
        writelog(LOG_WARNING, "WARNING There seem to be very few options for me in the configuration file(s). I hope that is what you want."); 
    }
    if (strlen(nextionPort)==0) { 
        writelog(LOG_ERR,"Configuration file(s) not correct/complete (is there a NextionDriver section ?)."); 
        exit(EXIT_FAILURE); 
    };
    if (become_daemon == FALSE) verbose=t;

    writelog(2,"Using verbose level %d", verbose);

    strcpy(OSname,"OS unknown"); readVersions("/etc/os-release");
    writelog(2,"Running on %s",OSname);
    readVersions("/etc/pistar-release");
    if (strlen(PIname)>1) writelog(2,"Pi-Star v %s",PIname); else { strcpy(PIname,"Not Pi-Star"); writelog(2,"%s",PIname); }

    //Open port ASAP to prevent issues on slow boards (like Pi Zero) -- thanks to KE7FNS
    writelog(2,"Opening ports");
    fd1=ptym_open(mux,mmdvmPort,sizeof(mux));
    if (strcmp(nextionPort,"modem")!=0) {
        if (screenLayout==4) {
            fd2=open_nextion_serial_port(nextionPort,BAUDRATE4);
        } else {
            fd2=open_nextion_serial_port(nextionPort,BAUDRATE3);
        }
    } else fd2=-1;

    ok=unlink(nextionDriverLink);
//    if (ok!=?) { writelog(LOG_ERR,"Link %s could not be removed (%d). Exiting.",nextionDriverLink,ok); exit(EXIT_FAILURE); }
    ok=symlink(mmdvmPort, nextionDriverLink);
    if (ok!=0) { writelog(LOG_ERR,"Link %s could not be created (%d). Exiting.",nextionDriverLink,ok); exit(EXIT_FAILURE); }

    /* 第二个虚拟串口：仪表盘的写入通道。
       只在配置文件里给了 DashboardLink 时才创建，没给就保持原版行为。 */
    if (strlen(dashboardLink)>0) {
        fd1b=ptym_open(muxB,dashPort,sizeof(muxB));
        if (fd1b<0) {
            writelog(LOG_ERR,"Cannot create the dashboard pty (%d). Continuing without it.",fd1b);
            fd1b=-1;
        } else {
            unlink(dashboardLink);
            ok=symlink(dashPort, dashboardLink);
            if (ok!=0) {
                writelog(LOG_ERR,"Link %s could not be created (%d). Continuing without it.",dashboardLink,ok);
                close(fd1b);
                fd1b=-1;
            } else {
                /* 非阻塞：主循环每轮只取当前可读的部分，取不到就立刻返回，
                   不能让它把整个主循环堵住。 */
                fcntl(fd1b,F_SETFL,fcntl(fd1b,F_GETFL,0)|O_NONBLOCK);
            }
        }
    }

    if (fd2>=0) {
        writelog(2," %s (=%s) <=> %s",nextionDriverLink,mmdvmPort,nextionPort);
    } else {
        writelog(2," %s (=%s) <=> modem",nextionDriverLink,mmdvmPort);
        if ((transparentIsEnabled==0)||(sendFrameType==0)) { 
            writelog(LOG_ERR,"Unable to start. For using a display connected to the modem,"); 
            writelog(LOG_ERR," you have to enable 'Transparent Data' and 'sendFrameType' !"); 
            exit(EXIT_FAILURE); 
        }
    }
    if (fd1b>=0) writelog(2," %s (=%s) <=> dashboard",dashboardLink,dashPort);

    if (strlen(datafiledir)<3) {
        ssize_t len;
        if ((len = readlink("/proc/self/exe", datafiledir, sizeof(datafiledir)-1)) != -1) {
            while ((strlen(datafiledir)>0)&&(datafiledir[strlen(datafiledir)-1]!='/')) {
                datafiledir[strlen(datafiledir)-1]=0;
            }
        }
    }
    writelog(4,"Data files directory: %s", datafiledir);

    updateDB(3000000);
    readGroups();
    readUserDB();

    getDiskFree(TRUE);

    writelog(2,"Started with screenLayout %d", screenLayout);
    writelog(2,"Started with verbose level %d", verbose);
    if (removeDim) writelog(2,"Dim commands will be removed");
    if (sleepWhenInactive) writelog(2,"Display will sleep when no data received for %d seconds",sleepWhenInactive);


    t=0; wait=0; int r=0;
    char buffer[SERBUFSIZE*2];
    char* s;
    int start=0, transparentIsOpen=0;

    if (transparentIsEnabled) transparentIsOpen=openTransparentDataPorts();

    int flash=0;
    char model[40];

    flash=checkDisplay(model);
    int display_found = (flash > 0);
    int disp_retries = 0;
    time_t disp_last_try = time(NULL);
    if (!display_found) writelog(LOG_ERR,"No Nextion display found.");
    else writeDisplayInfoFile(flash);

    sendCommand("bkcmd=0");
    sendCommand("sleep=0");
    sendCommand("page 0");
    sendCommand("cls 0");
    sendCommand("dim=100");
    sendCommand("t0.txt=\"NextionDriver\"");
    sprintf(TXbuffer,"t1.txt=\"%s\"",NextionDriver_VERSION);
    sendCommand(TXbuffer);
    sendCommand("t2.txt=\"Started\"");
    sprintf(TXbuffer,"ussp=%d",sleepWhenInactive);
    sendCommand(TXbuffer);
    sendCommand("thup=1");

    /* 开了仪表盘串口就把屏幕的主动上报重新打开（bkcmd=3：返回所有事件）。
       MMDVMHost 的 Nextion 驱动只写不读，它发 bkcmd=0 只是习惯动作，
       屏幕不回报文对它没有任何影响；而仪表盘要靠这些事件才能感知
       用户在屏幕上的按键和配置页操作。 */
    if (fd1b>=0) {
        sendCommand("bkcmd=3");
        writelog(LOG_NOTICE,"Screen events enabled for the dashboard (bkcmd=3)");
    }


    start=0;
    netIsActive[0]=0;
    if (waitForLan) {
        while ((start<180) && (netIsActive[0]==0)) {
            sleep(1);
            getNetworkInterface(ipaddr);
            netIsActive[0]=getInternetStatus(check);
            if (netIsActive[0])
                sprintf(TXbuffer,"t3.txt=\"%d %s\"", start, ipaddr);
            else
                sprintf(TXbuffer,"t3.txt=\"%d Waiting for network ...\"", start);
            sendCommand(TXbuffer);
            start++;
        }
        sprintf(TXbuffer,"t3.txt=\"%s\"", ipaddr);
        sendCommand(TXbuffer);
    }
    writelog(2,"Starting %s network interface %s", netIsActive[0] ? "with" : "without", netIsActive[0] ? ipaddr : "");

    //if needed, try again
    if (transparentIsEnabled && !transparentIsOpen) {
        writelog(2,"Retry to open sockets");
        start=0;
        while ((start<30) && !transparentIsOpen) {
            transparentIsOpen=openTransparentDataPorts();
            sleep(5);
            start+=5;
        }
    }

    start=0;
    RXtail=0;
    while(1)
    {
        if (start>SERBUFSIZE) start=0;

        /* 仪表盘那一路：每轮开头非阻塞地全部收干，再继续走原版的阻塞读。
           这里绝不能 continue 跳过下面的 talkToNextion()，否则屏幕回传
           和 MMDVMHost 的透传帧都会堆积，表现为整条链路卡死。 */
        if (fd1b>=0) {
            int drained=0;
            while (drained<8) {
                char dbuf[SERBUFSIZE+1];
                int dr=read(fd1b,dbuf,SERBUFSIZE);
                if (dr<=0) break;
                drained++;
                dbuf[dr]=0;
                dashFeed(dbuf,dr);
            }
        }

        /* 只等 MMDVMHost 那一路，最多 20ms。
           超时也继续往下走，保证仪表盘数据和空闲节拍都不会被饿死。 */
        {
            fd_set rfd;
            struct timeval tv;
            FD_ZERO(&rfd);
            FD_SET(fd1,&rfd);
            tv.tv_sec=0; tv.tv_usec=20000;
            if (select(fd1+1,&rfd,NULL,NULL,&tv)<=0) {
                r=0;
            } else {
                r = read (fd1,&buffer[start],SERBUFSIZE);
            }
        }
        if ((r>0)&&(inhibit)) {
            writelog(LOG_DEBUG,"Inhibit %d: dropping %d bytes from host",inhibit,r);
            r=0;
            start=0;
            memset(&buffer,0,SERBUFSIZE);
        }
        if (r>0) {
            writelog(LOG_DEBUG,"Received %d bytes from host",r);
            memset(&buffer[start+r],0,SERBUFSIZE);
            start+=r;
        }
        s=strstr(buffer,ENDMRKR);
        while (s!=NULL) {
            s[0]=0;
            strcpy(TXbuffer,buffer);
            memmove(&buffer,&s[3],SERBUFSIZE);
            start-=(strlen(TXbuffer)+3);
            wait=0;
            s=strstr(buffer,ENDMRKR);
//            writelog(LOG_DEBUG,"Process %s",TXbuffer);
            talkToNextion();
        }
        if ((start==0)||(wait++>1000)) { wait=0; memset(buffer,0,SERBUFSIZE*2); TXbuffer[0]=0; talkToNextion(); }
//        usleep(1000);

        /* 启动时的 checkDisplay() 可能早于 MMDVMHost 就绪（NextionDriver 先起，
           透传 UDP 链路还不通），comok 收不到就永久停在 "No Nextion display found."，
           仪表盘读不到屏幕型号。这里在前 60 秒内每 5 秒重试一次，成功后补写共享文件。 */
        if (!display_found && disp_retries < 12) {
            time_t now_s = time(NULL);
            if (now_s - disp_last_try >= 5) {
                disp_retries++;
                disp_last_try = now_s;
                flash = checkDisplay(model);
                if (flash > 0) {
                    display_found = 1;
                    writeDisplayInfoFile(flash);
                    writelog(LOG_NOTICE,"Nextion display found on retry %d", disp_retries);
                }
            }
        }

        sigprocmask(SIG_UNBLOCK, &blockset, NULL);
        if (signal_action == SIGUSR1) { readUsersGroups(); signal_action = 0; }
        if (signal_action == SIGUSR2) { print_users(); print_groups(); signal_action = 0; }
        sigprocmask(SIG_BLOCK, &blockset, NULL);

    }
    close(fd1);
    close(fd2);
    unlink(nextionDriverLink);
    if (fd1b>=0) {
        close(fd1b);
        unlink(dashboardLink);
    }
    return EXIT_SUCCESS;
}
