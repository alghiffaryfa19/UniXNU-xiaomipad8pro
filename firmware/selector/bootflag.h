/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * The Android/macOS/Ubuntu boot flag of piano's combined boot_a (T-16 UEFI OS switch). Plain C99, no library calls: the selector
 * (before UEFI, MMU off), the FD (UniXNULib), a kext (C++) and the host tests include it.
 *
 * Storage: one byte, SID 0 SDAM 0x7100 (PPID 0x071) offset 0x49, between ABL's restart reason (0x48) and the boot-guard byte
 * (0x4A, bootguard_sdam.h). The byte was a CANDIDATE until the read-only survey showed it reads 0x00 across boots
 * (private/host-checks/20261123-switcher/UEFI-SWITCH-DESIGN.md §2); it went live with the v13.1y12u switcher install.
 *
 * Encoding v2 (since impl-os-switch; v1 values keep their meaning byte for byte):
 *
 *   0x00              baseline: nothing pending, default macOS (also the stored form "default macOS, no one-shot")
 *   0xA0 | bits       v1 family, FROZEN, still honoured as input, never written by a v2 writer:
 *                     bit 0 once Android, bit 1 once macOS, bit 2 default Android, at most one ONCE bit;
 *                     ours = 0xA0, 0xA1, 0xA2, 0xA4, 0xA5, 0xA6; 0xA3 and 0xA7 (both ONCE bits) stay foreign
 *   0xE0 | bits       v2 family, what every writer now stores:
 *                     bits 1:0 ONCE field (0 none, 1 Android, 2 macOS, 3 Ubuntu),
 *                     bits 3:2 DEFAULT field (0 macOS, 1 Android, 2 Ubuntu, 3 Windows reserved)
 *                     stored form: 0x00 when both fields are none/macOS, else 0xE0 | once | default << 2
 *   anything else     foreign: never written by any of our writers; the selector boots macOS
 *
 * A v1 selector reading a v2 byte finds it foreign and boots macOS without writing (fail-safe); a v2 selector honours both
 * families, so a byte written before a firmware update still works.
 *
 * A writer only writes over 0x00 or one of our values, then reads the byte back. The pre-UEFI selector consumes a one-shot
 * (writes the default-only byte and reads it back) before it jumps: it is the only clearer of ONCE bits. DEFAULT bits persist
 * until a writer changes them. Whenever nothing is pending the byte is back at 0x00.
 *
 * Windows: PIANO_REQ_ONCE_WINDOWS and PIANO_REQ_DEFAULT_WINDOWS are reserved for impl-picker-windows (the coming Windows tile).
 * piano_bootflag_apply refuses both today — the DEFAULT field has the Windows code reserved but nothing consumes it yet, and a
 * Windows one-shot has no encoding at all (the ONCE field is full) — so no dead byte can reach the tablet. The requests land
 * together with the consumer.
 *
 * Boot-guard interaction: the guard counts failed pre-XNU macOS attempts in 0x4A and may halt to fastboot/shutdown; it never
 * touches 0x49. A default-Ubuntu boot is not an XNU entry, so a broken Ubuntu install cannot trip the guard — the escape is
 * vol-up at the next selector pass (Ubuntu's flip pair is macOS), or a writer on any OS clearing the flag.
 */
#ifndef PIANO_BOOTFLAG_H
#define PIANO_BOOTFLAG_H

#define PIANO_BOOTFLAG_PPID		0x071u	/* SID 0, SDAM 0x7100 */
#define PIANO_BOOTFLAG_OFFSET		0x49u
#define PIANO_BOOTFLAG_MAGIC		0xA0u	/* v1 family */
#define PIANO_BOOTFLAG_MAGIC_MASK	0xF8u	/* v1: magic nibble + reserved bit 3 */
#define PIANO_BOOTFLAG_ONCE_ANDROID	0x01u	/* v1 bits, frozen */
#define PIANO_BOOTFLAG_ONCE_MACOS	0x02u
#define PIANO_BOOTFLAG_DEFAULT_ANDROID	0x04u
#define PIANO_BOOTFLAG_ONCE_MASK	0x03u
#define PIANO_BOOTFLAG_MAGIC2		0xE0u	/* v2 family */
#define PIANO_BOOTFLAG_MAGIC2_MASK	0xF0u
#define PIANO_BOOTFLAG_ONCE_SHIFT	0	/* v2 bits 1:0: the ONCE field */
#define PIANO_BOOTFLAG_DEF_SHIFT	2	/* v2 bits 3:2: the DEFAULT field */
#define PIANO_BOOTFLAG_DEF_MASK		0x0Cu

/* ONCE-field values (v2 bits 1:0). */
#define PIANO_ONCE_F_NONE		0x0u
#define PIANO_ONCE_F_ANDROID		0x1u
#define PIANO_ONCE_F_MACOS		0x2u
#define PIANO_ONCE_F_UBUNTU		0x3u

/* DEFAULT-field values (v2 bits 3:2). macOS is 0 so "nothing pending" stores 0x00. */
#define PIANO_DEF_F_MACOS		0x0u
#define PIANO_DEF_F_ANDROID		0x1u
#define PIANO_DEF_F_UBUNTU		0x2u
#define PIANO_DEF_F_WINDOWS		0x3u	/* reserved for impl-picker-windows, never stored today */

/* What starts. */
enum piano_target {
	PIANO_TARGET_STOCK = 0,		/* the stock kernel, ABL's own path (recovery, off-mode charging, no UEFI payload, guards) */
	PIANO_TARGET_ANDROID = 1,	/* the stock kernel because the flag or the key asked for Android */
	PIANO_TARGET_MACOS = 2,		/* the UEFI payload (our FD), which boots macOS from the ESP */
	PIANO_TARGET_FASTBOOT = 3,	/* restart reason bootloader + PSCI reset: ABL fastboot */
	PIANO_TARGET_UBUNTU = 4		/* the UEFI payload, which hands the picker a Ubuntu preference (impl-os-switch) */
};

/* 1 when the byte is ours (or the 0x00 baseline), 0 when another writer owns it. */
static inline int piano_bootflag_ours(unsigned v)
{
	if (v == 0)
		return 1;
	if ((v & PIANO_BOOTFLAG_MAGIC2_MASK) == PIANO_BOOTFLAG_MAGIC2)
		return 1;
	return (v & PIANO_BOOTFLAG_MAGIC_MASK) == PIANO_BOOTFLAG_MAGIC &&
	       (v & PIANO_BOOTFLAG_ONCE_MASK) != PIANO_BOOTFLAG_ONCE_MASK;
}

/* Decode a byte that is ours into its v2 fields; -1 when it is foreign. ONCE_F_NONE with DEF_F_MACOS for 0x00. */
static inline int piano_bootflag_decode(unsigned v, unsigned *once_f, unsigned *def_f)
{
	if (!piano_bootflag_ours(v))
		return -1;
	*once_f = v ? (v >> PIANO_BOOTFLAG_ONCE_SHIFT) & PIANO_BOOTFLAG_ONCE_MASK : PIANO_ONCE_F_NONE;
	*def_f = (v & PIANO_BOOTFLAG_MAGIC2_MASK) == PIANO_BOOTFLAG_MAGIC2 ?
		(v >> PIANO_BOOTFLAG_DEF_SHIFT) & 0x3u :
		(v & PIANO_BOOTFLAG_DEFAULT_ANDROID) ? PIANO_DEF_F_ANDROID : PIANO_DEF_F_MACOS;
	return 0;
}

/* The stored form of a (once, default) pair: 0x00 when nothing is pending. */
static inline unsigned piano_bootflag_encode(unsigned once_f, unsigned def_f)
{
	if (once_f == PIANO_ONCE_F_NONE && def_f == PIANO_DEF_F_MACOS)
		return 0u;
	return PIANO_BOOTFLAG_MAGIC2 | ((once_f & 0x3u) << PIANO_BOOTFLAG_ONCE_SHIFT) |
	       ((def_f & 0x3u) << PIANO_BOOTFLAG_DEF_SHIFT);
}

/* The v1 stored set (what a v1 writer could leave) plus the v2 family; 0xA0 is valid-but-unstored in both. */
static inline int piano_bootflag_default_android(unsigned v)
{
	unsigned once, def;
	return piano_bootflag_decode(v, &once, &def) == 0 && def == PIANO_DEF_F_ANDROID;
}

/* Requests of the writers (FD menu, macOS sysctl, Android/Ubuntu CLI). */
enum piano_bootflag_req {
	PIANO_REQ_ONCE_ANDROID = 1,	/* next boot Android (a pending one-shot is replaced) */
	PIANO_REQ_ONCE_MACOS = 2,	/* next boot macOS */
	PIANO_REQ_ONCE_CLEAR = 3,	/* drop a pending one-shot */
	PIANO_REQ_DEFAULT_ANDROID = 4,	/* persistent default Android */
	PIANO_REQ_DEFAULT_MACOS = 5,	/* persistent default macOS (the factory state) */
	PIANO_REQ_RESET = 6,		/* everything back to 0x00 */
	PIANO_REQ_ONCE_UBUNTU = 7,	/* next boot Ubuntu */
	PIANO_REQ_DEFAULT_UBUNTU = 8,	/* persistent default Ubuntu */
	PIANO_REQ_ONCE_WINDOWS = 9,	/* reserved for impl-picker-windows: apply refuses it today */
	PIANO_REQ_DEFAULT_WINDOWS = 10	/* reserved for impl-picker-windows: apply refuses it today */
};

#define PIANO_REQ_LAST		PIANO_REQ_DEFAULT_WINDOWS

/*
 * The new byte for a request on the byte read now. Returns 0 and sets *out, or -1 when the byte is not ours (the writer must not
 * write), the request is unknown, or the request is a reserved WINDOWS one. A writer then writes *out (only when it differs) and
 * reads it back.
 */
static inline int piano_bootflag_apply(unsigned old, int req, unsigned *out)
{
	unsigned once, def;

	if (piano_bootflag_decode(old, &once, &def) != 0)
		return -1;
	switch (req) {
	case PIANO_REQ_ONCE_ANDROID:	once = PIANO_ONCE_F_ANDROID; break;
	case PIANO_REQ_ONCE_MACOS:	once = PIANO_ONCE_F_MACOS; break;
	case PIANO_REQ_ONCE_UBUNTU:	once = PIANO_ONCE_F_UBUNTU; break;
	case PIANO_REQ_ONCE_CLEAR:	once = PIANO_ONCE_F_NONE; break;
	case PIANO_REQ_DEFAULT_ANDROID:	def = PIANO_DEF_F_ANDROID; break;
	case PIANO_REQ_DEFAULT_MACOS:	def = PIANO_DEF_F_MACOS; break;
	case PIANO_REQ_DEFAULT_UBUNTU:	def = PIANO_DEF_F_UBUNTU; break;
	case PIANO_REQ_RESET:		once = PIANO_ONCE_F_NONE; def = PIANO_DEF_F_MACOS; break;
	default:			/* 1..8 handled above; 9/10 (WINDOWS) and everything else refuse */
		return -1;
	}
	*out = piano_bootflag_encode(once, def);
	return 0;
}

/* The selector's inputs, all read before any decision. */
struct piano_sel_in {
	int can_run;		/* EL1 with the MMU off */
	int bootmode_stock;	/* ABL's bootargs carry bootmonitor.bootmode=recovery or =poweroff_cg */
	int have_uefi;		/* the image carries the UEFI payload */
	int key_down;		/* vol-down held (debounced) */
	int key_up;		/* vol-up held (debounced) */
	int flag_ok;		/* the flag byte was read */
	unsigned flag;		/* its value */
};

/* The decision. *write_flag = 1 with *new_flag when the selector must consume a one-shot before it jumps. */
struct piano_sel_out {
	enum piano_target target;
	int write_flag;
	unsigned new_flag;
	enum piano_target if_write_fails;	/* the target when the write or its read-back fails */
};

/*
 * Order (UEFI-SWITCH-DESIGN.md §3, extended for Ubuntu in impl-os-switch):
 *   1. guards (not EL1 / MMU on) -> stock; ABL's recovery or off-mode-charging boot -> stock; no UEFI payload -> stock.
 *   2. vol-down -> ABL fastboot (a second road; ABL's own vol-down at power-on is before us and unchanged).
 *   3. the flag unreadable or not ours -> macOS, nothing written.
 *   4. the ONCE field picks the system, else the DEFAULT field (reserved Windows code falls back to macOS); vol-up overrides
 *      with the flip pair Android<->macOS, Ubuntu->macOS.
 *   5. a one-shot is consumed (written back without it); if that write fails -> macOS.
 * The FD's picker learns the macOS/Ubuntu choice from the selector's decision record (selector.c), not from the byte: the
 * one-shot is already consumed when the picker runs.
 */
static inline struct piano_sel_out piano_select(const struct piano_sel_in *in)
{
	struct piano_sel_out o;
	unsigned v = in->flag, once, def;
	int had_once;

	o.target = PIANO_TARGET_MACOS;
	o.write_flag = 0;
	o.new_flag = 0;
	o.if_write_fails = PIANO_TARGET_MACOS;
	if (!in->can_run || in->bootmode_stock || !in->have_uefi) {
		o.target = PIANO_TARGET_STOCK;
		return o;
	}
	if (in->key_down) {
		o.target = PIANO_TARGET_FASTBOOT;
		return o;
	}
	if (!in->flag_ok || piano_bootflag_decode(v, &once, &def) != 0) {
		/* fail-safe; vol-up still reaches Android */
		o.target = in->key_up ? PIANO_TARGET_ANDROID : PIANO_TARGET_MACOS;
		return o;
	}
	had_once = once != PIANO_ONCE_F_NONE;
	if (in->key_up) {
		/* vol-up overrides with the flip pair: Android<->macOS (v1), Ubuntu->macOS; the byte's default survives */
		unsigned eff = had_once ? once : def == PIANO_DEF_F_ANDROID ? PIANO_ONCE_F_ANDROID :
			def == PIANO_DEF_F_UBUNTU ? PIANO_ONCE_F_UBUNTU : PIANO_ONCE_F_MACOS;
		once = eff == PIANO_ONCE_F_ANDROID ? PIANO_ONCE_F_MACOS :
			eff == PIANO_ONCE_F_MACOS ? PIANO_ONCE_F_ANDROID : PIANO_ONCE_F_MACOS;
		o.target = once == PIANO_ONCE_F_ANDROID ? PIANO_TARGET_ANDROID : PIANO_TARGET_MACOS;
	} else if (!had_once) {
		/* no one-shot: the DEFAULT field decides; the reserved Windows code falls back to macOS */
		switch (def) {
		case PIANO_DEF_F_ANDROID:	o.target = PIANO_TARGET_ANDROID; break;
		case PIANO_DEF_F_UBUNTU:	o.target = PIANO_TARGET_UBUNTU; break;
		default:			o.target = PIANO_TARGET_MACOS; break;
		}
	} else {
		o.target = once == PIANO_ONCE_F_ANDROID ? PIANO_TARGET_ANDROID :
			once == PIANO_ONCE_F_UBUNTU ? PIANO_TARGET_UBUNTU : PIANO_TARGET_MACOS;
	}
	if (had_once) {
		o.write_flag = 1;
		o.new_flag = piano_bootflag_encode(PIANO_ONCE_F_NONE, def);
	}
	return o;
}

#endif
