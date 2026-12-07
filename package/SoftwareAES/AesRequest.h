// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

struct IOAESIV { unsigned char bytes[16]; };
struct IOAESKeyData {
  uint32_t bits;
  unsigned char bytes[32];
  uint32_t selector;
};

namespace softwareaes {

constexpr size_t kBlockBytes = sizeof(IOAESIV);
constexpr size_t kBufferBytes = 4096;

inline bool validShape(uint64_t bytes, const IOAESIV *iv, const IOAESKeyData *key)
{
  if (!iv || !key || uintptr_t(key) % alignof(IOAESKeyData) || !bytes || bytes % kBlockBytes) return false;
  return key->bits == 128 || key->bits == 192 || key->bits == 256;
}

constexpr bool fits(uint64_t length, uint64_t offset, uint64_t bytes)
{
  return offset <= length && bytes <= length - offset;
}

// Exact in-place operation is supported. A shifted output can overwrite unread input in a later chunk.
constexpr bool disjointOrInPlace(uint64_t input, uint64_t output, uint64_t bytes)
{
  if (input == output) return true;
  const uint64_t distance = input < output ? output - input : input - output;
  return distance >= bytes;
}

constexpr bool validRawRanges(uintptr_t input, uintptr_t output, uint64_t bytes)
{
  return input && output && fits(UINTPTR_MAX, input, bytes) && fits(UINTPTR_MAX, output, bytes) &&
         disjointOrInPlace(input, output, bytes);
}

template <class Read, class Write, class Cipher>
bool transform(uint64_t bytes, unsigned char *buffer, unsigned char *chaining, Read read, Write write, Cipher cipher)
{
  for (uint64_t done = 0; done < bytes;) {
    const size_t count = bytes - done > kBufferBytes ? kBufferBytes : size_t(bytes - done);
    if (read(done, buffer, count) != count || cipher(buffer, count, chaining) ||
        write(done, buffer, count) != count) return false;
    done += count;
  }
  return true;
}

}  // namespace softwareaes
