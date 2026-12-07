#!/usr/bin/env python3
"""w11-combined-esp: write an ESP image onto the MOVED ESP (#37 `esp`, LUN 0 LBA 90139648, 1 GiB) from the maintenance RAM image.
tooling/persist/maint-session.py cannot do this: its esp-delta/esp-final are pinned to the pre-cutover ESP (common.ESP_FIRST =
71527424) and refuse this layout. This follows its rules with the tablet.sh subcommands (one per maint-shell line):

  esp-write.py install  --new NEW.img --new-sha SHA --expect-files STATE.json --backup-dir DIR --log FILE
  esp-write.py rollback --to BACKUP.img --to-sha SHA [--from-sha SHA ...] --log FILE

install: map (esp = sda37 at 721117184+2097152 sectors, LUN 0 unmounted, 4 KiB blocks) -> GPT head/tail = the cutover's final GPT ->
  BACKUP: the whole partition streamed to the host (tablet-side sha of sda37 and of LUN 0 at the LBA, host copy re-read: all equal)
  -> the backup's files must be the expected installed state (kernel.macho 710355fc, trust 0a282c4a, ADT ff21ff05, toml, every
  other file; an extra kernel.macho.adt.bak is allowed) -> only the MiB that differ from the backup are written (runs <= 64 MiB,
  each piece sha-checked after the download on the tablet) -> drop caches -> read-back of sda37 and of LUN 0 at the LBA = NEW ->
  GPT unchanged. A read-back mismatch rolls the same runs back from the backup and reads that back.
rollback: the tablet's ESP now (must be one of --from-sha, default: anything) -> the differing MiB of --to -> read-back = --to-sha.
PIANO_MAINT_SHELL: the maint-shell stand-in (default tooling/native/maint-shell.py; the rehearsal uses fake-shell.py).
"""
import argparse, hashlib, json, os, subprocess, sys, tempfile, time
from pathlib import Path

W = Path(__file__).resolve().parents[2]
# Also support importlib loading by esp-write-pad1.py from any working directory.
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(W / 'tooling/persist'))
from installer_paths import configured_gpt_dir  # noqa: E402
from pad_esp_transfer import Server, Stop  # noqa: E402
import common  # noqa: E402

SHELL = Path(os.environ.get('PIANO_MAINT_SHELL', W / 'tooling/native/maint-shell.py'))
TABLET_SH = W / 'tooling/persist/tablet.sh'
FAST_IO = Path(os.environ.get('PIANO_FAST_IO', W / 'out/persist/maint-fast-io'))
# Compatibility for rehearsal harnesses that pin the writer to their fixture kit.
GPT_DIR = None
B, MiB = 4096, 1 << 20
ESP_LBA, ESP_BLOCKS, ESP_NODE = 90139648, 262144, 'sda37'
LUN_BLOCKS = 124552192
LOG = None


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
    r = subprocess.run([sys.executable, str(SHELL), cmd, str(timeout)], capture_output=True, text=True, timeout=timeout + 60)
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


def push_tools(srv):
    srv.files['tablet.sh'] = TABLET_SH
    ms(f'. /etc/piano-network && mkdir -p /run/pp && wget -q -O /run/pp/tablet.sh http://$PIANO_HOST_IP:{srv.port}/tablet.sh && chmod +x /run/pp/tablet.sh', 60)
    need(kv(tsh('file-sha', 'tablet.sh'), 'sha256') == fsha(TABLET_SH), f'tablet.sh on the tablet = {fsha(TABLET_SH)[:16]}')
    if FAST_IO.is_file():
        srv.files['maint-fast-io'] = FAST_IO
        out = tsh('fetch', 'maint-fast-io', fsha(FAST_IO), srv.port, timeout=60)
        need(kv(out, 'sha256') == fsha(FAST_IO), 'maint-fast-io fetched (hardware SHA-256 read-backs)')
        ms('chmod +x /run/pp/maint-fast-io', 10)


def gpt_dir():
    try:
        path = GPT_DIR if GPT_DIR is not None else configured_gpt_dir(W)
    except ValueError as error:
        raise Stop(str(error)) from None
    missing = [path / f'final-gpt-{part}.bin' for part in ('head', 'tail') if not (path / f'final-gpt-{part}.bin').is_file()]
    if missing:
        raise Stop(f'GPT directory {path} is missing {", ".join(str(item) for item in missing)}; '
                   'set PIANO_GPT_DIR to the cutover final GPT kit')
    return path


def check_layout():
    gpt = gpt_dir()
    m = tsh('map')
    need(kv(m, 'lun0') == 'sda' and kv(m, 'lun0_block_size') == str(B) and kv(m, 'lun0_bytes') == str(LUN_BLOCKS * B),
         'LUN 0 = sda, 4 KiB blocks, 124552192 blocks')
    need(kv(m, 'mounted') == '0', 'nothing of /dev/sd* mounted')
    need(kv(m, 'esp') == f'{ESP_NODE} {ESP_LBA * 8} {ESP_BLOCKS * 8}', f'esp = {ESP_NODE} at LBA {ESP_LBA}, 1 GiB ({kv(m, "esp")})')
    need(kv(m, 'macos_data') == f'sda36 {90401792 * 8} {(124552186 - 90401792 + 1) * 8}', f'macos_data where the cutover put it ({kv(m, "macos_data")})')
    head, tail = fsha(gpt / 'final-gpt-head.bin'), fsha(gpt / 'final-gpt-tail.bin')
    need(kv(tsh('hash', 'sda', 0, 6, B), 'sha256') == head, f'GPT head = the cutover final {head[:16]}')
    need(kv(tsh('hash', 'sda', LUN_BLOCKS - 5, 5, B), 'sha256') == tail, f'GPT tail = the cutover final {tail[:16]}')
    return head, tail


def esp_now():
    a = kv(tsh('hash', ESP_NODE, 0, ESP_BLOCKS, B, timeout=600), 'sha256')
    b = kv(tsh('hash', 'sda', ESP_LBA, ESP_BLOCKS, B, timeout=600), 'sha256')
    need(a == b, f'ESP read through {ESP_NODE} = through LUN 0 at LBA {ESP_LBA} ({a[:16]})')
    return a


def runs_between(old, new):
    runs = []
    with open(old, 'rb') as x, open(new, 'rb') as y:
        for i in range(ESP_BLOCKS * B // MiB):
            a, b = x.read(MiB), y.read(MiB)
            if len(a) != MiB or len(b) != MiB:
                raise Stop('ESP image shorter than 1 GiB')
            if a != b:
                if not runs or i != runs[-1][0] + runs[-1][1] or runs[-1][1] == 64:
                    runs.append([i, 0])
                runs[-1][1] += 1
    return runs


def write_runs(srv, src, runs, tag, on_first_write=None):
    with tempfile.TemporaryDirectory(prefix='esp-piece-') as work, open(src, 'rb') as f:
        for index, (first, count) in enumerate(runs):
            f.seek(first * MiB)
            data = f.read(count * MiB)
            name = f'{tag}-{first}.bin'
            digest = hashlib.sha256(data).hexdigest()
            piece = Path(work) / name
            piece.write_bytes(data)
            srv.files[name] = piece
            out = tsh('fetch', name, digest, srv.port, timeout=300)
            need(kv(out, 'sha256') == digest, f'{name} ({count} MiB) on the tablet = {digest[:16]}')
            if index == 0:
                log('ESP_WRITE_STARTED')
                if on_first_write:
                    on_first_write()
            tsh('write', name, ESP_NODE, first, MiB, timeout=600)
            log(f'  write {name} -> /dev/{ESP_NODE} at MiB {first} ({count} MiB)')
            ms(f'rm -f /run/pp/{name}', 10)
            srv.files.pop(name, None)


def expect_files(img, state):
    fat = common.fat32_read(Path(img))
    need(not fat['problems'], f'backup is a clean FAT32 ({fat["problems"]})')
    got = {k: hashlib.sha256(v).hexdigest() for k, v in fat['files'].items()}
    want = state['files']
    allowed = set(state.get('allowed_extra', {}))
    extra = sorted(set(got) - set(want))
    missing = sorted(set(want) - set(got))
    wrong = sorted(k for k in want if k in got and got[k] != want[k])
    for k in extra:
        need(k in allowed and got[k] == state['allowed_extra'][k], f'extra file {k} {got[k][:16]} is an allowed one')
    need(not missing and not wrong, f'backup files = the expected installed state (missing {missing}, different {wrong})')
    return got


def install(a):
    new, new_sha = Path(a.new), a.new_sha
    need(new.stat().st_size == ESP_BLOCKS * B and fsha(new) == new_sha, f'new ESP {new.name} = {new_sha[:16]}, 1 GiB')
    state = json.loads(Path(a.expect_files).read_text())
    bdir = Path(a.backup_dir); bdir.mkdir(parents=True, exist_ok=True)
    backup = bdir / f'esp-before-{time.strftime("%Y%m%d-%H%M%S")}.img'
    with Server() as srv:
        push_tools(srv)
        head, tail = check_layout()
        now = esp_now()
        log(f'  info  tablet ESP now {now}')
        if now == new_sha:
            log('ALREADY: the tablet ESP is the new image; nothing written'); return 0
        length = ESP_BLOCKS * B
        got, size = srv.receive(backup, lambda port: tsh('send', ESP_NODE, 0, ESP_BLOCKS, B, port, timeout=900))
        need(size == length, f'received {size} bytes of {length}')
        need(got == now, f'backup received = tablet sha ({got[:16]})')
        need(fsha(backup) == now, f'backup re-read from disk = tablet sha ({backup})')
        (backup.with_suffix('.sha256')).write_text(f'{now}  {backup.name}\n')
        files = expect_files(backup, state)
        log(f'  info  backup {backup} files {len(files)}')
        runs = runs_between(backup, new)
        total = sum(c for _, c in runs)
        log(f'  info  {total} MiB differ in {len(runs)} runs: {runs}')
        need(0 < total <= 1024, 'a delta to write')
        write_started = False

        def begin_write():
            nonlocal write_started
            write_started = True

        try:
            write_runs(srv, new, runs, 'new', begin_write)
            tsh('drop-caches')
            back = esp_now()
            need(back == new_sha, f'READ-BACK: tablet ESP = new {new_sha[:16]} (got {back[:16]})')
            need(kv(tsh('hash', 'sda', 0, 6, B), 'sha256') == head and kv(tsh('hash', 'sda', LUN_BLOCKS - 5, 5, B), 'sha256') == tail,
                 'GPT head/tail unchanged after the write')
        except Stop as e:
            if not write_started:
                raise
            log(f'WRITE FAILED ({e}): rolling the same runs back from the backup')
            try:
                write_runs(srv, backup, [list(x) for x in runs], 'back')
                tsh('drop-caches')
                r = esp_now()
                need(r == now, f'ROLLBACK READ-BACK: tablet ESP = the backup {now[:16]} (got {r[:16]})')
            except Stop as e2:
                log(f'STOP: AUTOMATIC ROLLBACK FAILED ({e2}): unknown ESP state; backup {backup} sha {now}')
                return 4
            log('ROLLED BACK: the tablet ESP is the backup again'); return 3
    log(f'ESP_WRITE_OK new={new_sha} backup={backup} backup_sha={now}')
    return 0


def rollback(a):
    to = Path(a.to)
    need(to.stat().st_size == ESP_BLOCKS * B and fsha(to) == a.to_sha, f'rollback image {to.name} = {a.to_sha[:16]}')
    with Server() as srv:
        push_tools(srv)
        check_layout()
        now = esp_now()
        if now == a.to_sha:
            log('ALREADY: the tablet ESP is the rollback image'); return 0
        if a.from_sha:
            need(now in a.from_sha, f'tablet ESP {now[:16]} is one of the expected states {[x[:16] for x in a.from_sha]}')
        if a.from_image:
            src = Path(a.from_image); need(fsha(src) == now, f'{src.name} = the tablet ESP now')
            runs = runs_between(src, to)
        else:
            runs = [[i, min(64, 1024 - i)] for i in range(0, 1024, 64)]   # unknown current bytes: the whole partition
        log(f'  info  rollback writes {sum(c for _, c in runs)} MiB in {len(runs)} runs')
        write_runs(srv, to, runs, 'rb')
        tsh('drop-caches')
        back = esp_now()
        need(back == a.to_sha, f'ROLLBACK READ-BACK = {a.to_sha[:16]} (got {back[:16]})')
    log(f'ESP_ROLLBACK_OK {a.to_sha}')
    return 0


def main():
    global LOG
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest='cmd', required=True)
    i = sub.add_parser('install'); i.add_argument('--new', required=True); i.add_argument('--new-sha', required=True)
    i.add_argument('--expect-files', required=True); i.add_argument('--backup-dir', required=True); i.add_argument('--log')
    r = sub.add_parser('rollback'); r.add_argument('--to', required=True); r.add_argument('--to-sha', required=True)
    r.add_argument('--from-sha', action='append', default=[]); r.add_argument('--from-image'); r.add_argument('--log')
    a = p.parse_args()
    LOG = a.log
    log('ESP_PREWRITE')
    try:
        return install(a) if a.cmd == 'install' else rollback(a)
    except Stop as e:
        log(f'STOP: {e}')
        return 1


if __name__ == '__main__':
    sys.exit(main())
