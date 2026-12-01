/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Maintenance Linux block I/O and SHA-256 (FIPS 180-4, sections 4–6). */
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__aarch64__) && defined(__linux__)
#include <arm_neon.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#define HAVE_ARM_SHA256 1
/* Keep the Linux translation unit at baseline ARMv8-A for runtime dispatch. */
#define SHA2_TARGET __attribute__((target("+sha2")))
#elif defined(__aarch64__) && defined(__APPLE__) && defined(__ARM_FEATURE_CRYPTO)
#include <arm_neon.h>
#define HAVE_ARM_SHA256 1
#define SHA2_TARGET
#endif

enum { LBA_BYTES = 4096, IO_BYTES = 4 * 1024 * 1024, SHA_BLOCK = 64 };
#define MAX_OFFSET ((uint64_t)INT64_MAX)
#define MAX_SHA_BYTES (UINT64_MAX / 8)

_Static_assert(sizeof(off_t) >= sizeof(int64_t), "64-bit file offsets required");

static const uint32_t k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t load_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t rotr(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_scalar(uint32_t state[8], const uint8_t *data, size_t blocks)
{
    for (; blocks; --blocks, data += SHA_BLOCK) {
        uint32_t w[64];
        for (size_t i = 0; i < 16; ++i)
            w[i] = load_be32(data + 4 * i);
        for (size_t i = 16; i < 64; ++i) {
            uint32_t x = w[i - 15], y = w[i - 2];
            uint32_t s0 = rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3);
            uint32_t s1 = rotr(y, 17) ^ rotr(y, 19) ^ (y >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (size_t i = 0; i < 64; ++i) {
            uint32_t sum1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = h + sum1 + ch + k[i] + w[i];
            uint32_t sum0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + sum0 + maj;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
}

#ifdef HAVE_ARM_SHA256
static uint32x4_t load_be_words(const uint8_t *p)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p)));
#else
    uint32_t words[4];
    memcpy(words, p, sizeof(words));
    return vld1q_u32(words);
#endif
}

static inline SHA2_TARGET void sha256_round4(uint32x4_t *abcd, uint32x4_t *efgh,
                                             uint32x4_t words, const uint32_t *constants)
{
    uint32x4_t wk = vaddq_u32(words, vld1q_u32(constants));
    uint32x4_t next = vsha256hq_u32(*abcd, *efgh, wk);
    *efgh = vsha256h2q_u32(*efgh, *abcd, wk);
    *abcd = next;
}

static SHA2_TARGET void sha256_arm(uint32_t state[8], const uint8_t *data, size_t blocks)
{
    uint32x4_t abcd = vld1q_u32(state);
    uint32x4_t efgh = vld1q_u32(state + 4);
    for (; blocks; --blocks, data += SHA_BLOCK) {
        uint32x4_t saved_abcd = abcd, saved_efgh = efgh;
        uint32x4_t w0 = load_be_words(data);
        uint32x4_t w1 = load_be_words(data + 16);
        uint32x4_t w2 = load_be_words(data + 32);
        uint32x4_t w3 = load_be_words(data + 48);
        /* Each iteration does 16 rounds and builds the next 16 schedule words. */
        for (size_t i = 0; i < 48; i += 16) {
            sha256_round4(&abcd, &efgh, w0, k + i);
            w0 = vsha256su1q_u32(vsha256su0q_u32(w0, w1), w2, w3);
            sha256_round4(&abcd, &efgh, w1, k + i + 4);
            w1 = vsha256su1q_u32(vsha256su0q_u32(w1, w2), w3, w0);
            sha256_round4(&abcd, &efgh, w2, k + i + 8);
            w2 = vsha256su1q_u32(vsha256su0q_u32(w2, w3), w0, w1);
            sha256_round4(&abcd, &efgh, w3, k + i + 12);
            w3 = vsha256su1q_u32(vsha256su0q_u32(w3, w0), w1, w2);
        }
        sha256_round4(&abcd, &efgh, w0, k + 48);
        sha256_round4(&abcd, &efgh, w1, k + 52);
        sha256_round4(&abcd, &efgh, w2, k + 56);
        sha256_round4(&abcd, &efgh, w3, k + 60);
        abcd = vaddq_u32(abcd, saved_abcd);
        efgh = vaddq_u32(efgh, saved_efgh);
    }
    vst1q_u32(state, abcd);
    vst1q_u32(state + 4, efgh);
}
#endif

typedef void (*sha256_compress)(uint32_t state[8], const uint8_t *data, size_t blocks);

static sha256_compress hardware_sha256(void)
{
#if defined(HAVE_ARM_SHA256) && defined(__linux__)
    return (getauxval(AT_HWCAP) & HWCAP_SHA2) ? sha256_arm : NULL;
#elif defined(HAVE_ARM_SHA256)
    return sha256_arm;
#else
    return NULL;
#endif
}

struct sha256 {
    uint32_t state[8];
    uint64_t bytes;
    uint8_t tail[SHA_BLOCK];
    sha256_compress compress;
};

static struct sha256 sha256_init(sha256_compress compress)
{
    return (struct sha256){
        .state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                  0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19},
        .compress = compress,
    };
}

static void sha256_update(struct sha256 *ctx, const uint8_t *data, size_t length)
{
    size_t used = ctx->bytes % SHA_BLOCK;
    ctx->bytes += length;
    if (used) {
        size_t fill = SHA_BLOCK - used;
        if (length < fill) {
            memcpy(ctx->tail + used, data, length);
            return;
        }
        memcpy(ctx->tail + used, data, fill);
        ctx->compress(ctx->state, ctx->tail, 1);
        data += fill;
        length -= fill;
    }
    size_t blocks = length / SHA_BLOCK;
    if (blocks)
        ctx->compress(ctx->state, data, blocks);
    memcpy(ctx->tail, data + blocks * SHA_BLOCK, length % SHA_BLOCK);
}

static void sha256_print(struct sha256 *ctx)
{
    uint8_t final[2 * SHA_BLOCK] = {0};
    size_t used = ctx->bytes % SHA_BLOCK;
    size_t blocks = used < SHA_BLOCK - 8 ? 1 : 2;
    uint64_t bits = ctx->bytes * 8;
    memcpy(final, ctx->tail, used);
    final[used] = 0x80;
    for (size_t i = 0; i < 8; ++i)
        final[blocks * SHA_BLOCK - 1 - i] = (uint8_t)(bits >> (8 * i));
    ctx->compress(ctx->state, final, blocks);
    printf("sha256=");
    for (size_t i = 0; i < 8; ++i)
        printf("%08" PRIx32, ctx->state[i]);
    putchar('\n');
}

static _Noreturn void fail(const char *message)
{
    fprintf(stderr, "error=%s\n", message);
    exit(EXIT_FAILURE);
}

static _Noreturn void fail_io(const char *operation, const char *path)
{
    fprintf(stderr, "error=%s %s: %s\n", operation, path, strerror(errno));
    exit(EXIT_FAILURE);
}

static uint64_t parse_number(const char **p)
{
    const char *start = *p;
    if (*start < '0' || *start > '9')
        fail("expected an unsigned decimal integer");
    char *end;
    errno = 0;
    uintmax_t number = strtoumax(start, &end, 10);
    if (errno == ERANGE || number > UINT64_MAX)
        fail("integer out of range");
    *p = end;
    return (uint64_t)number;
}

static uint64_t number_arg(const char *arg)
{
    uint64_t number = parse_number(&arg);
    if (*arg)
        fail("invalid integer argument");
    return number;
}

struct range {
    uint64_t offset;
    uint64_t bytes;
};

static struct range block_range(uint64_t start, uint64_t count, uint64_t bs)
{
    if (bs == 0 || start > MAX_OFFSET / bs)
        fail("invalid block size or file offset");
    uint64_t offset = start * bs;
    if (count > (MAX_OFFSET - offset) / bs)
        fail("file range out of bounds");
    return (struct range){.offset = offset, .bytes = count * bs};
}

struct run {
    uint64_t src;
    uint64_t dst;
    uint64_t count;
};

static const char *skip_space(const char *p)
{
    while (isspace((unsigned char)*p))
        ++p;
    return p;
}

static bool next_run(FILE *file, const char *path, char **line, size_t *capacity, struct run *run)
{
    ssize_t length = getline(line, capacity, file);
    if (length < 0) {
        if (!feof(file) || ferror(file))
            fail_io("read", path);
        return false;
    }
    if (memchr(*line, '\0', (size_t)length))
        fail("NUL in runs file");
    const char *field = skip_space(*line);
    run->src = parse_number(&field);
    field = skip_space(field);
    run->dst = parse_number(&field);
    field = skip_space(field);
    run->count = parse_number(&field);
    if (*skip_space(field))
        fail("expected exactly SRC DST COUNT in runs file");
    return true;
}

static FILE *open_runs(const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file)
        fail_io("open", path);
    return file;
}

static int open_path(const char *path, int flags)
{
    int fd = open(path, flags);
    if (fd < 0)
        fail_io("open", path);
    return fd;
}

static void close_path(int fd, const char *path)
{
    if (close(fd) < 0)
        fail_io("close", path);
}

static uint8_t *io_buffer(void)
{
    void *buffer;
    int error = posix_memalign(&buffer, IO_BYTES, IO_BYTES);
    if (error) {
        errno = error;
        fail_io("allocate", "I/O buffer");
    }
    return buffer;
}

static size_t chunk_bytes(uint64_t remaining)
{
    return remaining < IO_BYTES ? (size_t)remaining : IO_BYTES;
}

static void hash_range(struct sha256 *ctx, uint8_t *buffer, int fd, const char *path,
                       struct range range)
{
    if (range.bytes > MAX_SHA_BYTES - ctx->bytes)
        fail("SHA-256 message length exceeds FIPS 180-4 limit");
    while (range.bytes) {
        size_t size = chunk_bytes(range.bytes);
        size_t done = 0;
        while (done < size) {
            ssize_t got = pread(fd, buffer + done, size - done, (off_t)(range.offset + done));
            if (got < 0 && errno == EINTR)
                continue;
            if (got < 0)
                fail_io("pread", path);
            if (got == 0)
                fail("short read from hash input");
            done += (size_t)got;
        }
        sha256_update(ctx, buffer, size);
        range.offset += size;
        range.bytes -= size;
    }
}

static void hash_path(const char *path, struct range range, sha256_compress compress)
{
    struct sha256 ctx = sha256_init(compress);
    int fd = open_path(path, O_RDONLY);
    uint8_t *buffer = io_buffer();
    hash_range(&ctx, buffer, fd, path, range);
    free(buffer);
    close_path(fd, path);
    sha256_print(&ctx);
}

static void hash_list(const char *runs_path, const char *path, bool src, sha256_compress compress)
{
    struct sha256 ctx = sha256_init(compress);
    FILE *runs = open_runs(runs_path);
    int fd = open_path(path, O_RDONLY);
    uint8_t *buffer = io_buffer();
    char *line = NULL;
    size_t capacity = 0;
    struct run run;
    while (next_run(runs, runs_path, &line, &capacity, &run)) {
        struct range range = block_range(src ? run.src : run.dst, run.count, LBA_BYTES);
        hash_range(&ctx, buffer, fd, path, range);
    }
    free(line);
    fclose(runs);
    free(buffer);
    close_path(fd, path);
    sha256_print(&ctx);
}

static ssize_t read_input(uint8_t *buffer, size_t size)
{
    ssize_t got;
    do {
        got = read(STDIN_FILENO, buffer, size);
    } while (got < 0 && errno == EINTR);
    if (got < 0)
        fail_io("read", "stdin");
    return got;
}

static void read_input_exact(uint8_t *buffer, size_t size)
{
    size_t done = 0;
    while (done < size) {
        ssize_t got = read_input(buffer + done, size - done);
        if (got == 0)
            fail("short read from stdin");
        done += (size_t)got;
    }
}

static void require_input_eof(void)
{
    uint8_t extra;
    if (read_input(&extra, 1))
        fail("trailing bytes on stdin");
}

static void write_range(int fd, const char *path, uint8_t *buffer, struct range range,
                        uint64_t *remaining)
{
    while (range.bytes) {
        size_t size = chunk_bytes(range.bytes);
        read_input_exact(buffer, size);
        *remaining -= size;
        if (*remaining == 0)
            require_input_eof();
        size_t done = 0;
        while (done < size) {
            ssize_t wrote = pwrite(fd, buffer + done, size - done, (off_t)(range.offset + done));
            if (wrote < 0 && errno == EINTR)
                continue;
            if (wrote < 0)
                fail_io("pwrite", path);
            if (wrote == 0)
                fail("short write to target");
            done += (size_t)wrote;
        }
        range.offset += size;
        range.bytes -= size;
    }
}

static void write_list(const char *runs_path, const char *path, uint64_t min, uint64_t max)
{
    if (min >= max || max > MAX_OFFSET / LBA_BYTES)
        fail("invalid destination LBA interval");
    FILE *runs = open_runs(runs_path);
    struct range *ranges = NULL;
    size_t count = 0, capacity = 0;
    uint64_t bytes = 0;
    char *line = NULL;
    size_t line_capacity = 0;
    struct run run;
    /* Validate and retain the entire destination plan before opening the target. */
    while (next_run(runs, runs_path, &line, &line_capacity, &run)) {
        if (run.dst < min || run.dst >= max || run.count == 0 || run.count > max - run.dst)
            fail("destination run outside allowed LBA interval or empty");
        struct range range = block_range(run.dst, run.count, LBA_BYTES);
        if (range.bytes > UINT64_MAX - bytes)
            fail("total write size out of range");
        if (count == capacity) {
            if (capacity > SIZE_MAX / sizeof(*ranges) / 2)
                fail("too many write runs");
            capacity = capacity ? capacity * 2 : 64;
            struct range *grown = realloc(ranges, capacity * sizeof(*ranges));
            if (!grown)
                fail_io("allocate", "write runs");
            ranges = grown;
        }
        ranges[count++] = range;
        bytes += range.bytes;
    }
    free(line);
    fclose(runs);
    if (!count)
        require_input_eof();

    /* Stream with bounded memory. A late input or I/O failure can leave earlier chunks applied. */
    int fd = open_path(path, O_WRONLY);
    uint8_t *buffer = io_buffer();
    uint64_t remaining = bytes;
    for (size_t i = 0; i < count; ++i)
        write_range(fd, path, buffer, ranges[i], &remaining);
    int rc;
    do {
        rc = fsync(fd);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0)
        fail_io("fsync", path);
    close_path(fd, path);
    free(buffer);
    free(ranges);
    printf("applied_runs=%zu applied_blocks=%" PRIu64 " bytes=%" PRIu64 "\n",
           count, bytes / LBA_BYTES, bytes);
}

int main(int argc, char **argv)
{
    bool scalar = argc > 1 && strcmp(argv[1], "--scalar") == 0;
    bool hardware = argc > 1 && strcmp(argv[1], "--hardware") == 0;
    int arg = scalar || hardware ? 2 : 1;
    sha256_compress compress = scalar ? NULL : hardware_sha256();
    if (hardware && !compress)
        fail("hardware SHA-256 unavailable");
    if (!compress)
        compress = sha256_scalar;

    char **args = argv + arg;
    int n = argc - arg;
    if ((n == 4 || n == 5) && strcmp(args[0], "hash") == 0) {
        uint64_t bs = n == 5 ? number_arg(args[4]) : LBA_BYTES;
        hash_path(args[1], block_range(number_arg(args[2]), number_arg(args[3]), bs), compress);
    } else if (n == 4 && strcmp(args[0], "hash-list") == 0) {
        if (strcmp(args[3], "1") != 0 && strcmp(args[3], "2") != 0)
            fail("hash-list column must be 1 or 2");
        hash_list(args[1], args[2], strcmp(args[3], "1") == 0, compress);
    } else if (n == 5 && arg == 1 && strcmp(args[0], "write-list") == 0) {
        write_list(args[1], args[2], number_arg(args[3]), number_arg(args[4]));
    } else {
        fail("usage: maint-fast-io [--scalar|--hardware] hash PATH SKIP COUNT [BS]\n"
             "       maint-fast-io [--scalar|--hardware] hash-list RUNS_FILE PATH COLUMN\n"
             "       maint-fast-io write-list RUNS_FILE PATH MIN_LBA MAX_LBA_EXCL");
    }
    return fflush(stdout) == EOF ? EXIT_FAILURE : EXIT_SUCCESS;
}
