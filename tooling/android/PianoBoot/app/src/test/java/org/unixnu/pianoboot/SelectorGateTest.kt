package org.unixnu.pianoboot

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Test
import java.io.File

/**
 * Selector detection against the REAL images: the installed lineage (cand-quiet signed, cdbe3955…,
 * bootflag v1 semantics) and the v2 candidate (cand-osswitch, e157a984…), plus the stock negative
 * (pad2's boot_a and OS3 init_boot images — no UniXNU selector). When a big image is not on this
 * machine the test skips it (assumeTrue); when it is present it must classify exactly.
 */
class SelectorGateTest {
    // Optional archived selector and stock boot image fixtures.
    private val fixtures = File(System.getenv("PIANOBOOT_TEST_FIXTURES") ?: "selector-fixtures")
    private val imgV1 = File(fixtures, "s3-boota/cand-quiet/boot-piano-selector-apple-v11-s3-quiet-signed.img")
    private val imgV2 = File(fixtures, "s3-boota/cand-osswitch/boot-piano-selector-osswitch.img")
    private val imgV1b = File(fixtures, "s3-boota/cand/boot-piano-selector-apple-v11-s3-signed.img")
    private val stockBoot = File(fixtures, "pad2-root/boot_a.img")
    private val stockInit = File(fixtures, "pad2-root/init_boot_a.stock-OS4.0.5.0.img")
    private val os3Images = listOf(
        File(fixtures, "pad2-root/os3/init_boot_a.os3-magisk-v31.1.img"),
        File(fixtures, "pad2-root/os3/init_boot_a.os3-app-patched.img"),
        File(fixtures, "pad2-root/os3/init_boot_a.os3-shellgrant.img"))

    private fun data(f: File): ByteArray {
        assumeTrue("${f.path} not on this machine; skipping", f.isFile)
        return f.readBytes()
    }

    @Test
    fun installedSelectorDetectedAsV1() {
        val d = SelectorGate.findMeta(data(imgV1)) ?: throw AssertionError("no meta in the installed image")
        assertEquals(0x23e0000L, d.selectorOffset)
        assertEquals(0x23f0000L, d.uefiOffset)
        val img = imgV1.readBytes()
        val region = img.copyOfRange(d.selectorOffset.toInt(), d.uefiOffset.toInt())
        assertEquals(SelectorGate.FINGERPRINT_V1, SelectorGate.sha256Hex(region))
        assertEquals(BootFlag.SelectorKind.V1, SelectorGate.kindFor(SelectorGate.sha256Hex(region), 0x00))
    }

    @Test
    fun sameSelectorBinaryInSiblingV11Pack() {
        val d = SelectorGate.findMeta(data(imgV1b)) ?: return
        val img = imgV1b.readBytes()
        val region = img.copyOfRange(d.selectorOffset.toInt(), d.uefiOffset.toInt())
        // the cand fad51fb2 pack carries the same selector build as the installed cdbe3955 one
        assertEquals(SelectorGate.FINGERPRINT_V1, SelectorGate.sha256Hex(region))
    }

    @Test
    fun v2CandidateDetectedAsV2() {
        val d = SelectorGate.findMeta(data(imgV2)) ?: throw AssertionError("no meta in the v2 candidate")
        assertEquals(0x23e0000L, d.selectorOffset)
        val img = imgV2.readBytes()
        val region = img.copyOfRange(d.selectorOffset.toInt(), d.uefiOffset.toInt())
        assertEquals(SelectorGate.FINGERPRINT_V2, SelectorGate.sha256Hex(region))
        assertEquals(BootFlag.SelectorKind.V2, SelectorGate.kindFor(SelectorGate.sha256Hex(region), 0xA1))
    }

    @Test
    fun stockImagesHaveNoSelector() {
        for (f in listOf(stockBoot, stockInit) + os3Images) {
            val d = SelectorGate.findMeta(data(f))
            assertNull("unexpected selector meta in ${f.path}", d)
            assertFalse("unexpected tag in ${f.path}", String(f.readBytes(), Charsets.ISO_8859_1).contains("PIANO-SW-SEL-V1"))
        }
    }

    @Test
    fun unknownBuildFallsBackSafeAndPromotesOnV2FlagByte() {
        // unknown build + legacy byte -> V1 (safe: v1 bytes are honoured by old AND v2 selectors)
        assertEquals(BootFlag.SelectorKind.V1, SelectorGate.kindFor("deadbeef", 0xA1))
        // unknown build + a live 0xE0-family byte -> V2: only a v2 writer stores that family
        assertEquals(BootFlag.SelectorKind.V2, SelectorGate.kindFor("deadbeef", 0xE3))
        assertEquals(BootFlag.SelectorKind.V2, SelectorGate.kindFor(null, 0xE8))
        assertEquals(BootFlag.SelectorKind.V1, SelectorGate.kindFor(null, 0xA5))
    }

    @Test
    fun syntheticImageRoundTrip() {
        val metaOff = 0x1000
        val img = ByteArray(0x10000)
        "junk before".toByteArray().copyInto(img, 0)
        put(img, metaOff, SelectorGate.META_MAGIC)
        // selector_offset = 0x800, uefi_offset = 0x8000 (little-endian u64 at meta+16 / meta+40)
        le64(img, metaOff + 16, 0x800L)
        le64(img, metaOff + 40, 0x8000L)
        put(img, metaOff + 80, SelectorGate.SEL_TAG)
        val d = SelectorGate.findMeta(img)
        assertNotNull(d)
        assertEquals(metaOff.toLong(), d!!.imageOffset)
        assertEquals(0x800L, d.selectorOffset)
        assertEquals(0x8000L, d.uefiOffset)
        // tampered tag: not our meta
        img[metaOff + 80] = 'X'.code.toByte()
        assertNull(SelectorGate.findMeta(img))
    }

    @Test
    fun chunkedScanFindsMetaAcrossBoundaries() {
        val img = data(imgV2)
        val scanner = PartitionScanner()
        val step = 7919 // odd, not a multiple of the magic size: forces straddling boundaries
        var off = 0L
        var i = 0
        while (i < img.size && scanner.meta == null) {
            val n = minOf(step, img.size - i)
            scanner.feed(off, img, i, n)
            off += n
            i += n
        }
        assertNotNull("chunked scan missed the meta", scanner.meta)
        assertEquals(SelectorGate.findMeta(img), scanner.meta)
    }

    private fun put(img: ByteArray, at: Int, pat: ByteArray) = pat.copyInto(img, at)

    private fun le64(b: ByteArray, at: Int, v: Long) {
        for (j in 0 until 8) b[at + j] = (v ushr (8 * j)).toByte()
    }
}
