"""Release-local receipt and physical panel check for the production installer."""
from pathlib import Path
from panel_gate import qualify_panel

def bind(install, gate):
    gate.LEGACY_RECORDS = install.LEGACY_RECORDS = Path(__file__).with_name('userland-records.json')
    qualify = install.Install.qualify_boot

    def qualify_boot(self, identity, esp, folder, changes, manifest_matches, *, after_deploy=False):
        outcome = qualify(self, identity, esp, folder, changes, manifest_matches, after_deploy=after_deploy)
        if outcome == 'DEPLOYED' and self.bindfs_refresh_required:
            return outcome
        return qualify_panel(self, identity, folder, outcome, login_window=self.pending_login_items is not None)
    install.Install.qualify_boot = qualify_boot
