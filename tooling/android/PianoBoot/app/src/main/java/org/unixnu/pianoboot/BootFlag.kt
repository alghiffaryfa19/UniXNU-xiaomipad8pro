package org.unixnu.pianoboot

/**
 * The piano boot flag codec, byte for byte identical to firmware/selector/bootflag.h (v2) and
 * tooling/switch/bootflag.sh. One byte, SID 0 SDAM 0x7100 (PPID 0x071) offset 0x49.
 *
 *  0x00          baseline: nothing pending, default macOS (also the stored "default macOS, no one-shot")
 *  0xA0 | bits   v1 family, frozen: bit0 once Android, bit1 once macOS, bit2 default Android; at most one
 *                ONCE bit (0xA3/0xA7 are foreign)
 *  0xE0 | bits   v2 family, what every writer stores: bits 1:0 ONCE (none/Android/macOS/Ubuntu),
 *                bits 3:2 DEFAULT (macOS/Android/Ubuntu/Windows-reserved)
 *  anything else foreign: never written; the selector boots macOS
 */
object BootFlag {
    const val OFFSET: Int = 0x49

    const val MAGIC: Int = 0xA0          /* v1 family */
    const val MAGIC_MASK: Int = 0xF8     /* v1: magic nibble + reserved bit 3 */
    const val ONCE_ANDROID_V1: Int = 0x01
    const val ONCE_MACOS_V1: Int = 0x02
    const val DEFAULT_ANDROID_V1: Int = 0x04
    const val ONCE_MASK: Int = 0x03
    const val MAGIC2: Int = 0xE0         /* v2 family */
    const val MAGIC2_MASK: Int = 0xF0
    const val DEF_SHIFT: Int = 2
    const val DEF_MASK: Int = 0x0C

    /* v2 ONCE field (bits 1:0) */
    const val ONCE_F_NONE: Int = 0
    const val ONCE_F_ANDROID: Int = 1
    const val ONCE_F_MACOS: Int = 2
    const val ONCE_F_UBUNTU: Int = 3

    /* v2 DEFAULT field (bits 3:2); macOS is 0 so "nothing pending" stores 0x00 */
    const val DEF_F_MACOS: Int = 0
    const val DEF_F_ANDROID: Int = 1
    const val DEF_F_UBUNTU: Int = 2
    const val DEF_F_WINDOWS: Int = 3 /* reserved, never stored */

    /** Requests (enum piano_bootflag_req); 9/10 are reserved for the Windows picker and refused. */
    enum class Req(val num: Int) {
        ONCE_ANDROID(1), ONCE_MACOS(2), ONCE_CLEAR(3), DEFAULT_ANDROID(4),
        DEFAULT_MACOS(5), RESET(6), ONCE_UBUNTU(7), DEFAULT_UBUNTU(8),
        ONCE_WINDOWS(9), DEFAULT_WINDOWS(10);

        /** True when the request targets the ONCE field (a next-boot-only choice). */
        val isOnce: Boolean
            get() = this == ONCE_ANDROID || this == ONCE_MACOS || this == ONCE_UBUNTU
    }

    /** 1 when the byte is ours (or the 0x00 baseline), 0 when another writer owns it. */
    fun ours(v: Int): Boolean {
        if (v == 0) return true
        if (v and MAGIC2_MASK == MAGIC2) return true
        return v and MAGIC_MASK == MAGIC && v and ONCE_MASK != ONCE_MASK
    }

    /** The v2 fields of a byte that is ours; null when it is foreign. */
    fun decode(v: Int): Pair<Int, Int>? {
        if (!ours(v)) return null
        val once = if (v == 0) ONCE_F_NONE else v and ONCE_MASK
        val def = if (v and MAGIC2_MASK == MAGIC2) {
            (v shr DEF_SHIFT) and 0x3
        } else {
            if (v and DEFAULT_ANDROID_V1 != 0) DEF_F_ANDROID else DEF_F_MACOS
        }
        return Pair(once, def)
    }

    /** The stored form of a (once, default) pair: 0x00 when nothing is pending. */
    fun encode(once: Int, def: Int): Int {
        if (once == ONCE_F_NONE && def == DEF_F_MACOS) return 0
        return MAGIC2 or (once and 0x3) or ((def and 0x3) shl DEF_SHIFT)
    }

    /**
     * The new byte for a request on the byte read now; null when the byte is not ours (never write),
     * the request is unknown, or it is a reserved WINDOWS one.
     */
    fun apply(old: Int, req: Req): Int? {
        val (once0, def0) = decode(old) ?: return null
        var once = once0
        var def = def0
        when (req) {
            Req.ONCE_ANDROID -> once = ONCE_F_ANDROID
            Req.ONCE_MACOS -> once = ONCE_F_MACOS
            Req.ONCE_UBUNTU -> once = ONCE_F_UBUNTU
            Req.ONCE_CLEAR -> once = ONCE_F_NONE
            Req.DEFAULT_ANDROID -> def = DEF_F_ANDROID
            Req.DEFAULT_MACOS -> def = DEF_F_MACOS
            Req.DEFAULT_UBUNTU -> def = DEF_F_UBUNTU
            Req.RESET -> { once = ONCE_F_NONE; def = DEF_F_MACOS }
            else -> return null
        }
        return encode(once, def)
    }

    /** What a selector honours: v1 builds know only the frozen 0xA0 family; v2 knows both. */
    enum class SelectorKind { NONE, V1, V2 }

    /** The requests a selector kind honours. Windows (9/10) is refused everywhere today. */
    fun allowedRequests(kind: SelectorKind): List<Req> = when (kind) {
        SelectorKind.NONE -> emptyList()
        SelectorKind.V1 -> listOf(
            Req.ONCE_ANDROID, Req.ONCE_MACOS, Req.ONCE_CLEAR,
            Req.DEFAULT_ANDROID, Req.DEFAULT_MACOS, Req.RESET
        )
        SelectorKind.V2 -> listOf(
            Req.ONCE_ANDROID, Req.ONCE_MACOS, Req.ONCE_UBUNTU, Req.ONCE_CLEAR,
            Req.DEFAULT_ANDROID, Req.DEFAULT_MACOS, Req.DEFAULT_UBUNTU, Req.RESET
        )
    }

    /**
     * Legacy (v1-selector) apply: the old selector knows only the frozen 0xA0 family (bit 0 once
     * Android, bit 1 once macOS, bit 2 default Android), so a write targeting it must store THAT
     * family — a v2 byte would read as foreign there and fail-safe to macOS. The v2 fields are the
     * input; Ubuntu has no v1 encoding and is refused. Same "0x00 when nothing pending" stored form.
     */
    fun applyV1(old: Int, req: Req): Int? {
        val (once0, def0) = decode(old) ?: return null
        var once = once0
        var def = def0
        when (req) {
            Req.ONCE_ANDROID -> once = ONCE_F_ANDROID
            Req.ONCE_MACOS -> once = ONCE_F_MACOS
            Req.ONCE_CLEAR -> once = ONCE_F_NONE
            Req.DEFAULT_ANDROID -> def = DEF_F_ANDROID
            Req.DEFAULT_MACOS -> def = DEF_F_MACOS
            Req.RESET -> { once = ONCE_F_NONE; def = DEF_F_MACOS }
            else -> return null /* Ubuntu/Windows: no legacy encoding, never written */
        }
        return encodeV1(once, def)
    }

    /** The v1 stored form: 0xA0 | once-bit | default-Android-bit, 0x00 when nothing is pending. */
    fun encodeV1(once: Int, def: Int): Int {
        if (once == ONCE_F_NONE && def == DEF_F_MACOS) return 0
        val onceBits = when (once) {
            ONCE_F_ANDROID -> ONCE_ANDROID_V1
            ONCE_F_MACOS -> ONCE_MACOS_V1
            else -> 0
        }
        val defBits = if (def == DEF_F_ANDROID) DEFAULT_ANDROID_V1 else 0
        return MAGIC or onceBits or defBits
    }

    /** Human description, mirroring bootflag.sh describe (English side; the UI maps it to strings). */
    fun hex(v: Int): String = "0x%02x".format(v)
}
