"""Supply the installer's post-reboot live scanner with the replayed stage's real bytes and signatures."""
import hashlib
import shlex
from pathlib import Path
from types import SimpleNamespace

def verify(gate, unit, source_for, manifest, wanted, cache, log, stage_installer):
    def remote(cmd, logfile, timeout, **kwargs):
        shell=shlex.split(cmd)
        assert shell[:4]==['/bin/sh','-c',gate.LIVE_SCAN,'pad-userland-live']
        rows=[]
        for dest,archs in zip(shell[4::2],shell[5::2],strict=True):
            if dest == gate.STAGE_INSTALLER:
                assert archs == '-'
                sha = hashlib.sha256(stage_installer.read_bytes()).hexdigest()
                rows.append('\t'.join(('PIANO_LIVE', dest, '-', sha, '-')))
                continue
            row=manifest[dest.casefold()]
            p=source_for(row)
            link='-'
            if row[1]=='link':
                target=p.read_text()
                link=hashlib.sha256(target.encode()).hexdigest()
                if target.casefold() not in manifest:
                    assert target==gate.ADRENO_FRAMEWORKS[1]+Path(target).name
                    target=gate.ADRENO_FRAMEWORKS[0]+Path(target).name
                p=source_for(manifest[target.casefold()])
            sha=hashlib.sha256(p.read_bytes()).hexdigest()
            sig=gate.signatures(p) if archs!='-' else {}
            assert archs=='-' or archs.split()==list(sig)
            cds=','.join(f'{arch}={h}' for arch,h in sig.items()) or '-'
            rows.append('\t'.join(('PIANO_LIVE',dest,link,sha,cds)))
        return SimpleNamespace(returncode=0,stdout='\n'.join(rows))
    stub=SimpleNamespace(remote=remote,log=unit.log)
    assert gate.verify_live(stub,wanted,cache,log)
