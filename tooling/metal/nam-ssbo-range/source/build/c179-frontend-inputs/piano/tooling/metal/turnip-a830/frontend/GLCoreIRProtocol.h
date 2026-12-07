// Local stream protocol between the device and its adjacent GL compiler worker.
#pragma once
#include <errno.h>
#include <stdint.h>
#include <unistd.h>

struct NBGLRequest {
    uint32_t irSize, variantSize, stage, inputsSize;
};
struct NBGLReply {
    uint32_t airSize, infoSize;
};
constexpr uint32_t nbGLLimit = 64u << 20;

static bool nbGLTransfer(int fd, void *data, size_t n, bool writing) {
    char *p = static_cast<char *>(data);
    while (n) {
        ssize_t count = writing ? write(fd, p, n) : read(fd, p, n);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        p += count;
        n -= static_cast<size_t>(count);
    }
    return true;
}
