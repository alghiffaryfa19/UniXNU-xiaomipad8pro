#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of still-wallpaper.py and still-wallpaper.sh on a temporary fake root; no Apple files and no tablet access."""
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
GENERATOR = HERE / 'still-wallpaper.py'
SCRIPT = HERE / 'still-wallpaper.sh'
ROOT_ID = 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000'
AGENT_ID = 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000005C'
GUID = 'abcdefab-cdef-4abc-8def-abcdefabcdef'
STOCK_URL = 'file:///System/Library/CoreServices/DefaultDesktop.heic'


def run(*args, **kwargs):
    return subprocess.run(args, check=True, capture_output=True, text=True, **kwargs)


def check(choice):
    configuration = plistlib.loads(choice['Configuration'])
    assert configuration == {'type': 'imageFile', 'url': {'relative': STOCK_URL}}
    assert choice['Files'] == [{'relative': STOCK_URL}]
    assert choice['Provider'] == 'com.apple.wallpaper.choice.image'


def main():
    with tempfile.TemporaryDirectory(prefix='still-wallpaper-test-') as temporary:
        tmp = Path(temporary)
        stage = tmp / 'stage'
        made = run(sys.executable, str(GENERATOR), str(stage))
        assert made.stdout.count('--file ') == 3
        png = (stage / 'still.png').read_bytes()
        assert png[:8] == b'\x89PNG\r\n\x1a\n'
        assert struct.unpack('>II', png[16:24]) == (3200, 2136)
        metadata = plistlib.loads((stage / 'Metadata.plist').read_bytes())
        check(metadata['Content']['Choices'][0])
        index = plistlib.loads((stage / 'Index.plist').read_bytes())
        check(index['AllSpacesAndDisplays']['Linked']['Content']['Choices'][0])
        assert not any('UniXNU Still' in str(value) for value in (metadata, index))

        fake_bin = tmp / 'bin'
        fake_bin.mkdir()
        sips_log = tmp / 'sips-args'
        sips = fake_bin / 'sips'
        sips.write_text('''#!/bin/sh
printf '%s\\n' "$@" >> "$SIPS_LOG"
[ "${FAKE_SIPS_FAIL:-}" != 1 ] || exit 1
output=
while [ "$#" -gt 0 ]; do
  if [ "$1" = --out ]; then output=$2; shift 2; else input=$1; shift; fi
done
[ -z "$output" ] || cp "$input" "$output"
''')
        sips.chmod(0o755)
        stock = tmp / 'stock Default.heic'
        stock.write_bytes(b'synthetic stock picture')
        database = tmp / 'Wallpapers'
        users = tmp / 'dslocal-users'
        users.mkdir()
        home = tmp / 'home'
        (home / 'Library').mkdir(parents=True)
        record = {
            'uid': ['501'], 'gid': ['20'], 'generateduid': [GUID], 'home': [str(home)],
        }
        (users / 'owner.plist').write_bytes(plistlib.dumps(record, fmt=plistlib.FMT_BINARY))
        for name, guid in (('empty', ''), ('invalid', 'missing-uuid')):
            (users / f'{name}.plist').write_bytes(plistlib.dumps({**record, 'generateduid': [guid]}))
        env = {
            **os.environ,
            'PATH': f'{fake_bin}:{os.environ["PATH"]}',
            'SIPS_LOG': str(sips_log),
            'PIANO_WALLPAPER_DB': str(database),
            'PIANO_WALLPAPER_STOCK': str(stock),
            'PIANO_WALLPAPER_DSLOCAL': str(users),
            'PIANO_WALLPAPER_NOCHOWN': '1',
            'PIANO_WALLPAPER_STAMPS': str(tmp / 'stamps'),
        }
        stamps = tmp / 'stamps'
        account = database / GUID.upper()
        store = home / 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'

        def boot():
            sips_log.write_text('')
            return run('/bin/sh', str(SCRIPT), str(stage), env=env).stdout

        out = boot()
        assert 'uid 501: login picture written, store written' in out
        assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        assert not (database / 'Wallpaper.png').exists()
        assert not (database / 'MISSING-UUID').exists()
        assert (account / 'Metadata.plist').read_bytes() == (stage / 'Metadata.plist').read_bytes()
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()
        for identifier in (ROOT_ID, AGENT_ID):
            assert (database / identifier / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        args = sips_log.read_text().splitlines()
        assert args[:6] == ['-s', 'format', 'png', '--resampleHeight', '2136', str(stock)]
        assert args[6] == '--out' and args[7].startswith(str(database))
        assert args[8:11] == ['-c', '2136', '3200'] and args[11] == args[7]

        out = boot()
        assert 'uid 501: login picture replaced ours, store replaced ours' in out
        (account / 'Metadata.plist').write_bytes(b'binary plist with our old UniXNU Still choice')
        (account / 'Wallpaper.png').write_bytes(b'old ochre export')
        store.parent.mkdir(parents=True, exist_ok=True)
        store.write_bytes(b'binary plist with our old UniXNU Still choice')
        out = boot()
        assert 'uid 501: login picture replaced ours, store replaced ours' in out
        assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()

        user_metadata = plistlib.dumps({'Choice': 'the user selected another picture'}, fmt=plistlib.FMT_BINARY)
        user_index = plistlib.dumps({'User': 'a different wallpaper store'}, fmt=plistlib.FMT_BINARY)
        (account / 'Metadata.plist').write_bytes(user_metadata)
        (account / 'Wallpaper.png').write_bytes(b'the user picture')
        store.write_bytes(user_index)
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out
        assert (account / 'Metadata.plist').read_bytes() == user_metadata
        assert (account / 'Wallpaper.png').read_bytes() == b'the user picture'
        assert store.read_bytes() == user_index

        (account / 'Metadata.plist').unlink()
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out
        assert (account / 'Wallpaper.png').read_bytes() == b'the user picture'

        (account / 'Metadata.plist').write_bytes(b'our UniXNU Still choice')
        store.write_bytes(b'our UniXNU Still choice')
        stock.unlink()
        out = boot()
        assert 'stock picture' in out and 'missing; using the one-colour fallback' in out
        assert (account / 'Wallpaper.png').read_bytes() == png
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()

        stock.write_bytes(b'synthetic stock picture')
        (account / 'Metadata.plist').write_bytes(b'our UniXNU Still choice')
        env['FAKE_SIPS_FAIL'] = '1'
        out = boot()
        assert 'stock picture conversion failed; using the one-colour fallback' in out
        assert (account / 'Wallpaper.png').read_bytes() == png
        assert not list(database.glob('.piano-still-wallpaper.*.png'))
        del env['FAKE_SIPS_FAIL']
        # the first boot above stamped every id, so an Aerial choice made since is the user's
        assert sorted(p.name for p in stamps.iterdir()) == sorted([ROOT_ID, AGENT_ID, GUID.upper()])

        # One-time aerial migration, as pad1 had it (2026-12-06): the login picture exported from an Aerial choice, the store's
        # desktop choice Aerial, and a user picture whose only Aerial is the SystemDefault slot.
        aerial_choice = {'Configuration': plistlib.dumps({'assetID': '4C108785-A7BA-422E-9C79-B0129F1D5550'}, fmt=plistlib.FMT_BINARY),
                         'Files': [], 'Provider': 'com.apple.wallpaper.choice.aerials'}
        image_choice = {'Configuration': b'user image', 'Files': [{'relative': 'file:///Library/Desktop%20Pictures/mine.jpg'}],
                        'Provider': 'com.apple.wallpaper.choice.image'}

        def linked(choice):
            return {'Linked': {'Content': {'Choices': [choice], 'EncodedOptionValues': '$null', 'Shuffle': '$null'}}, 'Type': 'linked'}

        aerial_metadata = plistlib.dumps({'Content': {'Choices': [aerial_choice], 'Shuffle': '$null'}, 'IsSystemDefault': False},
                                         fmt=plistlib.FMT_BINARY)
        aerial_index = plistlib.dumps({'AllSpacesAndDisplays': linked(aerial_choice), 'Displays': {}, 'Spaces': {},
                                       'SystemDefault': linked(aerial_choice)}, fmt=plistlib.FMT_BINARY)
        image_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {}, 'Spaces': {},
                                      'SystemDefault': linked(aerial_choice)}, fmt=plistlib.FMT_BINARY)
        aerial_xml_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice),
                                           'Displays': {'display-1': linked(aerial_choice)}, 'Spaces': {}})

        def set_aerial():
            (account / 'Metadata.plist').write_bytes(aerial_metadata)
            (account / 'Wallpaper.png').write_bytes(b'aerial export')
            store.write_bytes(aerial_index)

        # stamped: an Aerial picked again later is kept byte for byte
        set_aerial()
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out, out
        assert (account / 'Metadata.plist').read_bytes() == aerial_metadata and store.read_bytes() == aerial_index

        # not yet migrated (an install over an existing Data store): replaced once, then stamped
        shutil.rmtree(stamps)
        out = boot()
        assert 'uid 501: login picture replaced aerial, store replaced aerial' in out, out
        assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        assert (account / 'Metadata.plist').read_bytes() == (stage / 'Metadata.plist').read_bytes()
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()
        assert (stamps / GUID.upper()).is_file() and (stamps / ROOT_ID).is_file() and (stamps / AGENT_ID).is_file()
        set_aerial()
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out, out
        assert (account / 'Metadata.plist').read_bytes() == aerial_metadata and store.read_bytes() == aerial_index

        # a user picture is kept even while the migration is due (an Aerial only in SystemDefault is not shown); its stamp is written
        shutil.rmtree(stamps)
        (account / 'Metadata.plist').write_bytes(user_metadata)
        (account / 'Wallpaper.png').write_bytes(b'the user picture')
        store.write_bytes(image_index)
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out, out
        assert (account / 'Metadata.plist').read_bytes() == user_metadata and store.read_bytes() == image_index
        assert (account / 'Wallpaper.png').read_bytes() == b'the user picture'
        assert (stamps / GUID.upper()).is_file()

        # a per-display Aerial in an XML store is found too
        shutil.rmtree(stamps)
        store.write_bytes(aerial_xml_index)
        out = boot()
        assert "uid 501: login picture kept the user's, store replaced aerial" in out, out
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()

        # an account without a home is not stamped (retried at the next boot)
        shutil.rmtree(stamps)
        shutil.rmtree(home / 'Library')
        out = boot()
        assert "uid 501: login picture kept the user's, store unavailable" in out, out
        assert not (stamps / GUID.upper()).exists()

    print('PASS: generated stock choice; stock conversion; written/replaced/kept rules; one-time aerial migration with stamps; '
          'both fallbacks; temporary-file cleanup')


if __name__ == '__main__':
    main()
