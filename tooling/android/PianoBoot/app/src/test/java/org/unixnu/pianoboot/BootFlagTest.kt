package org.unixnu.pianoboot

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The app's codec must be identical to firmware/selector/bootflag.h. The test PARSES the header (it
 * never retypes a constant): macros and the piano_bootflag_req enum numbers come from the header text,
 * a tiny reference evaluator mirrors the header's inline logic, and the app's BootFlag must agree with
 * it over every byte value, every (once, default) pair and every request.
 */
class BootFlagTest {
    private val h = Header.parse()

    // ---- the header parser -----------------------------------------------------------------------------------------

    private class Header(val m: Map<String, Int>, val reqs: Map<String, Int>) {
        companion object {
            fun parse(): Header {
                val f = locate("firmware/selector/bootflag.h")
                    ?: throw AssertionError("bootflag.h not found above ${System.getProperty("user.dir")}")
                val text = f.readText()
                    .replace(Regex("/\\*.*?\\*/", RegexOption.DOT_MATCHES_ALL), "") // strip /* */ comments
                val m = HashMap<String, Int>()
                for (e in Regex("#define\\s+(PIANO_[A-Z0-9_]+)\\s+(?:0x([0-9A-Fa-f]+)u?|(\\d+)u?)").findAll(text)) {
                    val hex = e.groupValues[2]
                    m[e.groupValues[1]] = if (hex.isNotEmpty()) hex.toInt(16) else e.groupValues[3].toInt()
                }
                val reqs = HashMap<String, Int>()
                for (e in Regex("PIANO_REQ_([A-Z_]+)\\s*=\\s*(\\d+)").findAll(text)) {
                    reqs[e.groupValues[1]] = e.groupValues[2].toInt()
                }
                return Header(m, reqs)
            }

            private fun locate(rel: String): java.io.File? {
                var d = java.io.File(System.getProperty("user.dir") ?: ".")
                repeat(6) {
                    val f = java.io.File(d, rel)
                    if (f.isFile) return f
                    d = d.parentFile ?: return null
                }
                return null
            }
        }

        fun c(name: String): Int = m[name] ?: throw AssertionError("missing define $name in bootflag.h")
        fun req(name: String): Int = reqs[name] ?: throw AssertionError("missing enum $name in bootflag.h")
    }

    // ---- reference evaluator, mirroring bootflag.h's inline logic from the parsed constants -------------------------

    private fun refOurs(v: Int): Boolean {
        if (v == 0) return true
        if (v and h.c("PIANO_BOOTFLAG_MAGIC2_MASK") == h.c("PIANO_BOOTFLAG_MAGIC2")) return true
        return v and h.c("PIANO_BOOTFLAG_MAGIC_MASK") == h.c("PIANO_BOOTFLAG_MAGIC") &&
            v and h.c("PIANO_BOOTFLAG_ONCE_MASK") != h.c("PIANO_BOOTFLAG_ONCE_MASK")
    }

    private fun refDecode(v: Int): Pair<Int, Int>? {
        if (!refOurs(v)) return null
        val once = if (v == 0) h.c("PIANO_ONCE_F_NONE") else
            (v shr h.c("PIANO_BOOTFLAG_ONCE_SHIFT")) and h.c("PIANO_BOOTFLAG_ONCE_MASK")
        val def = if (v and h.c("PIANO_BOOTFLAG_MAGIC2_MASK") == h.c("PIANO_BOOTFLAG_MAGIC2"))
            (v shr h.c("PIANO_BOOTFLAG_DEF_SHIFT")) and 0x3
        else if (v and h.c("PIANO_BOOTFLAG_DEFAULT_ANDROID") != 0) h.c("PIANO_DEF_F_ANDROID")
        else h.c("PIANO_DEF_F_MACOS")
        return Pair(once, def)
    }

    private fun refEncode(once: Int, def: Int): Int {
        if (once == h.c("PIANO_ONCE_F_NONE") && def == h.c("PIANO_DEF_F_MACOS")) return 0
        return h.c("PIANO_BOOTFLAG_MAGIC2") or
            ((once and 0x3) shl h.c("PIANO_BOOTFLAG_ONCE_SHIFT")) or
            ((def and 0x3) shl h.c("PIANO_BOOTFLAG_DEF_SHIFT"))
    }

    private fun refApply(old: Int, reqNum: Int): Int? {
        val (o0, d0) = refDecode(old) ?: return null
        var once = o0
        var def = d0
        when (reqNum) {
            h.req("ONCE_ANDROID") -> once = h.c("PIANO_ONCE_F_ANDROID")
            h.req("ONCE_MACOS") -> once = h.c("PIANO_ONCE_F_MACOS")
            h.req("ONCE_UBUNTU") -> once = h.c("PIANO_ONCE_F_UBUNTU")
            h.req("ONCE_CLEAR") -> once = h.c("PIANO_ONCE_F_NONE")
            h.req("DEFAULT_ANDROID") -> def = h.c("PIANO_DEF_F_ANDROID")
            h.req("DEFAULT_MACOS") -> def = h.c("PIANO_DEF_F_MACOS")
            h.req("DEFAULT_UBUNTU") -> def = h.c("PIANO_DEF_F_UBUNTU")
            h.req("RESET") -> { once = h.c("PIANO_ONCE_F_NONE"); def = h.c("PIANO_DEF_F_MACOS") }
            else -> return null // ONCE_WINDOWS / DEFAULT_WINDOWS and everything unknown: refused
        }
        return refEncode(once, def)
    }

    // ---- the tables ------------------------------------------------------------------------------------------------

    private val appReqByNum: Map<Int, BootFlag.Req> = BootFlag.Req.values().associateBy { it.num }

    @Test
    fun headerYieldsTheExpectedShapes() {
        assertEquals(0x49, h.c("PIANO_BOOTFLAG_OFFSET"))
        assertEquals(10, h.reqs.size)
        assertEquals(1, h.req("ONCE_ANDROID"))
        assertEquals(10, h.req("DEFAULT_WINDOWS"))
    }

    @Test
    fun oursMatchesHeaderOverEveryByte() {
        for (v in 0..255) assertEquals("ours($v)", refOurs(v), BootFlag.ours(v))
        // the frozen documented families
        for (v in listOf(0x00, 0xA0, 0xA1, 0xA2, 0xA4, 0xA5, 0xA6)) assertTrue(BootFlag.ours(v))
        for (v in listOf(0xA3, 0xA7, 0xB1, 0x51, 0xFF, 0xF0)) assertFalse(BootFlag.ours(v))
    }

    @Test
    fun decodeMatchesHeaderOverEveryByte() {
        for (v in 0..255) {
            val ref = refDecode(v)
            val app = BootFlag.decode(v)
            assertEquals("decode($v)", ref, app)
            if (ref == null) continue
            when {
                // "nothing pending" inputs 0x00, 0xA0 and 0xE0 all decode to (none, macOS) and their
                // stored form is 0x00 (bootflag.h: 0xA0/0xE0 are valid-but-unstored)
                ref.first == 0 && ref.second == 0 ->
                    assertEquals(0, BootFlag.encode(ref.first, ref.second))
                // the v2 family is the stored form: its pending bytes round-trip exactly
                v and h.c("PIANO_BOOTFLAG_MAGIC2_MASK") == h.c("PIANO_BOOTFLAG_MAGIC2") ->
                    assertEquals(v, BootFlag.encode(ref.first, ref.second))
                // the frozen 0xA0 family is honoured as input only: decode, then re-encode -> the v2
                // stored form (0xA1 -> (once Android) -> 0xE1, 0xA5 -> (once Android, def Android) -> 0xE5)
                else -> assertEquals(
                    h.c("PIANO_BOOTFLAG_MAGIC2") or ref.first or (ref.second shl 2),
                    BootFlag.encode(ref.first, ref.second))
            }
        }
        // 0xA0 decodes to "nothing pending" and its stored form is 0x00 (bootflag.h: valid-but-unstored)
        assertEquals(Pair(0, 0), BootFlag.decode(0xA0))
        assertEquals(0x00, BootFlag.encode(0, 0))
    }

    @Test
    fun encodeCoversAllFieldPairsAndCollapsesToZero() {
        for (once in 0..3) for (def in 0..3) {
            assertEquals("encode($once,$def)", refEncode(once, def), BootFlag.encode(once, def))
        }
        assertEquals(0x00, BootFlag.encode(0, 0))
        assertEquals(0xE1, BootFlag.encode(1, 0))
        assertEquals(0xE3, BootFlag.encode(3, 0))
        assertEquals(0xE8, BootFlag.encode(0, 2))
        assertEquals(0xEF, BootFlag.encode(3, 3)) // windows-reserved code encodes but is never offered
    }

    @Test
    fun applyMatchesHeaderOverOurBytesAndAllRequests() {
        val olds = listOf(0x00, 0xA0, 0xA1, 0xA2, 0xA4, 0xA5, 0xA6, 0xE0, 0xE3, 0xE8, 0xEC)
        for (old in olds) {
            for ((name, num) in h.reqs) {
                val req = appReqByNum[num] ?: throw AssertionError("app misses request #$num $name")
                assertEquals("apply(${BootFlag.hex(old)}, #$num $req)", refApply(old, num), BootFlag.apply(old, req))
            }
        }
        // the reserved Windows requests are refused everywhere, on every byte that is ours
        for (old in olds) {
            assertNull(BootFlag.apply(old, BootFlag.Req.ONCE_WINDOWS))
            assertNull(BootFlag.apply(old, BootFlag.Req.DEFAULT_WINDOWS))
        }
        assertNull(BootFlag.apply(0xB1, BootFlag.Req.ONCE_ANDROID)) // foreign byte: never write
    }

    @Test
    fun spotChecksMatchTheDocumentedBytes() {
        // once-android on default-macos baseline
        assertEquals(0xE1, BootFlag.apply(0x00, BootFlag.Req.ONCE_ANDROID))
        // once-ubuntu consumed on baseline -> back to 0x00 (encode of none/macos)
        assertEquals(0x00, BootFlag.apply(0xE3, BootFlag.Req.ONCE_CLEAR))
        // v1 legacy byte still decodes and flows into the v2 family (once Android + default Android -> 0xE5)
        assertEquals(Pair(1, 1), BootFlag.decode(0xA5))
        assertEquals(0xE5, BootFlag.apply(0xA5, BootFlag.Req.DEFAULT_ANDROID))
        // reset always lands at 0x00
        assertEquals(0x00, BootFlag.apply(0xE8, BootFlag.Req.RESET))
    }

    @Test
    fun legacyV1WritesUseTheFrozen0xA0Family() {
        // reference encoder built from the parsed v1 constants of the header
        fun refV1(once: Int, def: Int): Int {
            if (once == h.c("PIANO_ONCE_F_NONE") && def == h.c("PIANO_DEF_F_MACOS")) return 0
            val ob = when (once) {
                h.c("PIANO_ONCE_F_ANDROID") -> h.c("PIANO_BOOTFLAG_ONCE_ANDROID")
                h.c("PIANO_ONCE_F_MACOS") -> h.c("PIANO_BOOTFLAG_ONCE_MACOS")
                else -> 0
            }
            val db = if (def == h.c("PIANO_DEF_F_ANDROID")) h.c("PIANO_BOOTFLAG_DEFAULT_ANDROID") else 0
            return h.c("PIANO_BOOTFLAG_MAGIC") or ob or db
        }
        for (once in 0..3) for (def in 0..3) {
            assertEquals("encodeV1($once,$def)", refV1(once, def), BootFlag.encodeV1(once, def))
        }
        // the old selector's honourable requests, on old bytes: only 0x00 / 0xA0-family comes out
        val v1Reqs = listOf(BootFlag.Req.ONCE_ANDROID, BootFlag.Req.ONCE_MACOS, BootFlag.Req.ONCE_CLEAR,
            BootFlag.Req.DEFAULT_ANDROID, BootFlag.Req.DEFAULT_MACOS, BootFlag.Req.RESET)
        for (old in listOf(0x00, 0xA0, 0xA1, 0xA2, 0xA4, 0xA5, 0xA6)) {
            for (req in v1Reqs) {
                val out = BootFlag.applyV1(old, req) ?: throw AssertionError("$req refused on ${BootFlag.hex(old)}")
                assertTrue("out ${BootFlag.hex(out)}", out == 0 || out and h.c("PIANO_BOOTFLAG_MAGIC_MASK") == h.c("PIANO_BOOTFLAG_MAGIC"))
                assertEquals(out, BootFlag.encodeV1(BootFlag.decode(out)!!.first, BootFlag.decode(out)!!.second))
            }
        }
        // a pending once survives a default change and vice versa
        assertEquals(0xA5, BootFlag.applyV1(0xA1, BootFlag.Req.DEFAULT_ANDROID))
        assertEquals(0xA6, BootFlag.applyV1(0xA4, BootFlag.Req.ONCE_MACOS))
        // Ubuntu has no legacy encoding
        assertNull(BootFlag.applyV1(0x00, BootFlag.Req.ONCE_UBUNTU))
        assertNull(BootFlag.applyV1(0x00, BootFlag.Req.DEFAULT_UBUNTU))
        assertNull(BootFlag.applyV1(0x00, BootFlag.Req.ONCE_WINDOWS))
        // spot values: once-android = 0xA1, once-macos = 0xA2, default-android = 0xA4, reset = 0x00
        assertEquals(0xA1, BootFlag.applyV1(0x00, BootFlag.Req.ONCE_ANDROID))
        assertEquals(0xA2, BootFlag.applyV1(0x00, BootFlag.Req.ONCE_MACOS))
        assertEquals(0xA4, BootFlag.applyV1(0x00, BootFlag.Req.DEFAULT_ANDROID))
        assertEquals(0x00, BootFlag.applyV1(0xA5, BootFlag.Req.RESET))
    }

    @Test
    fun allowedRequestsFollowSelectorKind() {        val v1 = BootFlag.allowedRequests(BootFlag.SelectorKind.V1)
        assertEquals(
            listOf(BootFlag.Req.ONCE_ANDROID, BootFlag.Req.ONCE_MACOS, BootFlag.Req.ONCE_CLEAR,
                BootFlag.Req.DEFAULT_ANDROID, BootFlag.Req.DEFAULT_MACOS, BootFlag.Req.RESET), v1)
        assertTrue(v1.none { it == BootFlag.Req.ONCE_UBUNTU || it == BootFlag.Req.DEFAULT_UBUNTU })
        val v2 = BootFlag.allowedRequests(BootFlag.SelectorKind.V2)
        assertEquals(8, v2.size)
        assertTrue(v2.none { it.num > 8 })
        assertTrue(BootFlag.allowedRequests(BootFlag.SelectorKind.NONE).isEmpty())
    }
}
