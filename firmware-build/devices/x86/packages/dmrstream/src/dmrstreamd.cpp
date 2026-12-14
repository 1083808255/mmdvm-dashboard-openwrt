// dmrstreamd: 旁路抓取 MMDVMHost<->DMRGateway 的 DMRD 语音包，
// 按通联分路，AMBE+2(2450) 解码为 8kHz PCM，通过 WebSocket 推送给仪表盘。
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <string>
#include <vector>
#include <map>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <cstdarg>
#include <deque>
#include <array>
#include <sys/wait.h>

#define USE_DMR
#include "AMBEFEC.cpp"
#include "Golay24128.h"
#include "DMRDefines.h"
#include "DMRLC.h"
#include "DMRFullLC.h"
#include "DMREMB.h"
#include "DMRSlotType.h"
#include "Sync.h"
#include "Utils.h"

// MMDVMHost 的编码模块会调用 ::Log()，这里给一个最小实现，避免引入完整日志子系统
void Log(unsigned int level, const char* fmt, ...) {
	(void)level;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

// ---------------- AMBE 解码 ----------------
static inline int bitAt(const unsigned char* b, unsigned int pos) {
	return (b[pos >> 3] & (0x80 >> (pos & 7))) ? 1 : 0;
}
static unsigned int grab(const unsigned char* bytes, const unsigned int* tbl, int n, int sub) {
	unsigned int v = 0;
	for (int i = 0; i < n; i++) {
		unsigned int p = tbl[i];
		if (sub == 1) { p += 72U; if (p >= 108U) p += 48U; }
		else if (sub == 2) { p += 192U; }
		v = (v << 1) | (unsigned int)bitAt(bytes, p);
	}
	return v;
}
// 从 33 字节 DMR 帧的某个子帧取出 49 位 AMBE 参数（A/B 先做 Golay 纠错与去扰）
static void extract49(const unsigned char* voice, int sub, char d49[49], int& errBits) {
	unsigned int a = grab(voice, DMR_A_TABLE, 24, sub);
	unsigned int b = grab(voice, DMR_B_TABLE, 23, sub);
	unsigned int c = grab(voice, DMR_C_TABLE, 25, sub);
	unsigned int adata = 0;
	CGolay24128::decode24128(a, adata);
	unsigned int p = PRNG_TABLE[adata] >> 1;
	unsigned int bdata = CGolay24128::decode23127(b ^ p);
	unsigned int reA = CGolay24128::encode24128(adata);
	unsigned int reB = CGolay24128::encode23127(bdata) >> 1;
	errBits += (int)CUtils::countBits(a ^ reA) + (int)CUtils::countBits((b ^ p) ^ reB);
	int k = 0;
	for (int j = 11; j >= 0; j--) d49[k++] = (adata >> j) & 1;
	for (int j = 11; j >= 0; j--) d49[k++] = (bdata >> j) & 1;
	for (int j = 24; j >= 0; j--) d49[k++] = (c >> j) & 1;
}

// ---------------- SHA1 / base64（WebSocket 握手用） ----------------
static void sha1(const unsigned char* data, size_t len, unsigned char out[20]) {
	uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
	std::vector<unsigned char> m(data, data + len);
	uint64_t bits = (uint64_t)len * 8;
	m.push_back(0x80);
	while ((m.size() % 64) != 56) m.push_back(0);
	for (int i = 7; i >= 0; i--) m.push_back((unsigned char)(bits >> (i * 8)));
	for (size_t off = 0; off < m.size(); off += 64) {
		uint32_t w[80];
		for (int i = 0; i < 16; i++)
			w[i] = (m[off + i * 4] << 24) | (m[off + i * 4 + 1] << 16) | (m[off + i * 4 + 2] << 8) | m[off + i * 4 + 3];
		for (int i = 16; i < 80; i++) {
			uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
			w[i] = (v << 1) | (v >> 31);
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (int i = 0; i < 80; i++) {
			uint32_t f, k2;
			if (i < 20) { f = (b & c) | ((~b) & d); k2 = 0x5A827999; }
			else if (i < 40) { f = b ^ c ^ d; k2 = 0x6ED9EBA1; }
			else if (i < 60) { f = (b & c) | (b & d) | (c & d); k2 = 0x8F1BBCDC; }
			else { f = b ^ c ^ d; k2 = 0xCA62C1D6; }
			uint32_t t = ((a << 5) | (a >> 27)) + f + e + k2 + w[i];
			e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = t;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
	}
	for (int i = 0; i < 5; i++) {
		out[i * 4] = h[i] >> 24; out[i * 4 + 1] = h[i] >> 16; out[i * 4 + 2] = h[i] >> 8; out[i * 4 + 3] = h[i];
	}
}
static std::string base64(const unsigned char* in, size_t n) {
	static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string s;
	for (size_t i = 0; i < n; i += 3) {
		unsigned v = in[i] << 16;
		if (i + 1 < n) v |= in[i + 1] << 8;
		if (i + 2 < n) v |= in[i + 2];
		s += T[(v >> 18) & 63]; s += T[(v >> 12) & 63];
		s += (i + 1 < n) ? T[(v >> 6) & 63] : '=';
		s += (i + 2 < n) ? T[v & 63] : '=';
	}
	return s;
}

// ---------------- WebSocket ----------------
// wantSlot: 0=自动（跟随最近活跃通联）, 1/2=只收听指定时隙
struct Client {
	int fd;
	bool handshaken;
	int wantSlot;
	uint64_t curKey;
	double curSince;
	double slotStamp;
	std::vector<unsigned char> inbuf;
};
static std::vector<Client> clients;

static bool sendAll(int fd, const void* buf, size_t n) {
	const char* p = (const char*)buf;
	while (n) {
		// 非阻塞发送：客户端掉线或读得慢时立刻失败，避免整个进程被 send 卡死
		ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (w < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		if (w == 0) return false;
		p += w; n -= (size_t)w;
	}
	return true;
}
static bool wsSend(int fd, int opcode, const void* payload, size_t n) {
	unsigned char hdr[10];
	size_t h = 0;
	hdr[h++] = 0x80 | (unsigned char)opcode;
	if (n < 126) hdr[h++] = (unsigned char)n;
	else if (n <= 65535) { hdr[h++] = 126; hdr[h++] = (n >> 8) & 0xFF; hdr[h++] = n & 0xFF; }
	else return false;
	if (!sendAll(fd, hdr, h)) return false;
	return n == 0 || sendAll(fd, payload, n);
}
static bool wsTextTo(int fd, const char* s) { return wsSend(fd, 1, s, strlen(s)); }

// ---------------- 通联状态 ----------------
struct Call {
	uint32_t stream, src, dst;
	int slot;
	std::vector<short> pcm;
	double lastVoice;
	int errBits, frames, lastSeq;
	double lastSeqTime;
	int decSeq;          // 上一个参与解码的 DMRD 序号，用于识别丢失的突发
	Call() : stream(0), src(0), dst(0), slot(0), lastVoice(0), errBits(0), frames(0), lastSeq(-1), lastSeqTime(0), decSeq(-1) {}
};
static std::map<uint64_t, Call> calls;
static uint64_t decodeKey = 0;   // 当前正在解码的通联

static bool txActiveNow();   // 定义在发送模块，此处前向声明

static double nowSec() {
	struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}
static double lastFlush = 0;
static double lastPing = 0;

// ---------------- md380 编解码子进程 ----------------
// 板端自带 qemu-arm-static + md380-emu（ARM 静态二进制），通过管道做流式编解码。
#define MD380_QEMU "/usr/lib/md380/qemu-arm-static"
#define MD380_EMU  "/usr/lib/md380/md380-emu"

struct Proc {
	pid_t pid;
	int in;
	int out;
	Proc() : pid(-1), in(-1), out(-1) {}
};
static Proc decProc;
static Proc encProc;
static uint64_t decCurKey = 0;

static bool writeFull(int fd, const void* buf, size_t n) {
	const unsigned char* p = (const unsigned char*)buf;
	while (n > 0) {
		ssize_t k = write(fd, p, n);
		if (k < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		if (k == 0) return false;
		p += k; n -= (size_t)k;
	}
	return true;
}
// 带超时的读，子进程异常退出时不至于把主循环卡死
static bool readFull(int fd, void* buf, size_t n, int ms) {
	unsigned char* p = (unsigned char*)buf;
	while (n > 0) {
		fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
		struct timeval tv; tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
		int r = select(fd + 1, &rf, NULL, NULL, &tv);
		if (r <= 0) return false;
		ssize_t k = read(fd, p, n);
		if (k <= 0) return false;
		p += k; n -= (size_t)k;
	}
	return true;
}
static bool procOpen(Proc& pr, const char* mode) {
	int pin[2], pout[2];
	if (pipe(pin) < 0) return false;
	if (pipe(pout) < 0) { close(pin[0]); close(pin[1]); return false; }
	pid_t pid = fork();
	if (pid == 0) {
		dup2(pin[0], STDIN_FILENO);
		dup2(pout[1], STDOUT_FILENO);
		close(pin[0]); close(pin[1]);
		close(pout[0]); close(pout[1]);
		execl(MD380_QEMU, MD380_QEMU, MD380_EMU, mode, (char*)NULL);
		_exit(127);
	}
	close(pin[0]);
	close(pout[1]);
	if (pid < 0) { close(pin[1]); close(pout[0]); return false; }
	pr.pid = pid; pr.in = pin[1]; pr.out = pout[0];
	return true;
}
static void procClose(Proc& pr) {
	if (pr.in >= 0) close(pr.in);
	if (pr.out >= 0) close(pr.out);
	if (pr.pid > 0) { kill(pr.pid, SIGKILL); waitpid(pr.pid, NULL, 0); }
	pr.pid = -1; pr.in = -1; pr.out = -1;
}

// 49 位 AMBE 参数 → md380 的 8 字节 .amb 帧：bit0..47 放 byte1..6，bit48 放 byte7 的 bit0
static void pack49(const char d49[49], unsigned char out[8]) {
	memset(out, 0, 8);
	for (int i = 0; i < 48; i++)
		if (d49[i]) out[1 + (i >> 3)] |= (unsigned char)(0x80 >> (i & 7));
	if (d49[48]) out[7] |= 0x01;
}
// 8 字节 .amb 帧 → 49 位
static void unpack49(const unsigned char in[8], char d49[49]) {
	for (int i = 0; i < 48; i++) d49[i] = (in[1 + (i >> 3)] >> (7 - (i & 7))) & 1;
	d49[48] = in[7] & 1;
}

static bool decStart() {
	procClose(decProc);
	if (!procOpen(decProc, "-d")) return false;
	// 解码器先读 4 字节 .amb 头
	return writeFull(decProc.in, ".amb", 4);
}

// 用 md380 解码一路通联（切换到别的通联时重启解码器，清掉旧状态）
static void decodeForCall(const unsigned char* voice, Call& c) {
	if (decCurKey != decodeKey || decProc.pid <= 0) {
		procClose(decProc);
		decCurKey = 0;
		if (!decStart()) return;
		decCurKey = decodeKey;
	}
	unsigned char in[24];
	for (int sub = 0; sub < 3; sub++) {
		char d49[49];
		int e = 0;
		extract49(voice, sub, d49, e);
		c.errBits += e;
		pack49(d49, in + sub * 8);
	}
	if (!writeFull(decProc.in, in, 24)) { procClose(decProc); decCurKey = 0; return; }
	for (int sub = 0; sub < 3; sub++) {
		unsigned char out[320];
		if (!readFull(decProc.out, out, 320, 300)) { procClose(decProc); decCurKey = 0; return; }
		short pcm[160];
		memcpy(pcm, out, sizeof(pcm));
		c.pcm.insert(c.pcm.end(), pcm, pcm + 160);
	}
}

static bool sendCallInfoTo(int fd, const Call& c) {
	char buf[256];
	snprintf(buf, sizeof(buf),
		"{\"type\":\"call\",\"src\":%u,\"dst\":%u,\"slot\":%d,\"stream\":%u}",
		c.src, c.dst, c.slot, c.stream);
	return wsTextTo(fd, buf);
}

/* 解码器只有一个：以最近一次明确选择时隙的客户端为准（自动模式的客户端跟随解码器）。
   这样刷新残留的旧连接、或其它标签页还在别的时隙，都不会把解码器拉走造成静音。 */
static int preferSlot() {
	int s = 0; double best = -1;
	for (auto& cl : clients) {
		if (!cl.handshaken || cl.wantSlot == 0) continue;
		if (cl.slotStamp > best) { best = cl.slotStamp; s = cl.wantSlot; }
	}
	return s;
}

static void handleDMRD(const unsigned char* p, size_t len) {
	if (len < 53) return;
	unsigned char flags = p[15];
	// MMDVMHost: bit7=时隙2，bit6=单呼，bit5=数据帧(其后低 4 位是数据类型)，
	// bit4=语音同步突发，其余为普通语音突发。只有 bit5 置位的才是数据帧，需跳过。
	if (flags & 0x20) return;
	uint32_t src = ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
	uint32_t dst = ((uint32_t)p[8] << 16) | ((uint32_t)p[9] << 8) | p[10];
	uint32_t stream = ((uint32_t)p[16] << 24) | ((uint32_t)p[17] << 16) | ((uint32_t)p[18] << 8) | p[19];
	int slot = (flags & 0x80) ? 2 : 1;
	uint64_t key = ((uint64_t)stream << 32) | ((uint64_t)src << 8) | (uint64_t)slot;
	Call& c = calls[key];
	if (c.stream == 0 && c.src == 0 && c.lastVoice == 0) {
		c.stream = stream; c.src = src; c.dst = dst; c.slot = slot;
	}
	// raw packet socket 在 lo 上会看到 outgoing/host 两份拷贝：同序号且时间极近才算重复
	double t = nowSec();
	if (c.lastSeq == (int)p[4] && t - c.lastSeqTime < 0.3) return;
	c.lastSeq = p[4];
	c.lastSeqTime = t;
	c.lastVoice = t;
	c.frames += 3;

	// 有人收听（自动模式或匹配时隙）才解码，空闲时完全不解码
	bool wanted = false;
	for (auto& cl : clients) {
		if (!cl.handshaken) continue;
		if (cl.wantSlot == 0 || cl.wantSlot == slot) { wanted = true; break; }
	}
	if (!wanted) return;

	/* 所有客户端都锁定了同一个时隙时，解码器优先跟着该时隙。
	   否则两个时隙同时有通话时解码器会被另一路长期占住，选定时隙就一直没声音 */
	int prefer = preferSlot();

	// 解码目标保持稳定：当前目标静音超过 0.8 秒才换路，避免两个时隙的重复流来回切换
	if (decodeKey) {
		auto it = calls.find(decodeKey);
		if (it == calls.end() || t - it->second.lastVoice > 0.8) decodeKey = 0;
		else if (prefer && it->second.slot != prefer) decodeKey = 0;
	}
	if (!decodeKey) {
		double bt = 0;
		for (auto& kv : calls) {
			if (prefer && kv.second.slot != prefer) continue;   /* 锁定指定时隙时不抢别的时隙 */
			if (t - kv.second.lastVoice <= 0.8 && kv.second.lastVoice > bt) { bt = kv.second.lastVoice; decodeKey = kv.first; }
		}
	}
	if (key != decodeKey) return;
	/* 网络侧丢包时 DMRD 序号会出现空洞。按丢失的突发数补等长静音，
	   让 PCM 时间轴与真实时间对齐；否则客户端会把不足实时的音频
	   当成连续流播放，攒的缓冲很快排空，听感就是频繁卡顿。 */
	if (c.decSeq >= 0) {
		int miss = ((unsigned char)p[4] - (unsigned char)c.decSeq) & 0xFF;
		if (miss > 1 && miss <= 40)
			c.pcm.insert(c.pcm.end(), (size_t)(miss - 1) * 480, (short)0);
	}
	c.decSeq = p[4];
	decodeForCall(p + 20, c);
}

static void flushAudio() {
	/* 解码器只有一路，音频也只会产生在 decodeKey 这一路上。
	   因此所有客户端都必须收听「正在解码的那一路」：自动模式直接跟随解码器，
	   锁定时隙时只在该路刚好属于该时隙时收听，否则显示空闲。
	   以前给客户端挂「最近活跃通联」再靠呼号/目标保持，会在时隙切换后把客户端
	   钉在没有解码输出的另一路上（界面接收中但始终无声），只能刷新页面才恢复。 */
	auto itd = calls.find(decodeKey);
	bool decAlive = decodeKey && itd != calls.end() && nowSec() - itd->second.lastVoice < 1.0;
	/* 本站发射期间不下发任何接收音频：避免一边发射一边还在放别人的声音，
	   也避免网关把注入包转回来后听到自己的回环 */
	if (txActiveNow()) decAlive = false;

	uint64_t liveKey = decAlive ? decodeKey : 0;
	int liveSlot = decAlive ? itd->second.slot : 0;

	for (size_t i = clients.size(); i-- > 0;) {
		Client& cl = clients[i];
		if (!cl.handshaken) continue;
		uint64_t target = 0;
		if (liveKey && (cl.wantSlot == 0 || cl.wantSlot == liveSlot)) target = liveKey;
		if (target != cl.curKey) {
			bool ok = target ? sendCallInfoTo(cl.fd, calls[target]) : wsTextTo(cl.fd, "{\"type\":\"end\"}");
			if (!ok) { close(cl.fd); clients.erase(clients.begin() + i); continue; }
			cl.curKey = target;
			cl.curSince = nowSec();
		}
	}

	// 下发音频：每路只发给正在收听它的客户端，无人收听则丢弃，避免缓存堆积
	for (auto& kv : calls) {
		Call& c = kv.second;
		if (c.pcm.empty()) continue;
		for (size_t i = clients.size(); i-- > 0;) {
			Client& cl = clients[i];
			if (!cl.handshaken || cl.curKey != kv.first) continue;
			if (!wsSend(cl.fd, 2, c.pcm.data(), c.pcm.size() * 2)) {
				close(cl.fd);
				clients.erase(clients.begin() + i);
				
			}
		}
		c.pcm.clear();
	}
}

static void reapCalls() {
	double now = nowSec();
	for (auto it = calls.begin(); it != calls.end();) {
		if (now - it->second.lastVoice > 2) {
			if (decodeKey == it->first) decodeKey = 0;
			for (auto& cl : clients)
				if (cl.handshaken && cl.curKey == it->first) {
					wsTextTo(cl.fd, "{\"type\":\"end\"}");
					cl.curKey = 0;
				}
			it = calls.erase(it);
		} else ++it;
	}
}

// ---------------- 发送：md380 编码 → DMRD 注入 DMRGateway ----------------
static int txSock = -1;
static struct sockaddr_in txAddr;
static uint32_t txSrcId = 0;     // 来自 /etc/mmdvm/MMDVM.ini 的 [General] Id

struct Tx {
	bool active;
	bool priv;                    // true=私呼（单呼），false=组呼
	int slot;
	uint32_t dst, stream;
	unsigned char seq;
	int n;                        // 语音突发序号 0..5
	std::vector<unsigned char> pcm;
	double nextBurst;
	Tx() : active(false), priv(false), slot(1), dst(0), stream(0), seq(0), n(0), nextBurst(0) {}
};
static Tx tx;
static bool txActiveNow() { return tx.active; }   // 发射中：flushAudio 停发接收音频

static void writeBits(unsigned char* burst, const unsigned int* tbl, int n, int sub, unsigned int v, int top) {
	for (int i = 0; i < n; i++) {
		unsigned int pos = tbl[i];
		if (sub == 1) { pos += 72U; if (pos >= 108U) pos += 48U; }
		else if (sub == 2) pos += 192U;
		unsigned char mask = (unsigned char)(0x80 >> (pos & 7));
		if ((v >> (top - i)) & 1U) burst[pos >> 3] |= mask;
		else burst[pos >> 3] &= (unsigned char)~mask;
	}
}
// 49 位 AMBE 参数 → 33 字节突发的某个子帧（A/B 加 Golay 与 PRNG）
static void encode49(const char d49[49], unsigned char* burst, int sub) {
	unsigned int a = 0, b = 0, c = 0;
	for (int i = 0; i < 12; i++) a = (a << 1) | (d49[i] & 1);
	for (int i = 0; i < 12; i++) b = (b << 1) | (d49[12 + i] & 1);
	for (int i = 0; i < 25; i++) c = (c << 1) | (d49[24 + i] & 1);
	unsigned int ea = CGolay24128::encode24128(a);
	unsigned int p = PRNG_TABLE[a] >> 1;
	unsigned int eb = (CGolay24128::encode23127(b) >> 1) ^ p;
	writeBits(burst, DMR_A_TABLE, 24, sub, ea, 23);
	writeBits(burst, DMR_B_TABLE, 23, sub, eb, 22);
	writeBits(burst, DMR_C_TABLE, 25, sub, c, 24);
}

static void sendDMRD(unsigned char flags, const unsigned char* burst) {
	if (txSock < 0) {
		txSock = socket(AF_INET, SOCK_DGRAM, 0);
		if (txSock < 0) return;
		struct sockaddr_in a;
		memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = htons(62041);      // 固定源端口，DMRGateway 据此放行
		if (bind(txSock, (struct sockaddr*)&a, sizeof(a)) < 0) {
			close(txSock); txSock = -1; return;
		}
		memset(&txAddr, 0, sizeof(txAddr));
		txAddr.sin_family = AF_INET;
		txAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		txAddr.sin_port = htons(62031); // DMRGateway 的 MMDVM 端口
	}
	unsigned char p[55];
	memset(p, 0, sizeof(p));
	memcpy(p, "DMRD", 4);
	p[4] = tx.seq++;
	p[5] = (txSrcId >> 16) & 0xFF; p[6] = (txSrcId >> 8) & 0xFF; p[7] = txSrcId & 0xFF;
	p[8] = (tx.dst >> 16) & 0xFF; p[9] = (tx.dst >> 8) & 0xFF; p[10] = tx.dst & 0xFF;
	p[15] = flags;
	p[16] = (tx.stream >> 24) & 0xFF; p[17] = (tx.stream >> 16) & 0xFF;
	p[18] = (tx.stream >> 8) & 0xFF; p[19] = tx.stream & 0xFF;
	memcpy(p + 20, burst, 33);
	sendto(txSock, p, sizeof(p), 0, (struct sockaddr*)&txAddr, sizeof(txAddr));
}

static void txSendLC(unsigned char type) {
	unsigned char burst[33];
	memset(burst, 0, sizeof(burst));
	CDMRFullLC full;
	CDMRLC lc(tx.priv ? FLCO::USER_USER : FLCO::GROUP, txSrcId, tx.dst);
	full.encode(lc, burst, type);
	unsigned char flags = (unsigned char)(0x20U | type);
	if (tx.priv) flags |= 0x40U;
	if (tx.slot == 2) flags |= 0x80U;
	sendDMRD(flags, burst);
}

static bool encStart() {
	procClose(encProc);
	if (!procOpen(encProc, "-e")) return false;
	unsigned char hdr[4];
	return readFull(encProc.out, hdr, 4, 2000);
}
// 编码器丢弃前 26 帧输出，先灌 26 帧静音，之后 1 帧进 1 帧出（仅在进程启动后做一次）
static bool encWarm() {
	static const unsigned char zero[320] = {0};
	for (int i = 0; i < 26; i++)
		if (!writeFull(encProc.in, zero, 320)) return false;
	return true;
}
static bool encReady() {
	if (encProc.pid > 0) return true;
	return encStart() && encWarm();
}
static bool encFrame(const unsigned char* pcm, char d49[49]) {
	if (encProc.pid <= 0) return false;
	if (!writeFull(encProc.in, pcm, 320)) return false;
	unsigned char amb[8];
	if (!readFull(encProc.out, amb, 8, 1000)) return false;
	unpack49(amb, d49);
	return true;
}

static void txStop() {
	if (!tx.active) return;
	txSendLC(DT_TERMINATOR_WITH_LC);
	tx.active = false;
	tx.pcm.clear();
}

static void txStart(int slot, uint32_t dst, bool priv) {
	if (tx.active) txStop();
	if (txSrcId == 0) { fprintf(stderr, "tx: source id unavailable\n"); return; }
	if (!encReady()) { fprintf(stderr, "tx: md380 encoder unavailable\n"); return; }
	tx.active = true;
	tx.priv = priv;
	tx.slot = (slot == 2) ? 2 : 1;
	tx.dst = dst;
	tx.stream = (uint32_t)(nowSec() * 1000.0) ^ ((uint32_t)getpid() << 16);
	tx.seq = (unsigned char)(tx.stream & 0xFF);
	tx.n = 0;
	tx.pcm.clear();
	txSendLC(DT_VOICE_LC_HEADER);
	tx.nextBurst = nowSec() + 0.06;
}

static void txVoiceBurst() {
	unsigned char burst[33];
	memset(burst, 0, sizeof(burst));
	for (int sub = 0; sub < 3; sub++) {
		unsigned char pcm[320];
		if (tx.pcm.size() >= 320) {
			memcpy(pcm, tx.pcm.data(), 320);
			tx.pcm.erase(tx.pcm.begin(), tx.pcm.begin() + 320);
		} else {
			memset(pcm, 0, sizeof(pcm));   // 网络抖动导致缺帧时用静音补足
		}
		char d49[49];
		if (!encFrame(pcm, d49)) { procClose(encProc); tx.active = false; return; }
		encode49(d49, burst, sub);
	}
	unsigned char flags = (tx.slot == 2) ? 0x80U : 0x00U;
	if (tx.priv) flags |= 0x40U;
	int n = tx.n;
	if (n == 0) {
		CSync::addDMRAudioSync(burst, false);
		flags |= 0x10U;
	} else {
		CDMREMB emb;
		emb.setColorCode(0U);
		emb.setPI(false);
		emb.setLCSS((unsigned char)n);
		emb.getData(burst);
		flags |= (unsigned char)n;
	}
	sendDMRD(flags, burst);
	tx.n = (n + 1) % 6;
}

static void txPushPcm(const unsigned char* p, size_t n) {
	if (!tx.active) return;
	tx.pcm.insert(tx.pcm.end(), p, p + n);
	size_t cap = 320 * 200;   // 最多缓存 4 秒，超出丢最旧的
	if (tx.pcm.size() > cap) tx.pcm.erase(tx.pcm.begin(), tx.pcm.begin() + (tx.pcm.size() - cap));
}

// 主循环按 60ms 节拍驱动发送
static void txPump() {
	if (!tx.active) return;
	double t = nowSec();
	int guard = 0;
	while (tx.nextBurst <= t && tx.active && guard++ < 5) {
		txVoiceBurst();
		tx.nextBurst += 0.06;
	}
	if (t - tx.nextBurst > 0.3) tx.nextBurst = t + 0.06;   // 落后太多就重新对齐
}

// 解析浏览器帧（客户端帧带掩码）。opcode 1=文本指令，2=二进制 8kHz PCM
static void handleClientFrame(Client& cl, const unsigned char* d, size_t n) {
	if (n < 2) return;
	int op = d[0] & 0x0F;
	bool masked = (d[1] & 0x80) != 0;
	size_t off = 2, len = d[1] & 0x7F;
	if (len == 126) { if (n < 4) return; len = ((size_t)d[2] << 8) | d[3]; off = 4; }
	else if (len == 127) return;
	unsigned char mask[4] = {0, 0, 0, 0};
	if (masked) { if (n < off + 4) return; memcpy(mask, d + off, 4); off += 4; }
	if (n < off + len) return;

	if (op == 2) {
		if (len == 0) return;
		std::vector<unsigned char> buf(len);
		for (size_t k = 0; k < len; k++) buf[k] = (unsigned char)(d[off + k] ^ mask[k & 3]);
		txPushPcm(buf.data(), buf.size());
		return;
	}
	if (op != 1) return;
	if (len >= 300) len = 299;
	char s[300];
	for (size_t k = 0; k < len; k++) s[k] = (char)(d[off + k] ^ mask[k & 3]);
	s[len] = 0;

	// 时隙选择
	const char* sp = strstr(s, "\"slot\"");
	if (sp) {
		const char* colon = strchr(sp, ':');
		if (colon) {
			int v = atoi(colon + 1);
			if (v >= 0 && v <= 2 && v != cl.wantSlot) {
				int oldSlot = cl.wantSlot;
				cl.wantSlot = v;
				cl.slotStamp = nowSec();
				cl.curKey = 0;
				cl.curSince = 0;
				if (v != oldSlot) {
					wsTextTo(cl.fd, "{\"type\":\"end\"}");
					decodeKey = 0;
				}
			}
		}
	}

	// PTT
	const char* pp = strstr(s, "\"ptt\"");
	if (!pp) return;
	const char* on = strstr(s, "\"on\"");
	bool press = false;
	if (on) {
		const char* c = strchr(on, ':');
		if (c) { c++; while (*c == ' ') c++; press = (*c == 't'); }
	}
	if (!press) { txStop(); return; }
	uint32_t dst = tx.dst;
	const char* dp = strstr(s, "\"dst\"");
	if (dp) {
		const char* c = strchr(dp, ':');
		if (c) dst = (uint32_t)strtoul(c + 1, NULL, 10);
	}
	if (dst == 0 || dst > 0xFFFFFFU) { fprintf(stderr, "tx: invalid dst\n"); return; }
	bool priv = false;
	const char* cp = strstr(s, "\"call\"");
	if (cp) {
		const char* c = strchr(cp, ':');
		if (c && strstr(c, "private")) priv = true;
	}
	int slot = cl.wantSlot;
	txStart(slot, dst, priv);
}

// WebSocket 是字节流，累积后按完整帧切分
static void clientFeed(Client& cl, const unsigned char* d, size_t n) {
	cl.inbuf.insert(cl.inbuf.end(), d, d + n);
	size_t off = 0;
	while (cl.inbuf.size() - off >= 2) {
		const unsigned char* f = cl.inbuf.data() + off;
		size_t need = 2, len = f[1] & 0x7F;
		bool masked = (f[1] & 0x80) != 0;
		if (len == 126) {
			if (cl.inbuf.size() - off < 4) break;
			len = ((size_t)f[2] << 8) | f[3];
			need = 4;
		} else if (len == 127) { cl.inbuf.clear(); return; }
		need += masked ? 4 : 0;
		if (cl.inbuf.size() - off < need + len) break;
		handleClientFrame(cl, f, need + len);
		off += need + len;
	}
	if (off > 0) cl.inbuf.erase(cl.inbuf.begin(), cl.inbuf.begin() + off);
}

// 读取 MMDVM.ini 的 [General] Id，作为发送时的源 ID
static uint32_t readIniId(const char* path) {
	FILE* f = fopen(path, "r");
	if (!f) return 0;
	char line[256];
	bool inGeneral = false;
	uint32_t id = 0;
	while (fgets(line, sizeof(line), f)) {
		char* p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '[') { inGeneral = (strncmp(p, "[General]", 9) == 0); continue; }
		if (!inGeneral) continue;
		if ((p[0] == 'I' || p[0] == 'i') && p[1] == 'd') {
			char* e = strchr(p, '=');
			if (e) id = (uint32_t)strtoul(e + 1, NULL, 10);
		}
	}
	fclose(f);
	return id;
}

int main(int argc, char** argv) {
	int wsPort = (argc > 1) ? atoi(argv[1]) : 62040;
	const char* ifname = (argc > 2) ? argv[2] : "lo";
	signal(SIGPIPE, SIG_IGN);

	txSrcId = readIniId("/etc/mmdvm/MMDVM.ini");
	if (txSrcId == 0)
		fprintf(stderr, "dmrstreamd: warning: [General] Id not found, PTT disabled\n");
	else
		fprintf(stderr, "dmrstreamd: tx source id %u\n", txSrcId);

	// 抓包 socket
	int pfd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (pfd < 0) { perror("socket(AF_PACKET)"); return 1; }
	// 加大接收缓冲，设备繁忙时不至于丢 DMRD 包（丢包会表现为咔哒/杂音）
	int rcvbuf = 2 * 1024 * 1024;
	setsockopt(pfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	struct ifreq ifr; memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
	if (ioctl(pfd, SIOCGIFINDEX, &ifr) < 0) { perror("SIOCGIFINDEX"); return 1; }
	struct sockaddr_ll sll; memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET; sll.sll_ifindex = ifr.ifr_ifindex; sll.sll_protocol = htons(ETH_P_ALL);
	if (bind(pfd, (struct sockaddr*)&sll, sizeof(sll)) < 0) { perror("bind"); return 1; }

	// WebSocket 监听
	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1; setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_ANY); addr.sin_port = htons(wsPort);
	if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) < 0) { perror("ws bind"); return 1; }
	listen(lfd, 8);
	fprintf(stderr, "dmrstreamd: capturing on %s, ws port %d\n", ifname, wsPort);

	lastFlush = nowSec();
	for (;;) {
		fd_set rf; FD_ZERO(&rf);
		FD_SET(pfd, &rf); FD_SET(lfd, &rf);
		int maxfd = pfd > lfd ? pfd : lfd;
		for (auto& c : clients) { FD_SET(c.fd, &rf); if (c.fd > maxfd) maxfd = c.fd; }
		struct timeval tv = {0, 20000};   // 20ms 粒度，保证 60ms 的发送节拍
		int r = select(maxfd + 1, &rf, NULL, NULL, &tv);
		if (r < 0 && errno != EINTR) { perror("select"); break; }

		if (FD_ISSET(lfd, &rf)) {
			int cfd = accept(lfd, NULL, NULL);
			if (cfd >= 0) {
				// 读握手
				char req[4096]; size_t got = 0;
				struct timeval tv2 = {1, 0};
				setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv2, sizeof(tv2));
				while (got < sizeof(req) - 1) {
					ssize_t n2 = recv(cfd, req + got, sizeof(req) - 1 - got, 0);
					if (n2 <= 0) break;
					got += (size_t)n2; req[got] = 0;
					if (strstr(req, "\r\n\r\n")) break;
				}
				req[got] = 0;
				char* k = strstr(req, "Sec-WebSocket-Key:");
				if (k) {
					k += 18; while (*k == ' ') k++;
					char key[128]; size_t ki = 0;
					while (*k && *k != '\r' && ki < sizeof(key) - 1) key[ki++] = *k++;
					key[ki] = 0;
					std::string cat = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
					unsigned char dig[20]; sha1((const unsigned char*)cat.data(), cat.size(), dig);
					std::string acc = base64(dig, 20);
					char resp[512];
					snprintf(resp, sizeof(resp),
						"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", acc.c_str());
					if (sendAll(cfd, resp, strlen(resp))) {
						int nd = 1; setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
						/* 握手用的 1 秒读超时必须清掉：浏览器连上后不会主动发数据，
						   留着它会让 recv 每秒返回 EAGAIN，被误判成断线而反复重连 */
						struct timeval tv0 = {0, 0};
						setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
						clients.push_back({cfd, true, 0, 0, 0, 0});
						fprintf(stderr, "ws client connected (%zu)\n", clients.size());
					} else close(cfd);
				} else close(cfd);
			}
		}

		for (size_t i = 0; i < clients.size();) {
			int fd = clients[i].fd;
			if (FD_ISSET(fd, &rf)) {
				unsigned char tmp[4096];
				ssize_t n2 = recv(fd, tmp, sizeof(tmp), 0);
				if (n2 < 0) {
					// 超时/暂时无数据都不是断线，只有真正出错才关闭
					if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) { i++; continue; }
					close(fd); clients.erase(clients.begin() + i);
					
					continue;
				}
				if (n2 == 0) {   // 对端正常关闭
					close(fd); clients.erase(clients.begin() + i);
					continue;
				}
				clientFeed(clients[i], tmp, (size_t)n2);
			}
			i++;
		}

		if (FD_ISSET(pfd, &rf)) {
			unsigned char pkt[2048];
			ssize_t n2 = recv(pfd, pkt, sizeof(pkt), 0);
			if (n2 > 0) {
				// loopback 有伪以太头，直接在包内定位 DMRD
				for (ssize_t i = 0; i + 55 <= n2; i++) {
					if (memcmp(pkt + i, "DMRD", 4) != 0) continue;
					// DMRD 前 8 字节是 UDP 头，源端口 62041 是本站注入的发送包，不能当接收音频
					if (i >= 8) {
						unsigned int sport = ((unsigned int)pkt[i - 8] << 8) | pkt[i - 7];
						if (sport == 62041U) break;
					}
					handleDMRD(pkt + i, (size_t)(n2 - i));
					break;
				}
			}
		}

		txPump();

		double t = nowSec();
		// 60ms 一次下发，和 DMR 突发同节奏：每收到一个突发就尽快推给客户端，
		// 避免按 100ms/≥100ms 攒批导致 100～250ms 的下发抖动
		if (t - lastFlush >= 0.06) {
			lastFlush = t;
			flushAudio();
			reapCalls();
		}
		// 心跳：远程访问时 NAT/防火墙会掐掉空闲连接，定期发 ping 保活
		if (t - lastPing >= 15) {
			lastPing = t;
			for (size_t i = clients.size(); i-- > 0;)
				if (clients[i].handshaken && !wsSend(clients[i].fd, 9, nullptr, 0)) {
					close(clients[i].fd);
					clients.erase(clients.begin() + i);
				}
		}
	}
	return 0;
}
