/*
 * mmdvm-screen —— 通过 MMDVM_HS 双工板的 UART2 透传刷写淘晶弛(Nextion)串口屏
 *
 * 链路：7628 /dev/ttyS1 -> STM32 USART1 -> 透传 UART2 -> 屏幕
 *   下行/上行帧：[0xE0][总长 = payload + 3][cmd][payload...]
 * 帧内不携带校验，长度字段为整帧字节数（payload 上限 252）。
 *
 * 通道按用途四分，互不干扰：
 *   0x80 业务数据：MMDVMHost 与屏幕的显示数据，常态启用、刷机态关闭
 *   0x81 升级数据：刷屏专用的下行批量数据，常态回 NAK、刷机态启用
 *   0x82 仪表盘通道：仪表盘与屏幕之间的上下行，常态启用、刷机态关闭
 *   0x83 指令通道：切主机口/屏幕口速率、进出刷机态、下发 Nextion 指令，全部带 ACK
 * 上行应答标签按状态切换（STM32 writeSerialRpt 决定）：常态封 0x82、刷机态封 0x81，
 * 本程序两种状态都要读，所以解析上行时三个标签全部接受。
 *
 * 刷写流程按 Nextion 官方串口下载协议：
 *   BKCMD=0 -> 发送 "whmi-wri <文件字节数>,<波特率>,0" + FF FF FF
 *   -> 屏幕回 0x05 后按 4096 字节分块发送，每块结束等一个 0x05
 *   -> 全部发完再发 FF FF FF 退出，屏幕重启（没有任何结束字节）
 *   -> 用 connect 的 comok 应答确认新固件真的跑起来了
 *
 * 用法：
 *   mmdvm-screen flash <file.tft> [baud] [screen_baud]
 *   mmdvm-screen info                      探测屏幕是否在线（get sleep）
 *
 * 波特率分两级，互相独立：
 *   主机口 /dev/ttyS1 接 STM32 的 USART1，开机恒为 115200，刷写时临时拉到
 *     [baud]（默认 115200，可 230400/512000），结束一律回 115200；
 *   屏幕口 STM32 的 UART2 接屏幕，刷完后必须对齐到「屏幕固件自身配置的速率」
 *     即 [screen_baud]（.tft 工程 Program.s 里的 baud=，实测有 9600/19200/115200）。
 *   早先刷完固定回 115200，遇到 9600 的固件就两端失配，屏幕对所有指令都不应答。
 *
 * 每块数据都等屏幕回 0x05 再发下一块：超时即中止，不会在屏幕没进入
 * 接收态时白白把整份固件灌进 UART FIFO 里丢掉。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

/*
 * 非标准速率（512000）没有 Bxxx 常量，必须走 termios2 + BOTHER 把速率原样交给驱动。
 *
 * 这里不能直接包含 <asm/termbits.h>：它会和 musl 的 <termios.h> 撞车（两者都定义
 * struct termios，且 NCCS 不同）。也不能用「struct termios + 两个 speed_t」拼出来：
 * musl 的 NCCS 是 32，内核 MIPS 的 NCCS 是 23，结构体大小不同会让 ioctl 号里的
 * size 字段对不上，内核直接返回 ENOTTY（表现为 "Not a tty"）。
 * 所以按内核 asm/termbits.h 的原样布局手写一遍。
 */
#define K_NCCS 23
struct ktermios2 {
	unsigned int c_iflag;
	unsigned int c_oflag;
	unsigned int c_cflag;
	unsigned int c_lflag;
	unsigned char c_line;
	unsigned char c_cc[K_NCCS];
	unsigned int c_ispeed;
	unsigned int c_ospeed;
};
#define TCGETS2  _IOR('T', 0x2A, struct ktermios2)
#define TCSETS2  _IOW('T', 0x2B, struct ktermios2)
#ifndef BOTHER
#define BOTHER   0010000
#endif
#ifndef CBAUD
#define CBAUD    0010017
#endif

#define FRAME_START     0xE0
/* 四条通道分工固定，互不重叠：
     0x80 业务数据：MMDVMHost 与屏幕的显示数据，常态启用、刷机态关闭
     0x81 升级数据：刷屏时专用的下行批量数据，常态回 NAK、刷机态启用
     0x82 仪表盘通道：仪表盘与屏幕之间的上下行，常态启用、刷机态关闭
     0x83 指令通道：切速率、进出刷机态、下发 Nextion 指令，全部带 ACK
   上行（STM32 -> 主机）标签按状态切换：常态封 0x82、刷机态封 0x81。
   本程序两种状态都会用到，所以解析上行时三个标签全部接受。 */
#define FRAME_CMD_SERIAL 0x80
#define FRAME_CMD_UPDATE 0x81
#define FRAME_CMD_DASH   0x82
#define FRAME_CMD_CMD    0x83
/* payload 上限 252：整帧最长 255，扣掉 E0/len/cmd 三个字节 */
#define FRAME_PAYLOAD_MAX 252
#define NX_ACK          0x05
/* 每块 4096 字节。这个值由屏幕固件写死，不能改大：
   Nextion 串口下载协议规定屏幕每收满 4096 字节就回一个 0x05，粒度不可协商。
   早先改成 16384 后，一块内屏幕会回 4 个 0x05，而代码每块只消费 1 个，
   多出的 3 个残留到下一块被立刻「消费」掉，流控彻底失效——主机按线路满速
   灌数据，屏幕写 flash 跟不上，接收缓冲溢出丢字节（实测刷到 97% 就停）。 */
#define NX_CHUNK        4096

#define CMD_ACK          0x70
#define CMD_NAK          0x7F
/* 0x83 指令通道的子命令 */
#define CMD_SUB_HOST_BAUD   0x00
#define CMD_SUB_SCREEN_BAUD 0x01
#define CMD_SUB_NX_CMD      0x02
/* 0x03/0x04：显式进出刷机态。
   常态下 STM32 让 0x81 回 NAK、0x80/0x82 正常工作；刷机态反过来：
   0x81 直通 UART2，0x80/0x82 静默丢弃。这样两条数据流永不同时出现，
   刷写能跑满波特率，MMDVMHost 的显示数据也不会插进固件字节流里。
   为什么必须显式开关、不能靠 whmi-wri 字符串推断：STM32 是逐字节透传，
   它看到 whmi-wri 时屏幕早已收到，无法在数据流中间干净地切换。 */
#define CMD_SUB_FLASH_ON    0x03
#define CMD_SUB_FLASH_OFF   0x04

/* 屏幕侧默认速率：刷完统一回到这里 */
#define SCREEN_BAUD_DEF 115200

/*
 * 刷写成功后实测生效的屏幕波特率落盘位置。
 * 开机脚本 /etc/init.d/screen-baud 优先读这里，用它把 STM32 的 UART2
 * 对齐到屏幕真实档位；文件不存在时才回落到 /etc/mmdvm/screen-last.json。
 */
#define SCREEN_BAUD_FILE "/etc/mmdvm/screen-baud"
/* 主机口 /dev/ttyS1 默认速率：MMDVMHost 与 STM32 的固定约定 */
#define HOST_BAUD_DEF   115200

static const char *g_dev = "/dev/ttyS1";
static int g_fd = -1;

/*
 * 上行取字节缓冲。
 *
 * 组帧与取 payload 必须用两个独立缓冲：早先把帧头也存进同一个缓冲，
 * 结果下一轮取字节时把 E0 当 payload 返回，帧体随后被误判成新帧头整段丢弃，
 * 于是永远读不到屏幕的 0x05 ACK（切速率那条路用自己的原始读循环，所以不受影响）。
 */
typedef struct {
	unsigned char pay[256];    /* 已解出的 payload，待取 */
	unsigned int  fill;
	unsigned char frame[256];  /* 组帧中 */
	unsigned int  ffill;
} rx_t;

static int write_all(const void *buf, size_t len);
static int serial_set_baud(int fd, int baud);
static int set_screen_rate(rx_t *rx, int baud);
static void rx_push(rx_t *rx, const unsigned char *data, unsigned int len);

/*
 * 串口独占检查。
 *
 * /dev/ttyS1 是 MMDVMHost 与双工板通信的唯一通道。MMDVMHost 在跑时两边同时读写，
 * 它周期性发出的 GET_STATUS 会被我们的帧挤掉，超过时限就报
 * "No reply from the modem for some time, resetting it" 并复位双工板。
 * 所以任何要动串口的子命令都先确认它没在跑，避免又把 modem 打复位。
 */
static int modem_busy(void)
{
	DIR *d = opendir("/proc");
	if (d == NULL) return 0;

	int found = 0;
	struct dirent *e;
	while (!found && (e = readdir(d)) != NULL) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;

		char path[320];
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		FILE *f = fopen(path, "r");
		if (f == NULL) continue;

		char name[64];
		name[0] = '\0';
		if (fgets(name, sizeof(name), f) != NULL) {
			name[strcspn(name, "\n")] = '\0';
			if (strcmp(name, "MMDVMHost") == 0) found = 1;
		}
		fclose(f);
	}
	closedir(d);
	return found;
}

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* 主机口允许的刷写速率：与 STM32 0x83 指令通道的波特率白名单一致。
   9600 只留给 recover 探测用，不进刷写档位（2.5MB 固件要跑一个多小时）。
   921600 是 STM32 侧 36MHz/(16*921600)=2.25 整除、零误差的档位；
   7628 侧走 8250_mtk 分数分频，实际速率由驱动算出，是否可用要实测。 */
static int host_baud_ok(int baud)
{
	return baud == 115200 || baud == 230400 || baud == 512000 || baud == 921600;
}

/*
 * 按目标速率打开串口。
 * 512000 这类非标准速率没有 Bxxx 常量，glibc 的 cfsetospeed 会直接失败，
 * 必须走 termios2 + BOTHER 把速率原样交给驱动（7628 的 8250 驱动支持任意值）。
 */
static int serial_open(const char *dev, int baud)
{
	int fd = open(dev, O_RDWR | O_NOCTTY);
	if (fd < 0) {
		fprintf(stderr, "mmdvm-screen: open %s: %s\n", dev, strerror(errno));
		return -1;
	}

	struct ktermios2 tio2;
	memset(&tio2, 0, sizeof(tio2));
	if (ioctl(fd, TCGETS2, &tio2) != 0) {
		fprintf(stderr, "mmdvm-screen: TCGETS2: %s\n", strerror(errno));
		close(fd);
		return -1;
	}

	tio2.c_cflag &= ~(CBAUD | PARENB | CSTOPB | CSIZE | CRTSCTS);
	tio2.c_cflag |= (BOTHER | CS8 | CLOCAL | CREAD);
	tio2.c_iflag &= ~(IXON | IXOFF | IXANY | ICRNL | INLCR);
	tio2.c_lflag &= ~(ICANON | ECHO | ECHOE | ISIG);
	tio2.c_oflag &= ~OPOST;
	tio2.c_cc[VMIN]  = 0;
	tio2.c_cc[VTIME] = 0;
	tio2.c_ispeed = (unsigned int)baud;
	tio2.c_ospeed = (unsigned int)baud;

	if (ioctl(fd, TCSETS2, &tio2) != 0) {
		fprintf(stderr, "mmdvm-screen: TCSETS2 %d: %s\n", baud, strerror(errno));
		close(fd);
		return -1;
	}

	tcflush(fd, TCIOFLUSH);
	return fd;
}

/*
 * 在已打开的 fd 上原地改速率，不 close。
 *
 * 早先用 close + reopen：close 会让 tty 挂断、驱动复位 UART，重开后收发器要重新
 * 建立同步；而 STM32 那边早已切到新速率并开始发帧，这段时间的字节全部丢失，
 * 表现为切速后一问三不知（probe 0/5）。stty 改速率就是在同一个 fd 上做 TCSETS，
 * 驱动只改分频、不清 FIFO、不挂断线路，这才是可靠做法。
 */
static int serial_set_baud(int fd, int baud)
{
	struct ktermios2 tio2;
	memset(&tio2, 0, sizeof(tio2));
	if (ioctl(fd, TCGETS2, &tio2) != 0) {
		fprintf(stderr, "mmdvm-screen: TCGETS2: %s\n", strerror(errno));
		return -1;
	}

	tio2.c_cflag &= ~(CBAUD | PARENB | CSTOPB | CSIZE | CRTSCTS);
	tio2.c_cflag |= (BOTHER | CS8 | CLOCAL | CREAD);
	tio2.c_ispeed = (unsigned int)baud;
	tio2.c_ospeed = (unsigned int)baud;

	if (ioctl(fd, TCSETS2, &tio2) != 0) {
		fprintf(stderr, "mmdvm-screen: TCSETS2 %d: %s\n", baud, strerror(errno));
		return -1;
	}
	return 0;
}

/*
 * 把主机口 /dev/ttyS1 切到目标速率。
 *
 * 时序：发 0x83 -> STM32 用旧速率把 ACK 发完（TXSerialFlush1 等到 TC）再切自己的
 *       USART1 -> 主机在旧速率下收完 ACK -> 主机原地改速率（不 close）。
 *
 * 两端切换之间必须留出静默时间：STM32 改完分频后收发器要重新同步，这期间线上
 * 的抖动会被当成有效字节塞进 FIFO，紧接着的探测帧就会被这些垃圾字节淹没。
 * 所以这里在「收完 ACK」与「主机改速率」之间插一段延时，再丢掉这段窗口内的
 * 全部输入，然后才开始发探测。
 */
#define HOST_SWITCH_DELAY_MS 200

/*
 * 在当前 fd 速率下发一次「设主机口速率」指令，并等 ACK。
 *
 * 返回 0 表示收到 ACK（STM32 已切到 to_baud），-1 表示超时或收到 NAK。
 * 缓冲取 320 字节：帧长上限 255，缓冲必须容得下一个完整帧，否则 64 字节的
 * 小缓冲会在帧中间溢出，把正好跨越边界的 ACK 一起丢掉。
 */
static int host_baud_cmd(int to_baud, int wait_ms)
{
	/* 0x83 指令通道子命令 0x00：payload = [0x00][baud 三字节大端] */
	unsigned char frame[7];
	frame[0] = FRAME_START;
	frame[1] = 7;
	frame[2] = FRAME_CMD_CMD;
	frame[3] = CMD_SUB_HOST_BAUD;
	frame[4] = (unsigned char)((to_baud >> 16) & 0xFF);
	frame[5] = (unsigned char)((to_baud >> 8) & 0xFF);
	frame[6] = (unsigned char)(to_baud & 0xFF);

	if (write_all(frame, 7) != 0) return -1;
	tcdrain(g_fd);

	/* 在旧速率下等 ACK / NAK */
	long deadline = now_ms() + wait_ms;
	unsigned char buf[320];
	unsigned int fill = 0;
	while (now_ms() < deadline) {
		struct pollfd p = { .fd = g_fd, .events = POLLIN };
		int r = poll(&p, 1, (int)(deadline - now_ms()));
		if (r <= 0) break;
		ssize_t n = read(g_fd, buf + fill, sizeof(buf) - fill);
		if (n <= 0) continue;
		fill += (unsigned int)n;

		unsigned int i = 0;
		int acked = 0;
		while (i + 3 <= fill) {
			if (buf[i] != FRAME_START) { i++; continue; }
			unsigned int len = buf[i + 1];
			if (len < 3 || i + len > fill) break;
			if (buf[i + 2] == CMD_ACK) { acked = 1; i += len; break; }
			if (buf[i + 2] == CMD_NAK) return -1;
			i += len;
		}
		if (acked) return 0;
		if (i > 0) { memmove(buf, buf + i, fill - i); fill -= i; }
		/* 缓冲满仍凑不出完整帧：只丢 1 字节重新找帧头，不能整块清空 */
		if (fill >= sizeof(buf)) { memmove(buf, buf + 1, fill - 1); fill--; }
	}
	return -1;
}

static int switch_host_baud(int from_baud, int to_baud)
{
	if (host_baud_cmd(to_baud, 2000) != 0) return -1;

	/* 等 STM32 的分频切换稳定，再把主机侧改到新速率 */
	usleep(HOST_SWITCH_DELAY_MS * 1000);
	if (serial_set_baud(g_fd, to_baud) != 0) return -1;
	/* 丢掉切换窗口里的线路抖动 */
	tcflush(g_fd, TCIFLUSH);
	usleep(HOST_SWITCH_DELAY_MS * 1000);

	(void)from_baud;
	return 0;
}

/*
 * 回滚兜底：把主机口强制拉回 to_baud，用于 switch_host_baud 失败之后。
 *
 * switch_host_baud 失败时无法判断 STM32 到底有没有执行切速——可能指令根本没送达
 * （帧被屏幕重启期间的透传垃圾淹没、或 STM32 帧解析被错位字节带偏），也可能已经
 * 切了只是 ACK 没收到。两种情况下主机和 STM32 的速率都可能不一致。
 *
 * STM32 独立供电，重启 7628 不会复位它，一旦两端速率失配就永久失联，只能给双工板
 * 断电才能恢复（512000 刷写后实测出现过两次，MMDVMHost 报 Unable to read the
 * firmware version after six attempts）。所以这里逐档探测：在每一档都发一次
 * 「设主机口速率」，哪一档收到 ACK 就说明 STM32 当前在该档、且已被切成 to_baud，
 * 随后把主机侧也切过去即可。
 *
 * 每档重复发几遍：STM32 的帧解析器若被错位字节带偏，单帧会被当成某个更长帧的
 * 续帧吃掉，多帧重发才能重新同步到帧头 E0。
 */
/*
 * 强制 STM32 的帧解析器重新同步。
 *
 * STM32 收帧是「见到 0xE0 才认为新帧开始，然后按长度字段吞够字节」的流式状态机。
 * 一旦某个长度字节被错位字节污染成一个大值（典型是 0xFF=255），解析器就会一直
 * 等剩余字节，把随后发来的每一个正常帧都当成这一帧的续帧吃掉，再也回不到帧头。
 * 表现是 STM32 对所有指令都不应答，换任何波特率都没用。
 *
 * 这里灌一大段 0x00：解析器若停在 m_ptr==0 会直接忽略（0x00 不是 0xE0），
 * 若停在等续帧的状态则被这段填充字节喂饱，凑够长度后自动回到 m_ptr==0。
 * 两种状态下都是安全的，不会误触发任何子命令。
 */
static void bus_resync(void)
{
	unsigned char pad[320];
	memset(pad, 0x00, sizeof(pad));
	write_all(pad, sizeof(pad));
	tcdrain(g_fd);
	usleep(120 * 1000);
	tcflush(g_fd, TCIFLUSH);
}

static int force_host_baud(int cur_baud, int to_baud)
{
	/* 候选档位：已知可能被切到的全部主机口速率。STM32 只会在 host_baud_ok()
	   白名单里取值，所以这里穷举同一组即可，不需要任意速率扫描。 */
	int cand[5];
	cand[0] = cur_baud;
	cand[1] = HOST_BAUD_DEF;
	cand[2] = 230400;
	cand[3] = 512000;
	cand[4] = 921600;

	for (int i = 0; i < 5; i++) {
		int b = cand[i];
		if (b <= 0) continue;
		if (i > 0 && cand[i] == cand[i - 1]) continue;
		if (serial_set_baud(g_fd, b) != 0) continue;
		tcflush(g_fd, TCIFLUSH);
		usleep(HOST_SWITCH_DELAY_MS * 1000);
		/* 先灌填充字节把可能卡住的解析器顶回帧头，再试指令 */
		bus_resync();

		for (int t = 0; t < 3; t++) {
			if (host_baud_cmd(to_baud, 1200) == 0) {
				usleep(HOST_SWITCH_DELAY_MS * 1000);
				if (serial_set_baud(g_fd, to_baud) != 0) return -1;
				tcflush(g_fd, TCIFLUSH);
				usleep(HOST_SWITCH_DELAY_MS * 1000);
				return 0;
			}
			tcflush(g_fd, TCIFLUSH);
		}
	}
	return -1;
}

/* 等待可写（防止 write 在无缓冲的串口上阻塞） */
static int wait_writable(int timeout_ms)
{
	struct pollfd p = { .fd = g_fd, .events = POLLOUT };
	int r = poll(&p, 1, timeout_ms);
	return (r > 0 && (p.revents & POLLOUT)) ? 0 : -1;
}

static int write_all(const void *buf, size_t len)
{
	const unsigned char *p = buf;
	size_t done = 0;

	while (done < len) {
		if (wait_writable(1000) != 0) return -1;
		ssize_t n = write(g_fd, p + done, len - done);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN) continue;
			return -1;
		}
		done += (size_t)n;
	}
	return 0;
}

/*
 * 向 STM32 发一帧。
 *
 * flush 为 false 时不在每帧后 tcdrain：批量刷写一帧 252 字节在 512000 下只要
 * 约 5ms，而 tcdrain 会触发内核 uart_wait_until_sent() 的 max(tx_empty, HZ/50)，
 * CONFIG_HZ=100 时每次至少睡 20ms，一帧一睡就把整块耗时从几十毫秒拉到近一秒。
 * 刷写路径因此改成整块写完再统一 drain 一次。
 *
 * 指令路径仍要 flush：ACK 必须真正上了线，主机才好按时序切速率。
 */
static int send_frame(unsigned char cmd, const unsigned char *payload, size_t len, int flush)
{
	if (len > FRAME_PAYLOAD_MAX) len = FRAME_PAYLOAD_MAX;

	unsigned char frame[FRAME_PAYLOAD_MAX + 3];
	frame[0] = FRAME_START;
	frame[1] = (unsigned char)(len + 3);
	frame[2] = cmd;
	memcpy(frame + 3, payload, len);

	if (write_all(frame, len + 3) != 0) return -1;
	if (flush) tcdrain(g_fd);
	return 0;
}

/* 读走 1 字节，超时返回 -2，错误返回 -1，读到返回字节值 */
static int read_byte(int timeout_ms)
{
	unsigned char c;
	struct pollfd p = { .fd = g_fd, .events = POLLIN };
	int r = poll(&p, 1, timeout_ms);
	if (r == 0) return -2;
	if (r < 0) return -1;

	ssize_t n = read(g_fd, &c, 1);
	if (n == 1) return c;
	if (n == 0) return -2;
	return (errno == EINTR || errno == EAGAIN) ? -2 : -1;
}

/*
 * 从 STM32 上行里取出一个透传字节。
 * 上行帧：E0 | len | 80/81/82 | payload...；标签由 STM32 的 writeSerialRpt
 * 按状态决定（常态 0x82、刷机态 0x81），这里三个都接受，其余帧丢弃。
 */
/* 已从帧里解出的 payload 字节暂存在 rx.pay[0..rx.fill)，逐个取出 */
static int rx_get(rx_t *rx)
{
	if (rx->fill == 0) return -1;
	int c = rx->pay[0];
	if (rx->fill > 1) memmove(rx->pay, rx->pay + 1, rx->fill - 1);
	rx->fill--;
	return c;
}

static int rx_next(rx_t *rx, int timeout_ms)
{
	for (;;) {
		int c = rx_get(rx);
		if (c >= 0) return c;

		c = read_byte(timeout_ms);
		if (c < 0) return c;

		if (rx->ffill == 0) {
			if (c == FRAME_START) rx->frame[rx->ffill++] = (unsigned char)c;
			continue;
		}
		if (rx->ffill == 1) {
			if (c < 3) { rx->ffill = 0; continue; }
			rx->frame[rx->ffill++] = (unsigned char)c;
			continue;
		}

		unsigned char len = rx->frame[1];
		rx->frame[rx->ffill++] = (unsigned char)c;
		if (rx->ffill < len) continue;

		rx->ffill = 0;
		if (rx->frame[2] != FRAME_CMD_SERIAL && rx->frame[2] != FRAME_CMD_UPDATE &&
		    rx->frame[2] != FRAME_CMD_DASH) continue;
		if (len <= 3) continue;

		/* 帧头之后整段都是透传 payload，拷到取用缓冲逐个取 */
		rx->fill = (unsigned int)(len - 3);
		memcpy(rx->pay, rx->frame + 3, rx->fill);
	}
}

/*
 * 把一段原始字节喂给组帧器。
 *
 * 与 rx_next 共用同一套组帧规则，区别只是数据来源：rx_next 自己从串口读，
 * 这里处理已经读进来的整块数据。wait_frame_ack 必须用它——ACK 与屏幕应答
 * 常常挤在同一次 read 里，若只挑出 ACK 就返回，ACK 之后的应答字节连同
 * 不完整的半帧都会被丢掉，随后 read_payload 永远等不到应答。
 *
 * 返回 0 正常；返回 -1 表示收到 NAK；*got_ack 置 1 表示见到 ACK。
 */
static int rx_feed(rx_t *rx, const unsigned char *data, unsigned int len, int *got_ack)
{
	for (unsigned int k = 0; k < len; k++) {
		unsigned char c = data[k];

		if (rx->ffill == 0) {
			if (c == FRAME_START) rx->frame[rx->ffill++] = c;
			continue;
		}
		if (rx->ffill == 1) {
			if (c < 3) { rx->ffill = 0; continue; }
			rx->frame[rx->ffill++] = c;
			continue;
		}

		unsigned char flen = rx->frame[1];
		rx->frame[rx->ffill++] = c;
		if (rx->ffill < flen) continue;

		rx->ffill = 0;
		unsigned char cmd = rx->frame[2];
		if (cmd == CMD_NAK) return -1;
		if (cmd == CMD_ACK) { *got_ack = 1; continue; }
		if (cmd != FRAME_CMD_SERIAL && cmd != FRAME_CMD_UPDATE && cmd != FRAME_CMD_DASH) continue;
		if (flen <= 3) continue;
		rx_push(rx, rx->frame + 3, (unsigned int)(flen - 3));
	}
	return 0;
}

static int read_payload(rx_t *rx, int timeout_ms)
{
	return rx_next(rx, timeout_ms);
}

/* 清空输入缓冲，丢掉之前残留的应答 */
static void flush_rx(rx_t *rx, int quiet_ms)
{
	rx->fill = 0;
	rx->ffill = 0;
	tcflush(g_fd, TCIFLUSH);
	while (read_byte(quiet_ms) >= 0)
		;
}

/* 把一批透传字节塞回待取缓冲，供随后的 read_payload 使用。
   用途：0x83 指令通道会先回 ACK，ACK 与屏幕应答可能在同一批 read 里到达，
   等 ACK 的循环必须把顺路读到的屏幕应答留下，不能丢掉。 */
static void rx_push(rx_t *rx, const unsigned char *data, unsigned int len)
{
	if (rx == NULL) return;
	for (unsigned int i = 0; i < len; i++) {
		if (rx->fill >= sizeof(rx->pay)) break;
		rx->pay[rx->fill++] = data[i];
	}
}

/* 等 0x83 指令的 ACK：整块数据交给 rx_feed，顺路读到的 0x80/0x81 透传数据转存进 rx。
   rx 传 NULL 表示调用方不关心透传数据（切速率时屏幕正在静默），此时用本地临时缓冲
   接住字节，既不会崩也不会把数据带进下一次读。 */
static int wait_frame_ack(rx_t *rx, int timeout_ms)
{
	long deadline = now_ms() + timeout_ms;
	unsigned char buf[128];
	rx_t sink;

	if (rx == NULL) {
		memset(&sink, 0, sizeof(sink));
		rx = &sink;
	}

	while (now_ms() < deadline) {
		struct pollfd p = { .fd = g_fd, .events = POLLIN };
		int r = poll(&p, 1, (int)(deadline - now_ms()));
		if (r <= 0) break;
		ssize_t n = read(g_fd, buf, sizeof(buf));
		if (n <= 0) continue;

		int got_ack = 0;
		if (rx_feed(rx, buf, (unsigned int)n, &got_ack) != 0) return -1;
		if (got_ack) return 0;
	}
	return -1;
}

/* 显式进出刷机态：0x83 子命令 0x03 / 0x04，必须等 ACK。
 *
 * 常态 STM32 只放行 0x80（MMDVMHost 的屏幕数据）和 0x82（仪表盘），0x81 回 NAK；
 * 刷机态反过来，只放行 0x81 和 0x83，0x80/0x82 静默丢弃。
 * 两边是互斥的，所以刷写一帧都不会和 MMDVMHost 的显示数据交错。
 *
 * 进出都必须确认成功：进不去就往下刷，数据全被 NAK 掉，屏幕会卡在下载态；
 * 出不来则 MMDVMHost 之后所有显示数据都被丢弃，屏幕永久停在最后一屏。
 */
static int set_flash_mode(int on)
{
	unsigned char frame[4];
	frame[0] = FRAME_START;
	frame[1] = 4;
	frame[2] = FRAME_CMD_CMD;
	frame[3] = on ? CMD_SUB_FLASH_ON : CMD_SUB_FLASH_OFF;

	if (write_all(frame, 4) != 0) return -1;
	tcdrain(g_fd);
	return wait_frame_ack(NULL, 2000);
}

/* 设屏幕口 UART2 速率：0x83 指令通道子命令 0x01 */
static int set_screen_baud(int baud)
{
	unsigned char frame[7];
	frame[0] = FRAME_START;
	frame[1] = 7;
	frame[2] = FRAME_CMD_CMD;
	frame[3] = CMD_SUB_SCREEN_BAUD;
	frame[4] = (unsigned char)((baud >> 16) & 0xFF);
	frame[5] = (unsigned char)((baud >> 8) & 0xFF);
	frame[6] = (unsigned char)(baud & 0xFF);

	if (write_all(frame, 7) != 0) return -1;
	tcdrain(g_fd);
	return wait_frame_ack(NULL, 2000);
}

/* 发一条屏幕指令：走 0x83 指令通道子命令 0x02，FF FF FF 由 STM32 补 */
static int send_cmd(rx_t *rx, const char *cmd)
{
	size_t len = strlen(cmd);
	if (len + 1 > FRAME_PAYLOAD_MAX) return -1;

	unsigned char payload[FRAME_PAYLOAD_MAX];
	payload[0] = CMD_SUB_NX_CMD;
	memcpy(payload + 1, cmd, len);

	unsigned char frame[FRAME_PAYLOAD_MAX + 3];
	frame[0] = FRAME_START;
	frame[1] = (unsigned char)(len + 1 + 3);
	frame[2] = FRAME_CMD_CMD;
	memcpy(frame + 3, payload, len + 1);

	if (write_all(frame, len + 4) != 0) return -1;
	tcdrain(g_fd);
	return wait_frame_ack(rx, 2000);
}

/* 等一个 0x05 ACK（跳过其它状态字节） */
static int wait_ack(rx_t *rx, int timeout_ms)
{
	long deadline = now_ms() + timeout_ms;
	for (;;) {
		long left = deadline - now_ms();
		if (left <= 0) return -2;
		int c = read_payload(rx, (int)left);
		if (c == -1) return -1;
		if (c == -2) return -2;
		if (c == NX_ACK) return 0;
	}
}

/*
 * 流式文件读取。
 *
 * 绝不能把整个 .tft 一次性 malloc 进来。实测血案：11.19MB 的 tft 全量读入时，
 * 本机 MemAvailable 只剩约 1MB（MMDVMHost 与 NextionDriver 的 VmData 各占
 * 60MB/46MB，zram swap 已用 47MB），内核被迫回收并把两个进程往 zram 里压，
 * 而 zram 本身又是内存盘，压缩过程再吃 RAM，形成正反馈雪崩，最后连 SSH
 * 都不响应，只能断电重启。
 *
 * 改成按块读取：缓冲区固定 NX_CHUNK，与刷写分块粒度一致，
 * 内存占用从 O(文件大小) 降到 O(4096)，峰值下降约 11MB。
 */
struct buffered_file {
	int fd;
	size_t size;
};

static int load_file(const char *path, struct buffered_file *out)
{
	struct stat st;
	if (stat(path, &st) != 0) {
		fprintf(stderr, "mmdvm-screen: stat %s: %s\n", path, strerror(errno));
		return -1;
	}
	if (st.st_size <= 0) {
		fprintf(stderr, "mmdvm-screen: %s is empty\n", path);
		return -1;
	}

	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "mmdvm-screen: open %s: %s\n", path, strerror(errno));
		return -1;
	}

	out->fd   = fd;
	out->size = (size_t)st.st_size;
	return 0;
}

/* 从指定偏移读满 len 字节。tft 在刷写期间不会被改动，顺序读即可。 */
static int read_at(struct buffered_file *fw, size_t off, unsigned char *dst, size_t len)
{
	if (lseek(fw->fd, (off_t)off, SEEK_SET) == (off_t)-1) return -1;

	size_t done = 0;
	while (done < len) {
		ssize_t n = read(fw->fd, dst + done, len - done);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) continue;
			return -1;
		}
		done += (size_t)n;
	}
	return 0;
}

static int progress_pct(size_t done, size_t total)
{
	if (total == 0) return 100;
	return (int)(done * 100 / total);
}

static const int g_baud_list[] = { 9600, 115200, 230400, 512000, 921600 };

/* 兜底探测用的全档位列表，覆盖 screen_baud_ok() 认可的全部速率 */
static const int g_screen_baud_list[] = {
	9600, 19200, 38400, 57600, 115200, 230400, 460800, 512000, 921600
};

/*
 * 屏幕固件自身可用的波特率白名单，与 STM32 0x83 通道的 baudOk() 保持一致。
 *
 * .tft 工程里配的速率（Nextion 编辑器 Program.s 的 baud=）决定屏幕刷完后
 * 跑哪一档：可能 9600、19200、115200，也可能是别的。刷写结束后 UART2 必须
 * 跟到这一档，否则屏幕虽然刷成功了，但整条链路两端速率失配，屏幕对任何
 * 指令都不应答（实测 tft 配 9600 时固定回 115200 就是这个现象）。
 */
static int screen_baud_ok(int baud)
{
	return baud == 9600   || baud == 19200  || baud == 38400 ||
	       baud == 57600  || baud == 115200 || baud == 230400 ||
	       baud == 460800 || baud == 512000 || baud == 921600;
}

/*
 * 屏幕卡住时按档位逐档救回。
 *
 * 屏幕可能停在三处：① 下载态等数据；② 正常界面但 baud= 被改到了别的档；
 * ③ 正在重启。逐档做的动作是：把 UART2 切到这一档 -> 发 FF FF FF 结束下载态
 * -> rest 让固件重新加载 -> 用 baud=115200 把它自己的串口速率改回来
 * -> 再把 UART2 切到 115200 用 get sleep 确认。
 *
 * 注意 baud=115200 必须在屏幕还停在这一档时下发，否则它收不到；而 rest 之后
 * 屏幕的 baud 设置仍然保留（存在自身配置里），所以必须先改回再验证。
 */
static int recover_screen(rx_t *rx)
{
	for (unsigned int i = 0; i < sizeof(g_baud_list) / sizeof(g_baud_list[0]); i++) {
		int baud = g_baud_list[i];

		/* 切不过去说明 STM32 不支持这档，屏幕不可能停在这档，跳过 */
		if (set_screen_baud(baud) != 0) {
			printf("try %d: STM32 unsupported\n", baud);
			continue;
		}
		flush_rx(rx, 100);

		/* 结束下载态并重启固件 */
		send_cmd(rx, "");
		usleep(300 * 1000);
		send_cmd(rx, "rest");
		usleep(1500 * 1000);

		/* 屏幕此刻仍跑在这一档，趁能通信把它的串口速率改回 115200 */
		set_screen_rate(rx, SCREEN_BAUD_DEF);
		flush_rx(rx, 100);

		/* UART2 跟随到 115200 再验证 */
		set_screen_baud(SCREEN_BAUD_DEF);
		flush_rx(rx, 100);
		send_cmd(rx, "bkcmd=3");
		send_cmd(rx, "get sleep");
		int c = read_payload(rx, 800);
		printf("try %d: screen %s\n", baud, (c < 0) ? "silent" : "alive");
		if (c >= 0) return 0;
	}

	set_screen_baud(SCREEN_BAUD_DEF);
	flush_rx(rx, 100);
	return -1;
}

/* 在某档速率下发一次 connect，看屏幕是否回 comok。返回 1 表示应答正常。 */
static int probe_at_baud(rx_t *rx, int baud)
{
	if (set_screen_baud(baud) != 0) return 0;
	flush_rx(rx, 300);

	/* 切速后紧跟的第一帧会被丢掉：0x83/0x01 的帧 ACK 在 STM32 的 UART2
	   真正切换完成之前就回了，随后这条 connect 正好落在切换窗口里。
	   实测 9600 档（屏幕固件默认 baud=9600）第一次 connect 无应答，
	   再发一次就拿到完整 comok —— 于是「探测不到」纯属假象。
	   这里最多发 3 次，任一拿到 comok 即判定该档位有效。 */
	char text[64];
	for (int attempt = 0; attempt < 3; attempt++) {
		/* connect 的 FF FF FF 由 STM32 在 0x83/0x02 里补，不能自己裸写：
		   STM32 帧解析器在 m_ptr==1 时会把裸 0xFF 当长度 255，吞掉后面整帧。 */
		send_cmd(rx, "connect");

		int n = 0;
		long dl = now_ms() + (attempt == 0 ? 1500 : 1000);
		while (now_ms() < dl && n < (int)sizeof(text) - 1) {
			int c = read_payload(rx, 150);
			if (c < 0) continue;
			if (c == 0xFF) continue;
			text[n++] = (char)c;
		}
		text[n] = '\0';

		if (strncmp(text, "comok", 5) == 0) {
			printf("probe %d: comok\n", baud);
			fflush(stdout);
			return 1;
		}
		flush_rx(rx, 100);
	}

	printf("probe %d: none\n", baud);
	fflush(stdout);
	return 0;
}

/*
 * 刷写成功后自动探测屏幕真实跑在哪一档，并让 UART2 跟随。
 *
 * 为什么不再依赖界面上的「屏幕固件波特率」下拉框：屏幕速率由刷进去的
 * .tft 里 Program.s 的 baud= 决定，用户看到的档位未必等于固件里配的档位。
 * 两者不一致时数据其实已经全部写进屏幕、新固件也在正常运行，只是两端
 * 速率失配，connect 收不到 comok，最后按失败上报——界面显示失败而屏幕
 * 已经刷好，正是这个原因。探测以屏幕的实际应答为准，与用户选了什么无关。
 *
 * prefer_baud 先试（用户选的档位多数情况是对的，先试能省一轮扫描），
 * 不对再按全档位逐个试。屏幕重启需要时间，整轮扫完还没应答就再扫一轮。
 *
 * 返回屏幕实际所在档位，UART2 停在该档；全档位都无应答返回 0。
 */
static int probe_screen_baud(rx_t *rx, int prefer_baud)
{
	for (int round = 0; round < 2; round++) {
		if (screen_baud_ok(prefer_baud) && probe_at_baud(rx, prefer_baud)) return prefer_baud;

		for (unsigned int i = 0; i < sizeof(g_screen_baud_list) / sizeof(g_screen_baud_list[0]); i++) {
			int baud = g_screen_baud_list[i];
			if (baud == prefer_baud) continue;
			if (probe_at_baud(rx, baud)) return baud;
		}
		/* 屏幕可能还在重启，等一会儿再扫一轮 */
		if (round == 0) usleep(1500 * 1000);
	}
	return 0;
}

/*
 * 把屏幕自己的串口速率改掉（Nextion 指令 baud=<rate>，立即生效、无回传）。
 * 必须在 UART2 还停在旧速率时下发，否则屏幕收不到。
 */
static int set_screen_rate(rx_t *rx, int baud)
{
	char cmd[32];
	snprintf(cmd, sizeof(cmd), "baud=%d", baud);
	if (send_cmd(rx, cmd) != 0) return -1;
	/* 屏幕改分频需要时间，这期间线上是乱码，等它稳定 */
	usleep(200 * 1000);
	return 0;
}

/*
 * 把屏幕链路（屏幕本体 + STM32 UART2）从 from_baud 一起切到 to_baud，并验证。
 *
 * 顺序不能颠倒：先让屏幕自己改（此时 UART2 还在旧速率，屏幕能收到这条指令），
 * 再让 STM32 的 UART2 跟随，最后丢掉切换窗口里的乱码，用 get sleep 确认
 * 新速率下能一问一答。只有验证通过才允许继续，否则后面整段刷写都是白发。
 */
static int switch_screen_link(rx_t *rx, int from_baud, int to_baud)
{
	if (from_baud == to_baud) return 0;

	if (set_screen_rate(rx, to_baud) != 0) return -1;
	flush_rx(rx, 100);

	if (set_screen_baud(to_baud) != 0) return -1;
	flush_rx(rx, 100);
	usleep(HOST_SWITCH_DELAY_MS * 1000);
	flush_rx(rx, 100);

	/* 新速率下问一次，确认两端都切到位 */
	send_cmd(rx, "get sleep");
	if (read_payload(rx, 1500) < 0) return -1;
	flush_rx(rx, 100);
	return 0;
}

/*
 * 刷写流程：先把两级波特率都切好并验证，再进入刷机。
 *
 *   1) 主机口 /dev/ttyS1：115200 -> 目标速率（0x83），用 get sleep 验证链路
 *   2) 屏幕链路：屏幕本体 baud=<目标> + STM32 UART2（0x83/0x01），再用 get sleep 验证
 *   3) rest 后轮询等屏幕真正启动完成，bkcmd=0 关主动上报
 *   4) 发 whmi-wri <size>,<baud>,0 进入下载态，等 0x05
 *   5) 按 4096 字节分块写，每块等一个 0x05
 *   6) 收尾：屏幕口回到 .tft 里配的速率，主机口回 115200，再用 connect 验证
 *
 * 为什么不把切速留到 whmi-wri 里做：whmi-wri 的 baud 参数会让屏幕在握手过程中
 * 自己切速，而 0x05 究竟由旧速率还是新速率发出，官方文档没写清楚，实测时
 * 一旦时序错开就永远等不到 ACK，屏幕还卡在下载态只能断电。拆成独立一步，
 * 整段刷写协议（含 0x05）都在同一速率下跑，就没有这个歧义。
 *
 * 关键点：主机口必须先切且验证通过。若先动屏幕，一旦主机口切不过去，
 * 两级速率失配，屏幕会卡在下载态，只能断电恢复。
 */
static int cmd_flash(const char *path, int baud, int screen_final_baud)
{
	struct buffered_file fw;
	int rc = 1;
	int host_baud = HOST_BAUD_DEF;

	if (!host_baud_ok(baud)) {
		fprintf(stderr, "mmdvm-screen: unsupported baud %d (use 115200/230400/512000/921600)\n", baud);
		return 1;
	}
	if (!screen_baud_ok(screen_final_baud)) {
		fprintf(stderr, "mmdvm-screen: unsupported screen baud %d\n", screen_final_baud);
		return 1;
	}

	if (load_file(path, &fw) != 0) return 1;

	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) {
		close(fw.fd);
		return 1;
	}

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	printf("file=%s size=%zu baud=%d\n", path, fw.size, baud);
	fflush(stdout);

	/* 屏幕口先拉回已知速率，作为探测起点 */
	if (set_screen_baud(SCREEN_BAUD_DEF) != 0) {
		fprintf(stderr, "flush: STM32 rejects screen baud %d\n", SCREEN_BAUD_DEF);
		goto out;
	}
	flush_rx(&rx, 100);

	/* 0) 刷前必须先探出屏幕真实所在的波特率。
	   屏幕的 baud= 由上一次刷进去的 .tft 里 Program.s 决定，可能是 9600、
	   19200、115200 等任意一档，并不等于 SCREEN_BAUD_DEF。若不做这一步，
	   后面 switch_screen_link() 会按 115200 下发 baud=，屏幕根本收不到，
	   接着 whmi-wri 也在错误的速率上发出，屏幕一个字都收不到——
	   实测现象就是 stage=recv 之后第一块就 no ACK，屏幕卡在下载态。
	   探到真实档位后，切速的起点就是这一档，整条链路才对得上。 */
	printf("stage=probe_baud\n");
	fflush(stdout);
	int cur_baud = probe_screen_baud(&rx, SCREEN_BAUD_DEF);
	if (cur_baud == 0) {
		fprintf(stderr, "flush: screen silent on all baud, run: mmdvm-screen recover\n");
		goto out;
	}
	printf("stage=probe_ok %d\n", cur_baud);
	fflush(stdout);

	/* 1) 主机口切速并验证：这一步不通就不要碰屏幕 */
	if (baud != HOST_BAUD_DEF) {
		printf("stage=host_baud %d\n", baud);
		fflush(stdout);
		if (switch_host_baud(HOST_BAUD_DEF, baud) != 0) {
			fprintf(stderr, "flush: STM32 rejects host baud %d (firmware too old?)\n", baud);
			goto out;
		}
		host_baud = baud;

		/* 链路自检：屏幕停在实测档位，经新主机速率问一次必须应答 */
		flush_rx(&rx, 100);
		send_cmd(&rx, "get sleep");
		int c = read_payload(&rx, 1500);
		if (c < 0) {
			fprintf(stderr, "flush: host link dead at %d (no reply)\n", baud);
			goto out;
		}
		printf("stage=host_ok %d reply=%02X\n", baud, c);
		fflush(stdout);
		flush_rx(&rx, 100);
	}

	/* 不做 rest，直接进下载态。
	   Nextion 官方串口刷写流程不需要 rest：whmi-wri 本身就会让屏幕进入下载态。
	   而 rest 在固件已损坏时有害——屏幕启动校验失败会回落到 9600 恢复模式，
	   此时 UART2 停在 115200/512000，整段失联（实测 stage=ready after=0，
	   随后 recover 在 9600 找到屏幕）。 */

	/* 3) 屏幕链路切速并验证：屏幕本体 baud= + STM32 UART2（0x83/0x01）一起拉到目标速率。
	   起点是上一步实测出的 cur_baud，不是固定的 115200——屏幕跑 9600 时
	   按 115200 下发 baud= 它收不到，切速必然失败。
	   切完之后整段刷写协议（含 0x05 握手）都在同一速率下进行，不再有
	   「whmi-wri 中途切速、ACK 到底走哪一档」的歧义。 */
	if (baud != cur_baud) {
		printf("stage=screen_baud %d\n", baud);
		fflush(stdout);
		if (switch_screen_link(&rx, cur_baud, baud) != 0) {
			fprintf(stderr, "flush: switch screen link %d -> %d failed\n", cur_baud, baud);
			goto out;
		}
		printf("stage=screen_ok %d\n", baud);
		fflush(stdout);
	}

	/* 屏幕已就绪，关掉主动上报，避免状态字节混进 0x05 应答流 */
	send_cmd(&rx, "bkcmd=0");
	usleep(200 * 1000);
	flush_rx(&rx, 100);

	/* 3.5) 进入刷机态：0x81 启用，0x80/0x82 关闭。
	   必须放在发 whmi-wri 之前——屏幕回的 0x05 会经 STM32 封成上行帧，
	   常态封的是 0x82，而 rx_next/rx_feed 只认 0x80/0x81，会把 ACK 丢掉，
	   表现为「屏幕没应答 whmi-wri」而其实它已经进下载态了。
	   切进刷机态后 0x05 封成 0x81，正好落在白名单里。 */
	printf("stage=flash_mode\n");
	fflush(stdout);
	if (set_flash_mode(1) != 0) {
		fprintf(stderr, "flush: STM32 did not enter flash mode\n");
		goto out;
	}
	flush_rx(&rx, 100);

	/* 4) 进入串口刷写。速率已经在前面切好，这里 baud 参数填当前速率，
	   屏幕收到后不会再有速率变化，0x05 一定在当前速率下回来。 */
	{
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "whmi-wri %zu,%d,0", fw.size, baud);
		if (send_cmd(&rx, cmd) != 0) {
			fprintf(stderr, "flush: send whmi-wri failed\n");
			goto out;
		}
	}
	printf("stage=enter\n");
	fflush(stdout);

	if (wait_ack(&rx, 5000) != 0) {
		fprintf(stderr, "flush: screen did not answer whmi-wri (no ACK)\n");
		goto out;
	}
	printf("stage=recv\n");
	fflush(stdout);

	/* 4) 按 4096 字节分块写，每块结束等一个 ACK。
	   4096 是屏幕固件规定的 ACK 粒度，块长必须与之一致，否则流控失效丢字节。
	   数据走 0x81 升级数据通道，payload 上限 252，一块 4096 字节约 17 帧。
	   整块写完直接等屏幕的 0x05，不再按块 drain：STM32 的 UART2 TX FIFO
	   已扩到 1024 字节且满时会阻塞等 TXE，主机连续写不会丢字节。
	   每块记录两段耗时：send = 本机写帧，ack = 等屏幕回 0x05。 */
	size_t off = 0;
	int last = -1;
	/* 固定 4KB 缓冲，按块从文件读入后再拆成 252 字节的帧。
	   绝不整文件 malloc：见 load_file() 上方的内存血案说明。 */
	unsigned char chunk[NX_CHUNK];
	while (off < fw.size) {
		size_t n = fw.size - off;
		if (n > NX_CHUNK) n = NX_CHUNK;

		if (read_at(&fw, off, chunk, n) != 0) {
			fprintf(stderr, "flush: read %s at offset %zu failed\n", path, off);
			goto out;
		}

		long t0 = now_ms();
		size_t sent = 0;
		while (sent < n) {
			size_t part = n - sent;
			if (part > FRAME_PAYLOAD_MAX) part = FRAME_PAYLOAD_MAX;
			if (send_frame(FRAME_CMD_UPDATE, chunk + sent, part, 0) != 0) {
				fprintf(stderr, "flush: write failed at offset %zu\n", off + sent);
				goto out;
			}
			sent += part;
		}
		/* 不再每块 tcdrain：STM32 的 UART2 TX FIFO 已扩到 1024 字节并在满时
		   阻塞等 TXE，主机连续下发不会丢字节；数据在线上的真实节奏由
		   STM32 FIFO 背压决定，tcdrain 只是让主机白等一个 HZ/50 周期。
		   同步点改为屏幕回的 0x05。 */
		long t1 = now_ms();

		int r = wait_ack(&rx, 15000);
		long t2 = now_ms();
		if (r != 0) {
			fprintf(stderr, "flush: no ACK after chunk at offset %zu\n", off);
			goto out;
		}
		printf("chunk=%zu send=%ldms ack=%ldms\n",
		       off / NX_CHUNK, t1 - t0, t2 - t1);
		fflush(stdout);

		off += n;
		int pct = progress_pct(off, fw.size);
		if (pct / 5 != last / 5) {
			last = pct;
			printf("progress=%d\n", pct);
			fflush(stdout);
		}
	}

	/* 5) 结束 */
	send_cmd(&rx, "");
	printf("stage=done\n");
	fflush(stdout);
	usleep(500 * 1000);
	rc = 0;
	int verified = 0;

out:
	/* 收尾把屏幕口恢复到「屏幕固件自身配置的速率」，而不是固定 115200。
	   .tft 工程里 Program.s 的 baud= 决定刷完后屏幕跑哪一档，实测有 9600、
	   115200 等多种；UART2 必须跟到同一档，否则两端失配，屏幕对任何指令都不应答。

	   成功路径：屏幕此刻已按新固件跑在它自己的 baud= 上，下面直接交给
	             probe_screen_baud 逐档找出来，再把 UART2 停在那一档。
	             这里不要再按用户选的 screen_final_baud 预切一次：用户选错时
	             那一步会把链路切到错误档位，随后探测还得把它找回来，白绕一圈。
	   失败路径：屏幕可能卡在下载态或半刷状态，交给 recover_screen 逐档救回，
	             它会把屏幕自己的 baud= 和 UART2 一起拉回 115200。 */
	if (rc == 0) {
		/* 屏幕收到最后一块后要重启跑新固件，这段窗口内不应答 */
		usleep(800 * 1000);

		/* 真正的成功判据：屏幕重启后回 connect 的 comok 应答。
		   Nextion 协议在数据收完后没有任何「刷写成功」结束字节，屏幕直接重启、
		   静默；最后一块的 0x05 只证明数据都送到了，不证明固件有效。只有拿到
		   comok,<型号>,<固件版本>,... 才说明新固件真的跑起来了。

		   而且不能只按界面选的档位问一次：屏幕速率由刷进去的 .tft 里
		   Program.s 的 baud= 决定，与用户在下拉框里选的档位未必一致。
		   档位不对时屏幕明明已经刷好、正在正常运行，只是两端速率失配收不到
		   应答，最后会被误报成失败。所以这里无条件自动探测：先试用户选的档位
		   （多数情况是对的），不行再逐档扫描，以屏幕的实际应答为准。 */
		int found = probe_screen_baud(&rx, screen_final_baud);

		char comok[256];
		comok[0] = '\0';
		if (found) {
			verified = 1;
			screen_final_baud = found;

			/* 探测阶段只判断了「有没有 comok」，这里再取一次完整应答，
			   用于在日志里显示型号与固件版本 */
			flush_rx(&rx, 100);
			send_cmd(&rx, "");
			send_cmd(&rx, "connect");
			int n = 0;
			long dl = now_ms() + 2000;
			while (now_ms() < dl && n < (int)sizeof(comok) - 1) {
				int c = read_payload(&rx, 200);
				if (c < 0) continue;
				if (c == 0xFF) continue;
				comok[n++] = (char)c;
			}
			comok[n] = '\0';
		}

		/* comok 里夹着不可打印的结束符，清一遍再输出 */
		char cl[256];
		int k = 0;
		for (int i = 0; comok[i] != '\0' && k < (int)sizeof(cl) - 1; i++) {
			unsigned char c = (unsigned char)comok[i];
			if (c >= 0x20 && c < 0x7F) cl[k++] = (char)c;
		}
		cl[k] = '\0';
		printf("stage=final_baud %d reply=%s\n", screen_final_baud, verified ? "comok" : "none");
		if (verified) printf("stage=verify ok comok=%s\n", cl);
		else          printf("stage=verify fail (screen not answering on any baud)\n");
		fflush(stdout);

		/* 把实测生效的屏幕波特率落盘：它可能与用户选的档位不同，
		   开机脚本按这个文件设置 UART2，才不会重启后两端失配黑屏。 */
		if (verified) {
			FILE *bf = fopen(SCREEN_BAUD_FILE, "w");
			if (bf != NULL) {
				fprintf(bf, "%d\n", screen_final_baud);
				fclose(bf);
			}
		}
	} else {
		(void)recover_screen(&rx);
	}

	/* 退出刷机态：0x81 重新回 NAK，0x80/0x82 恢复。
	   必须放在所有验证之后——探测屏幕速率和 recover 都靠上行帧，
	   常态上行封 0x82，而这里的分帧器只认 0x80/0x81，提前退出会让
	   后面的探测全部收不到应答，误判成刷写失败。
	   失败也要退：卡在刷机态时 MMDVMHost 的显示数据全被丢弃，屏幕永久黑屏。 */
	if (set_flash_mode(0) != 0)
		fprintf(stderr, "flush: STM32 did not leave flash mode (will recover on reboot)\n");

	/* 主机口必须最后回 115200，否则 MMDVMHost 起来后整条链路不通。
	   这一步失败绝不能只把主机侧改成 115200 了事：STM32 独立供电，重启 7628 不会
	   复位它，一旦两端速率失配就永久失联，只能给双工板断电（实测 512000 刷写后
	   出现过两次，MMDVMHost 报 Unable to read the firmware version after six attempts）。
	   所以失败时交给 force_host_baud 逐档探测，确认 STM32 真实所在档位再对齐。 */
	if (host_baud != HOST_BAUD_DEF) {
		if (switch_host_baud(host_baud, HOST_BAUD_DEF) != 0) {
			fprintf(stderr, "flush: restore host baud via 0x83 failed, probing\n");
			if (force_host_baud(host_baud, HOST_BAUD_DEF) != 0) {
				fprintf(stderr, "flush: host link unrecoverable, modem needs power cycle\n");
			} else {
				printf("stage=host_restore ok %d\n", HOST_BAUD_DEF);
				fflush(stdout);
			}
		}
		host_baud = HOST_BAUD_DEF;
	}

	if (g_fd >= 0) close(g_fd);
	if (fw.fd >= 0) close(fw.fd);

	/* 数据发完但屏幕重启后不认，说明刷进去的固件没跑起来（文件损坏或型号不符）。
	   这种情况必须按失败上报，否则界面显示成功、实际屏幕已经黑屏。 */
	if (rc == 0 && !verified) {
		fprintf(stderr, "flush: data sent but screen did not come back (verify failed)\n");
		return 2;
	}
	return rc;
}

/*
 * 只把 STM32 的 UART2 切到指定速率，不碰屏幕本体。
 *
 * 开机脚本用它把屏幕口对齐到屏幕固件自身配置的波特率：.tft 工程里 Program.s
 * 的 baud= 决定屏幕跑哪一档（9600 / 19200 / 115200 都有），而 STM32 的 UART2
 * 上电初值是 SERIAL_REPEATER_BAUD（115200）。屏幕若不是 115200，开机后两端
 * 就失配，屏幕对任何指令都不应答，表现为「屏幕黑屏无反应」。
 *
 * 不校验屏幕应答：这一步只负责把 UART2 设对，屏幕在不在线由后续的
 * MMDVMHost / NextionDriver 自己探测。
 */
static int cmd_screenbaud(int baud)
{
	if (!screen_baud_ok(baud)) {
		fprintf(stderr, "mmdvm-screen: unsupported screen baud %d\n", baud);
		return 1;
	}

	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	/* 内联 7 字节帧 + tcdrain，不等 ACK：
	   本命令用于 MMDVMHost 在跑时手动矫正 UART2 波特率，
	   此时 ACK 可能被 MMDVMHost 读走导致 wait_frame_ack 超时误报失败。
	   write_all 保证帧已发入内核缓冲区，tcdrain 保证 STM32 已收到，
	   之后 UART2 就切过去了。只有 write_all 真正失败（tty 不可写）才返回错误。 */
	unsigned char frame[7];
	frame[0] = FRAME_START;
	frame[1] = 7;
	frame[2] = FRAME_CMD_CMD;
	frame[3] = CMD_SUB_SCREEN_BAUD;
	frame[4] = (unsigned char)((baud >> 16) & 0xFF);
	frame[5] = (unsigned char)((baud >> 8) & 0xFF);
	frame[6] = (unsigned char)(baud & 0xFF);

	if (write_all(frame, 7) != 0) {
		fprintf(stderr, "mmdvm-screen: write screen baud frame failed\n");
		close(g_fd);
		return 1;
	}
	tcdrain(g_fd);
	close(g_fd);

	/* 落盘：只改 UART2 也记住这个档位，重启后开机脚本按此对齐。
	   不发 baud=，屏幕本体速率不动 —— 用于手动矫正失配。 */
	{
		FILE *bf = fopen(SCREEN_BAUD_FILE, "w");
		if (bf) { fprintf(bf, "%d\n", baud); fclose(bf); }
	}
	printf("stage=screen_baud %d ok\n", baud);
	return 0;
}

/*
 * 把屏幕的「默认波特率」正式改到指定档位：屏幕本体 baud= + STM32 UART2 + 落盘。
 *
 * 与 screenbaud 的区别：screenbaud 只动 STM32 的 UART2（用于开机对齐），
 * 本命令连屏幕固件自己的 baud= 一起改，并写进 /etc/mmdvm/screen-baud，
 * 开机脚本按这个文件把 UART2 设成同一档，重启后两端不会失配。
 *
 * 仪表盘「确认」按钮走这条路径：用户选定档位后点确认，屏幕就永久跑这一档。
 */
static int cmd_setbaud(int baud)
{
	if (!screen_baud_ok(baud)) {
		fprintf(stderr, "mmdvm-screen: unsupported screen baud %d\n", baud);
		return 1;
	}

	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	/* 先探屏幕当前真实档位：屏幕可能已经跑在别的速率上，直接按 115200 发
	   baud= 它收不到。探测以 connect 的 comok 应答为准。 */
	int cur = probe_screen_baud(&rx, baud);
	if (cur == 0) {
		fprintf(stderr, "mmdvm-screen: screen silent on all baud, cannot set\n");
		close(g_fd);
		return 2;
	}
	printf("stage=current %d\n", cur);
	fflush(stdout);

	/* 屏幕还在 cur 档，此时下发 baud= 才能被收到 */
	if (cur != baud) {
		if (set_screen_rate(&rx, baud) != 0) {
			fprintf(stderr, "mmdvm-screen: set screen baud failed\n");
			close(g_fd);
			return 1;
		}
		printf("stage=screen_rate %d\n", baud);
		fflush(stdout);
	}

	/* 屏幕改完分频后要等它稳定，再把 STM32 的 UART2 跟过去 */
	if (set_screen_baud(baud) != 0) {
		fprintf(stderr, "mmdvm-screen: STM32 rejects screen baud %d\n", baud);
		close(g_fd);
		return 1;
	}
	usleep(200 * 1000);
	flush_rx(&rx, 100);

	/* 验证：新速率下必须能一问一答，否则不能落盘（否则重启后黑屏） */
	send_cmd(&rx, "get sleep");
	int c = read_payload(&rx, 1500);
	if (c < 0) {
		fprintf(stderr, "mmdvm-screen: verify failed at %d (no reply)\n", baud);
		close(g_fd);
		return 2;
	}
	close(g_fd);

	/* 只有验证通过才落盘 */
	FILE *bf = fopen(SCREEN_BAUD_FILE, "w");
	if (bf != NULL) {
		fprintf(bf, "%d\n", baud);
		fclose(bf);
	}

	printf("stage=setbaud %d ok\n", baud);
	return 0;
}

static int cmd_info(void)
{
	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	send_cmd(&rx, "connect");
	usleep(300 * 1000);
	flush_rx(&rx, 200);

	send_cmd(&rx, "bkcmd=3");

	/* 型号/版本：用 get 读系统变量，屏幕不回则报无应答 */
	send_cmd(&rx, "get sleep");
	printf("stage=probe\n");
	fflush(stdout);

	int c = read_payload(&rx, 1500);
	close(g_fd);
	if (c < 0) {
		printf("reply=none\n");
		return 2;
	}
	printf("reply=%02X\n", c);
	return 0;
}

/* 在某档速率下发一次 connect，把 comok 应答清成可打印串写进 out。
   返回 1 表示拿到 comok，0 表示无应答或应答不是 comok。 */
static int model_at_baud(rx_t *rx, int baud, char *out, size_t outsz)
{
	if (set_screen_baud(baud) != 0) return 0;
	flush_rx(rx, 300);

	out[0] = '\0';

	/* 切速后的第一帧会被丢掉（与 probe_at_baud 同因，见那里的注释）：
	   connect 重发最多 3 次，拿到 comok 即返回。 */
	for (int attempt = 0; attempt < 3; attempt++) {
		/* connect 的 FF FF FF 由 STM32 在 0x83/0x02 里补，这里不能自己再裸写一遍：
		   STM32 帧解析器在 m_ptr==1（刚收到 E0）时会把裸 0xFF 当成长度 255，
		   随后吞掉 253 字节，正好把紧跟的指令帧吃掉。 */
		send_cmd(rx, "connect");

		char text[256];
		int n = 0;
		long deadline = now_ms() + (attempt == 0 ? 3000 : 1500);
		while (now_ms() < deadline && n < (int)sizeof(text) - 1) {
			int c = read_payload(rx, 200);
			if (c < 0) continue;
			text[n++] = (char)c;
			if (n >= 4 && memcmp(text + n - 4, "\xFF\xFF\xFF", 3) == 0) break;
		}
		text[n] = '\0';

		/* 只保留可打印字符，comok 应答里夹着结束符，直接打印会把终端弄乱 */
		int k = 0;
		for (int i = 0; i < n && k < (int)outsz - 1; i++) {
			unsigned char c = (unsigned char)text[i];
			out[k++] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
		}
		out[k] = '\0';

		if (strncmp(out, "comok", 5) == 0) return 1;
		out[0] = '\0';
		flush_rx(rx, 100);
	}
	return 0;
}

/* 读屏幕型号与 flash 容量：发 connect 后屏幕回
   comok,<touch>,<reserved>,<model>,<fwver>,<mcu>,<sn>,<flashsize>
   刷大固件前必须确认 flash 容量，11MB 的 .tft 只有 16MB 版本装得下。 */
static int cmd_model(int baud)
{
	if (!screen_baud_ok(baud)) baud = SCREEN_BAUD_DEF;

	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	char clean[256];
	clean[0] = '\0';

	/* 屏幕固件可能跑在 9600/19200/115200 等任一档，先把 UART2 对到目标档位，
	   否则指令发出去屏幕收不到，永远拿不到 comok */
	int ok = model_at_baud(&rx, baud, clean, sizeof(clean));
	int found_baud = ok ? baud : 0;

	/* 目标档位问不到时逐档兜底：屏幕真实速率由 .tft 里 Program.s 的 baud= 决定，
	   调用方给的档位未必与之一致（固件配 9600、调用方按默认 115200 传）。
	   这种「档位填错」不能当成屏幕坏掉，否则刷写成功也会被报成失败。 */
	if (!ok) {
		for (unsigned int i = 0; i < sizeof(g_screen_baud_list) / sizeof(g_screen_baud_list[0]); i++) {
			if (g_screen_baud_list[i] == baud) continue;
			if (model_at_baud(&rx, g_screen_baud_list[i], clean, sizeof(clean))) {
				found_baud = g_screen_baud_list[i];
				ok = 1;
				break;
			}
		}
	}

	close(g_fd);

	printf("stage=model\n");
	printf("raw=%s\n", clean);
	/* 成功时必须始终输出实际生效档位（默认档直接命中也要打）：
	   仪表盘 probebaud 靠这一行确定屏幕当前波特率，只在兜底分支打印会导致
	   屏幕正好跑默认 115200 时被判成「无法解析探测结果」。 */
	if (ok) printf("probe_baud=%d\n", found_baud);

	if (!ok) {
		printf("reply=none\n");
		return 2;
	}
	printf("reply=comok\n");
	return 0;
}

/* 手动救屏：屏幕卡在下载态时逐档速率发 FF FF FF + rest 把它拉回正常界面 */
static int cmd_recover(void)
{
	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	int r = recover_screen(&rx);
	close(g_fd);
	printf("stage=recover result=%s\n", (r == 0) ? "alive" : "silent");
	return (r == 0) ? 0 : 2;
}

/* 诊断用：把一段时间内收到的透传 payload 字节按十六进制打出来 */
static void dump_payload(rx_t *rx, int ms, const char *tag)
{
	long deadline = now_ms() + ms;
	printf("%s:", tag);
	int n = 0;
	while (now_ms() < deadline) {
		int c = read_payload(rx, 100);
		if (c < 0) continue;
		printf(" %02X", c);
		n++;
		if (n >= 64) break;
	}
	printf("%s\n", n ? "" : " (none)");
	fflush(stdout);
}

/*
 * 逐步诊断链路：每发一条只读指令就把屏幕回的原字节打出来，
 * 用来区分「屏幕没收到指令」和「屏幕回了但不是预期值」。
 *
 * 这里绝不能发 whmi-wri：那是真正的下载握手，屏幕一应答 0x05 就进入下载态，
 * 只认数据字节与 FF FF FF，所有文本指令全部失效，必须补发满 4096 字节才能退出。
 * 旧版 diag 正是因此把屏幕打进了下载态。刷写握手本身由 cmd_flash() 覆盖，无需在此复现。
 */
static int cmd_diag(int baud)
{
	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	printf("diag baud=%d\n", baud);

	set_screen_baud(SCREEN_BAUD_DEF);
	flush_rx(&rx, 100);

	/* bkcmd=3 让屏幕把执行结果也回传，便于判断指令到底有没有被接受 */
	send_cmd(&rx, "bkcmd=3");
	dump_payload(&rx, 600, "bkcmd=3");

	send_cmd(&rx, "get sleep");
	dump_payload(&rx, 800, "get sleep@115200");

	if (baud != SCREEN_BAUD_DEF) {
		if (set_screen_baud(baud) != 0) {
			printf("switch %d failed\n", baud);
			close(g_fd);
			return 1;
		}
		flush_rx(&rx, 100);
		send_cmd(&rx, "get sleep");
		dump_payload(&rx, 1500, "get sleep@target");

		/* connect 是波特率探测唯一的判据（comok 应答），必须单独看它的原始回包：
		   若这里收到 1A 等错误码而非 comok，说明链路通但 STM32 没把 connect
		   的 FF FF FF 补上，探测逻辑本身没有缺陷，问题在 STM32 转发。 */
		flush_rx(&rx, 100);
		send_cmd(&rx, "connect");
		dump_payload(&rx, 2000, "connect@target");
	}

	/* 收尾：UART2 回默认档，屏幕本体不动 */
	set_screen_baud(SCREEN_BAUD_DEF);
	flush_rx(&rx, 100);
	close(g_fd);
	return 0;
}

/*
 * 只切主机口并验证链路，不碰屏幕固件。
 * 用来单独确认「7628 -> STM32」这一段在目标速率下是否可靠，
 * 验证完自动切回 115200。
 */
static int cmd_hostbaud(int baud)
{
	if (!host_baud_ok(baud)) {
		fprintf(stderr, "mmdvm-screen: unsupported host baud %d\n", baud);
		return 1;
	}

	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	set_screen_baud(SCREEN_BAUD_DEF);
	flush_rx(&rx, 100);

	printf("host: 115200 -> %d\n", baud);
	if (baud != HOST_BAUD_DEF) {
		if (switch_host_baud(HOST_BAUD_DEF, baud) != 0) {
			/* 收不到 ACK 不代表 STM32 没切：它可能已经切到 baud 只是应答丢了。
			   此时主机侧还停在 115200，两端失配，必须把 STM32 拉回来，
			   否则这条链路会一直失联到给双工板断电。 */
			printf("stage=host_fail (STM32 rejected or no ACK), rolling back\n");
			fflush(stdout);
			if (force_host_baud(baud, HOST_BAUD_DEF) == 0)
				printf("stage=rollback ok %d\n", HOST_BAUD_DEF);
			else
				printf("stage=rollback fail, run: mmdvm-screen hostforce\n");
			close(g_fd);
			return 1;
		}
		printf("stage=host_switched\n");
		fflush(stdout);
	}

	/* 连问 5 次，看新速率下链路是否稳定（丢包会体现在应答次数上） */
	flush_rx(&rx, 100);
	int ok = 0;
	for (int i = 0; i < 5; i++) {
		send_cmd(&rx, "get sleep");
		if (read_payload(&rx, 800) >= 0) ok++;
	}
	printf("stage=probe ok=%d/5\n", ok);

	/* 切回 115200 */
	if (baud != HOST_BAUD_DEF) {
		if (switch_host_baud(baud, HOST_BAUD_DEF) != 0) {
			printf("stage=restore_fail, probing\n");
			fflush(stdout);
			if (force_host_baud(baud, HOST_BAUD_DEF) != 0) {
				printf("stage=restore_fail unrecoverable, run: mmdvm-screen hostforce\n");
				close(g_fd);
				return 1;
			}
			printf("stage=restore ok %d\n", HOST_BAUD_DEF);
		}
		flush_rx(&rx, 100);
		send_cmd(&rx, "get sleep");
		int c = read_payload(&rx, 1500);
		printf("stage=restored reply=%s\n", (c < 0) ? "none" : "ok");
	}

	close(g_fd);
	return (ok == 5) ? 0 : 1;
}

/*
 * 把主机口强制拉回 to_baud（默认 115200），用于 STM32 卡在非默认速率、
 * 115200 完全失联的场合（切速后 ACK 丢失、进程异常退出没来得及回滚等）。
 *
 * 逐档探测：哪一档能收到「设主机口速率」的 ACK，就说明 STM32 当前在该档，
 * 指令已把它改成 to_baud，随后主机侧跟过去即可。每档重发多遍，
 * 给 STM32 的帧解析器重新同步到帧头 E0 的机会。
 */
static int cmd_hostforce(int to_baud)
{
	if (!host_baud_ok(to_baud)) {
		fprintf(stderr, "mmdvm-screen: unsupported host baud %d\n", to_baud);
		return 1;
	}

	g_fd = serial_open(g_dev, to_baud);
	if (g_fd < 0) return 1;

	printf("force host -> %d\n", to_baud);
	fflush(stdout);

	if (force_host_baud(0, to_baud) != 0) {
		printf("stage=hostforce fail (STM32 not answering on any baud)\n");
		close(g_fd);
		return 1;
	}

	/* 用一条屏幕指令确认整条链路真的通了，而不只是 STM32 收了切速帧 */
	rx_t rx;
	memset(&rx, 0, sizeof(rx));
	flush_rx(&rx, 100);
	set_screen_baud(SCREEN_BAUD_DEF);
	flush_rx(&rx, 100);
	send_cmd(&rx, "get sleep");
	int c = read_payload(&rx, 1500);

	printf("stage=hostforce ok %d screen=%s\n", to_baud, (c < 0) ? "silent" : "reply");
	close(g_fd);
	return (c < 0) ? 2 : 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: mmdvm-screen flash <file.tft> [baud] [screen_baud]\n"
		"       baud: 刷写速率 115200 | 230400 | 512000 | 921600 (default 115200)\n"
		"       screen_baud: 屏幕固件自身配置的波特率，刷完后屏幕口恢复到这一档\n"
		"                    (default 115200；常见 9600 / 19200 / 115200)\n"
		"       mmdvm-screen screenbaud [baud]\n"
		"       mmdvm-screen setbaud [baud]     改屏幕默认波特率（屏幕本体+UART2+落盘）\n"
		"       mmdvm-screen info\n"
		"       mmdvm-screen model [screen_baud]\n"
		"       mmdvm-screen recover\n"
		"       mmdvm-screen hostbaud [baud]\n"
		"       mmdvm-screen hostforce [baud]   主机口卡在非默认速率时逐档找回\n"
		"       mmdvm-screen diag [baud]\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}

	/* screenbaud 只发 7 字节帧给 STM32 改 UART2，瞬间完成；
	   用于手动矫正 MMDVMHost 在跑时的波特率失配场景，
	   此时 ttyS1 上可能有 MMDVMHost 的流量但不影响这一帧的发出。
	   直接跳过 busy 检查。 */
	if (strcmp(argv[1], "screenbaud") == 0) {
		int baud = (argc >= 3) ? atoi(argv[2]) : SCREEN_BAUD_DEF;
		return cmd_screenbaud(baud);
	}

	/* 其他子命令（flash/setbaud/hostbaud 等）要独占 /dev/ttyS1，
	   MMDVMHost 在跑就拒绝执行。procd stop 是异步的，先等最多 3 秒。 */
	for (int i = 0; i < 30 && modem_busy(); i++) usleep(100000);
	if (modem_busy()) {
		fprintf(stderr, "mmdvm-screen: MMDVMHost is running, stop it first "
			"(/etc/init.d/mmdvmhost stop)\n");
		return 1;
	}

	if (strcmp(argv[1], "flash") == 0) {
		if (argc < 3) {
			usage();
			return 1;
		}
		int baud = (argc >= 4) ? atoi(argv[3]) : 115200;
		/* 第 4 个参数：屏幕固件自身配置的波特率。刷完后 UART2 跟到这一档，
		   与 .tft 工程里的 baud= 对齐。省略时按 115200 处理。 */
		int screen_final_baud = (argc >= 5) ? atoi(argv[4]) : SCREEN_BAUD_DEF;
		return cmd_flash(argv[2], baud, screen_final_baud);
	}
	if (strcmp(argv[1], "setbaud") == 0) {
		int baud = (argc >= 3) ? atoi(argv[2]) : SCREEN_BAUD_DEF;
		return cmd_setbaud(baud);
	}
	if (strcmp(argv[1], "info") == 0)
		return cmd_info();
	if (strcmp(argv[1], "model") == 0) {
		int baud = (argc >= 3) ? atoi(argv[2]) : SCREEN_BAUD_DEF;
		return cmd_model(baud);
	}
	if (strcmp(argv[1], "recover") == 0)
		return cmd_recover();
	if (strcmp(argv[1], "hostbaud") == 0) {
		int baud = (argc >= 3) ? atoi(argv[2]) : HOST_BAUD_DEF;
		return cmd_hostbaud(baud);
	}
	if (strcmp(argv[1], "diag") == 0) {
		int baud = (argc >= 3) ? atoi(argv[2]) : 115200;
		return cmd_diag(baud);
	}
	if (strcmp(argv[1], "hostforce") == 0) {
		int baud = (argc >= 3) ? atoi(argv[2]) : HOST_BAUD_DEF;
		return cmd_hostforce(baud);
	}

	usage();
	return 1;
}
