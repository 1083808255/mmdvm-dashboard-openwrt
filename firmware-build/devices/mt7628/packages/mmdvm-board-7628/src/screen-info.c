/* screen-info.c —— 通过 NextionDriver 的 dashboard pty 实时读取屏幕型号/固件
 *
 * 走 NextionDriver → MMDVMHost Transparent Data → STM32 0x80 帧 → UART2 → 屏幕
 * 这条通路，**不需要停 MMDVMHost / NextionDriver / DMRGateway** 中的任何一个。
 * 链路中间每一层都各自处理自己的流量，仪表盘的 connect 指令是纯透明透传，
 * 不影响 MMDVMHost 正在跑的 GET_STATUS 或 NextionDriver 的按键处理。
 *
 * 上行回包在 pty 上是屏幕串口上的原始字节，NextionDriver 的 handleButton()
 * 不再加任何私有前缀（与"仪表盘和屏幕之间不加协议"的定案一致）。
 *
 * 实测回包（TJC3224T128）：
 *   63 6F 6D 6F 6B 20 31 2C ... FF FF FF
 *   comok 1,37644-0,TJC3224T128_011R,89,61760,97283501D787A068,4194304
 * 注意 "comok" 与后面的标志位之间是**空格**而非逗号。
 *
 * 输出 JSON 到 stdout：
 *   {"ok":true,"screen":"TJC3224T128","screenfw":"89","flashKb":4194}
 * 找不到 pty 或超时：
 *   {"ok":false,"error":"..."}
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/poll.h>
#include <sys/ioctl.h>

#define PTY_PATH       "/dev/ttyNextionDash"
#define TIMEOUT_MS     3000        /* connect 走 MMDVMHost → STM32 → 屏幕 → 原路回来，整条链路留足余量 */
#define READ_CHUNK     512

/* 上行不再有私有前缀，回包就是屏幕串口上的原始字节。 */
#define DASH_UPMARK    ""

static int set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl < 0) return -1;
	return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void strip_fw_suffix(char *s)
{
	/* "TJC4832K035_011R" → "TJC4832K035" */
	char *p = strchr(s, '_');
	if (p) *p = 0;
}

static void emit_error(const char *msg)
{
	printf("{\"ok\":false,\"error\":\"%s\"}\n", msg);
}

int main(void)
{
	int fd = open(PTY_PATH, O_RDWR);
	if (fd < 0) {
		/* NextionDriver 没跑或 modem 模式关了，pty 不存在 */
		emit_error("dashboard pty not available");
		return 1;
	}
	if (set_nonblock(fd) < 0) {
		emit_error("fcntl O_NONBLOCK failed");
		close(fd);
		return 1;
	}

	/* 先读掉 pty 上可能残留的旧数据（上次探测没读完的回包）。
	   如果 NextionDriver 刚刚连上，pty 应该是干净的；
	   但如果连续两次探测，上一次的残留会污染这次的解析。 */
	char drainbuf[READ_CHUNK];
	int d;
	while ((d = read(fd, drainbuf, sizeof(drainbuf))) > 0) {
		/* 纯丢弃 */
	}

	/* 发 connect：NextionDriver 的 dashFeed() 按 \xFF\xFF\xFF 切包，
	   末尾的 \xFF\xFF\xFF 可以加也可以不加——dashFeed 自己处理。
	   但加了更明确，sendCommand 也会再补一次，不影响。 */
	const char *cmd = "connect\xFF\xFF\xFF";
	if (write(fd, cmd, strlen(cmd)) != (int)strlen(cmd)) {
		emit_error("write connect failed");
		close(fd);
		return 1;
	}

	/* poll 等待回包，最多 TIMEOUT_MS */
	struct pollfd pfd = { fd, POLLIN, 0 };
	int total = 0;
	char buf[READ_CHUNK * 2];          /* comok 回包一般 80 字节以内 */
	buf[0] = 0;

	while (total < (int)sizeof(buf) - 1) {
		int pr = poll(&pfd, 1, TIMEOUT_MS);
		if (pr < 0) {
			if (errno == EINTR) continue;
			emit_error("poll failed");
			close(fd);
			return 1;
		}
		if (pr == 0) break;             /* 超时 */
		if (!(pfd.revents & POLLIN)) break;

		int r = read(fd, buf + total, sizeof(buf) - 1 - total);
		if (r <= 0) break;
		total += r;
		buf[total] = 0;

		/* 收满一个完整帧（以 \xFF\xFF\xFF 结尾）就可以停了 */
		if (total >= 3 &&
		    (unsigned char)buf[total-3] == 0xFF &&
		    (unsigned char)buf[total-2] == 0xFF &&
		    (unsigned char)buf[total-1] == 0xFF) {
			break;
		}
	}
	close(fd);

	if (total == 0) {
		emit_error("no response from display");
		return 1;
	}

	/* 找 comok。回包可能混杂其他事件（页面切换、按键等），
	   但只有 connect 会产生 comok。 */
	int w = 0;
	for (int i = 0; i < total; i++) {
		unsigned char c = (unsigned char)buf[i];
		buf[w++] = (c == 0x00) ? ' ' : (char)c;
	}
	buf[w] = 0;

	char *p = strstr(buf, "comok");
	if (!p) {
		emit_error("no comok in response");
		fprintf(stderr, "raw bytes (%d): %s\n", total, buf);
		return 1;
	}

	/* 实际回包（Nextion 屏幕实测）：
	     comok 1,37644-0,TJC3224T128_011R,89,61760,97283501D787A068,4194304\xFF\xFF\xFF
	   注意 "comok" 和 touch 标志之间是**空格**，不是逗号，
	   所以不能直接按逗号切了就拿第一个 token 跟 "comok" 比。
	   跳过 "comok" 和其后的空格，剩下的字段顺序与 NextionDriver
	   checkDisplay() 里的 DisplayInfo 一致：
	       [0]=touch  [1]=reserved  [2]=model  [3]=fw  [4]=mcu  [5]=sn  [6]=flash */
	p += 5;                                   /* 跳过 "comok" */
	while (*p == ' ') p++;

	/* 截掉结尾的 \xFF，避免污染最后一个字段 */
	{
		char *q;
		while ((q = strchr(p, (char)0xFF)) != NULL) *q = 0;
	}

	char *saveptr = NULL;
	char *tok;
	char *model = NULL, *fw = NULL, *flash = NULL;
	int idx = 0;

	for (tok = strtok_r(p, ",", &saveptr); tok != NULL;
	     tok = strtok_r(NULL, ",", &saveptr), idx++) {
		if (idx == 2) model = tok;
		else if (idx == 3) fw = tok;
		else if (idx == 6) flash = tok;
	}

	if (!model || !*model) {
		emit_error("no model field");
		return 1;
	}

	char model_clean[64] = {0};
	snprintf(model_clean, sizeof(model_clean), "%s", model);
	strip_fw_suffix(model_clean);

	int flash_kb = flash ? (atoi(flash) / 1024) : 0;

	printf("{\"ok\":true,\"screen\":\"%s\",\"screenfw\":\"%s\",\"flashKb\":%d}\n",
	       model_clean,
	       fw ? fw : "",
	       flash_kb);
	return 0;
}
