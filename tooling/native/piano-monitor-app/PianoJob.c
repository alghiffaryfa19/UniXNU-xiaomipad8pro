// SPDX-License-Identifier: GPL-2.0-or-later
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

// launchd supplies the executable and its original argv from a root-owned plist.
// This helper has no special privileges of its own and keeps launchd's PID,
// signals, exit status, environment and session for the real program.
int main(int argc, char *argv[])
{
    if (argc < 3 || argv[1][0] != '/') {
        fputs("usage: PianoJob /absolute/program argv0 [args...]\n", stderr);
        return 64;
    }
    execv(argv[1], argv + 2);
    int error = errno;
    perror(argv[1]);
    return error == ENOENT ? 127 : 126;
}
