# A2 storage pool tooling

The A2 installer copies the System and SystemOS volumes into the owner's Data APFS
container. The pool ESP adds the `macos-27.3-pool` boot entry and keeps the base
entry available for rollback. [Workflow and safety gates](../../docs/persistent-boot.md#a2-storage-pool-tooling)

## v10-daily package

Set `BASE_OUT` to the persistence directory containing
`esp-k273-v131y12y-v10-daily.img`, its build and installed receipts, the GPT
records, and `boot-piano-selector-apple-v10-tools-signed.img` with
`boot-v10-tools-apple-picker.json`. Set `BASE_PACKAGE` to a compatible helper
package with `install-functions.sh`, `install-gate.sh`, `installed-check.py`,
and `maintenance/`. Set `POOL_MAIN_LEDGER` to the intended observer ledger with
the same installed receipt. Keep `PIANO_PERSIST_OUT` as a separate session
directory. Both `mk-pool-package.sh` and `pool-install.sh` honor `POOL_PACKAGE`
and `PIANO_PERSIST_OUT`.

The installer checks the base's recorded loader line and selected ADT tail
through the package's profile checker. It defaults to `maint-attach` for the
attended v10 Tools **Boot Maintenance OS** route. Set
`POOL_MAINT_ENTRY=maint-boot` for the pinned ABL RAM maintenance image.

R1b records the boot UUID and mount table with the root proof. When the lower
root is hidden, the device reads the backing mount and its read-only flag
through a lower-only file from the System manifest and resolves the device
against the expected UUID. Pool boot and rollback use the same check.

## Offline recovery tests

Run from the repository root with `mformat` and `mcopy` from mtools on PATH.

```sh
/usr/bin/python3 tooling/pool/test-pool-recovery-invariants.py
/opt/homebrew/bin/python3 tooling/pool/test-pool-recovery-invariants.py
python3 scripts/ci/self-tests.py --list --match tooling/pool
python3 scripts/ci/self-tests.py --match tooling/pool
```

The Python suite runs the installer preflight, the APFS volume lifecycle against
the mock tablet, and the ESP maintenance apply and rollback subcommands. It uses
temporary files and replaces disk, network, and tablet I/O at the test boundaries.
It checks that bad receipts and protected partition targets refuse writes, failed
read-back preserves the installed pointer and verified backups, and a partial copy
can only proceed after a successful verification or recovery.

An unconfirmed device or maintenance step holds the round for recovery. The
round and backup receipts identify the saved state. Routine ESP updates use the
previous validated build and the session's rollback receipt. A NAS ESP backup with no verified
receipt is kept as evidence. A new backup set can be used once the installed ESP
has been confirmed again.
