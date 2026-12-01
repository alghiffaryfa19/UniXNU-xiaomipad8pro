/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests of bootflag.h: the codec over all 256 byte values, every writer request (incl. the reserved WINDOWS ones), and
 * the selector decision over every input. v1 values (0x00, 0xA1, 0xA2, 0xA4, 0xA5, 0xA6) keep their v1 meaning byte for byte;
 * v2 stores the 0xE0 family. */
#include <stdio.h>
#include <string.h>
#include "bootflag.h"
#include "selector_fdt.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* What a writer stores: 0x00, the frozen v1 set, and the v2 family (0xE0 included: valid-but-unstored, like 0xA0). */
static int is_ours(unsigned v)
{
	if (v == 0 || v == 0xA0)
		return 1;
	if (v >= 0xA1 && v <= 0xA6 && v != 0xA3)
		return 1;
	return (v & 0xF0u) == 0xE0u;
}

/* What piano_bootflag_apply and the selector's consume write can output: 0x00 plus the 0xE0 family (a request never creates
 * the reserved Windows default, but a byte that already carries it keeps it across one-shot requests). */
static int is_stored_form(unsigned v)
{
	if (v == 0)
		return 1;
	return v >= 0xE1 && v <= 0xEF;
}

static void test_ours(void)
{
	unsigned v;
	for (v = 0; v < 256; v++)
		CHECK(piano_bootflag_ours(v) == is_ours(v), "ours(%#x) = %d, want %d", v, piano_bootflag_ours(v), is_ours(v));
	/* v1 compatibility byte for byte */
	CHECK(!piano_bootflag_ours(0xA3) && !piano_bootflag_ours(0xA7), "both v1 once bits are not ours");
	CHECK(!piano_bootflag_ours(0xA8) && !piano_bootflag_ours(0xFF) && !piano_bootflag_ours(0x01), "foreign values");
	/* the v2 neighbours stay foreign */
	CHECK(!piano_bootflag_ours(0xB1) && !piano_bootflag_ours(0xC4) && !piano_bootflag_ours(0xF3), "0xB0/0xC0/0xF0 foreign");
}

static unsigned once_field(unsigned v)
{
	unsigned o, d;
	return piano_bootflag_decode(v, &o, &d) == 0 ? o : 0xFu;
}

static unsigned def_field(unsigned v)
{
	unsigned o, d;
	return piano_bootflag_decode(v, &o, &d) == 0 ? d : 0xFu;
}

static void test_decode(void)
{
	unsigned v, o, d;
	CHECK(piano_bootflag_decode(0x00, &o, &d) == 0 && o == PIANO_ONCE_F_NONE && d == PIANO_DEF_F_MACOS, "0x00 decodes to none/macos");
	CHECK(piano_bootflag_decode(0xA1, &o, &d) == 0 && o == PIANO_ONCE_F_ANDROID && d == PIANO_DEF_F_MACOS, "0xA1 legacy once android");
	CHECK(piano_bootflag_decode(0xA2, &o, &d) == 0 && o == PIANO_ONCE_F_MACOS, "0xA2 legacy once macos");
	CHECK(piano_bootflag_decode(0xA4, &o, &d) == 0 && o == PIANO_ONCE_F_NONE && d == PIANO_DEF_F_ANDROID, "0xA4 legacy default android");
	CHECK(piano_bootflag_decode(0xA5, &o, &d) == 0 && o == PIANO_ONCE_F_ANDROID && d == PIANO_DEF_F_ANDROID, "0xA5 legacy pair");
	CHECK(piano_bootflag_decode(0xA6, &o, &d) == 0 && o == PIANO_ONCE_F_MACOS && d == PIANO_DEF_F_ANDROID, "0xA6 legacy pair");
	CHECK(piano_bootflag_decode(0xE3, &o, &d) == 0 && o == PIANO_ONCE_F_UBUNTU && d == PIANO_DEF_F_MACOS, "0xE3 once ubuntu");
	CHECK(piano_bootflag_decode(0xE8, &o, &d) == 0 && o == PIANO_ONCE_F_NONE && d == PIANO_DEF_F_UBUNTU, "0xE8 default ubuntu");
	CHECK(piano_bootflag_decode(0xEB, &o, &d) == 0 && o == PIANO_ONCE_F_UBUNTU && d == PIANO_DEF_F_UBUNTU, "0xEB ubuntu pair");
	CHECK(piano_bootflag_decode(0xEC, &o, &d) == 0 && d == PIANO_DEF_F_WINDOWS, "0xEC reserved windows default decodes");
	for (v = 0; v < 256; v++) {
		if (!piano_bootflag_ours(v))
			CHECK(piano_bootflag_decode(v, &o, &d) == -1, "decode refuses foreign %#x", v);
		else {
			CHECK(piano_bootflag_decode(v, &o, &d) == 0, "decode ours %#x", v);
			CHECK(o <= 3 && d <= 3, "decode fields in range %#x", v);
			if ((v & 0xF0u) == 0xE0u && v) {
				CHECK(o == (v & 3u) && d == ((v >> 2) & 3u), "v2 fields %#x", v);
			}
		}
	}
	/* encode/decode round trip over every pair */
	for (o = 0; o <= 3; o++)
		for (d = 0; d <= 3; d++) {
			unsigned enc = piano_bootflag_encode(o, d);
			if (o == PIANO_ONCE_F_NONE && d == PIANO_DEF_F_MACOS)
				CHECK(enc == 0, "encode none/macos = 0");
			else
				CHECK((enc & 0xF0u) == 0xE0u && once_field(enc) == o && def_field(enc) == d,
				      "encode(%u,%u) = %#x", o, d, enc);
		}
	CHECK(piano_bootflag_encode(PIANO_ONCE_F_NONE, PIANO_DEF_F_MACOS) == 0, "encode none/macos is 0x00, not 0xE0");
}

static void test_apply(void)
{
	unsigned v, out;
	int req;
	for (v = 0; v < 256; v++) {
		for (req = 0; req <= 12; req++) {
			int r = piano_bootflag_apply(v, req, &out);
			if (!piano_bootflag_ours(v) || req < 1 || req > 8) {
				/* foreign byte, request 0, the reserved WINDOWS requests and garbage all refuse */
				CHECK(r == -1, "apply(%#x, %d) must refuse", v, req);
				continue;
			}
			CHECK(r == 0, "apply(%#x, %d) refused", v, req);
			CHECK(is_stored_form(out), "apply(%#x, %d) = %#x not a stored form", v, req, out);
			CHECK(piano_bootflag_ours(out) && out != 0xE0 && out != 0xA0, "apply(%#x, %d) = %#x not ours", v, req, out);
			switch (req) {
			case PIANO_REQ_ONCE_ANDROID:
				CHECK(once_field(out) == PIANO_ONCE_F_ANDROID, "once android %#x", out);
				break;
			case PIANO_REQ_ONCE_MACOS:
				CHECK(once_field(out) == PIANO_ONCE_F_MACOS, "once macos %#x", out);
				break;
			case PIANO_REQ_ONCE_UBUNTU:
				CHECK(once_field(out) == PIANO_ONCE_F_UBUNTU, "once ubuntu %#x", out);
				break;
			case PIANO_REQ_ONCE_CLEAR:
				CHECK(once_field(out) == PIANO_ONCE_F_NONE, "clear %#x", out);
				break;
			case PIANO_REQ_DEFAULT_ANDROID:
				CHECK(def_field(out) == PIANO_DEF_F_ANDROID, "default android %#x", out);
				break;
			case PIANO_REQ_DEFAULT_MACOS:
				CHECK(def_field(out) == PIANO_DEF_F_MACOS, "default macos %#x", out);
				break;
			case PIANO_REQ_DEFAULT_UBUNTU:
				CHECK(def_field(out) == PIANO_DEF_F_UBUNTU, "default ubuntu %#x", out);
				break;
			case PIANO_REQ_RESET:
				CHECK(out == 0, "reset %#x", out);
				break;
			}
			/* the default survives a one-shot request, the one-shot survives a default request */
			if (req == PIANO_REQ_ONCE_ANDROID || req == PIANO_REQ_ONCE_MACOS || req == PIANO_REQ_ONCE_UBUNTU ||
			    req == PIANO_REQ_ONCE_CLEAR)
				CHECK(def_field(out) == def_field(v), "default kept %#x->%#x", v, out);
			if ((req == PIANO_REQ_DEFAULT_ANDROID || req == PIANO_REQ_DEFAULT_MACOS ||
			     req == PIANO_REQ_DEFAULT_UBUNTU) && v)
				CHECK(once_field(out) == once_field(v), "once kept %#x->%#x", v, out);
			/* v1 byte-compatibility: the frozen values keep their meaning under the v1 requests; a v1 default
			 * normalizes to the v2 family when a write happens */
			if (req == PIANO_REQ_ONCE_ANDROID && v == 0xA2) CHECK(out == 0xE1, "0xA2 -> once android = 0xE1");
			if (req == PIANO_REQ_ONCE_CLEAR && v == 0xA1) CHECK(out == 0x00, "0xA1 clear = 0x00");
			if (req == PIANO_REQ_ONCE_CLEAR && v == 0xA5) CHECK(out == 0xE4, "0xA5 clear keeps default android");
			if (req == PIANO_REQ_ONCE_ANDROID && v == 0xA4) CHECK(out == 0xE5, "0xA4 + once android = 0xE5");
			if (req == PIANO_REQ_ONCE_ANDROID && v == 0xA6) CHECK(out == 0xE5, "0xA6 replaced = 0xE5");
			if (req == PIANO_REQ_RESET && v == 0xA2) CHECK(out == 0x00, "0xA2 reset = 0x00");
		}
	}
}

static const char *tname(enum piano_target t)
{
	return t == PIANO_TARGET_STOCK ? "stock" : t == PIANO_TARGET_ANDROID ? "android" :
	       t == PIANO_TARGET_MACOS ? "macos" : t == PIANO_TARGET_UBUNTU ? "ubuntu" : "fastboot";
}

/* The table of named cases (UEFI-SWITCH-DESIGN.md §3 + impl-os-switch) */
static void test_named(void)
{
	struct { const char *name; struct piano_sel_in in; enum piano_target want; int write; unsigned nf; } c[] = {
		{ "factory: no key, 0x00 -> macOS", { 1, 0, 1, 0, 0, 1, 0x00 }, PIANO_TARGET_MACOS, 0, 0 },
		{ "vol-up, 0x00 -> Android", { 1, 0, 1, 0, 1, 1, 0x00 }, PIANO_TARGET_ANDROID, 0, 0 },
		{ "vol-down -> fastboot", { 1, 0, 1, 1, 0, 1, 0x00 }, PIANO_TARGET_FASTBOOT, 0, 0 },
		{ "both keys -> fastboot", { 1, 0, 1, 1, 1, 1, 0xA1 }, PIANO_TARGET_FASTBOOT, 0, 0 },
		{ "recovery bootmode -> stock even with a key", { 1, 1, 1, 1, 1, 1, 0xA1 }, PIANO_TARGET_STOCK, 0, 0 },
		{ "poweroff_cg -> stock", { 1, 1, 1, 0, 0, 1, 0x00 }, PIANO_TARGET_STOCK, 0, 0 },
		{ "MMU on -> stock", { 0, 0, 1, 0, 0, 1, 0x00 }, PIANO_TARGET_STOCK, 0, 0 },
		{ "no UEFI payload -> stock", { 1, 0, 0, 0, 0, 1, 0xA1 }, PIANO_TARGET_STOCK, 0, 0 },
		{ "once android -> Android, consumed to 0x00", { 1, 0, 1, 0, 0, 1, 0xA1 }, PIANO_TARGET_ANDROID, 1, 0x00 },
		{ "once android + vol-up -> macOS, consumed", { 1, 0, 1, 0, 1, 1, 0xA1 }, PIANO_TARGET_MACOS, 1, 0x00 },
		{ "default android -> Android, nothing written", { 1, 0, 1, 0, 0, 1, 0xA4 }, PIANO_TARGET_ANDROID, 0, 0 },
		{ "default android + vol-up -> macOS", { 1, 0, 1, 0, 1, 1, 0xA4 }, PIANO_TARGET_MACOS, 0, 0 },
		{ "default android + once macos -> macOS, back to 0xE4 (v2 normalize)", { 1, 0, 1, 0, 0, 1, 0xA6 }, PIANO_TARGET_MACOS, 1, 0xE4 },
		{ "default android + once android -> Android, 0xE4 (v2 normalize)", { 1, 0, 1, 0, 0, 1, 0xA5 }, PIANO_TARGET_ANDROID, 1, 0xE4 },
		{ "once macos on default macos -> macOS, 0x00", { 1, 0, 1, 0, 0, 1, 0xA2 }, PIANO_TARGET_MACOS, 1, 0x00 },
		{ "foreign value -> macOS, untouched", { 1, 0, 1, 0, 0, 1, 0x5C }, PIANO_TARGET_MACOS, 0, 0 },
		{ "foreign value + vol-up -> Android, untouched", { 1, 0, 1, 0, 1, 1, 0x5C }, PIANO_TARGET_ANDROID, 0, 0 },
		{ "unreadable flag -> macOS", { 1, 0, 1, 0, 0, 0, 0xA4 }, PIANO_TARGET_MACOS, 0, 0 },
		{ "both v1 once bits (not ours) -> macOS, untouched", { 1, 0, 1, 0, 0, 1, 0xA3 }, PIANO_TARGET_MACOS, 0, 0 },
		/* v2 */
		{ "once ubuntu (v2) -> Ubuntu, consumed to 0x00", { 1, 0, 1, 0, 0, 1, 0xE3 }, PIANO_TARGET_UBUNTU, 1, 0x00 },
		{ "default ubuntu (v2) -> Ubuntu, nothing written", { 1, 0, 1, 0, 0, 1, 0xE8 }, PIANO_TARGET_UBUNTU, 0, 0 },
		{ "default ubuntu + once macos -> macOS, back to 0xE8", { 1, 0, 1, 0, 0, 1, 0xEA }, PIANO_TARGET_MACOS, 1, 0xE8 },
		{ "default ubuntu + once android -> Android, back to 0xE8", { 1, 0, 1, 0, 0, 1, 0xE9 }, PIANO_TARGET_ANDROID, 1, 0xE8 },
		{ "default ubuntu + once ubuntu -> Ubuntu, back to 0xE8", { 1, 0, 1, 0, 0, 1, 0xEB }, PIANO_TARGET_UBUNTU, 1, 0xE8 },
		{ "once ubuntu + vol-up -> macOS (pair), consumed", { 1, 0, 1, 0, 1, 1, 0xE3 }, PIANO_TARGET_MACOS, 1, 0x00 },
		{ "default ubuntu + vol-up -> macOS, nothing written", { 1, 0, 1, 0, 1, 1, 0xE8 }, PIANO_TARGET_MACOS, 0, 0 },
		{ "default ubuntu + once ubuntu + vol-up -> macOS, 0xE8", { 1, 0, 1, 0, 1, 1, 0xEB }, PIANO_TARGET_MACOS, 1, 0xE8 },
		{ "v1 once android read by v2 -> Android, consumed to 0x00", { 1, 0, 1, 0, 0, 1, 0xA1 }, PIANO_TARGET_ANDROID, 1, 0x00 },
		{ "reserved windows default (0xEC) falls back to macOS", { 1, 0, 1, 0, 0, 1, 0xEC }, PIANO_TARGET_MACOS, 0, 0 },
		{ "0xE0 (nothing set) -> macOS, untouched", { 1, 0, 1, 0, 0, 1, 0xE0 }, PIANO_TARGET_MACOS, 0, 0 },
	};
	unsigned i;
	for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		struct piano_sel_out o = piano_select(&c[i].in);
		CHECK(o.target == c[i].want, "%s: target %s", c[i].name, tname(o.target));
		CHECK(o.write_flag == c[i].write, "%s: write %d", c[i].name, o.write_flag);
		if (c[i].write)
			CHECK(o.new_flag == c[i].nf, "%s: new %#x", c[i].name, o.new_flag);
		CHECK(o.if_write_fails == PIANO_TARGET_MACOS, "%s: fail-safe", c[i].name);
	}
	printf("named cases: %u\n", i);
}

/* Invariants over every input combination and byte value. */
static void test_exhaustive(void)
{
	unsigned v, bits;
	for (bits = 0; bits < 64; bits++) {
		for (v = 0; v < 256; v++) {
			struct piano_sel_in in = { bits & 1, !!(bits & 2), !!(bits & 4), !!(bits & 8), !!(bits & 16), !!(bits & 32), v };
			struct piano_sel_out o = piano_select(&in);
			int pre = !in.can_run || in.bootmode_stock || !in.have_uefi;
			if (pre)
				CHECK(o.target == PIANO_TARGET_STOCK && !o.write_flag, "pre %u %#x", bits, v);
			else if (in.key_down)
				CHECK(o.target == PIANO_TARGET_FASTBOOT && !o.write_flag, "down %u %#x", bits, v);
			/* never a write over a foreign or unread byte, never a write of a non-stored form */
			if (o.write_flag) {
				unsigned vo = 0, vd = 0, no = 0, nd = 0;
				CHECK(in.flag_ok && piano_bootflag_ours(v) && v, "write over %#x", v);
				CHECK(is_stored_form(o.new_flag), "new %#x", o.new_flag);
				CHECK(piano_bootflag_decode(v, &vo, &vd) == 0 && piano_bootflag_decode(o.new_flag, &no, &nd) == 0,
				      "decode write %#x", v);
				CHECK(no == PIANO_ONCE_F_NONE && nd == vd, "consume keeps the default %#x->%#x", v, o.new_flag);
			}
			/* a pending one-shot is always consumed when the selector picks a system */
			if (!pre && !in.key_down && in.flag_ok && piano_bootflag_ours(v) && once_field(v) != PIANO_ONCE_F_NONE)
				CHECK(o.write_flag, "once not consumed %u %#x", bits, v);
			/* and a byte with no one-shot is never written (vol-up flips are this-boot only) */
			if (!pre && !in.key_down && in.flag_ok && piano_bootflag_ours(v) && once_field(v) == PIANO_ONCE_F_NONE)
				CHECK(!o.write_flag, "spurious write %u %#x", bits, v);
			/* the stock path is only reached from the guards; ANDROID, MACOS and UBUNTU are the only picks after them */
			if (!pre && !in.key_down)
				CHECK(o.target == PIANO_TARGET_ANDROID || o.target == PIANO_TARGET_MACOS ||
				      o.target == PIANO_TARGET_UBUNTU, "pick %u %#x", bits, v);
			/* without a key and without any ours-and-set bit, macOS */
			if (!pre && !in.key_down && !in.key_up && (!in.flag_ok || !piano_bootflag_ours(v) || v == 0))
				CHECK(o.target == PIANO_TARGET_MACOS, "default macos %u %#x", bits, v);
			/* the Ubuntu targets always take the UEFI road's write discipline: once consumed, default untouched */
			if (!pre && !in.key_down && o.target == PIANO_TARGET_UBUNTU && once_field(v) == PIANO_ONCE_F_NONE)
				CHECK(def_field(v) == PIANO_DEF_F_UBUNTU, "ubuntu only from the ubuntu fields %#x", v);
		}
	}
}

static void fdt_word(unsigned char *p, unsigned value)
{
	p[0] = (unsigned char)(value >> 24);
	p[1] = (unsigned char)(value >> 16);
	p[2] = (unsigned char)(value >> 8);
	p[3] = (unsigned char)value;
}

static unsigned fdt_fixture(unsigned char *fdt, const char *node, const char *args)
{
	const unsigned structure = 56, prop = structure + 20;
	unsigned length = (unsigned)strlen(args) + 1;
	unsigned end = prop + 12 + ((length + 3) & ~3u);
	unsigned strings = end + 12;
	unsigned total = strings + 9;

	memset(fdt, 0, total);
	fdt_word(fdt, 0xd00dfeedu);
	fdt_word(fdt + 4, total);
	fdt_word(fdt + 8, structure);
	fdt_word(fdt + 12, strings);
	fdt_word(fdt + 16, 40);
	fdt_word(fdt + 20, 17);
	fdt_word(fdt + 24, 16);
	fdt_word(fdt + 32, 9);
	fdt_word(fdt + 36, strings - structure);
	fdt_word(fdt + structure, 1);	/* root */
	fdt_word(fdt + structure + 8, 1);
	memcpy(fdt + structure + 12, node, strlen(node));
	fdt_word(fdt + prop, 3);
	fdt_word(fdt + prop + 4, length);
	memcpy(fdt + prop + 12, args, length);
	fdt_word(fdt + end, 2);
	fdt_word(fdt + end + 4, 2);
	fdt_word(fdt + end + 8, 9);
	memcpy(fdt + strings, "bootargs", 9);
	return total;
}

static void test_fdt(void)
{
	static const char recovery[] = "bootmonitor.bootmode=recovery";
	static const char charging[] = "bootmonitor.bootmode=poweroff_cg";
	unsigned char fdt[256];
	unsigned size = fdt_fixture(fdt, "chosen", "quiet\tbootmonitor.bootmode=recovery\tdebug");
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == 1, "tab-delimited recovery");
	for (unsigned i = 0; i < size; i++)
		CHECK(piano_fdt_has_bootarg(fdt, i, recovery, sizeof(recovery) - 1) == -1, "truncated FDT at %u", i);
	size = fdt_fixture(fdt, "chosen", charging);
	CHECK(piano_fdt_has_bootarg(fdt, size, charging, sizeof(charging) - 1) == 1, "off-mode charging");
	size = fdt_fixture(fdt, "chosen", "alias=bootmonitor.bootmode=recovery bootmonitor.bootmode=recovery-extra");
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == 0, "only exact recovery tokens");
	fdt_word(fdt + size - 13, 0);
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == -1, "bad structure after bootargs takes stock");
	size = fdt_fixture(fdt, "chosen", "quiet");
	{
		const unsigned end = size - 21;
		memmove(fdt + end + 16, fdt + end, size - end);
		memcpy(fdt + end, fdt + 76, 16);
		fdt_word(fdt + end + 4, 4);
		memcpy(fdt + end + 12, "a=b", 4);
		fdt_word(fdt + 4, size + 16);
		fdt_word(fdt + 12, size - 9 + 16);
		fdt_word(fdt + 36, size - 9 + 16 - 56);
		CHECK(piano_fdt_has_bootarg(fdt, size + 16, recovery, sizeof(recovery) - 1) == -1, "duplicate bootargs takes stock");
	}
	size = fdt_fixture(fdt, "other", recovery);
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == 0, "recovery token outside /chosen");
	size = fdt_fixture(fdt, "chosen", recovery);
	fdt_word(fdt + 80, ~0u);
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == -1, "oversized bootargs property");
	size = fdt_fixture(fdt, "chosen", recovery);
	fdt_word(fdt + 84, 9);
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == -1, "out-of-range property name");
	size = fdt_fixture(fdt, "chosen", recovery);
	fdt[88 + strlen(recovery)] = 'X';
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == -1, "unterminated bootargs");
	fdt_word(fdt + 56, 9);
	CHECK(piano_fdt_has_bootarg(fdt, size, recovery, sizeof(recovery) - 1) == -1, "missing FDT root");
	CHECK(piano_fdt_has_bootarg(NULL, size, recovery, sizeof(recovery) - 1) == -1, "missing FDT");
}

int main(void)
{
	test_ours();
	test_decode();
	test_apply();
	test_named();
	test_exhaustive();
	test_fdt();
	printf("%s: %d checks, %d failures\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails != 0;
}
