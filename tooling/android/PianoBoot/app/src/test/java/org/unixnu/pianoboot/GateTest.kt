package org.unixnu.pianoboot

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The gate logic: what the UI may offer in each state. The mandatory rule — no selector, nothing is
 * offered (pad2 today); old selector, only the values it honours; foreign flag byte, no writes at all.
 */
class GateTest {
    private val v1Legacy = listOf(
        BootFlag.Req.ONCE_ANDROID, BootFlag.Req.ONCE_MACOS, BootFlag.Req.ONCE_CLEAR,
        BootFlag.Req.DEFAULT_ANDROID, BootFlag.Req.DEFAULT_MACOS, BootFlag.Req.RESET)

    @Test
    fun noSelectorOffersNothing() {
        val g = SelectorGate.gate(BootFlag.SelectorKind.NONE, 0x00, su = true)
        assertEquals(SelectorGate.GateStatus.NO_SELECTOR, g.status)
        assertTrue(g.offers.isEmpty())
    }

    @Test
    fun noRootOffersNothingEvenWithSelector() {
        val g = SelectorGate.gate(BootFlag.SelectorKind.V2, 0x00, su = false)
        assertEquals(SelectorGate.GateStatus.NO_ROOT, g.status)
        assertEquals(BootFlag.SelectorKind.NONE, g.kind)
        assertTrue(g.offers.isEmpty())
    }

    @Test
    fun oldSelectorOffersOnlyThe0xA0Family() {
        for (flag in listOf(0x00, 0xA0, 0xA1, 0xA2, 0xA4, 0xA5, 0xA6)) {
            val g = SelectorGate.gate(BootFlag.SelectorKind.V1, flag, su = true)
            assertEquals(SelectorGate.GateStatus.OPEN, g.status)
            assertEquals("flag ${BootFlag.hex(flag)}", v1Legacy, g.offers)
            assertTrue(g.offers.none { it == BootFlag.Req.ONCE_UBUNTU || it == BootFlag.Req.DEFAULT_UBUNTU })
        }
    }

    @Test
    fun v2SelectorOffersAllEightRequests() {
        for (flag in listOf(0x00, 0xA1, 0xE3, 0xE8)) {
            val g = SelectorGate.gate(BootFlag.SelectorKind.V2, flag, su = true)
            assertEquals(SelectorGate.GateStatus.OPEN, g.status)
            assertEquals(8, g.offers.size)
            assertTrue(g.offers.none { it.num > 8 }) // the reserved Windows requests are never offered
        }
    }

    @Test
    fun unreadableFlagBlocksWrites() {
        val g = SelectorGate.gate(BootFlag.SelectorKind.V2, null, su = true)
        assertEquals(SelectorGate.GateStatus.FLAG_UNREADABLE, g.status)
        assertTrue(g.offers.isEmpty())
    }

    @Test
    fun foreignFlagByteBlocksWrites() {
        for (flag in listOf(0xB1, 0xA3, 0xA7, 0x51, 0xFF)) {
            val g = SelectorGate.gate(BootFlag.SelectorKind.V2, flag, su = true)
            assertEquals("flag ${BootFlag.hex(flag)}", SelectorGate.GateStatus.FLAG_FOREIGN, g.status)
            assertTrue(g.offers.isEmpty())
            // and even a direct apply on such a byte refuses
            assertEquals(null, BootFlag.apply(flag, BootFlag.Req.ONCE_ANDROID))
        }
    }

    @Test
    fun expectedWriteValuesStayInProtocol() {
        // what the app cross-checks the read-back against
        assertEquals(0xE2, BootFlag.apply(0x00, BootFlag.Req.ONCE_MACOS))
        assertEquals(0xE3, BootFlag.apply(0x00, BootFlag.Req.ONCE_UBUNTU))
        assertEquals(0xE4, BootFlag.apply(0x00, BootFlag.Req.DEFAULT_ANDROID))
        assertEquals(0xEB, BootFlag.apply(0xE3, BootFlag.Req.DEFAULT_UBUNTU))
        // a v1 selector's allowed set goes through the legacy writer: only 0x00 / 0xA0-family bytes
        for (old in listOf(0x00, 0xA1, 0xA5)) {
            for (req in v1Legacy) {
                val out = BootFlag.applyV1(old, req)!!
                assertTrue("out ${BootFlag.hex(out)}", out == 0 || out and 0xF8 == 0xA0)
            }
        }
        // the v2 writer's outputs on the same requests are 0x00 / 0xE0-family
        for (old in listOf(0x00, 0xA1, 0xA5)) {
            for (req in v1Legacy) {
                val out = BootFlag.apply(old, req)!!
                assertTrue("out ${BootFlag.hex(out)}", out == 0 || out and 0xF0 == 0xE0)
            }
        }
    }

    @Test
    fun parseFlagLineUnderstandsTheScriptOutput() {
        assertEquals(0xE3, PianoBootCli.parseFlagLine("flag 0xe3: default Ubuntu, next boot once: Ubuntu"))
        assertEquals(0xA5, PianoBootCli.parseFlagLine("flag 0xA5: default Android, next boot once: Android"))
        assertEquals(null, PianoBootCli.parseFlagLine("not ours (0xB1): untouched, the selector boots macOS"))
        assertEquals(null, PianoBootCli.parseFlagLine("bootflag: cannot read the flag"))
    }

    @Test
    fun scriptArgMappingCoversEveryOfferedRequest() {
        for (req in BootFlag.allowedRequests(BootFlag.SelectorKind.V2)) {
            assertTrue("no script arg for ${req}", PianoBootCli.scriptArg(req) != null)
        }
        assertEquals(null, PianoBootCli.scriptArg(BootFlag.Req.ONCE_WINDOWS))
        assertEquals(null, PianoBootCli.scriptArg(BootFlag.Req.DEFAULT_WINDOWS))
    }
}
