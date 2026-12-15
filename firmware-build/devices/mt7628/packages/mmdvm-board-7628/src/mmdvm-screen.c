/*
 * mmdvm-screen —— 通过 MMDVM_HS 双工板的 UART2 透传刷写淘晶弛(Nextion)串口屏
 *
 * 链路：7628 /dev/ttyS1 -> STM32 USART1 -> 透传 UART2 -> 屏幕
 *   下行/上行帧：[0xE0][总长 = payload + 3][cmd][payload...]
 * 帧内不携带校验，长度字段为整帧字节数（payload 上限 252）。
 *
 * 通道按用途三分，互不干扰：
 *   0x80 业务数据：MMDVMHost 与仪表盘的屏幕显示、触摸回传、配置回传（双向）
 *   0x81 升级数据：刷屏专用的下行批量数据，STM32 侧 FIFO 满时等待而不丢字节
 *   0x83 指令通道：切主机口/屏幕口速率、下发 Nextion 指令，全部带 ACK
 * 上行应答固定封成 0x80（STM32 writeSerialRpt 写死），所以解析时两者都接受。
 *
 * 刷写流程按 Nextion 官方串口下载协议：
 *   BKCMD=0 -> 发送 "whmi-wri <文件字节数>,<波特率>,0" + FF FF FF
 *   -> 屏幕回 0x05 后按 4096 字节分块发送，每块结束等一个 0x05
 *   -> 全部发完再发 FF FF FF 退出。
 *
 * 用法：
 *   mmdvm-screen flash <file.tft> [baud]   刷写固件（默认 115200）
 *   mmdvm-screen info                      探测屏幕是否在线（get sleep）
 *
 * 波特率：主机口 /dev/ttyS1 接的是 STM32 的 USART1，开机恒为 115200；
 * 屏幕挂在 STM32 的 UART2 上。两级速率都由 0x83 指令通道在运行时切换。
 * 刷写前把两级都拉到目标波特率，结束时（成功或失败）一律恢复 115200，
 * 与屏幕新固件默认的 115200 保持一致。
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
/* 三条通道分工固定，互不重叠：
     0x80 业务数据：MMDVMHost 与仪表盘的屏幕显示、触摸回传、配置回传（双向）
     0x81 升级数据：刷屏时专用的下行批量数据，STM32 侧 FIFO 满会等待而不丢字节
     0x83 指令通道：切速率、下发 Nextion 指令，全部带 ACK
   上行（STM32 -> 主机）永远走 0x80：屏幕的应答由 writeSerialRpt 固定封成 0x80，
   所以解析上行时 0x80 与 0x81 都接受。 */
#define FRAME_CMD_SERIAL 0x80
#define FRAME_CMD_UPDATE 0x81
#define FRAME_CMD_CMD    0x83
/* payload 上限 252：整帧最长 255，扣掉 E0/len/cmd 三个字节 */
#define FRAME_PAYLOAD_MAX 252
#define NX_ACK          0x05
#define NX_CHUNK        4096

#define CMD_ACK          0x70
#define CMD_NAK          0x7F
/* 0x83 指令通道的子命令 */
#define CMD_SUB_HOST_BAUD   0x00
#define CMD_SUB_SCREEN_BAUD 0x01
#define CMD_SUB_NX_CMD      0x02

/* 屏幕侧默认速率：刷完统一回到这里 */
#define SCREEN_BAUD_DEF 115200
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
   9600 只留给 recover 探测用，不进刷写档位（2.5MB 固件要跑一个多小时）。 */
static int host_baud_ok(int baud)
{
	return baud == 115200 || baud == 230400 || baud == 512000;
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

static int switch_host_baud(int from_baud, int to_baud)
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
	long deadline = now_ms() + 2000;
	unsigned char buf[64];
	unsigned int fill = 0;
	int acked = 0;
	while (now_ms() < deadline) {
		struct pollfd p = { .fd = g_fd, .events = POLLIN };
		int r = poll(&p, 1, (int)(deadline - now_ms()));
		if (r <= 0) break;
		ssize_t n = read(g_fd, buf + fill, sizeof(buf) - fill);
		if (n <= 0) continue;
		fill += (unsigned int)n;

		unsigned int i = 0;
		while (i + 3 <= fill) {
			if (buf[i] != FRAME_START) { i++; continue; }
			unsigned int len = buf[i + 1];
			if (len < 3 || i + len > fill) break;
			if (buf[i + 2] == CMD_ACK) { acked = 1; i += len; break; }
			if (buf[i + 2] == CMD_NAK) return -1;
			i += len;
		}
		if (acked) break;
		if (i > 0) { memmove(buf, buf + i, fill - i); fill -= i; }
		if (fill >= sizeof(buf)) fill = 0;
	}
	if (!acked) return -1;

	/* 等 STM32 的分频切换稳定，再把主机侧改到新速率 */
	usleep(HOST_SWITCH_DELAY_MS * 1000);
	if (serial_set_baud(g_fd, to_baud) != 0) return -1;
	/* 丢掉切换窗口里的线路抖动 */
	tcflush(g_fd, TCIFLUSH);
	usleep(HOST_SWITCH_DELAY_MS * 1000);

	(void)from_baud;
	return 0;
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
 * 上行帧：E0 | len | 80 | payload...；STM32 的 writeSerialRpt 把屏幕应答固定封成
 * 0x80，但为了兼容将来可能出现的 0x81 上行，这里两者都接受，其余帧丢弃。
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
		if (rx->frame[2] != FRAME_CMD_SERIAL && rx->frame[2] != FRAME_CMD_UPDATE) continue;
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
		if (cmd != FRAME_CMD_SERIAL && cmd != FRAME_CMD_UPDATE) continue;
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

struct buffered_file {
	unsigned char *data;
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

	/* 5MB 以内的 tft 一次性读入；本机内存约 120MB，可接受 */
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "mmdvm-screen: open %s: %s\n", path, strerror(errno));
		return -1;
	}
	unsigned char *buf = malloc((size_t)st.st_size);
	if (buf == NULL) {
		close(fd);
		fprintf(stderr, "mmdvm-screen: out of memory\n");
		return -1;
	}
	size_t done = 0;
	while (done < (size_t)st.st_size) {
		ssize_t n = read(fd, buf + done, (size_t)st.st_size - done);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) continue;
			free(buf);
			close(fd);
			fprintf(stderr, "mmdvm-screen: read %s failed\n", path);
			return -1;
		}
		done += (size_t)n;
	}
	close(fd);

	out->data = buf;
	out->size = done;
	return 0;
}

static int progress_pct(size_t done, size_t total)
{
	if (total == 0) return 100;
	return (int)(done * 100 / total);
}

static const int g_baud_list[] = { 9600, 115200, 230400, 512000 };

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
 *   6) 收尾：屏幕口回 115200，主机口也回 115200
 *
 * 为什么不把切速留到 whmi-wri 里做：whmi-wri 的 baud 参数会让屏幕在握手过程中
 * 自己切速，而 0x05 究竟由旧速率还是新速率发出，官方文档没写清楚，实测时
 * 一旦时序错开就永远等不到 ACK，屏幕还卡在下载态只能断电。拆成独立一步，
 * 整段刷写协议（含 0x05）都在同一速率下跑，就没有这个歧义。
 *
 * 关键点：主机口必须先切且验证通过。若先动屏幕，一旦主机口切不过去，
 * 两级速率失配，屏幕会卡在下载态，只能断电恢复。
 */
static int cmd_flash(const char *path, int baud)
{
	struct buffered_file fw;
	int rc = 1;
	int host_baud = HOST_BAUD_DEF;
	int screen_baud = SCREEN_BAUD_DEF;

	if (!host_baud_ok(baud)) {
		fprintf(stderr, "mmdvm-screen: unsupported baud %d (use 115200/230400/512000)\n", baud);
		return 1;
	}

	if (load_file(path, &fw) != 0) return 1;

	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) {
		free(fw.data);
		return 1;
	}

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	printf("file=%s size=%zu baud=%d\n", path, fw.size, baud);
	fflush(stdout);

	/* 屏幕口先拉回已知速率，后面所有屏幕指令都按 115200 下发 */
	if (set_screen_baud(SCREEN_BAUD_DEF) != 0) {
		fprintf(stderr, "flush: STM32 rejects screen baud %d\n", SCREEN_BAUD_DEF);
		goto out;
	}
	flush_rx(&rx, 100);

	/* 1) 主机口切速并验证：这一步不通就不要碰屏幕 */
	if (baud != HOST_BAUD_DEF) {
		printf("stage=host_baud %d\n", baud);
		fflush(stdout);
		if (switch_host_baud(HOST_BAUD_DEF, baud) != 0) {
			fprintf(stderr, "flush: STM32 rejects host baud %d (firmware too old?)\n", baud);
			goto out;
		}
		host_baud = baud;

		/* 链路自检：屏幕在 115200，经新主机速率问一次必须应答 */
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
	   切完之后整段刷写协议（含 0x05 握手）都在同一速率下进行，不再有
	   「whmi-wri 中途切速、ACK 到底走哪一档」的歧义。 */
	if (baud != SCREEN_BAUD_DEF) {
		printf("stage=screen_baud %d\n", baud);
		fflush(stdout);
		if (switch_screen_link(&rx, SCREEN_BAUD_DEF, baud) != 0) {
			fprintf(stderr, "flush: switch screen link to %d failed\n", baud);
			goto out;
		}
		screen_baud = baud;
		printf("stage=screen_ok %d\n", baud);
		fflush(stdout);
	}

	/* 屏幕已就绪，关掉主动上报，避免状态字节混进 0x05 应答流 */
	send_cmd(&rx, "bkcmd=0");
	usleep(200 * 1000);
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
	   数据走 0x81 升级数据通道，payload 上限 252，一块 4096 字节约 17 帧。
	   每块只在末尾 drain 一次：tcdrain 会触发内核 uart_wait_until_sent() 的
	   max(tx_empty, HZ/50)，CONFIG_HZ=100 时每帧至少睡 20ms，17 帧就是 340ms，
	   而 252 字节在 512000 下实际只需 5ms。这是原先 540 秒的主要来源。
	   每块记录两段耗时：send = 本机写帧 + 一次 drain，ack = 等屏幕回 0x05。 */
	size_t off = 0;
	int last = -1;
	while (off < fw.size) {
		size_t n = fw.size - off;
		if (n > NX_CHUNK) n = NX_CHUNK;

		long t0 = now_ms();
		size_t sent = 0;
		while (sent < n) {
			size_t part = n - sent;
			if (part > FRAME_PAYLOAD_MAX) part = FRAME_PAYLOAD_MAX;
			if (send_frame(FRAME_CMD_UPDATE, fw.data + off + sent, part, 0) != 0) {
				fprintf(stderr, "flush: write failed at offset %zu\n", off + sent);
				goto out;
			}
			sent += part;
		}
		/* 整块写完再等它真正发完，之后才去等屏幕的 0x05 */
		tcdrain(g_fd);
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

out:
	/* 屏幕口一律拉回 115200。
	   成功时新固件自带 115200，只需把 STM32 的 UART2 拉回来对齐；
	   失败时 recover_screen 会逐档把屏幕自己的 baud= 改回 115200 再对齐 UART2。 */
	if (rc == 0) {
		if (screen_baud != SCREEN_BAUD_DEF) {
			set_screen_baud(SCREEN_BAUD_DEF);
			flush_rx(&rx, 100);
		}
	} else {
		(void)recover_screen(&rx);
	}

	/* 主机口必须最后回 115200，否则 MMDVMHost 起来后整条链路不通 */
	if (host_baud != HOST_BAUD_DEF) {
		if (switch_host_baud(host_baud, HOST_BAUD_DEF) != 0) {
			/* 退一步：直接按默认速率重开，STM32 侧由下面的复位兜底 */
			if (g_fd >= 0) { close(g_fd); g_fd = -1; }
			g_fd = serial_open(g_dev, HOST_BAUD_DEF);
			if (g_fd >= 0) {
				set_screen_baud(SCREEN_BAUD_DEF);
				flush_rx(&rx, 100);
			}
			fprintf(stderr, "flush: restore host baud via 0x83 failed, reopened at %d\n",
				HOST_BAUD_DEF);
		}
		host_baud = HOST_BAUD_DEF;
	}

	if (g_fd >= 0) close(g_fd);
	free(fw.data);
	return rc;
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

/* 读屏幕型号与 flash 容量：发 connect 后屏幕回
   comok,<touch>,<reserved>,<model>,<fwver>,<mcu>,<sn>,<flashsize>
   刷大固件前必须确认 flash 容量，11MB 的 .tft 只有 16MB 版本装得下。 */
static int cmd_model(void)
{
	g_fd = serial_open(g_dev, HOST_BAUD_DEF);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	set_screen_baud(SCREEN_BAUD_DEF);
	flush_rx(&rx, 100);

	/* connect 不会自动加 FF FF FF，手动补；前面先清一次，避免接在残留指令后面 */
	write_all((const unsigned char *)"\xFF\xFF\xFF", 3);
	tcdrain(g_fd);
	send_cmd(&rx, "connect");

	char text[256];
	int n = 0;
	long deadline = now_ms() + 3000;
	while (now_ms() < deadline && n < (int)sizeof(text) - 1) {
		int c = read_payload(&rx, 200);
		if (c < 0) continue;
		text[n++] = (char)c;
		if (n >= 4 && memcmp(text + n - 4, "\xFF\xFF\xFF", 3) == 0) break;
	}
	text[n] = '\0';

	close(g_fd);

	/* 只保留可打印字符，comok 应答里夹着结束符，直接打印会把终端弄乱 */
	char clean[256];
	int k = 0;
	for (int i = 0; i < n && k < (int)sizeof(clean) - 1; i++) {
		unsigned char c = (unsigned char)text[i];
		clean[k++] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
	}
	clean[k] = '\0';

	printf("stage=model\n");
	printf("raw=%s\n", clean);

	if (strncmp(clean, "comok", 5) != 0) {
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
			printf("stage=host_fail (STM32 rejected or no ACK)\n");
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
			printf("stage=restore_fail\n");
			close(g_fd);
			return 1;
		}
		flush_rx(&rx, 100);
		send_cmd(&rx, "get sleep");
		int c = read_payload(&rx, 1500);
		printf("stage=restored reply=%s\n", (c < 0) ? "none" : "ok");
	}

	close(g_fd);
	return (ok == 5) ? 0 : 1;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: mmdvm-screen flash <file.tft> [baud]\n"
		"       baud: 115200 | 230400 | 512000 (default 115200)\n"
		"       mmdvm-screen info\n"
		"       mmdvm-screen model\n"
		"       mmdvm-screen recover\n"
		"       mmdvm-screen hostbaud [baud]\n"
		"       mmdvm-screen diag [baud]\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}

	/* 所有子命令都要独占 /dev/ttyS1，MMDVMHost 在跑就拒绝执行。
	   仪表盘的刷写流程是先停服务再调本程序，而 procd 的 stop 是异步的，
	   进程未必已经退干净，所以先等最多 3 秒再判定。 */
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
		return cmd_flash(argv[2], baud);
	}
	if (strcmp(argv[1], "info") == 0)
		return cmd_info();
	if (strcmp(argv[1], "model") == 0)
		return cmd_model();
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

	usage();
	return 1;
}
