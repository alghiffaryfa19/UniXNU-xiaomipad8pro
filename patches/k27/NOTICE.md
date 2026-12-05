# k27 third-party patch notices

These k27 deltas adapt the listed revisions of [UniXNU](https://github.com/UniXNU/UniXNU).
Existing XNU source retains its Apple Public Source License headers. Files
introduced by an upstream patch retain their file-level license notices.

Patch 0101 adapts the idle CPU selector and validates SM8750 affinities from UniXNU-sheng `875bfbd3879d6118604339f5394d71c5fa52e22d`, `patches/xnu-12377/sheng-edge-prime-cpu.patch` (BSD-2-Clause-Patent).

Copyright (c) 2026, UniXNU contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

## Source revisions

- 0120 Cap duplicate host VM statistics diagnostics. UniXNU [`c5e4924`](https://github.com/UniXNU/UniXNU/commit/c5e492463fcd11ed65cd4cc6800e219af85ab94b).
- 0121 Bound pmap removal batches. UniXNU [`1a28bc3`](https://github.com/UniXNU/UniXNU/commit/1a28bc300f918c8cc6888cd72e825bb2d6be659b).
- 0122 Use macOS pageout balance under jetsam. UniXNU [`5c6e178`](https://github.com/UniXNU/UniXNU/commit/5c6e17802241096708dcceb6781320294b479750).
- 0123 Scale macOS free-page caps for 4 KiB pages. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd), [`9f99f14`](https://github.com/UniXNU/UniXNU/commit/9f99f1450f8afa37ba3beab0c02a8b3b21628b64).
- 0124 Add a bounded in-core idle compressor. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd), [`9f99f14`](https://github.com/UniXNU/UniXNU/commit/9f99f1450f8afa37ba3beab0c02a8b3b21628b64).
- 0125 Qualify the PIPT I-cache fast path on every CPU. UniXNU [`06e5e42`](https://github.com/UniXNU/UniXNU/commit/06e5e42eb704cb53c72668173b0d83ea636bb691).
- 0126 Decode architectural CCIDX cache geometry. UniXNU [`1a28bc3`](https://github.com/UniXNU/UniXNU/commit/1a28bc300f918c8cc6888cd72e825bb2d6be659b).
- 0127 Warn on clean transitions before the inactive memory limit. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd).
- 0128 Keep sealed submaps nested on plain protection no-ops. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd).
- 0129 Warn system processes entering the stuck aging band. UniXNU [`06e5e42`](https://github.com/UniXNU/UniXNU/commit/06e5e42eb704cb53c72668173b0d83ea636bb691).
