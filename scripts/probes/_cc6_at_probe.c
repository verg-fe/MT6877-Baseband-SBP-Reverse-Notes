#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <poll.h>
#include <errno.h>

static void set_raw(int fd) {
    struct termios t;
    if (tcgetattr(fd, &t) == 0) {
        cfmakeraw(&t);
        tcsetattr(fd, TCSANOW, &t);
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <dev> <timeout_ms> <cmd1> [cmd2 ...]\n", argv[0]);
        return 1;
    }
    const char *dev = argv[1];
    int timeout_ms = atoi(argv[2]);
    int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "open(%s) failed: %d (%s)\n", dev, errno, strerror(errno));
        return 2;
    }
    set_raw(fd);
    // Drain stale input
    uint8_t buf[2048];
    while (read(fd, buf, sizeof(buf)) > 0) {}

    for (int i = 3; i < argc; i++) {
        char line[512];
        int n = snprintf(line, sizeof(line), "%s\r\n", argv[i]);
        ssize_t w = write(fd, line, (size_t)n);
        printf("=== CMD[%s] write=%zd ===\n", argv[i], w);
        int elapsed = 0;
        char acc[4096];
        size_t alen = 0;
        while (elapsed < timeout_ms && alen + 1 < sizeof(acc)) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
            int step = 50;
            int pr = poll(&pfd, 1, step);
            elapsed += step;
            if (pr > 0 && (pfd.revents & POLLIN)) {
                ssize_t r = read(fd, acc + alen, sizeof(acc) - 1 - alen);
                if (r > 0) {
                    alen += (size_t)r;
                    acc[alen] = '\0';
                    if (strstr(acc, "OK\r") || strstr(acc, "OK\n") || strstr(acc, "ERROR")) break;
                }
            }
        }
        acc[alen] = '\0';
        printf("OUT(%zu): %s\nHEX:", alen, acc);
        for (size_t k = 0; k < alen; k++) printf(" %02x", (unsigned char)acc[k]);
        printf("\n");
    }
    close(fd);
    return 0;
}
