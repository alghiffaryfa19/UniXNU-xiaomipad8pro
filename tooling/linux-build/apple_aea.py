#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 yzddMr6 (adapted; original of this file: yzddmr6/onepluspad-2pro-macos
# tools/apple_aea.py, GPL-2.0-only, from GunyahVM's macOS input code src/gunyahvm/macos_aea.py; the
# format and the key derivation follow blacktop/ipsw pkg/aea (MIT), reimplemented).
# Piano adaptation: the cryptography import is lazy, so metadata inspection runs on hosts without it,
# and a UDIF (.dmg) reader inspects the KDK without macOS hdiutil/xip/aa.
"""Decrypt an Apple Encrypted Archive (profile 1) of an official IPSW, on any host, and inspect Apple
containers without macOS tools.

The archive key is wrapped for Apple's published FCS key (HPKE, RFC 9180,
DHKEM(P-256, HKDF-SHA256)/HKDF-SHA256/AES-256-GCM). The FCS key is fetched
from the Apple URL named in the archive's own metadata (or read from a file
saved by an earlier run). Every root header, cluster header and segment is
authenticated before it is used; LZFSE segments are decoded by liblzfse.

    tooling/linux-build/apple_aea.py metadata FILE.aea   inspect the archive metadata
    tooling/linux-build/apple_aea.py dmg FILE.dmg        inspect a UDIF disk image (KDK .dmg)
    tooling/linux-build/apple_aea.py decrypt SRC TARGET [--fcs-pem FILE] [--offset N]
"""

import argparse
import base64
import ctypes
import ctypes.util
import hashlib
import hmac
import json
import os
import plistlib
import struct
import threading
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

PROFILE_SYMMETRIC = 1
CHECKSUM_BYTES = {0: 0, 1: 8, 2: 32}
ZERO_BLOCK = 64 * 1024


class Invalid(ValueError):
    pass


def official(url):
    """Apple inputs come from Apple over HTTPS, nothing else."""
    parsed = urllib.parse.urlsplit(url)
    host = parsed.hostname or ""
    if (parsed.scheme != "https" or parsed.username or parsed.password
            or parsed.port not in (None, 443)
            or not (host in ("apple.com", "cdn-apple.com") or host.endswith(".apple.com")
                    or host.endswith(".cdn-apple.com"))):
        raise Invalid(f"not an Apple HTTPS URL: {url}")
    return url


class AppleRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        official(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def _extract(salt, ikm):
    return hmac.new(salt, ikm, hashlib.sha256).digest()


def _expand(prk, info, length):
    out, block, counter = b"", b"", 1
    while len(out) < length:
        block = hmac.new(prk, block + info + bytes([counter]), hashlib.sha256).digest()
        out += block
        counter += 1
    return out[:length]


def _hkdf(ikm, salt, info, length):
    return _expand(_extract(salt or b"", ikm), info, length)


_KEM = b"KEM" + struct.pack(">H", 0x10)
_SUITE = b"HPKE" + struct.pack(">HHH", 0x10, 1, 2)


def _labeled_extract(suite, salt, label, ikm):
    return _extract(salt, b"HPKE-v1" + suite + label + ikm)


def _labeled_expand(suite, prk, label, info, length):
    return _expand(prk, struct.pack(">H", length) + b"HPKE-v1" + suite + label + info, length)


def hpke_open(private_key, enc, ciphertext):
    """RFC 9180 base mode, empty info and AAD, first message."""
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    ephemeral = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), enc)
    shared_dh = private_key.exchange(ec.ECDH(), ephemeral)
    recipient = private_key.public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    shared = _labeled_expand(_KEM, _labeled_extract(_KEM, b"", b"eae_prk", shared_dh),
                             b"shared_secret", enc + recipient, 32)
    context = (b"\0" + _labeled_extract(_SUITE, b"", b"psk_id_hash", b"")
               + _labeled_extract(_SUITE, b"", b"info_hash", b""))
    secret = _labeled_extract(_SUITE, shared, b"secret", b"")
    key = _labeled_expand(_SUITE, secret, b"key", context, 32)
    nonce = _labeled_expand(_SUITE, secret, b"base_nonce", context, 12)
    return AESGCM(key).decrypt(nonce, ciphertext, b"")


def _ctr(key, iv, data):
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    return Cipher(algorithms.AES(key[:32]), modes.CTR(iv)).decryptor().update(data)


def _mac(key, data, salt=b""):
    mac = hmac.new(key, salt, hashlib.sha256)
    mac.update(data)
    mac.update(struct.pack("<Q", len(salt)))
    return mac.digest()


class _Lzfse:
    def __init__(self):
        name = ctypes.util.find_library("lzfse") or "liblzfse.so.1"
        try:
            lib = ctypes.CDLL(name)
        except OSError as exc:
            raise Invalid("liblzfse is not installed (Debian/Ubuntu: liblzfse1)") from exc
        self.decode = lib.lzfse_decode_buffer
        self.decode.restype = ctypes.c_size_t
        self.decode.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p,
                                ctypes.c_size_t, ctypes.c_void_p]
        self.scratch_size = lib.lzfse_decode_scratch_size
        self.scratch_size.restype = ctypes.c_size_t
        self.local = threading.local()

    def __call__(self, data, size):
        local = self.local
        if getattr(local, "out", None) is None or len(local.out) < size + 1:
            local.out = ctypes.create_string_buffer(size + 1)
            local.scratch = ctypes.create_string_buffer(self.scratch_size())
        n = self.decode(local.out, size + 1, data, len(data), local.scratch)
        if n != size:
            raise Invalid(f"LZFSE segment decoded to {n} bytes, expected {size}")
        return local.out.raw[:size]


def metadata(path):
    with open(path, "rb") as stream:
        magic, profile, size = struct.unpack("<4sII", stream.read(12))
        if magic != b"AEA1":
            raise Invalid("not an Apple Encrypted Archive")
        if size > 1 << 20:
            raise Invalid("AEA metadata too large")
        auth = stream.read(size)
    values, at = {}, 0
    while at < len(auth):
        (length,) = struct.unpack_from("<I", auth, at)
        if length < 5 or at + length > len(auth):
            raise Invalid("invalid AEA metadata entry")
        key, sep, value = auth[at + 4:at + length].partition(b"\0")
        if not sep:
            raise Invalid("invalid AEA metadata entry")
        values[key.decode()] = value
        at += length
    return profile, auth, values


def fcs_key_pem(values, opener=None):
    """The PEM of the FCS private key the archive's metadata names (fetched from Apple)."""
    url = official(values["com.apple.wkms.fcs-key-url"].decode())
    opener = opener or urllib.request.build_opener(AppleRedirect()).open
    with opener(urllib.request.Request(url, headers={"Accept-Encoding": "identity"}),
                timeout=60) as reply:
        official(reply.geturl())
        return reply.read(1 << 16)


def archive_key(values, pem):
    """Unwrap the archive key with the FCS private key."""
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    key = serialization.load_pem_private_key(pem, None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or key.curve.name != "secp256r1":
        raise Invalid("unexpected FCS key type")
    response = json.loads(values["com.apple.wkms.fcs-response"])
    return hpke_open(key, base64.b64decode(response["enc-request"]),
                     base64.b64decode(response["wrapped-key"]))


def _zero(out, at, length):
    """Zero a window of the output (hole-punching where the OS supports it, else writing zeros): a
    reused output file must never keep stale bytes under an all-zero plaintext block."""
    if hasattr(os, "FALLOC_FL_PUNCH_HOLE"):
        try:
            os.fallocate(out.fileno(), os.FALLOC_FL_PUNCH_HOLE | os.FALLOC_FL_KEEP_SIZE, at, length)
            return
        except OSError:
            pass
    out.seek(at)
    out.write(b"\0" * length)


def _window_digest(out, offset, size):
    """The digest of the actually written file window, read back from TARGET: a stale byte or a skipped
    block can never yield a "correct" digest over corrupted output."""
    digest = hashlib.sha256()
    out.seek(offset)
    remaining = size
    while remaining:
        want = min(1 << 20, remaining)
        chunk = out.read(want)
        if len(chunk) != want:
            raise Invalid("AEA output window readback is short")
        digest.update(chunk)
        remaining -= want
    return digest


def _open_output(target):
    """The output fd: read-write (O_WRONLY would break the digest readback with EBADF), no truncation,
    so a sparse file can receive the payload in a window."""
    return os.fdopen(os.open(target, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o644), "r+b")


def decrypt(source, target, key, offset=0, progress=None, workers=None):
    """Write the plain archive into TARGET at OFFSET; return (size, sha256 of the written window).

    TARGET is opened without truncation, so a sparse file can receive the
    payload in a window. All-zero blocks are explicitly zeroed (hole-punched
    where supported), so a reused window never keeps stale bytes. The
    returned digest is read back from TARGET after the writes land.
    """
    profile, auth, values = metadata(source)
    if profile & 0xFFFFFF != PROFILE_SYMMETRIC:
        raise Invalid("unsupported AEA profile")
    lzfse = _Lzfse()
    total_in = os.path.getsize(source)
    workers = workers or min(4, os.cpu_count() or 1)
    with open(source, "rb") as stream, _open_output(target) as out:
        stream.seek(12 + len(auth))
        salt = stream.read(32)
        main = _hkdf(key, salt, b"AEA_AMK" + struct.pack("<I", profile), 32)
        root_mac, root_data, cluster_mac = stream.read(32), stream.read(48), stream.read(32)
        rk = _hkdf(main, b"", b"AEA_RHEK", 80)
        mac = hmac.new(rk[:32], cluster_mac, hashlib.sha256)
        mac.update(auth)
        mac.update(root_data)
        mac.update(struct.pack("<Q", 32 + len(auth)))
        if not hmac.compare_digest(mac.digest(), root_mac):
            raise Invalid("AEA root header authentication failed (wrong key?)")
        root = _ctr(rk[32:64], rk[64:80], root_data)
        size, encrypted, segment, per_cluster, compression, checksum = struct.unpack_from("<QQIIBB", root)
        if encrypted != total_in:
            raise Invalid("AEA archive is incomplete")
        if checksum not in CHECKSUM_BYTES or compression not in b"-e" or not 0 < segment <= 1 << 28 \
                or not 0 < per_cluster <= 1 << 18:
            raise Invalid("unsupported AEA layout")
        entry = 8 + CHECKSUM_BYTES[checksum]

        def segment_job(prk, index, data, plain_size, expected_mac, expected_sum):
            k = _expand(prk, b"AEA_SK" + struct.pack("<I", index), 80)
            if not hmac.compare_digest(_mac(k[:32], data), expected_mac):
                raise Invalid(f"AEA segment {index} authentication failed")
            plain = _ctr(k[32:64], k[64:80], data)
            if len(data) != plain_size:
                if compression != ord("e"):
                    raise Invalid("AEA segment compression mismatch")
                plain = lzfse(plain, plain_size)
            if checksum == 2 and hashlib.sha256(plain).digest() != expected_sum:
                raise Invalid(f"AEA segment {index} checksum mismatch")
            return plain

        done = 0
        with ThreadPoolExecutor(workers) as pool:
            cluster = 0
            while done < size:
                ck = _hkdf(main, b"", b"AEA_CK" + struct.pack("<I", cluster), 32)
                material = _hkdf(ck, b"", b"AEA_CHEK", 80)
                headers = stream.read(entry * per_cluster)
                macs = stream.read(32 + 32 * per_cluster)
                if len(macs) != 32 + 32 * per_cluster:
                    raise Invalid("truncated AEA cluster")
                if not hmac.compare_digest(_mac(material[:32], headers, macs), cluster_mac):
                    raise Invalid(f"AEA cluster {cluster} authentication failed")
                cluster_mac = macs[:32]
                headers = _ctr(material[32:64], material[64:80], headers)
                prk = _extract(b"", ck)
                jobs, queued = [], done
                for index in range(per_cluster):
                    plain_size, packed = struct.unpack_from("<II", headers, index * entry)
                    expected = min(segment, size - queued)
                    if plain_size != expected:
                        raise Invalid("AEA segment size mismatch")
                    if expected == 0:
                        if packed:
                            raise Invalid("nonempty unused AEA segment")
                        continue
                    if not 0 < packed <= segment:
                        raise Invalid("invalid AEA segment size")
                    data = stream.read(packed)
                    if len(data) != packed:
                        raise Invalid("truncated AEA segment")
                    checksum_bytes = headers[index * entry + 8:(index + 1) * entry]
                    future = pool.submit(segment_job, prk, index, data, plain_size,
                                         macs[32 + 32 * index:64 + 32 * index], checksum_bytes)
                    jobs.append((future, plain_size))
                    queued += plain_size
                    # Bound memory to a few segments per worker.
                    if len(jobs) >= workers * 2:
                        done = _drain(jobs[:1], out, offset, done)
                        jobs = jobs[1:]
                done = _drain(jobs, out, offset, done)
                if progress:
                    progress(done, size)
                cluster += 1
            padding = stream.read()
            pad_key = _hkdf(main, b"", b"AEA_PAK", 80)
            if not hmac.compare_digest(hmac.new(pad_key[:32], padding, hashlib.sha256).digest(),
                                       cluster_mac):
                raise Invalid("AEA padding authentication failed")
        end = offset + size
        out.seek(0, os.SEEK_END)
        if out.tell() < end:
            out.truncate(end)
        out.flush()
        os.fsync(out.fileno())
        digest = _window_digest(out, offset, size)
    return size, digest.hexdigest()


def _drain(jobs, out, offset, done):
    """Write the segments' plaintext into the output window: nonzero blocks are written, all-zero
    blocks are explicitly zeroed (never skipped over stale bytes of a reused output file)."""
    for future, plain_size in jobs:
        plain = future.result()
        view = memoryview(plain)
        for at in range(0, len(plain), ZERO_BLOCK):
            end = min(at + ZERO_BLOCK, len(plain))
            if plain.count(0, at, end) != end - at:
                out.seek(offset + done + at)
                out.write(view[at:end])
            else:
                _zero(out, offset + done + at, end - at)
        done += plain_size
    return done


def koly(path):
    """Inspect a UDIF (.dmg) image without macOS hdiutil/xip/aa: the koly trailer at the end of the
    file, the data fork size, and the XML plist Apple embeds in the trailer (if present)."""
    size = os.path.getsize(path)
    if size < 512:
        raise Invalid("file too small to be a UDIF image")
    with open(path, "rb") as stream:
        stream.seek(size - 512)
        trailer = stream.read(512)
    if trailer[:4] != b"koly":
        raise Invalid("no koly trailer: not a UDIF disk image")
    version, header_size = struct.unpack_from("<II", trailer, 4)
    (data_fork_size,) = struct.unpack_from("<Q", trailer, 12)
    if header_size != 512 or version != 1:
        raise Invalid(f"unsupported UDIF trailer (version {version}, header {header_size})")
    info = dict(version=version, header_size=header_size, data_fork_size=data_fork_size)
    xml_at = trailer.find(b"<?xml")
    if xml_at >= 0:
        blob = trailer[xml_at:]
        end = blob.find(b"</plist>")
        if end >= 0:
            blob = blob[:end + len(b"</plist>")]
        try:
            plist = plistlib.loads(blob)
            info["plist"] = {k: v for k, v in plist.items()
                             if k in ("blk-size", "blk-cnt", "xml-off", "xml-len", "checksum-type",
                                      "checksum-size", "udif-xml-plist-off", "udif-xml-plist-len")}
        except Exception:
            info["plist_error"] = True
    return info


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("metadata", help="inspect an AEA archive's metadata")
    p.add_argument("file", type=Path)
    p = sub.add_parser("dmg", help="inspect a UDIF .dmg (KDK) without macOS tools")
    p.add_argument("file", type=Path)
    p = sub.add_parser("decrypt", help="decrypt an AEA archive")
    p.add_argument("source", type=Path)
    p.add_argument("target", type=Path)
    p.add_argument("--fcs-pem", type=Path, help="FCS private key saved by an earlier run")
    p.add_argument("--offset", type=int, default=0, help="write the payload at this offset (sparse window)")
    args = parser.parse_args()

    if args.command == "metadata":
        profile, auth, values = metadata(args.file)
        summary = {k: (len(v) if k in ("com.apple.wkms.fcs-response", "com.apple.Private-Funcs") else
                       v.decode(errors="replace")) for k, v in values.items()}
        print(json.dumps(dict(profile=profile, metadata_size=len(auth), values=summary), indent=2))
    elif args.command == "dmg":
        info = koly(args.file)
        info["sha256"] = hashlib.file_digest(open(args.file, "rb"), "sha256").hexdigest()
        print(json.dumps(info, indent=2))
    else:
        _, _, values = metadata(args.source)
        if args.fcs_pem:
            pem = args.fcs_pem.read_bytes()
        else:
            pem = fcs_key_pem(values)
        size, sha = decrypt(args.source, args.target, archive_key(values, pem), offset=args.offset)
        print(f"{args.target}: {size} bytes, sha256 {sha}")


if __name__ == "__main__":
    main()

