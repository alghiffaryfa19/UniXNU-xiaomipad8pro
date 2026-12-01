#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Compute Clang's arm64e string discriminator using SipHash-2-4."""

import sys

# Constants of Clang's getPointerAuthStableSipHash ABI and SipHash-2-4.
KEY = bytes.fromhex('b5d4c9eb79104a796fec8b1b428781d4')
MASK = (1 << 64) - 1


def rotate(word, bits):
    return ((word << bits) | (word >> (64 - bits))) & MASK


def siphash24(key, data):
    k0, k1 = int.from_bytes(key[:8], 'little'), int.from_bytes(key[8:], 'little')
    state = [k0 ^ 0x736f6d6570736575, k1 ^ 0x646f72616e646f6d, k0 ^ 0x6c7967656e657261, k1 ^ 0x7465646279746573]
    full = len(data) & ~7
    blocks = [int.from_bytes(data[i:i + 8], 'little') for i in range(0, full, 8)]
    blocks.append(((len(data) & 0xff) << 56) | int.from_bytes(data[full:], 'little'))

    def rounds(count):
        for _ in range(count):
            for left, right, shift in ((0, 1, 13), (2, 3, 16), (0, 3, 21), (2, 1, 17)):
                state[left] = (state[left] + state[right]) & MASK
                state[right] = rotate(state[right], shift) ^ state[left]
                if shift in (13, 17):
                    state[left] = rotate(state[left], 32)

    for block in blocks:
        state[3] ^= block
        rounds(2)
        state[0] ^= block
    state[2] ^= 0xff
    rounds(4)
    return state[0] ^ state[1] ^ state[2] ^ state[3]


def discriminator(name):
    return 1 + siphash24(KEY, name.encode()) % 65535


if __name__ == '__main__':
    for name in sys.argv[1:]:
        print(f'{discriminator(name):#06x} {name}')
