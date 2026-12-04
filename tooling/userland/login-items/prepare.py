#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare a checksum-bound login-item migration from a copy of the installed staging tree."""
import argparse
from pathlib import Path
import plistlib
import re
import shutil
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import stage


def prepare(source, output, trust):
    plan = stage.load_manifest(stage.D / 'configs/userland.toml')
    rows, files = stage.read_staging(source)
    by_dest = {row[8]: (row, files[row[7]]) for row in rows}
    agents = {f['name']: f for u in plan['units'] for f in u['files'] if stage.BUNDLED_AGENT.fullmatch(f['dest'])}
    legacy = {f'/Library/LaunchAgents/{name}' for name in agents} | {'/Library/LaunchAgents/com.unixnu.piano-monitor.plist'}
    if not all(path in by_dest for path in legacy):
        raise SystemExit('expected the complete legacy Piano login layer; use the normal stager for a fresh install')
    flags = {f['unit']: by_dest['/Library/LaunchAgents/' + name][0][2] == '1' for name, f in agents.items()}
    flags['piano-monitor-app'] = by_dest['/Library/LaunchAgents/com.unixnu.piano-monitor.plist'][0][2] == '1'
    selected = {}
    for u in plan['units']:
        for f in u['files']:
            if (u['name'] in ('piano-first-login', 'piano-monitor-app') or stage.BUNDLED_AGENT.fullmatch(f['dest'])
                    or f['dest'].endswith('-loginwindow.plist')):
                data = stage.build_file(f, output.parent / 'build').read_bytes()
                selected[f['dest']] = (dict(f, on=flags.get(u['name'], u['on']), sha256=stage.sha(data)), data)
                if f['kind'] in ('agent', 'daemon'):
                    info, data = selected[f['dest']]
                    job = plistlib.loads(data)
                    info['label'] = job['Label']
                    if not info['on']:
                        job['Disabled'] = True
                        data = plistlib.dumps(job)
                        info['sha256'] = stage.sha(data)
                        selected[f['dest']] = info, data
    built = []
    scripts = {dest: data.partition(b'\n')[0] for dest, (row, data) in by_dest.items()
               if data.startswith(b'#!') and int(row[3], 8) & 0o111}
    for dest, (row, data) in by_dest.items():
        if dest in selected or dest in legacy:
            continue
        unit, kind, on, mode, user, group, _, staged, _, label = row
        if kind == 'daemon' and dest.startswith('/Library/LaunchDaemons/com.unixnu.'):
            job = plistlib.loads(data)
            argv = job.get('ProgramArguments', [])
            # Unwrap only the exact trampoline emitted by the previous stager.
            if argv[:3] == ['/bin/sh', '-c', 'exec "$0" "$@"'] and len(argv) > 3 and argv[3] in by_dest:
                job['ProgramArguments'] = argv[3:]
                data = plistlib.dumps(job)
            elif stage.name_script(job, scripts):
                data = plistlib.dumps(job)
        built.append((dict(unit=unit, kind=kind, on=on == '1', mode=mode, owner=f'{user}:{group}', staged=staged,
                           dest=dest, name=Path(dest).name, label=label, sha256=stage.sha(data)), data))
    built.extend(selected.values())
    tree = stage.staging_tree(plan, built)
    output.mkdir(parents=True, exist_ok=True)
    stage.sync_tree(output / 'staging', tree)
    archive = stage.deterministic_tar(tree, 'userland')
    (output / 'userland-update.tar').write_bytes(archive)
    # Preserve the original manifest (including its legacy staged-path aliases) and
    # all payload bytes on revert. kext12's installer lacks the narrow alias check.
    sums = (source / 'SHA256SUMS').read_bytes()
    prior = files['install.sh']
    validator = re.compile(rb'^valid_rows\(\) \{\n.*?^\}', re.M | re.S)
    rollback = prior
    if any(not r[7].startswith(f'files/{r[0]}/') for r in rows):
        fixed = validator.search(stage.INSTALLER.read_bytes())
        rollback, count = validator.subn(lambda _: fixed.group(), prior, count=1)
        if count != 1:
            raise SystemExit('unknown installer validation for historical pad-install jobs')
    rollback_sums = sums.replace((stage.sha(prior) + '  install.sh\n').encode(),
                                 (stage.sha(rollback) + '  install.sh\n').encode())
    (output / 'rollback.install.sh').write_bytes(rollback)
    (output / 'rollback.SHA256SUMS').write_bytes(rollback_sums)
    (output / 'migration.sha256').write_text('\n'.join([
        stage.sha((source / 'SHA256SUMS').read_bytes()), stage.sha(tree['SHA256SUMS'][0]), stage.sha(archive), stage.sha(rollback_sums)]) + '\n')
    for name in ('live-apply-item.sh', 'live-revert-item.sh', 'migrate.sh'):
        shutil.copy2(HERE / name, output / name)
    binary = selected[stage.MONITOR][1]
    cdhash = stage.macho_cdhash(binary)
    print(f'{stage.MONITOR} CDHash={cdhash}')
    if trust:
        packed, added = stage.add_trust(trust.read_bytes(), [cdhash])
        (output / 'kernel.macho.trustcache').write_bytes(packed)
        print(f'release trust cache: {len(added)} added, {int.from_bytes(packed[:4], "little")} modules')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('installed_stage', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--installed-trust', type=Path)
    args = parser.parse_args()
    prepare(args.installed_stage.resolve(), args.output.resolve(), args.installed_trust)
