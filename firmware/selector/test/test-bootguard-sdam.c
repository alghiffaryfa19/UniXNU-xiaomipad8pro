/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Exhaustive host unit tests for firmware/selector/bootguard_sdam.h:
 *   - All 256 byte values (0x00..0xFF) + out-of-range values
 *   - Foreign-byte detection and strict non-overwrite guarantee
 *   - Count transitions: 0 -> 1 (0x51) -> 2+rollback (0x56) -> halt (0x58) -> manual restart -> 0x51
 *   - Escalation when count == 1 and no rollback payload exists
 *   - USB-present -> HALT_FASTBOOT vs unplugged / low-battery (< 3600 mV) -> HALT_SHUTDOWN
 *   - Healthy clear value (0x00 only when ours, refused on foreign)
 */
#include <stdio.h>
#include "bootguard_sdam.h"

static int fails, checks;
#define CHECK(c, ...) do { \
	checks++; \
	if (!(c)) { \
		fails++; \
		printf("FAIL %s:%d: ", __FILE__, __LINE__); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static void test_ours_and_decode(void)
{
	unsigned v;

	CHECK(PIANO_BOOTGUARD_PPID == 0x071u, "PPID must be 0x071");
	CHECK(PIANO_BOOTGUARD_OFFSET == 0x4Au, "offset must be 0x4A");
	CHECK(PIANO_BOOTGUARD_MAGIC == 0x50u, "magic nibble must be 0x50");

	for (v = 0; v < 256; v++) {
		int want_ours = (v == 0x00u) || ((v & 0xF0u) == 0x50u);
		CHECK(piano_bootguard_ours(v) == want_ours, "ours(%#04x) = %d, want %d", v, piano_bootguard_ours(v), want_ours);
		if (want_ours) {
			CHECK(piano_bootguard_count(v) == (v & 0x03u), "count(%#04x)", v);
			CHECK(piano_bootguard_flags(v) == (v & 0x0Cu), "flags(%#04x)", v);
		} else {
			CHECK(piano_bootguard_count(v) == 0u, "foreign count(%#04x) must be 0", v);
			CHECK(piano_bootguard_flags(v) == 0u, "foreign flags(%#04x) must be 0", v);
		}
	}
	/* Out-of-byte range values must never be considered ours */
	CHECK(!piano_bootguard_ours(0x100u), "0x100 not ours");
	CHECK(!piano_bootguard_ours(0x150u), "0x150 not ours");
	CHECK(!piano_bootguard_ours(~0u), "~0u not ours");

	/* Encode invariants */
	CHECK(piano_bootguard_encode(0, 0) == 0x00u, "encode(0,0) == 0x00");
	CHECK(piano_bootguard_encode(1, 0) == 0x51u, "encode(1,0) == 0x51");
	CHECK(piano_bootguard_encode(2, PIANO_BOOTGUARD_FLAG_ROLLBACK) == 0x56u, "encode(2,RB) == 0x56");
	CHECK(piano_bootguard_encode(0, PIANO_BOOTGUARD_FLAG_LAST_FAIL) == 0x58u, "encode(0,LF) == 0x58");
}

static void test_clear_value(void)
{
	unsigned v, out;

	for (v = 0; v < 256; v++) {
		out = 0xEEu;
		int rc = piano_bootguard_clear_value(v, &out);
		if (piano_bootguard_ours(v)) {
			CHECK(rc == 0 && out == 0x00u, "clear(%#04x) -> rc=%d out=%#04x", v, rc, out);
		} else {
			CHECK(rc == -1 && out == 0xEEu, "foreign clear(%#04x) must refuse without writing out", v);
		}
	}
}

static void test_state_sequences(void)
{
	struct piano_bootguard_decision d;
	unsigned clear_out = 0xFFu;

	/* Sequence 1: full loop with rollback + USB attached + healthy battery -> fastboot -> manual restart */
	d = piano_bootguard_next_action(0x00u, 1, 1, 4100u);
	CHECK(d.action == PIANO_BG_NORMAL && d.write_byte == 1 && d.next_byte == 0x51u && d.prev_count == 0u,
	      "attempt 0 -> NORMAL 0x51");

	/* Attempt 1 failed before XNU cleared 0x4A -> next boot sees 0x51 -> ROLLBACK 0x56 */
	d = piano_bootguard_next_action(d.next_byte, 1, 1, 4100u);
	CHECK(d.action == PIANO_BG_ROLLBACK && d.write_byte == 1 && d.next_byte == 0x56u && d.prev_count == 1u,
	      "attempt 1 with rollback -> ROLLBACK 0x56");

	/* Rollback also failed -> next boot sees 0x56 -> HALT_FASTBOOT (USB present, battery OK) -> 0x58 */
	d = piano_bootguard_next_action(d.next_byte, 1, 1, 4100u);
	CHECK(d.action == PIANO_BG_HALT_FASTBOOT && d.write_byte == 1 && d.next_byte == 0x58u && d.prev_count == 2u,
	      "attempt 2 on USB + 4100mV -> HALT_FASTBOOT 0x58");

	/* Next intentional power-on sees 0x58 (count=0, LAST_FAILED) -> NORMAL 0x51 (not locked out!) */
	d = piano_bootguard_next_action(d.next_byte, 1, 1, 4100u);
	CHECK(d.action == PIANO_BG_NORMAL && d.write_byte == 1 && d.next_byte == 0x51u && d.prev_count == 0u,
	      "post-halt 0x58 -> NORMAL 0x51");

	/* Healthy boot disarms 0x51 -> 0x00 */
	CHECK(piano_bootguard_clear_value(d.next_byte, &clear_out) == 0 && clear_out == 0x00u,
	      "healthy disarm 0x51 -> 0x00");

	/* Sequence 2: unplugged overnight -> HALT_SHUTDOWN */
	d = piano_bootguard_next_action(0x56u, 1, 0, 4100u);
	CHECK(d.action == PIANO_BG_HALT_SHUTDOWN && d.write_byte == 1 && d.next_byte == 0x58u,
	      "unplugged halt -> HALT_SHUTDOWN 0x58");

	/* Sequence 3: USB plugged in BUT battery critically low (< 3600 mV) -> HALT_SHUTDOWN */
	d = piano_bootguard_next_action(0x56u, 1, 1, 3599u);
	CHECK(d.action == PIANO_BG_HALT_SHUTDOWN && d.write_byte == 1 && d.next_byte == 0x58u,
	      "USB + 3599mV -> HALT_SHUTDOWN");
	d = piano_bootguard_next_action(0x56u, 1, 1, 3600u);
	CHECK(d.action == PIANO_BG_HALT_FASTBOOT && d.write_byte == 1 && d.next_byte == 0x58u,
	      "USB + 3600mV boundary -> HALT_FASTBOOT");

	/* Sequence 4: unknown battery voltage (0 mV) follows usb_present */
	d = piano_bootguard_next_action(0x56u, 1, 1, 0u);
	CHECK(d.action == PIANO_BG_HALT_FASTBOOT && d.next_byte == 0x58u, "USB + batt 0 (unknown) -> FASTBOOT");
	d = piano_bootguard_next_action(0x56u, 1, 0, 0u);
	CHECK(d.action == PIANO_BG_HALT_SHUTDOWN && d.next_byte == 0x58u, "no USB + batt 0 (unknown) -> SHUTDOWN");

	/* Sequence 5: count == 1 with NO rollback escalates straight to halt */
	d = piano_bootguard_next_action(0x51u, 0, 1, 4000u);
	CHECK(d.action == PIANO_BG_HALT_FASTBOOT && d.write_byte == 1 && d.next_byte == 0x58u && d.prev_count == 1u,
	      "count 1 without rollback on USB -> HALT_FASTBOOT");
	d = piano_bootguard_next_action(0x51u, 0, 0, 4000u);
	CHECK(d.action == PIANO_BG_HALT_SHUTDOWN && d.write_byte == 1 && d.next_byte == 0x58u && d.prev_count == 1u,
	      "count 1 without rollback unplugged -> HALT_SHUTDOWN");
}

static void test_exhaustive_256(void)
{
	static const unsigned batt_cases[] = { 0u, 1u, 3200u, 3599u, 3600u, 4200u };
	unsigned v, b;
	int rb, usb;

	for (v = 0; v < 256; v++) {
		for (rb = 0; rb <= 1; rb++) {
			for (usb = 0; usb <= 1; usb++) {
				for (b = 0; b < sizeof(batt_cases) / sizeof(batt_cases[0]); b++) {
					unsigned mv = batt_cases[b];
					struct piano_bootguard_decision d = piano_bootguard_next_action(v, rb, usb, mv);
					if (!piano_bootguard_ours(v)) {
						CHECK(d.action == PIANO_BG_FOREIGN_BYPASS,
						      "foreign %#04x must bypass", v);
						CHECK(d.write_byte == 0 && d.next_byte == v,
						      "foreign %#04x must NEVER write", v);
						continue;
					}
					/* Every write produced by our state machine must be ours and non-zero */
					CHECK(d.write_byte == 1, "ours %#04x must write next state", v);
					CHECK(piano_bootguard_ours(d.next_byte) && d.next_byte != 0x00u,
					      "next_byte %#04x from %#04x must be ours and non-zero", d.next_byte, v);
					unsigned c = v & 0x03u;
					if (c == 0u) {
						CHECK(d.action == PIANO_BG_NORMAL && d.next_byte == 0x51u,
						      "%#04x count=0 -> NORMAL 0x51", v);
					} else if (c == 1u && rb) {
						CHECK(d.action == PIANO_BG_ROLLBACK && d.next_byte == 0x56u,
						      "%#04x count=1 rb -> ROLLBACK 0x56", v);
					} else {
						int low = (mv > 0u && mv < PIANO_BOOTGUARD_LOW_BATT_MV);
						enum piano_bootguard_action want = (usb && !low)
							? PIANO_BG_HALT_FASTBOOT : PIANO_BG_HALT_SHUTDOWN;
						CHECK(d.action == want && d.next_byte == 0x58u,
						      "%#04x rb=%d usb=%d mv=%u -> halt %d (got %d, next %#04x)",
						      v, rb, usb, mv, want, d.action, d.next_byte);
					}
				}
			}
		}
	}
}

int main(void)
{
	test_ours_and_decode();
	test_clear_value();
	test_state_sequences();
	test_exhaustive_256();
	printf("%s: bootguard_sdam %d checks, %d failures\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails != 0;
}
