// SPDX-License-Identifier: GPL-2.0-or-later
#include <string.h>
#include <unistd.h>

static inline int snap_socket_path(char *path, size_t capacity)
{
    const char name[] = "piano-snap.sock";
    size_t size = confstr(_CS_DARWIN_USER_TEMP_DIR, path, capacity);
    if (size < 2 || size > capacity || sizeof(name) > capacity - size + 1)
        return -1;
    memcpy(path + size - 1, name, sizeof(name));
    return 0;
}
