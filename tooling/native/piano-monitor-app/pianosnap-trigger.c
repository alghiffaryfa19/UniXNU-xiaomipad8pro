// Tablet-side client for the bundled PianoSnap agent. Run as the GUI account.
//   pianosnap-trigger --ping x        -> prints the agent reply; exit 0 on PONG, 1 else,
//                                         2 if the socket is unreachable
//   pianosnap-trigger /abs/out.png    -> asks OUT; exit 0 on "OK ...", 1 on ERR, 2 unreachable
//   pianosnap-trigger -S <path> ...   -> socket override (local testing on the Mac)
// SPDX-License-Identifier: MIT
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "SnapSocket.h"

#define TIMEOUT_MS 45000

// returns 0 with reply copied to *reply, -1 on protocol/timeout failure, -2 unreachable.
static int send_recv(const char *sock, const char *line, char *reply, size_t replysz) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock) >= sizeof(addr.sun_path)) { close(fd); return -2; }
    strcpy(addr.sun_path, sock);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "TRIGGER_NO_AGENT socket unreachable (%s)\n", strerror(errno));
        close(fd);
        return -2;
    }
    size_t len = strlen(line);
    char out[4096];
    if (len + 2 > sizeof(out)) { close(fd); return -1; }
    memcpy(out, line, len);
    out[len] = '\n';
    out[len + 1] = '\0';
    ssize_t off = 0;
    while (off < (ssize_t)len + 1) {
        ssize_t w = write(fd, out + off, (size_t)(len + 1 - (size_t)off));
        if (w <= 0) {
            fprintf(stderr, "TRIGGER_FAIL write: %s\n", strerror(errno));
            close(fd);
            return -1;
        }
        off += w;
    }
    size_t used = 0;
    for (;;) {
        if (used == replysz) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, TIMEOUT_MS);
        if (pr < 0) { close(fd); fprintf(stderr, "TRIGGER_TIMEOUT poll: %s\n", strerror(errno)); return -1; }
        if (pr == 0) { close(fd); fprintf(stderr, "TRIGGER_TIMEOUT waiting for reply\n"); return -1; }
        ssize_t n = read(fd, reply + used, replysz - used);
        if (n <= 0) { close(fd); fprintf(stderr, "TRIGGER_FAIL agent closed connection\n"); return -1; }
        used += (size_t)n;
        if (memchr(reply, '\n', used)) break;
        if (used == replysz) break;
    }
    close(fd);
    if (used == replysz) used--;
    reply[used] = '\0';
    char *nl = strchr(reply, '\n');
    if (nl) *nl = '\0';
    fputs(reply, stdout);
    fputc('\n', stdout);
    return 0;
}

int main(int argc, char *argv[]) {
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    const char *sock = NULL;
    char reply[512];
    int i = 1;
    if (i < argc && strcmp(argv[i], "-S") == 0) {
        if (++i >= argc) { fprintf(stderr, "usage: %s [-S path] --ping x | /abs/out.png\n", argv[0]); return 2; }
        sock = argv[i++];
    }
    if (!sock) {
        if (snap_socket_path(path, sizeof(path)) != 0) return 2;
        sock = path;
    }
    if (i == argc - 2 && strcmp(argv[i], "--ping") == 0) {
        int rc = send_recv(sock, "PING", reply, sizeof(reply));
        if (rc == -2) return 2;
        if (rc < 0) return 1;
        return strncmp(reply, "PONG", 4) == 0 ? 0 : 1;
    }
    if (i == argc - 1 && argv[i][0] == '/') {
        char line[4096];
        if (snprintf(line, sizeof(line), "OUT %s", argv[i]) >= (int)sizeof(line)) {
            fprintf(stderr, "TRIGGER_FAIL path too long\n");
            return 1;
        }
        int rc = send_recv(sock, line, reply, sizeof(reply));
        if (rc == -2) return 2;
        if (rc < 0) return 1;
        if (strncmp(reply, "OK", 2) == 0) return 0;
        fprintf(stderr, "TRIGGER_FAIL %s\n", reply);
        return 1;
    }
    fprintf(stderr, "usage: %s [-S path] --ping x | /abs/out.png\n", argv[0]);
    return 2;
}
