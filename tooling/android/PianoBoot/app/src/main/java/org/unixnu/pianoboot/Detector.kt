package org.unixnu.pianoboot

import java.io.File

/**
 * One detection pass: su availability, the active boot partition, the selector scan (meta block +
 * region fingerprint) and the current flag byte through the script. Everything the UI and the tiles
 * need to decide what may be offered.
 */
object Detector {
    data class Snapshot(
        val su: Boolean,
        val partition: String,
        val meta: SelectorGate.Meta?,
        val fingerprint: String?,
        val flag: Int?,
        val gate: SelectorGate.Gate
    )

    fun detect(script: File): Snapshot {
        val su = Su.available()
        if (!su) {
            return Snapshot(false, "", null, null, null,
                SelectorGate.gate(BootFlag.SelectorKind.NONE, null, false))
        }
        val partition = PianoBootCli.bootPartition()
        if (partition.isEmpty()) {
            val flag = PianoBootCli.readFlag(script)
            return Snapshot(true, "", null, null, flag,
                SelectorGate.gate(BootFlag.SelectorKind.NONE, null, true))
        }
        val scanner = PartitionScanner()
        var offset = 0L
        Su.stream("dd if=$partition bs=1048576", timeoutMs = 120_000) { buf, n ->
            if (scanner.meta == null) scanner.feed(offset, buf, 0, n)
            offset += n
        } // a failed read leaves meta null -> NONE; the flag read below still runs
        val meta = scanner.meta
        val fingerprint = if (meta != null) scanner.hashRegion(partition, meta) else null
        val flag = PianoBootCli.readFlag(script)
        val kind = if (meta == null) BootFlag.SelectorKind.NONE else SelectorGate.kindFor(fingerprint, flag)
        return Snapshot(true, partition, meta, fingerprint, flag, SelectorGate.gate(kind, flag, true))
    }

    /** UI name for a v2 ONCE field value. */
    fun onceName(f: Int): Int = when (f) {
        BootFlag.ONCE_F_ANDROID -> R.string.os_android
        BootFlag.ONCE_F_MACOS -> R.string.os_macos
        BootFlag.ONCE_F_UBUNTU -> R.string.os_ubuntu
        else -> R.string.pending_none
    }

    /** UI name for a v2 DEFAULT field value (3 = the reserved Windows code, falls back to macOS). */
    fun defName(f: Int): Int = when (f) {
        BootFlag.DEF_F_ANDROID -> R.string.os_android
        BootFlag.DEF_F_UBUNTU -> R.string.os_ubuntu
        BootFlag.DEF_F_WINDOWS -> R.string.os_windows
        else -> R.string.os_macos
    }

    /** UI name for a request's target OS. */
    fun reqName(req: BootFlag.Req): Int = when (req) {
        BootFlag.Req.ONCE_ANDROID, BootFlag.Req.DEFAULT_ANDROID -> R.string.os_android
        BootFlag.Req.ONCE_MACOS, BootFlag.Req.DEFAULT_MACOS -> R.string.os_macos
        BootFlag.Req.ONCE_UBUNTU, BootFlag.Req.DEFAULT_UBUNTU -> R.string.os_ubuntu
        else -> R.string.os_windows
    }
}
