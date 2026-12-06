"""Verify the physical panel within the same installer boot identity."""
from pathlib import Path
import re
import shlex

from pad_install import LOGIN_WINDOW_PANEL_FAILURE
from pad_gui_alive import GuiUnverified, verify_panel_scanout


def panel_passed(output):
    lines = output.splitlines()
    if not lines:
        return False
    if lines[-1] != 'panel pre-gate PASS':
        return False
    # The login-window probe has no Core Graphics display list.
    reports = [line for line in lines[:-1] if 'displayID=' in line]
    if not reports:
        return True
    mode = re.fullmatch(r'\S+ displayID=([0-9]{1,10}) pixels=([0-9]{1,10})x([0-9]{1,10}) '
                        r'modes=([0-9]{1,10}) hz=([0-9]+(?:\.[0-9]+)?)', reports[0])
    if len(reports) != 1 or not mode:
        return False
    display, width, height, count = map(int, mode.groups()[:4])
    hz = float(mode[5])
    return (0 < display < 2**32 and (width, height) in ((3200, 2136), (2136, 3200)) and count in (25, 50)
            and (59.5 <= hz <= 60.5 or 119.5 <= hz <= 120.5))


def qualify_panel(run, identity, folder, outcome, *, login_window=False):
    if outcome not in ('PASS', 'DEPLOYED') and not outcome.startswith('FAIL gui-unverified'):
        return outcome
    log = folder / 'panel-pre-gate.log'
    probe = 'login-window' if login_window else 'desktop'
    script = 'panel-pre-gate-login-window.sh' if login_window else 'panel-pre-gate.sh'
    command = shlex.join(['/bin/sh', '-s', '--', identity.session]) if login_window else '/bin/sh -s'
    run.log(f'{folder.name} panel pre-gate: {probe}. See {log}')
    with Path(__file__).with_name(script).open('rb') as stream:
        result = run.remote(command, log, 45, stream, gui_probe=True)
    if outcome not in ('PASS', 'DEPLOYED'):
        return outcome
    try:
        if result.returncode or not panel_passed(result.stdout) or run.boot_identity(log) != identity:
            raise GuiUnverified("panel metadata probe failed or the boot changed")
        verify_panel_scanout(run, identity, log)
    except GuiUnverified as error:
        with log.open('a') as stream:
            print(f'panel pre-gate FAIL: {error}', file=stream)
        run.log(f'{folder.name} panel pre-gate: {error}')
        prefix = LOGIN_WINDOW_PANEL_FAILURE if login_window else 'FAIL gui-unverified (panel pre-gate, see '
        return f'{prefix}{log})'
    run.log(f'{folder.name} panel pre-gate passed. See {log}')
    return outcome
