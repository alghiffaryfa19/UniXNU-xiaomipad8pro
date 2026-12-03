package org.unixnu.pianoboot

import java.security.MessageDigest

/**
 * The safety gate: detect the UniXNU selector in the active boot slot and decide what the app may offer.
 *
 * Presence: the selector's meta block, filled by tooling/switch/pack-selector.py — "PIANO-UEFI-SEL1\0"
 * magic with the "PIANO-SW-SEL-V1\0" tag at +80 (the same marker tooling/persist/maint-session.py scans
 * for; stock boot_a has neither, so pad2 without the menu detects NONE and every option stays disabled).
 *
 * v1 vs v2: the two selector builds differ only in code, not in strings, so the selector region
 * [selector_offset, uefi_offset) is fingerprinted (sha256). Known fingerprints classify directly; an
 * unknown build falls back to V1 (safe both ways: a v1 byte is honoured by old AND v2 selectors, while
 * only the ONCE-Ubuntu/DEFAULT-Ubuntu options stay hidden), promoted to V2 by a live clue — a current
 * flag byte in the 0xE0 family, which only a v2 writer (v2 selector or v2 FD) can have written.
 */
object SelectorGate {
    val META_MAGIC: ByteArray = "PIANO-UEFI-SEL1\u0000".toByteArray(Charsets.US_ASCII)
    val SEL_TAG: ByteArray = "PIANO-SW-SEL-V1\u0000".toByteArray(Charsets.US_ASCII)

    /** sha256 of the selector region of the installed lineage (cand-quiet signed cdbe3955… and cand fad51fb2… share it). */
    const val FINGERPRINT_V1: String =
        "f9ce7f8686fce75cb6a84a400b45ab86d03d16d3b904e253ca84bb8380c1d1a8"

    /** sha256 of the bootflag-v2 selector region (cand-osswitch e157a984…, Ubuntu honouring). */
    const val FINGERPRINT_V2: String =
        "51455ecb4493de70bc8da291fdc02a2f15f64c8d82f69739c68e4cc9fe366834"

    /** The meta block, read from the image at imageOffset. */
    data class Meta(
        val imageOffset: Long,      /* where "PIANO-UEFI-SEL1\0" starts */
        val selectorOffset: Long,   /* meta.selector_offset (+16) */
        val uefiOffset: Long        /* meta.uefi_offset (+40), 0 when none */
    )

    /** Find the meta block in an image (or a scanned chunk). Null when absent. */
    fun findMeta(image: ByteArray): Meta? = findMetaIn(image, 0, image.size)

    /** Chunked variant: bytes are image[chunkStart .. chunkStart+chunk.size); magic must not straddle chunks
     *  badly — callers keep a small overlap. Returns the meta when found, else null. */
    fun findMetaIn(image: ByteArray, chunkStart: Long, length: Int): Meta? {
        val end = length - META_MAGIC.size
        var i = 0
        while (i <= end) {
            if (matchAt(image, i, META_MAGIC) && i + 96 <= length && matchAt(image, i + 80, SEL_TAG)) {
                val selectorOffset = le64(image, i + 16)
                val uefiOffset = le64(image, i + 40)
                return Meta(chunkStart + i, selectorOffset, uefiOffset)
            }
            i++
        }
        return null
    }

    private fun matchAt(b: ByteArray, at: Int, pat: ByteArray): Boolean {
        for (j in pat.indices) if (b[at + j] != pat[j]) return false
        return true
    }

    private fun le64(b: ByteArray, at: Int): Long {
        var v = 0L
        for (j in 7 downTo 0) v = (v shl 8) or (b[at + j].toLong() and 0xFF)
        return v
    }

    /** sha256 hex of a selector region (the bytes from selector_offset up to uefi_offset). */
    fun sha256Hex(region: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(region).joinToString("") { "%02x".format(it) }

    /** The selector kind for a region fingerprint; null when the build is unknown to this app version. */
    fun kindForFingerprint(fingerprint: String?): BootFlag.SelectorKind? = when (fingerprint) {
        FINGERPRINT_V1 -> BootFlag.SelectorKind.V1
        FINGERPRINT_V2 -> BootFlag.SelectorKind.V2
        else -> null
    }

    /**
     * The final verdict: fingerprint first; an unknown build is V1, promoted to V2 when the live flag
     * byte is in the 0xE0 family (only a v2 writer stores that family).
     */
    fun kindFor(fingerprint: String?, flag: Int?): BootFlag.SelectorKind {
        kindForFingerprint(fingerprint)?.let { return it }
        if (flag != null && flag and BootFlag.MAGIC2_MASK == BootFlag.MAGIC2) return BootFlag.SelectorKind.V2
        return BootFlag.SelectorKind.V1
    }

    /** Why the gate is closed — shown to the user; OPEN means writes may be offered. */
    enum class GateStatus {
        OPEN,               /* selector detected, flag readable and ours, su available */
        NO_ROOT,            /* no su: nothing can be read or written */
        NO_SELECTOR,        /* no UniXNU selector in the active boot slot */
        FLAG_UNREADABLE,    /* selector there but the SDAM byte could not be read */
        FLAG_FOREIGN        /* the byte belongs to another writer; piano-boot refuses it (exit 3) */
    }

    data class Gate(val status: GateStatus, val kind: BootFlag.SelectorKind, val flag: Int?) {
        /** The requests this gate may offer; empty when closed. Windows (9/10) is never offered. */
        val offers: List<BootFlag.Req>
            get() = if (status == GateStatus.OPEN) BootFlag.allowedRequests(kind) else emptyList()
    }

    fun gate(kind: BootFlag.SelectorKind, flag: Int?, su: Boolean): Gate {
        if (!su) return Gate(GateStatus.NO_ROOT, BootFlag.SelectorKind.NONE, null)
        if (kind == BootFlag.SelectorKind.NONE) return Gate(GateStatus.NO_SELECTOR, kind, null)
        if (flag == null) return Gate(GateStatus.FLAG_UNREADABLE, kind, null)
        if (!BootFlag.ours(flag)) return Gate(GateStatus.FLAG_FOREIGN, kind, flag)
        return Gate(GateStatus.OPEN, kind, flag)
    }
}
