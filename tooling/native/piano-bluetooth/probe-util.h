/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. All rights reserved. */
/* Pure helpers of piano-bt-probe's pairing and HID modes (no framework calls), so the host tests can check them:
 * the address argument, the bounded windows, the match of an IOHIDDevice property against the target address (bluetoothd's
 * SerialNumber and LocationID forms, either byte order; the Product fallback; the address form for a log line), the HID keyboard
 * usage table (the inverse of the test peer's), the keyboard/mouse input report decoder of the raw L2CAP path, and the escaping
 * of decoded text inside a key=value line. */
#ifndef PIANO_BT_PROBE_UTIL_H
#define PIANO_BT_PROBE_UTIL_H
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline int pbp_hex(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* XX-XX-XX-XX-XX-XX or XX:XX:XX:XX:XX:XX (one separator kind throughout), most significant octet first. */
static inline int pbp_parse_addr(const char *text, uint8_t out[6])
{
    if (!text || strlen(text) != 17) return 0;
    const char sep = text[2];
    if (sep != '-' && sep != ':') return 0;
    for (int i = 0; i < 6; i++) {
        int hi = pbp_hex((unsigned char)text[3 * i]), lo = pbp_hex((unsigned char)text[3 * i + 1]);
        if (hi < 0 || lo < 0 || (i < 5 && text[3 * i + 2] != sep)) return 0;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return 1;
}

/* The form IOBluetooth's deviceWithAddressString: takes. */
static inline void pbp_format_addr(const uint8_t a[6], char out[18])
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 6; i++) {
        out[3 * i] = digits[a[i] >> 4];
        out[3 * i + 1] = digits[a[i] & 15];
        out[3 * i + 2] = i < 5 ? '-' : '\0';
    }
}

/* The last two octets only ("5e-99"): enough to tell the test peer from another paired device without printing an address. */
static inline void pbp_addr_tail(const uint8_t a[6], char out[6])
{
    static const char digits[] = "0123456789abcdef";
    out[0] = digits[a[4] >> 4]; out[1] = digits[a[4] & 15]; out[2] = '-';
    out[3] = digits[a[5] >> 4]; out[4] = digits[a[5] & 15]; out[5] = '\0';
}

/* A registry string names the address when its hex digits, separators (- : space .) ignored, are exactly the 12 of the address. */
static inline int pbp_addr_matches_text(const uint8_t a[6], const char *text)
{
    if (!text) return 0;
    uint8_t got[6];
    int n = 0;
    for (const char *p = text; *p; p++) {
        if (*p == '-' || *p == ':' || *p == ' ' || *p == '.') continue;
        int v = pbp_hex((unsigned char)*p);
        if (v < 0 || n >= 12) return 0;
        if (n % 2 == 0) got[n / 2] = (uint8_t)(v << 4);
        else got[n / 2] |= (uint8_t)v;
        n++;
    }
    return n == 12 && !memcmp(got, a, 6);
}

/* The first XX?XX?XX?XX?XX?XX (separator - or :) inside a longer string, e.g. a type prefix before the address. */
static inline int pbp_find_addr(const char *text, uint8_t out[6])
{
    if (!text) return 0;
    size_t n = strlen(text);
    for (size_t i = 0; i + 17 <= n; i++) {
        char window[18];
        memcpy(window, text + i, 17);
        window[17] = '\0';
        if ((i == 0 || !isxdigit((unsigned char)text[i - 1])) && (i + 17 == n || !isxdigit((unsigned char)text[i + 17])) &&
            pbp_parse_addr(window, out))
            return 1;
    }
    return 0;
}

/* A registry or framework string names the address: the 12 digits alone (separators ignored) or an address inside it. */
static inline int pbp_text_has_addr(const uint8_t a[6], const char *text)
{
    uint8_t found[6];
    if (pbp_addr_matches_text(a, text)) return 1;
    return pbp_find_addr(text, found) && !memcmp(found, a, 6);
}

/* Six raw bytes in either order (BluetoothDeviceAddress order, or the little-endian HCI order). */
static inline int pbp_addr_matches_bytes(const uint8_t a[6], const uint8_t *b, size_t n)
{
    if (!b || n != 6) return 0;
    if (!memcmp(a, b, 6)) return 1;
    for (int i = 0; i < 6; i++)
        if (a[i] != b[5 - i]) return 0;
    return 1;
}

/* --hid-watch's registry match. 27.3 bluetoothd's IOHIDUserDevice for a Classic HID device ("Creating IOHIDUserDevice for
 * device") carries SerialNumber = the address as "%02X:%02X:%02X:%02X:%02X:%02X" of its six bytes and LocationID = their last
 * four, the top bit of the third byte cleared; its own HID profile looks the device up again by SerialNumber (or DeviceAddress,
 * '-' for ':') from HardwareAddressToCString. Both are taken here in the address's order and byte-reversed (the HCI
 * little-endian order, should a layer on the way have kept it). 1 forward, 2 reversed, 0 no. */
static inline void pbp_addr_reverse(const uint8_t a[6], uint8_t out[6])
{
    for (int i = 0; i < 6; i++) out[i] = a[5 - i];
}
static inline int pbp_hid_text_names_addr(const uint8_t a[6], const char *text)
{
    uint8_t r[6];
    if (pbp_text_has_addr(a, text)) return 1;
    pbp_addr_reverse(a, r);
    return pbp_text_has_addr(r, text) ? 2 : 0;
}
static inline uint32_t pbp_bt_location_id(const uint8_t a[6])
{
    return (uint32_t)(a[2] & 0x7f) << 24 | (uint32_t)a[3] << 16 | (uint32_t)a[4] << 8 | a[5];
}
static inline int pbp_location_names_addr(const uint8_t a[6], long long value)
{
    uint8_t r[6];
    if (value < 0 || value > 0x7fffffffLL) return 0;
    if ((uint32_t)value == pbp_bt_location_id(a)) return 1;
    pbp_addr_reverse(a, r);
    return (uint32_t)value == pbp_bt_location_id(r) ? 2 : 0;
}

/* The shape of a registry address string without the address, for a log line: "colon-upper", "dash-lower", "plain-upper",
 * "mixed" (a separator or case mix), "other" (not an address: never printed), "none" (NULL); TAIL gets the last two octets as
 * written ("5e-99", lower case) for an address, else "none". */
static inline const char *pbp_addr_text_form(const char *text, char tail[6])
{
    memcpy(tail, "none", 5);
    if (!text) return "none";
    char hex[12];
    int n = 0, upper = 0, lower = 0;
    char sep = 0;
    int seps = 0, mixed_sep = 0;
    for (const char *p = text; *p; p++) {
        if (*p == ':' || *p == '-') {
            if (sep && *p != sep) mixed_sep = 1;
            sep = *p;
            seps++;
            continue;
        }
        if (pbp_hex((unsigned char)*p) < 0 || n >= 12) return "other";
        if (*p >= 'A' && *p <= 'F') upper = 1;
        if (*p >= 'a' && *p <= 'f') lower = 1;
        hex[n++] = (char)tolower((unsigned char)*p);
    }
    if (n != 12 || (seps != 0 && seps != 5)) return "other";
    tail[0] = hex[8]; tail[1] = hex[9]; tail[2] = '-'; tail[3] = hex[10]; tail[4] = hex[11]; tail[5] = '\0';
    if (mixed_sep || (upper && lower)) return "mixed";
    const int up = upper || !lower;   /* digits only: called upper */
    if (!sep) return up ? "plain-upper" : "plain-lower";
    if (sep == ':') return up ? "colon-upper" : "colon-lower";
    return up ? "dash-upper" : "dash-lower";
}

/* The fallback when no IOHIDDevice names the address: a Bluetooth-transport IOHIDDevice whose Product is the target's name
 * (IOBluetooth's name for the address, or --hid-watch's product=NAME), taken only when exactly one does. Names compare
 * ASCII case-insensitively, both non-empty. */
static inline int pbp_product_matches(const char *product, const char *want)
{
    if (!product || !want || !*product || !*want) return 0;
    for (; *product && *want; product++, want++)
        if (tolower((unsigned char)*product) != tolower((unsigned char)*want)) return 0;
    return !*product && !*want;
}
static inline int pbp_hid_fallback_ok(unsigned address_matches, unsigned product_candidates)
{
    return address_matches == 0 && product_candidates == 1;
}

/* A decimal window in [lo, hi], else 0. */
static inline long pbp_bounded(const char *text, long lo, long hi)
{
    if (!text || !*text) return 0;
    char *end = NULL;
    long v = strtol(text, &end, 10);
    return end && !*end && v >= lo && v <= hi ? v : 0;
}

/* HID keyboard page usage -> ASCII (US layout), 0 when the usage has no character. */
static inline int pbp_usage_char(unsigned usage, int shift)
{
    if (usage >= 0x04 && usage <= 0x1d) return (shift ? 'A' : 'a') + (int)(usage - 0x04);
    if (usage >= 0x1e && usage <= 0x26) return shift ? "!@#$%^&*("[usage - 0x1e] : '1' + (int)(usage - 0x1e);
    switch (usage) {
    case 0x27: return shift ? ')' : '0';
    case 0x28: return '\n';
    case 0x2b: return '\t';
    case 0x2c: return ' ';
    case 0x2d: return shift ? '_' : '-';
    case 0x2e: return shift ? '+' : '=';
    case 0x2f: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    default: return 0;
    }
}

/* Decoded text inside a key=value line: [A-Za-z0-9._-] as is, everything else %XX. Truncated at cap (always terminated). */
static inline void pbp_text_append(char *buf, size_t cap, int ch)
{
    size_t len = strlen(buf);
    if (isalnum(ch) || ch == '.' || ch == '_' || ch == '-') {
        if (len + 1 < cap) { buf[len] = (char)ch; buf[len + 1] = '\0'; }
        return;
    }
    static const char digits[] = "0123456789ABCDEF";
    if (len + 3 < cap) {
        buf[len] = '%'; buf[len + 1] = digits[(ch >> 4) & 15]; buf[len + 2] = digits[ch & 15]; buf[len + 3] = '\0';
    }
}

/* The raw interrupt-channel reports of a Bluetooth HID keyboard/mouse: 0xA1 (DATA, Input), report ID, payload. Report 1 =
 * keyboard (modifiers, reserved, six key slots), report 2 = mouse (buttons, dx, dy[, wheel]): the test peer's descriptor, and the
 * Bluetooth HID boot protocol's IDs (which keep the ID byte, unlike USB boot reports). Any other report is only counted. */
struct pbp_hid_state {
    unsigned long reports, keyboard_reports, mouse_reports, other_reports, key_downs, button_presses;
    long dx, dy, wheel;
    uint8_t keys[6];
    uint8_t buttons;
    char text[256];
};

static inline void pbp_hid_keyboard(struct pbp_hid_state *s, uint8_t mods, const uint8_t *keys)
{
    const int shift = (mods & 0x22) != 0;
    s->keyboard_reports++;
    for (int i = 0; i < 6; i++) {
        uint8_t k = keys[i];
        if (k < 0x04) continue;  /* none / ErrorRollOver / POSTFail / undefined */
        int held = 0;
        for (int j = 0; j < 6; j++) held |= s->keys[j] == k;
        if (held) continue;
        s->key_downs++;
        int ch = pbp_usage_char(k, shift);
        if (ch) pbp_text_append(s->text, sizeof s->text, ch);
    }
    memcpy(s->keys, keys, 6);
}

static inline void pbp_hid_report(struct pbp_hid_state *s, const uint8_t *d, size_t n)
{
    if (!d || n < 2 || d[0] != 0xa1) return;
    s->reports++;
    if (d[1] == 1 && n >= 10) {
        pbp_hid_keyboard(s, d[2], d + 4);
    } else if (d[1] == 2 && n >= 5) {
        s->mouse_reports++;
        uint8_t b = d[2];
        s->button_presses += (unsigned long)__builtin_popcount((unsigned)(b & ~s->buttons));
        s->buttons = b;
        s->dx += (int8_t)d[3];
        s->dy += (int8_t)d[4];
        if (n >= 6) s->wheel += (int8_t)d[5];
    } else {
        s->other_reports++;
    }
}
#endif
