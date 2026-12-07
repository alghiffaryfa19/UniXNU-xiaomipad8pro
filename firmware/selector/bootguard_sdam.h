/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pre-XNU anti-bootloop and overnight battery-drain guard (SDAM byte).
 * Plain C99, zero library calls: shared by UEFI (UniXNULib), XNU (PianoDwc3 /
 * PianoBootGuardSdam.h), and host unit tests.
 *
 * Storage: one byte in PMIC SID 0 SDAM 0x7100 (PPID 0x071), offset 0x4A,
 * immediately adjacent to ABL's restart reason (0x48) and the OS-switch boot
 * flag (0x49, bootflag.h).
 *
 * Byte encoding:
 *   0x00                          clean / idle (0 failed attempts)
 *   0x50 | (count & 3) | flags    ours: magic high nibble 0x5, count in 0..3,
 *                                 bit 2 = USING_ROLLBACK (0x04),
 *                                 bit 3 = LAST_FAILED    (0x08)
 *   anything else                 foreign / unowned: NEVER written by any of
 *                                 our writers; guard degrades to read-only bypass
 *
 * State transitions before launching a persistent (data-persist=2) XNU entry:
 *   count == 0 -> NORMAL:        write 0x51 (count=1), boot primary entry
 *   count == 1 (rollback avail)  -> ROLLBACK: write 0x56 (count=2 | ROLLBACK),
 *                                   boot rollback entry
 *   count == 1 (no rollback) or  -> HALT: write 0x58 (count=0 | LAST_FAILED) so
 *   count >= 2                      the next manual power-on is not locked out:
 *                                   - USB/VBUS present (or vol-down) AND battery
 *                                     not low (< 3600 mV): HALT_FASTBOOT
 *                                   - unplugged OR battery < 3600 mV:
 *                                     HALT_SHUTDOWN (clean power-off)
 *
 * battery_low_mv parameter in piano_bootguard_next_action:
 *   0                  unknown / not low (decision follows usb_present)
 *   1 .. 3599          battery critically low (< 3600 mV) -> forces SHUTDOWN
 *   >= 3600            battery voltage OK (mV) -> follows usb_present
 */
#ifndef PIANO_BOOTGUARD_SDAM_H
#define PIANO_BOOTGUARD_SDAM_H

#define PIANO_BOOTGUARD_PPID            0x071u  /* SID 0, SDAM 0x7100 */
#define PIANO_BOOTGUARD_OFFSET          0x4Au
#define PIANO_BOOTGUARD_MAGIC           0x50u
#define PIANO_BOOTGUARD_MAGIC_MASK      0xF0u
#define PIANO_BOOTGUARD_COUNT_MASK      0x03u
#define PIANO_BOOTGUARD_FLAG_ROLLBACK   0x04u   /* bit 2: USING_ROLLBACK */
#define PIANO_BOOTGUARD_FLAG_LAST_FAIL  0x08u   /* bit 3: LAST_FAILED */
#define PIANO_BOOTGUARD_FLAGS_MASK      0x0Cu
#define PIANO_BOOTGUARD_MAX_FAILS       2u
#define PIANO_BOOTGUARD_LOW_BATT_MV     3600u

enum piano_bootguard_action {
	PIANO_BG_NORMAL = 0,         /* boot primary persistent XNU entry */
	PIANO_BG_ROLLBACK = 1,       /* boot fallback macos-rollback entry */
	PIANO_BG_HALT_FASTBOOT = 2,  /* stop loop: set bootloader reason + cold reset */
	PIANO_BG_HALT_SHUTDOWN = 3,  /* stop loop: clean EfiResetShutdown */
	PIANO_BG_FOREIGN_BYPASS = 4  /* foreign byte in 0x4A: never write, boot primary */
};

struct piano_bootguard_decision {
	enum piano_bootguard_action action;
	int write_byte;              /* 1: write next_byte to 0x4A; 0: untouched */
	unsigned next_byte;          /* value to write when write_byte == 1 */
	unsigned prev_count;         /* count decoded from v (0 if foreign) */
};

/* 1 when v is 0x00 (clean baseline) or carries our 0x5x magic nibble; 0 if foreign. */
static inline int piano_bootguard_ours(unsigned v)
{
	if (v == 0u)
		return 1;
	if (v > 0xFFu)
		return 0;
	return (v & PIANO_BOOTGUARD_MAGIC_MASK) == PIANO_BOOTGUARD_MAGIC;
}

/* Decoded failed-attempt count (0..3); returns 0 for foreign bytes. */
static inline unsigned piano_bootguard_count(unsigned v)
{
	if (!piano_bootguard_ours(v))
		return 0u;
	return v & PIANO_BOOTGUARD_COUNT_MASK;
}

/* Decoded flag bits (USING_ROLLBACK / LAST_FAIL); returns 0 for foreign bytes. */
static inline unsigned piano_bootguard_flags(unsigned v)
{
	if (!piano_bootguard_ours(v))
		return 0u;
	return v & PIANO_BOOTGUARD_FLAGS_MASK;
}

/* Encoded byte: 0x00 when count and flags are both 0, else 0x50 | count | flags. */
static inline unsigned piano_bootguard_encode(unsigned count, unsigned flags)
{
	count &= PIANO_BOOTGUARD_COUNT_MASK;
	flags &= PIANO_BOOTGUARD_FLAGS_MASK;
	return (count || flags) ? (PIANO_BOOTGUARD_MAGIC | count | flags) : 0u;
}

/*
 * Healthy-boot disarm value: sets *out = 0x00 and returns 0 ONLY when old is
 * ours (0x00 or 0x5x). Returns -1 on any foreign byte (caller must not write).
 */
static inline int piano_bootguard_clear_value(unsigned old, unsigned *out)
{
	if (!piano_bootguard_ours(old))
		return -1;
	*out = 0x00u;
	return 0;
}

/*
 * Decide the pre-XNU action and next SDAM byte from the current byte v.
 * Never requests a write when v is foreign.
 */
static inline struct piano_bootguard_decision piano_bootguard_next_action(
	unsigned v,
	int has_rollback,
	int usb_present,
	unsigned battery_low_mv)
{
	struct piano_bootguard_decision d;
	unsigned count;
	int batt_low;

	d.action = PIANO_BG_FOREIGN_BYPASS;
	d.write_byte = 0;
	d.next_byte = v;
	d.prev_count = 0u;

	if (!piano_bootguard_ours(v))
		return d;

	count = piano_bootguard_count(v);
	d.prev_count = count;

	if (count == 0u) {
		d.action = PIANO_BG_NORMAL;
		d.write_byte = 1;
		d.next_byte = piano_bootguard_encode(1u, 0u);  /* 0x51 */
		return d;
	}

	if (count == 1u && has_rollback) {
		d.action = PIANO_BG_ROLLBACK;
		d.write_byte = 1;
		d.next_byte = piano_bootguard_encode(2u, PIANO_BOOTGUARD_FLAG_ROLLBACK);  /* 0x56 */
		return d;
	}

	/* count >= 2, or count == 1 with no valid rollback payload: stop the loop. */
	batt_low = (battery_low_mv > 0u && battery_low_mv < PIANO_BOOTGUARD_LOW_BATT_MV);
	d.action = (usb_present && !batt_low) ? PIANO_BG_HALT_FASTBOOT : PIANO_BG_HALT_SHUTDOWN;
	d.write_byte = 1;
	/* Clear count to 0 and set LAST_FAILED (0x58) so the next manual power-on works. */
	d.next_byte = piano_bootguard_encode(0u, PIANO_BOOTGUARD_FLAG_LAST_FAIL);  /* 0x58 */
	return d;
}

#endif
