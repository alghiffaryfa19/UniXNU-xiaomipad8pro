"""Replay both panel probes without a display or a tablet."""
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
here=Path(__file__).resolve().parent
sys.path[:0] = [str(here.parent), str(here.parents[1])]
from panel_gate import panel_passed

gate=(here.parent/'panel-pre-gate.sh').read_text()
# Prior on-disk evidence supplies the mode and DPU fields, not a live query.
record=here/'panel-pre-gate.log'
log=record.read_text()
mode=re.search(r'^machdep.piano_dpu_initial_mode (.+)$',log,re.M)[1]
idle=re.search(r'^machdep.piano_dpu_idle_state: (.+)$',log,re.M)[1]
fields=re.search(r'displayID=(\d+) pixels=(\d+)x(\d+) modes=(\d+) hz=(\d+)',log).groups()
values=dict(zip(('id','width','height','modes','hz'),fields),status0='0',count0='1',status1='0',count1='1')
with tempfile.TemporaryDirectory() as td:
    tmp=Path(td)
    sysctl=tmp/'sysctl'
    sysctl.write_text('''#!/bin/sh
case "$*" in
"-n kern.bootsessionuuid") echo fixture-boot;;
"-n machdep.piano_dpu_initial_mode") echo "$MODE";;
"machdep.piano_dpu_idle_state") echo "machdep.piano_dpu_idle_state: $IDLE";;
*) exit 99;;
esac
''')
    sysctl.chmod(0o700)
    for src,dst in {'/usr/sbin/sysctl':shlex.quote(str(sysctl)),'/usr/bin/pgrep -x WindowServer':'echo 172',
                    '/usr/bin/osascript':shlex.quote(str(here/'fake-osascript'))}.items():
        assert src in gate
        gate=gate.replace(src,dst)
    for case,data,expect in [('strings',values,True),('numbers',{k:int(v) for k,v in values.items()},True),
                             ('paired 120 Hz',dict(values,modes='50'),True),
                             ('paired 60 Hz',dict(values,modes='50',hz='60'),True),
                             ('unpaired 60 Hz with 120 Hz initial mode',dict(values,hz='60'),False),
                             ('portrait (auto-rotated)',dict(values,width=values['height'],height=values['width']),True),
                             ('wrong width',dict(values,width='3199'),False),('square',dict(values,width='2136',height='2136'),False),('invalid count',dict(values,modes=''),False)]:
        result=subprocess.run(['/bin/sh','-s'],input=gate,capture_output=True,text=True,cwd=tmp,
                              env=dict(os.environ,MODE=mode,IDLE=idle,PANEL_FIXTURE=json.dumps(data)))
        assert (result.returncode==0)==expect and panel_passed(result.stdout)==expect,case
        print(case,'PASS')

    login_gate = (here.parent / 'panel-pre-gate-login-window.sh').read_text()
    replacements = {
        '/usr/sbin/sysctl': shlex.quote(str(sysctl)),
        '/usr/bin/pgrep -x WindowServer': 'if [ -f ws-sampled ]; then echo "$AFTER_WS"; else touch ws-sampled; echo 172; fi',
        '/usr/bin/pgrep -x loginwindow': 'sh -c \'[ "$LOGINWINDOW_STATUS" -ne 0 ] || echo 173; '
                                        'exit "$LOGINWINDOW_STATUS"\'',
    }
    for command, fake in replacements.items():
        assert command in login_gate
        # Each fixture replaces the command inside its existing substitution.
        login_gate = login_gate.replace(command, fake)
    cases = [
        ('stable WindowServer', {}, 'loginwindow PID(s): 173', True),
        ('WindowServer restart', {'AFTER_WS': '174'}, 'boot or WindowServer changed', False),
        ('wrong boot', {'EXPECTED_BOOT': 'other-boot'}, 'expected boot or WindowServer unavailable', False),
        ('missing mode', {'MODE': ''}, 'missing initial-mode counters', False),
        ('missing loginwindow', {'LOGINWINDOW_STATUS': '1'}, 'loginwindow process missing', False),
        ('process check unavailable', {'LOGINWINDOW_STATUS': '3'}, 'loginwindow process check unavailable', True),
    ]
    for case, overrides, detail, expect in cases:
        (tmp / 'ws-sampled').unlink(missing_ok=True)
        env = dict(os.environ, MODE=mode, IDLE=idle, AFTER_WS='172',
                   EXPECTED_BOOT='fixture-boot', LOGINWINDOW_STATUS='0')
        env.update(overrides)
        result = subprocess.run(['/bin/sh', '-s', '--', env['EXPECTED_BOOT']], input=login_gate,
                                capture_output=True, text=True, cwd=tmp, env=env)
        assert (result.returncode == 0) == expect and panel_passed(result.stdout) == expect, (case, result)
        assert detail in (result.stdout if expect else result.stderr), (case, result)
        print('login-window', case, 'PASS')
