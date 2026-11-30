#!/usr/bin/env python3
"""The pad2 ESP writer, de-pinned to the unit profile (LAYOUT.md R7 / M7): the daily ESP delta-write flow of the 20261129
combined-update kit's esp-write.py, with every number from the unit layout profile and the build records instead of that
kit's hard-coded pins (worktree paths, ESP sda37 at LBA 90139648, 1 GiB, pad1's LUN 0, the cutover GPT bins).

  esp-write-pad2.py install  --new NEW.img --profile P.json [--new-sha SHA] [--expect-record REC.json]
                             [--backup-dir DIR] [--gpt-record OUT/gpt.json] [--log FILE]
  esp-write-pad2.py rollback --to BACKUP.img --to-sha SHA --profile P.json [--from-sha SHA ...] [--from-image IMG]
                             [--gpt-record OUT/gpt.json] [--log FILE]

install: map (LUN 0 = sda, 4 KiB, the profile's block count, nothing mounted; esp at the profile's LBA and size through its
own node and through LUN 0; both GPT copies = --gpt-record's pins, i.e. the new tables the gpt stage wrote) -> the ESP now
(dual read) -> BACKUP: the whole partition streamed to the host, tablet-side sha = received = re-read -> its files must be the
expected installed state (--expect-record, default the ledger installed.json's record; 'private' entries must exist) -> only
the MiB that differ from the backup are written (runs <= 64 MiB, each piece sha-checked on the tablet after the download)
-> drop caches -> dual read-back = NEW, GPT unchanged. A read-back mismatch rolls the same runs back from the backup and
reads that back; if THAT fails the state is unknown (rc 4): stay in maintenance.
rollback: the tablet's ESP now (one of --from-sha, or --from-image's sha) -> the differing MiB of --to (else the whole
partition) -> read-back = --to-sha.

PIANO_MAINT_SHELL: the maint-shell stand-in (default tooling/native/maint-shell.py; the rehearsal uses a fake). Every tablet
line is one tooling/persist/tablet.sh subcommand served from this host, exactly as maint-session serves it.
"""
import argparse
import hashlib
import http.server
import json
import os
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402
import unit_profile  # noqa: E402

SHELL = Path(os.environ.get('PIANO_MAINT_SHELL', common.DEVICE / 'tooling/native/maint-shell.py'))
TABLET_SH = common.DEVICE / 'tooling/persist/tablet.sh'
B, MiB = common.LBA, 1 << 20
PORT = int(os.environ.get('PIANO_ESP_PORT', '8093'))
LOG = None


class Stop(Exception):
    pass


def log(msg):
    line = f'{time.strftime("%H:%M:%S")} {msg}'
    print(line, flush=True)
    if LOG:
        with open(LOG, 'a') as f:
            f.write(line + '\n')


def need(ok, what):
    log(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        raise Stop(what)


def fsha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(8 * MiB):
            h.update(chunk)
    return h.hexdigest()


def ms(cmd, timeout=120):
    r = subprocess.run([sys.executable, str(SHELL), cmd, str(timeout)], capture_output=True, text=True,
                       timeout=timeout + 60, env=dict(os.environ))
    out = r.stdout
    if r.returncode != 0 or 'error=' in out:
        raise Stop(f'maint shell rc={r.returncode}: {cmd}\n{out[-2000:]}\n{r.stderr[-1000:]}')
    return out


def kv(out, key):
    for line in out.splitlines():
        line = line.strip()
        if line.startswith(key + '='):
            return line.split('=', 1)[1].strip()
        for tok in line.split():
            if tok.startswith(key + '='):
                return tok.split('=', 1)[1]
    raise Stop(f'no {key}= in {out[-500:]!r}')


def tsh(*args, timeout=120):
    return ms('sh /run/pp/tablet.sh ' + ' '.join(str(a) for a in args), timeout)


class Server:
    """GET /NAME from a dict; one TCP listener (port+1) receiving a `send` stream into a file."""
    def __init__(self):
        self.files = {}

    def __enter__(self):
        files = self.files

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'
            def log_message(self, *a): pass
            def do_GET(self):
                p = files.get(self.path.lstrip('/'))
                if p is None:
                    self.send_error(404); return
                data = p if isinstance(p, bytes) else None
                size = len(data) if data is not None else p.stat().st_size
                self.send_response(200)
                self.send_header('Content-Length', str(size)); self.send_header('Connection', 'close'); self.end_headers()
                if data is not None:
                    self.wfile.write(data); return
                with p.open('rb') as f:
                    while chunk := f.read(4 * MiB):
                        self.wfile.write(chunk)

        class S(socketserver.ThreadingTCPServer):
            allow_reuse_address = True
            daemon_threads = True
        self.httpd = S(('0.0.0.0', PORT), H)
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()
        return self

    def __exit__(self, *e):
        self.httpd.shutdown(); self.httpd.server_close()

    def receive(self, dest, start_cmd, length, timeout=900):
        """Listen on PORT+1, run start_cmd (the tablet's send), write exactly length bytes to dest; return the sha256."""
        ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        ls.bind(('0.0.0.0', PORT + 1)); ls.listen(1); ls.settimeout(timeout)
        result = {}

        def run():
            try:
                result['out'] = start_cmd()
            except Exception as e:  # noqa: BLE001
                result['err'] = e
        t = threading.Thread(target=run); t.start()
        h, n = hashlib.sha256(), 0
        try:
            c, _ = ls.accept(); c.settimeout(120)
            with open(dest, 'wb') as f:
                while True:
                    d = c.recv(4 * MiB)
                    if not d:
                        break
                    f.write(d); h.update(d); n += len(d)
                f.flush(); os.fsync(f.fileno())
            c.close()
        finally:
            ls.close(); t.join()
        if 'err' in result:
            raise Stop(f'send failed: {result["err"]}')
        need(n == length, f'received {n} bytes of {length}')
        return h.hexdigest()


def push_tools(srv):
    srv.files['tablet.sh'] = TABLET_SH
    ms(f'. /etc/piano-network && mkdir -p /run/pp && wget -q -O /run/pp/tablet.sh http://$PIANO_HOST_IP:{PORT}/tablet.sh '
       f'&& chmod +x /run/pp/tablet.sh', 60)
    need(kv(tsh('file-sha', 'tablet.sh'), 'sha256') == fsha(TABLET_SH), f'tablet.sh on the tablet = {fsha(TABLET_SH)[:16]}')


def check_layout(s, gpt_pins):
    """LUN 0 as the profile says it, and both GPT copies at the pinned (new) tables."""
    m = tsh('map')
    need(kv(m, 'lun0') == 'sda' and kv(m, 'lun0_block_size') == str(B) and
         kv(m, 'lun0_bytes') == str(s.lun0_bytes), f'LUN 0 = sda, 4 KiB blocks, {s.lun0_blocks} blocks')
    need(kv(m, 'mounted') == '0', 'nothing of /dev/sd* mounted')
    want_esp = f'sda{s.esp_number} {s.esp_first * 8} {s.esp_blocks * 8}'
    need(kv(m, 'esp') == want_esp, f'esp = {want_esp} ({kv(m, "esp")})')
    head = kv(tsh('hash', 'sda', 0, 6, B), 'sha256')
    tail = kv(tsh('hash', 'sda', s.tail_lba, 5, B), 'sha256')
    need((head, tail) == gpt_pins, f'GPT head/tail = the pinned tables ({gpt_pins[0][:16]}/{gpt_pins[1][:16]})')
    return head, tail


def esp_now(s):
    a = kv(tsh('hash', f'sda{s.esp_number}', 0, s.esp_blocks, B, timeout=900), 'sha256')
    b = kv(tsh('hash', 'sda', s.esp_first, s.esp_blocks, B, timeout=900), 'sha256')
    need(a == b, f'ESP read through sda{s.esp_number} = through LUN 0 at LBA {s.esp_first} ({a[:16]})')
    return a


def runs_between(old, new, blocks_mib):
    runs = []
    with open(old, 'rb') as x, open(new, 'rb') as y:
        for i in range(blocks_mib):
            a, b = x.read(MiB), y.read(MiB)
            if len(a) != MiB or len(b) != MiB:
                raise Stop('an ESP image ended early')
            if a != b:
                if not runs or i != runs[-1][0] + runs[-1][1] or runs[-1][1] == 64:
                    runs.append([i, 0])
                runs[-1][1] += 1
    return runs


def write_runs(srv, src, runs, tag, node):
    with tempfile.TemporaryDirectory(prefix='esp-piece-') as work, open(src, 'rb') as f:
        for first, count in runs:
            f.seek(first * MiB)
            data = f.read(count * MiB)
            name = f'{tag}-{first}.bin'
            digest = hashlib.sha256(data).hexdigest()
            piece = Path(work) / name
            piece.write_bytes(data)
            srv.files[name] = piece
            out = tsh('fetch', name, digest, PORT, timeout=300)
            need(kv(out, 'sha256') == digest, f'{name} ({count} MiB) on the tablet = {digest[:16]}')
            tsh('write', name, node, first, MiB, timeout=600)
            log(f'  write {name} -> /dev/{node} at MiB {first} ({count} MiB)')
            ms(f'rm -f /run/pp/{name}', 10)
            srv.files.pop(name, None)


def expect_files(img, state):
    """The ESP on the tablet is the state its record describes: every file hashes to the record's value ('private' entries
    must exist), nothing extra, nothing missing."""
    fat = common.fat32_read(Path(img))
    need(not fat['problems'], f'backup is a clean FAT32 ({fat["problems"]})')
    got = {k: hashlib.sha256(v).hexdigest() for k, v in fat['files'].items()}
    want = state['files']
    extra = sorted(set(got) - set(want))
    missing = sorted(set(want) - set(got))
    wrong = sorted(k for k in want if k in got and got[k] != want[k] and want[k] != 'private')
    need(not extra, f'no files beyond the record ({extra})')
    need(not missing and not wrong, f'backup files = the record (missing {missing}, different {wrong})')
    return got


def resolve_record(out, name_or_sha):
    """The build record of the ESP with this image name or sha256, from OUT (the ledger installed.json names the installed
    one); None when unknown."""
    if name_or_sha:
        path = out / (name_or_sha.removesuffix('.img') + '.json')
        if path.is_file():
            try:
                record = json.loads(path.read_text())
                if record.get('image'):
                    return record
            except ValueError:
                pass
    for path in sorted(out.glob('*.json')):
        if path.name == 'installed.json':
            continue
        try:
            record = json.loads(path.read_text())
        except ValueError:
            continue
        if isinstance(record, dict) and record.get('sha256') == name_or_sha and record.get('image'):
            return record
    return None


def gpt_pins_of(a, layout):
    if a.gpt_head and a.gpt_tail:
        return a.gpt_head.lower(), a.gpt_tail.lower()
    path = a.gpt_record or (a.out / 'gpt.json')
    if not Path(path).is_file():
        raise Stop(f'no GPT pins: give --gpt-record (the gpt stage\'s gpt.json, keys gpt-head.bin/gpt-tail.bin), '
                   f'or --gpt-head/--gpt-tail')
    record = json.loads(Path(path).read_text())
    try:
        return record['gpt-head.bin']['sha256'], record['gpt-tail.bin']['sha256']
    except (KeyError, TypeError) as exc:
        raise Stop(f'{path}: no gpt-head.bin/gpt-tail.bin sha256 pins ({exc})') from None


def install(a, layout):
    global LOG
    LOG = a.log
    out = Path(a.out)
    new = Path(a.new)
    new_sha = a.new_sha or fsha(new)
    gpt_pins = gpt_pins_of(a, layout)
    record = json.loads((new.with_suffix('.json')).read_text()) if new.with_suffix('.json').is_file() else None
    if record is None or record.get('sha256') != new_sha or record.get('image') != new.name:
        raise Stop(f'{new.name}: no build record beside it naming this image and sha256 ({new_sha[:16]})')
    need(new.stat().st_size == layout.esp_blocks * B, f'new ESP {new.name} = {layout.esp_blocks * B} bytes')
    window = record.get('ram_window')
    need(window is None or window <= common.OLD_DARWINBOOT_WINDOW_MAX or
         os.environ.get('PIANO_BOOT_FD_RAM_WINDOW') == '1',
         f'the ESP asks for a {(window or 0) >> 20} MiB RAM window: the selector on boot_a must take it first (the pair '
         'rule; PIANO_BOOT_FD_RAM_WINDOW=1 attests an FD with darwinboot/0001)')
    bdir = Path(a.backup_dir) if a.backup_dir else out / 'esp-backups'
    bdir.mkdir(parents=True, exist_ok=True)
    node = f'sda{layout.esp_number}'
    blocks_mib = layout.esp_blocks * B // MiB
    with Server() as srv:
        push_tools(srv)
        check_layout(layout, gpt_pins)
        now = esp_now(layout)
        log(f'  info  tablet ESP now {now}')
        if now == new_sha:
            log('ALREADY: the tablet ESP is the new image; nothing written')
            return 0
        current = resolve_record(out, now)
        expect = a.expect_record
        if expect:
            current = json.loads(Path(expect).read_text())
        if not current:
            raise Stop(f'the tablet ESP ({now[:16]}) matches no build record in {out}: give --expect-record')
        backup = bdir / f'esp-before-{time.strftime("%Y%m%d-%H%M%S")}.img'
        got = srv.receive(backup, lambda: tsh('send', node, 0, layout.esp_blocks, B, PORT + 1, timeout=1200),
                          layout.esp_blocks * B)
        need(got == now, f'backup received = tablet sha ({got[:16]})')
        need(fsha(backup) == now, f'backup re-read from disk = tablet sha ({backup})')
        (backup.with_suffix('.sha256')).write_text(f'{now}  {backup.name}\n')
        files = expect_files(backup, current)
        log(f'  info  backup {backup} files {len(files)} (expected state: {current["image"]})')
        runs = runs_between(backup, new, blocks_mib)
        total = sum(c for _, c in runs)
        log(f'  info  {total} MiB differ in {len(runs)} runs: {runs}')
        need(0 < total <= blocks_mib * 7 // 8, 'a delta to write (more means the base was not the installed ESP)')
        try:
            write_runs(srv, new, runs, 'new', node)
            tsh('drop-caches')
            back = esp_now(layout)
            need(back == new_sha, f'READ-BACK: tablet ESP = new {new_sha[:16]} (got {back[:16]})')
            head = kv(tsh('hash', 'sda', 0, 6, B), 'sha256')
            tail = kv(tsh('hash', 'sda', layout.tail_lba, 5, B), 'sha256')
            need((head, tail) == gpt_pins, 'GPT head/tail unchanged after the write')
        except Stop as e:
            log(f'WRITE FAILED ({e}): rolling the same runs back from the backup')
            try:
                write_runs(srv, backup, [list(x) for x in runs], 'back', node)
                tsh('drop-caches')
                r = esp_now(layout)
                need(r == now, f'ROLLBACK READ-BACK: tablet ESP = the backup {now[:16]} (got {r[:16]})')
            except Stop as e2:
                log(f'STOP: AUTOMATIC ROLLBACK FAILED ({e2}): unknown ESP state; backup {backup} sha {now}')
                return 4
            log('ROLLED BACK: the tablet ESP is the backup again')
            return 3
    log(f'ESP_WRITE_OK new={new_sha} backup={backup} backup_sha={now}')
    return 0


def rollback(a, layout):
    global LOG
    LOG = a.log
    gpt_pins = gpt_pins_of(a, layout)
    to = Path(a.to)
    to_sha = a.to_sha or fsha(to)
    need(to.stat().st_size == layout.esp_blocks * B, f'rollback image {to.name} = {layout.esp_blocks * B} bytes')
    node = f'sda{layout.esp_number}'
    blocks_mib = layout.esp_blocks * B // MiB
    with Server() as srv:
        push_tools(srv)
        check_layout(layout, gpt_pins)
        now = esp_now(layout)
        if now == to_sha:
            log('ALREADY: the tablet ESP is the rollback image')
            return 0
        if a.from_sha:
            need(now in [x.lower() for x in a.from_sha],
                 f'tablet ESP {now[:16]} is one of the expected states {[x[:16] for x in a.from_sha]}')
        if a.from_image:
            src = Path(a.from_image)
            need(fsha(src) == now, f'{src.name} = the tablet ESP now')
            runs = runs_between(src, to, blocks_mib)
        else:
            runs = [[i, min(64, blocks_mib - i)] for i in range(0, blocks_mib, 64)]   # unknown current bytes: the whole partition
        log(f'  info  rollback writes {sum(c for _, c in runs)} MiB in {len(runs)} runs')
        write_runs(srv, to, runs, 'rb', node)
        tsh('drop-caches')
        back = esp_now(layout)
        need(back == to_sha, f'ROLLBACK READ-BACK = {to_sha[:16]} (got {back[:16]})')
    log(f'ESP_ROLLBACK_OK {to_sha}')
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--profile', type=Path, required=True, help='the unit layout profile (unit_profile.py: the ESP geometry, '
                   'the LUN 0 size, the node numbers)')
    p.add_argument('--out', type=Path, default=common.DEVICE / 'out/persistent')
    p.add_argument('--gpt-record', type=Path, help='the gpt stage\'s gpt.json (gpt-head.bin/gpt-tail.bin sha pins); '
                   'default --out/gpt.json')
    p.add_argument('--gpt-head', help='the pinned primary GPT sha256 (instead of --gpt-record)')
    p.add_argument('--gpt-tail', help='the pinned backup GPT sha256 (instead of --gpt-record)')
    p.add_argument('--log')
    sub = p.add_subparsers(dest='cmd', required=True)
    i = sub.add_parser('install')
    i.add_argument('--new', required=True)
    i.add_argument('--new-sha')
    i.add_argument('--expect-record', help='the record whose files the tablet ESP must match (default: the record of the '
                   'sha the tablet shows, or installed.json\'s)')
    i.add_argument('--backup-dir')
    r = sub.add_parser('rollback')
    r.add_argument('--to', required=True)
    r.add_argument('--to-sha')
    r.add_argument('--from-sha', action='append', default=[])
    r.add_argument('--from-image')
    a = p.parse_args()
    if a.log:
        Path(a.log).parent.mkdir(parents=True, exist_ok=True)
    try:
        layout, source = unit_profile.resolve(a.profile, None)
        if layout.legacy:
            raise Stop(f'{a.profile}: the fixed pad1 layout never comes from a profile (pad1 uses maint-session esp-delta)')
        log(f'== esp-write-pad2 {a.cmd}: ESP sda{layout.esp_number} LBA {layout.esp_first}+{layout.esp_blocks} '
            f'(layout {layout.kind}, {source})')
        return install(a, layout) if a.cmd == 'install' else rollback(a, layout)
    except Stop as e:
        log(f'STOP: {e}')
        return 1


if __name__ == '__main__':
    sys.exit(main())
