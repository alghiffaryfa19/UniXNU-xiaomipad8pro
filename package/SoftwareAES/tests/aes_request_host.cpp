// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer aes_request_host.cpp -o /tmp/aes_request_host && /tmp/aes_request_host
#include "../AesRequest.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace softwareaes;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "AES request line %d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

static void testShape()
{
  IOAESIV iv = {};
  IOAESKeyData key = {};
  for (const uint32_t bits : {0u, 127u, 128u, 129u, 191u, 192u, 193u, 255u, 256u, 257u, UINT32_MAX}) {
    key.bits = bits;
    CHECK(validShape(16, &iv, &key) == (bits == 128 || bits == 192 || bits == 256));
  }
  key.bits = 128;
  CHECK(!validShape(16, nullptr, &key) && !validShape(16, &iv, nullptr));
  alignas(IOAESKeyData) unsigned char unaligned[sizeof key + 1] = {};
  CHECK(!validShape(16, &iv, reinterpret_cast<const IOAESKeyData *>(unaligned + 1)));
  for (uint64_t n = 0; n < 64; ++n) CHECK(validShape(n, &iv, &key) == (n && !(n % 16)));
  CHECK(!validShape(UINT64_MAX, &iv, &key));
  CHECK(!fits(16, 17, 16) && !fits(UINT64_MAX, UINT64_MAX - 15, 16));
  CHECK(fits(UINT64_MAX, UINT64_MAX - 16, 16));
  CHECK(!validRawRanges(0, 0x40, 16) && !validRawRanges(0x40, 0, 16));
  CHECK(validRawRanges(0x41, 0x41, 16) && validRawRanges(0x41, 0x51, 16));
  CHECK(!validRawRanges(0x41, 0x50, 16) && !validRawRanges(0x50, 0x41, 16));
  CHECK(!validRawRanges(UINTPTR_MAX - 15, 0x40, 16) && !validRawRanges(0x40, UINTPTR_MAX - 15, 16));
  CHECK(validRawRanges(UINTPTR_MAX - 16, 0x40, 16));
}

static void testTransform()
{
  constexpr size_t bytes = 2 * kBufferBytes + kBlockBytes;
  enum Failure { none, readShort, cipherFailed, writeShort };
  for (Failure failure : {none, readShort, cipherFailed, writeShort}) {
    std::array<unsigned char, bytes + 2> data;
    data.fill(0x21);
    std::array<unsigned char, kBufferBytes> scratch = {};
    unsigned char iv[kBlockBytes] = {};
    unsigned reads = 0, writes = 0, calls = 0;
    CHECK(transform(bytes, scratch.data(), iv,
        [&](uint64_t off, unsigned char *buf, size_t n) {
          CHECK(off == reads++ * kBufferBytes && n == (off == 2 * kBufferBytes ? kBlockBytes : kBufferBytes));
          if (off && failure == readShort) return n - 1;
          memcpy(buf, data.data() + off + 1, n);
          return n;
        },
        [&](uint64_t off, const unsigned char *buf, size_t n) {
          ++writes;
          if (off && failure == writeShort) return n - 1;
          memcpy(data.data() + off + 1, buf, n);
          return n;
        },
        [&](unsigned char *buf, size_t n, unsigned char *chain) {
          CHECK(chain[0] == calls && buf[n - 1] == 0x21 && n % kBlockBytes == 0);
          ++calls;
          if (calls == 2 && failure == cipherFailed) return 1;
          chain[0] = static_cast<unsigned char>(calls);
          memset(buf, chain[0], n);
          return 0;
        }) == (failure == none));
    CHECK(data.front() == 0x21 && data.back() == 0x21 && data[1] == 1 && data[kBufferBytes] == 1);
    if (failure == none) {
      CHECK(reads == 3 && calls == 3 && writes == 3 && iv[0] == 3 && data[bytes] == 3);
    } else {
      CHECK(reads == 2 && calls == (failure == readShort ? 1u : 2u) && writes == (failure == writeShort ? 2u : 1u));
      CHECK(data[kBufferBytes + 1] == 0x21 && data[bytes] == 0x21);
    }
  }
}

int main()
{
  testShape();
  testTransform();
  std::puts("SoftwareAES host tests: request validation and chunk failure handling passed");
}
