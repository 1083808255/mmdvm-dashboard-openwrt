/* _dashprobe.c —— 仪表盘 pty 原始字节探测：写 connect，读回 3 秒，十六进制打印 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>

#define PTY "/dev/ttyNextionDash"

int main(int argc, char **argv)
{
    const char *cmd = (argc > 1) ? argv[1] : "connect";
    int fd = open(PTY, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) { perror("open"); return 1; }

    /* 清空残留 */
    char tmp[512];
    while (read(fd, tmp, sizeof(tmp)) > 0) {}

    char out[256];
    int n = snprintf(out, sizeof(out), "%s\xFF\xFF\xFF", cmd);
    int w = write(fd, out, n);
    printf("write %d of %d bytes: ", w, n);
    for (int i = 0; i < n; i++) printf("%02X ", (unsigned char)out[i]);
    printf("\n");

    struct pollfd pfd = { fd, POLLIN, 0 };
    int total = 0;
    char buf[2048];
    memset(buf, 0, sizeof(buf));

    for (int round = 0; round < 40 && total < (int)sizeof(buf) - 1; round++) {
        int pr = poll(&pfd, 1, 100);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            int r = read(fd, buf + total, sizeof(buf) - 1 - total);
            if (r > 0) {
                printf("read %d bytes\n", r);
                total += r;
                buf[total] = 0;
            }
        }
    }
    close(fd);

    printf("total=%d\n", total);
    printf("hex: ");
    for (int i = 0; i < total; i++) printf("%02X ", (unsigned char)buf[i]);
    printf("\n");
    printf("printable: ");
    for (int i = 0; i < total; i++) {
        unsigned char c = (unsigned char)buf[i];
        putchar((c >= 32 && c < 127) ? c : '.');
    }
    printf("\n");
    return 0;
}
