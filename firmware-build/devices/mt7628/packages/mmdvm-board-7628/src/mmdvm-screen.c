/*
 * mmdvm-screen —— 通过 MMDVM_HS 双工板的 UART2 透传刷写淘晶弛(Nextion)串口屏
 *
 * 链路：7628 /dev/ttyS1 -> STM32 USART1 -> 透传 UART2 -> 屏幕
 *   下行（7628 -> STM32）：[0xE0][总长 = payload + 3][0x80][payload...]
 *   上行（STM32 -> 7628）：[0xE0][总长 = payload + 3][0x80][payload...]
 * 帧内不携带校验，长度字段为整帧字节数（payload 上限 128）。
 *
 * 刷写流程按 Nextion 官方串口下载协议：
 *   BKCMD=0 -> 复位 -> 发送 "whmi-wri <文件字节数>,<波特率>,0" + FF FF FF
 *   -> 屏幕回 0x05 后按 4096 字节分块发送，每块结束等一个 0x05
 *   -> 全部发完再发 FF FF FF 退出。
 *
 * 用法：
 *   mmdvm-screen flash <file.tft> [baud]   刷写固件（默认 115200）
 *   mmdvm-screen info                      探测屏幕是否在线（get sleep）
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
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define FRAME_START     0xE0
#define FRAME_CMD_SERIAL 0x80
#define FRAME_PAYLOAD_MAX 128
#define NX_ACK          0x05
#define NX_CHUNK        4096

static const char *g_dev = "/dev/ttyS1";
static int g_fd = -1;

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int serial_open(const char *dev, int baud)
{
	int fd = open(dev, O_RDWR | O_NOCTTY);
	if (fd < 0) {
		fprintf(stderr, "mmdvm-screen: open %s: %s\n", dev, strerror(errno));
		return -1;
	}

	struct termios tio;
	memset(&tio, 0, sizeof(tio));
	if (tcgetattr(fd, &tio) != 0) {
		fprintf(stderr, "mmdvm-screen: tcgetattr: %s\n", strerror(errno));
		close(fd);
		return -1;
	}

	cfmakeraw(&tio);
	tio.c_cflag &= ~(PARENB | CSTOPB | CSIZE);
	tio.c_cflag |= (CS8 | CLOCAL | CREAD);
	tio.c_cflag &= ~CRTSCTS;
	tio.c_lflag &= ~(ICANON | ECHO | ECHOE | ISIG);
	tio.c_iflag &= ~(IXON | IXOFF | IXANY);
	tio.c_cc[VMIN]  = 0;
	tio.c_cc[VTIME] = 0;

	cfsetispeed(&tio, baud);
	cfsetospeed(&tio, baud);
	if (tcsetattr(fd, TCSANOW, &tio) != 0) {
		fprintf(stderr, "mmdvm-screen: tcsetattr: %s\n", strerror(errno));
		close(fd);
		return -1;
	}

	tcflush(fd, TCIOFLUSH);
	return fd;
}

static int serial_baud_const(int baud)
{
	switch (baud) {
	case 9600:   return B9600;
	case 19200:  return B19200;
	case 38400:  return B38400;
	case 57600:  return B57600;
	case 115200: return B115200;
	case 230400: return B230400;
	case 460800: return B460800;
	case 921600: return B921600;
	default:     return -1;
	}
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

/* 向 STM32 发一帧 MMDVM_SERIAL（0x80 透传），payload 不超过 128 字节 */
static int send_serial(const unsigned char *payload, size_t len)
{
	if (len > FRAME_PAYLOAD_MAX) len = FRAME_PAYLOAD_MAX;

	unsigned char frame[FRAME_PAYLOAD_MAX + 3];
	frame[0] = FRAME_START;
	frame[1] = (unsigned char)(len + 3);
	frame[2] = FRAME_CMD_SERIAL;
	memcpy(frame + 3, payload, len);

	if (write_all(frame, len + 3) != 0) return -1;
	tcdrain(g_fd);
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
 * 上行帧：E0 | len | 80 | payload...；只解析 0x80 命令，其余帧丢弃。
 */
typedef struct {
	unsigned char buf[256];
	unsigned int  fill;
} rx_t;

/* 已从帧里解出的 payload 字节暂存在 rx.buf[0..rx.fill)，由 rx_get 逐个取出 */
static int rx_get(rx_t *rx)
{
	if (rx->fill == 0) return -1;
	int c = rx->buf[0];
	if (rx->fill > 1) memmove(rx->buf, rx->buf + 1, rx->fill - 1);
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

		if (rx->fill == 0) {
			if (c == FRAME_START) rx->buf[rx->fill++] = (unsigned char)c;
			continue;
		}
		if (rx->fill == 1) {
			unsigned char len = (unsigned char)c;
			if (len < 3) { rx->fill = 0; continue; }
			rx->buf[rx->fill++] = len;
			continue;
		}

		unsigned char len = rx->buf[1];
		rx->buf[rx->fill++] = (unsigned char)c;
		if (rx->fill < len) continue;

		rx->fill = 0;
		if (rx->buf[2] != FRAME_CMD_SERIAL) continue;
		if (len <= 3) continue;

		/* 帧头之后整段都是透传 payload，全部转入缓存再逐个取 */
		rx->fill = (unsigned int)(len - 3);
		memmove(rx->buf, rx->buf + 3, (size_t)(len - 3));
	}
}

static int read_payload(rx_t *rx, int timeout_ms)
{
	return rx_next(rx, timeout_ms);
}

/* 清空输入缓冲，丢掉之前残留的应答 */
static void flush_rx(rx_t *rx, int quiet_ms)
{
	rx->fill = 0;
	tcflush(g_fd, TCIFLUSH);
	while (read_byte(quiet_ms) >= 0)
		;
}

/* 发一条屏幕指令，末尾补 FF FF FF（Nextion 命令结束符） */
static int send_cmd(const char *cmd)
{
	unsigned char payload[FRAME_PAYLOAD_MAX];
	size_t len = strlen(cmd);
	if (len + 3 > sizeof(payload)) return -1;
	memcpy(payload, cmd, len);
	payload[len + 0] = 0xFF;
	payload[len + 1] = 0xFF;
	payload[len + 2] = 0xFF;
	return send_serial(payload, len + 3);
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

static int cmd_flash(const char *path, int baud)
{
	struct buffered_file fw;
	if (load_file(path, &fw) != 0) return 1;

	int b = serial_baud_const(baud);
	if (b < 0) {
		fprintf(stderr, "mmdvm-screen: unsupported baud %d\n", baud);
		free(fw.data);
		return 1;
	}

	g_fd = serial_open(g_dev, b);
	if (g_fd < 0) {
		free(fw.data);
		return 1;
	}

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	printf("file=%s size=%zu baud=%d\n", path, fw.size, baud);
	fflush(stdout);

	/* 1) 关掉屏幕主动上报，避免状态字节混进 ACK 流 */
	send_cmd("bkcmd=0");
	usleep(200 * 1000);
	flush_rx(&rx, 100);

	/* 2) 复位到下载模式；下一步的 whmi-wri 本身也会让屏幕进入接收态 */
	send_cmd("rest");
	sleep(1);
	flush_rx(&rx, 100);

	/* 3) 进入串口刷写：whmi-wri <size>,<baud>,0 */
	{
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "whmi-wri %zu,%d,0", fw.size, baud);
		if (send_cmd(cmd) != 0) {
			fprintf(stderr, "flush: send whmi-wri failed\n");
			close(g_fd);
			free(fw.data);
			return 1;
		}
	}
	printf("stage=enter\n");
	fflush(stdout);

	if (wait_ack(&rx, 5000) != 0) {
		fprintf(stderr, "flush: screen did not answer whmi-wri (no ACK)\n");
		close(g_fd);
		free(fw.data);
		return 1;
	}

	/* 4) 按 4096 字节分块写，每块结束等一个 ACK */
	size_t off = 0;
	int last = -1;
	while (off < fw.size) {
		size_t n = fw.size - off;
		if (n > NX_CHUNK) n = NX_CHUNK;

		size_t sent = 0;
		while (sent < n) {
			size_t part = n - sent;
			if (part > FRAME_PAYLOAD_MAX) part = FRAME_PAYLOAD_MAX;
			if (send_serial(fw.data + off + sent, part) != 0) {
				fprintf(stderr, "flush: write failed at offset %zu\n", off + sent);
				close(g_fd);
				free(fw.data);
				return 1;
			}
			sent += part;
		}

		int r = wait_ack(&rx, 15000);
		if (r != 0) {
			fprintf(stderr, "flush: no ACK after chunk at offset %zu\n", off);
			close(g_fd);
			free(fw.data);
			return 1;
		}

		off += n;
		int pct = progress_pct(off, fw.size);
		if (pct / 5 != last / 5) {
			last = pct;
			printf("progress=%d\n", pct);
			fflush(stdout);
		}
	}

	/* 5) 结束 */
	send_cmd("");
	printf("stage=done\n");
	fflush(stdout);

	usleep(500 * 1000);
	close(g_fd);
	free(fw.data);
	return 0;
}

static int cmd_info(void)
{
	g_fd = serial_open(g_dev, B115200);
	if (g_fd < 0) return 1;

	rx_t rx;
	memset(&rx, 0, sizeof(rx));

	send_cmd("connect");
	usleep(300 * 1000);
	flush_rx(&rx, 200);

	send_cmd("bkcmd=3");

	/* 型号/版本：用 get 读系统变量，屏幕不回则报无应答 */
	send_cmd("get sleep");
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

static void usage(void)
{
	fprintf(stderr,
		"usage: mmdvm-screen flash <file.tft> [baud]\n"
		"       mmdvm-screen info\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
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

	usage();
	return 1;
}
