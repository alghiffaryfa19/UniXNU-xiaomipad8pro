package org.unixnu.pianoboot

import android.content.Context
import java.io.File
import java.security.MessageDigest

/**
 * The bridge to the bundled piano-boot script (tooling/android/piano-boot/piano-boot + bootflag.sh as
 * assets). Every write goes through the script under su: it only ever writes offset 0x49 of the SDAM
 * 0x7100 block, only over a byte that is ours, only a value of the protocol, and it reads the byte back
 * (exit 3 refused, 4 write failed, 5 read-back mismatch). This class adds the selector gate on top.
 */
object PianoBootCli {
    private const val DIR = "pianoboot"
    private const val OFFSET_DEC = 73 /* the boot flag: SDAM 0x7100 byte 0x49 */
    private val ASSETS = listOf("piano-boot", "bootflag.sh")

    /** Copy the scripts from assets to filesDir (fresh every launch, so app and scripts stay in sync). */
    fun installScripts(ctx: Context): File {
        val dir = File(ctx.filesDir, DIR)
        dir.mkdirs()
        for (name in ASSETS) {
            val out = File(dir, name)
            ctx.assets.open("$DIR/$name").use { ins ->
                out.outputStream().use { os -> ins.copyTo(os) }
            }
            out.setExecutable(true, false)
        }
        return File(dir, "piano-boot")
    }

    /** The active slot suffix from the system property, "" when the property is missing. */
    fun slotSuffix(): String {
        val p = ProcessBuilder("getprop", "ro.boot.slot_suffix").start()
        val s = p.inputStream.bufferedReader().readText().trim()
        p.waitFor()
        return if (s == "_a" || s == "_b") s else ""
    }

    /** /dev/block/by-name/boot_<slot>; "" when the slot is unknown. */
    fun bootPartition(): String {
        val s = slotSuffix()
        return if (s.isEmpty()) "" else "/dev/block/by-name/boot$s"
    }

    /** The script's request argument for a Req; null for the reserved Windows requests. */
    fun scriptArg(req: BootFlag.Req): String? = when (req) {
        BootFlag.Req.ONCE_ANDROID -> "android"
        BootFlag.Req.ONCE_MACOS -> "macos"
        BootFlag.Req.ONCE_UBUNTU -> "ubuntu"
        BootFlag.Req.ONCE_CLEAR -> "clear"
        BootFlag.Req.DEFAULT_ANDROID -> "default-android"
        BootFlag.Req.DEFAULT_MACOS -> "default-macos"
        BootFlag.Req.DEFAULT_UBUNTU -> "default-ubuntu"
        BootFlag.Req.RESET -> "reset"
        else -> null
    }

    /** Read the current byte through the script ("show"): null when unreadable. */
    fun readFlag(script: File): Int? {
        val r = Su.run("sh ${q(script.path)} show")
        if (!r.ok) return null
        return parseFlagLine(r.stdout) ?: return null
    }

    /** Extract "flag 0x..:" from the script's describe output; null when the byte is not ours. */
    fun parseFlagLine(out: String): Int? {
        val m = Regex("flag\\s+0x([0-9a-fA-F]{2})").find(out) ?: return null
        return m.groupValues[1].toInt(16)
    }

    /**
     * One user request, gated. V2 selector: through the script (it stores the 0xE0 family and reads
     * back). V1 selector: the legacy write path below — the script only stores the 0xE0 family, which
     * a v1 selector reads as foreign, so the app writes the frozen 0xA0 family itself under the same
     * single-byte rules (offset 0x49 only, over a byte that is ours, read back before reporting).
     * Returns the byte after the write (read back), or throws GateException.
     */
    fun apply(script: File, gate: SelectorGate.Gate, req: BootFlag.Req): Int {
        val reason = when {
            gate.status != SelectorGate.GateStatus.OPEN -> "gate closed: ${gate.status}"
            req !in gate.offers -> "request ${req} not offered by selector ${gate.kind}"
            else -> null
        }
        if (reason != null) throw GateException(reason)
        val old = gate.flag!!
        return when (gate.kind) {
            BootFlag.SelectorKind.V1 -> applyLegacy(old, req)
            else -> applyV2(script, old, req)
        }
    }

    /** v2 path: piano-boot does apply + write + read-back in one go. */
    private fun applyV2(script: File, old: Int, req: BootFlag.Req): Int {
        val arg = scriptArg(req) ?: throw GateException("reserved request $req")
        val expected = BootFlag.apply(old, req) ?: throw GateException("current byte not ours")
        val r = Su.run("sh ${q(script.path)} $arg", timeoutMs = 60_000)
        when (r.exit) {
            0 -> {}
            3 -> throw GateException("refused by piano-boot: ${lastLine(r)}")
            4 -> throw GateException("write failed: ${lastLine(r)}")
            5 -> throw GateException("read-back mismatch: ${lastLine(r)}")
            else -> throw GateException("piano-boot exit ${r.exit}: ${lastLine(r)}")
        }
        val now = parseFlagLine(r.stdout) ?: throw GateException("no read-back in output")
        if (now != expected) throw GateException("read-back ${BootFlag.hex(now)} != expected ${BootFlag.hex(expected)}")
        return now
    }

    /*
     * Legacy (v1-selector) path. The same mechanics as bootflag.sh's nvmem backend: the kernel's
     * qcom-sdam nvmem device whose of_node is sdam@7100, one byte at offset 0x49 (73), write only over
     * a byte that is ours and only the value the codec produced, then read the byte back.
     */
    private fun applyLegacy(old: Int, req: BootFlag.Req): Int {
        val expected = BootFlag.applyV1(old, req) ?: throw GateException("no legacy encoding for $req")
        val f = nvmemPath() ?: throw GateException("no sdam@7100 nvmem device")
        // only write when it differs (the script's rule), with the old byte re-checked under root
        val now = legacyRead(f) ?: throw GateException("cannot read the flag under root")
        if (now != old) throw GateException("flag changed under us: ${BootFlag.hex(now)}")
        if (expected != now) {
            if (!legacyWrite(f, expected)) throw GateException("write failed")
            val back = legacyRead(f) ?: throw GateException("cannot read back the flag")
            if (back != expected) throw GateException("read-back ${BootFlag.hex(back)} != expected ${BootFlag.hex(expected)}")
        }
        return expected
    }

    /** The nvmem device whose of_node is sdam@7100 (bootflag.sh's nvmem() logic), first match. */
    fun nvmemPath(): String? {
        val cmd = "for d in /sys/bus/nvmem/devices/*; do " +
            "case \$(readlink -f \"\$d/of_node\" 2>/dev/null) in *sdam@7100) echo \"\$d/nvmem\";; esac; done"
        val out = Su.run(cmd, timeoutMs = 20_000).stdout.trim().lineSequence().firstOrNull { it.isNotBlank() }
        return out?.trim()
    }

    /** bootflag.sh's rd(): one byte at offset 73, decimal, or null when unreadable/not a byte. */
    fun legacyRead(f: String): Int? {
        val cmd = "{ dd if=${q(f)} bs=1 skip=$OFFSET_DEC count=1 2>/dev/null || printf 'XX'; } | " +
            "od -An -tu1 | tr -d ' \\n'"
        val out = Su.run(cmd, timeoutMs = 20_000).stdout.trim()
        val v = out.toIntOrNull() ?: return null
        return if (v in 0..255) v else null
    }

    /** bootflag.sh's wrt(): exactly one byte, written at offset 73, nothing else touched. */
    fun legacyWrite(f: String, v: Int): Boolean {
        require(v in 0..255)
        val cmd = "printf \"\\$(printf '%03o' $v)\" | dd of=${q(f)} bs=1 seek=$OFFSET_DEC count=1 conv=notrunc 2>/dev/null"
        return Su.run(cmd, timeoutMs = 20_000).ok
    }

    /** Reboot through su (the same road the CLI documents: `su -c reboot`). */
    fun reboot() {
        Su.run("reboot", timeoutMs = 30_000)
    }

    private fun lastLine(r: CmdResult): String =
        (r.stdout.trim().lineLastOrNull() ?: r.stderr.trim().lineLastOrNull() ?: "?").take(120)

    private fun q(path: String): String = "'" + path.replace("'", "'\\''") + "'"

    class GateException(msg: String) : Exception(msg)
}

private fun String.lineLastOrNull(): String? = trimEnd().lineSequence().lastOrNull()

/**
 * Streams the boot partition once under su, looking for the selector meta block
 * (SelectorGate.META_MAGIC + tag at +80). Finds the FIRST occurrence; the scan keeps a small overlap
 * so a magic straddling a chunk boundary cannot be missed.
 */
class PartitionScanner {
    var meta: SelectorGate.Meta? = null
        private set

    /** Feed one chunk (image offset chunkStart, bytes buf[off .. off+n)). Returns true once the meta is found. */
    fun feed(chunkStart: Long, buf: ByteArray, off: Int, n: Int): Boolean {
        val prev = overlap
        val window = ByteArray(prev + n)
        System.arraycopy(overlapBuf, 0, window, 0, prev)
        System.arraycopy(buf, off, window, prev, n)
        val found = SelectorGate.findMetaIn(window, chunkStart - prev, window.size)
        if (found != null) {
            meta = found
            return true
        }
        val keep = SelectorGate.META_MAGIC.size.coerceAtMost(window.size)
        System.arraycopy(window, window.size - keep, overlapBuf, 0, keep)
        overlap = keep
        return false
    }

    private val overlapBuf = ByteArray(SelectorGate.META_MAGIC.size)
    private var overlap = 0

    /** Second pass: hash the selector region [selectorOffset, uefiOffset) under su. */
    fun hashRegion(partition: String, m: SelectorGate.Meta): String? {
        val regionLen = if (m.uefiOffset > m.selectorOffset) m.uefiOffset - m.selectorOffset else 0L
        if (regionLen <= 0 || regionLen > 16L * 1024 * 1024) return null
        val bs = 512L
        if (m.selectorOffset % bs != 0L || regionLen % bs != 0L) return null
        val md = MessageDigest.getInstance("SHA-256")
        val skip = m.selectorOffset / bs
        val count = regionLen / bs
        val cmd = "dd if=$partition bs=$bs skip=$skip count=$count"
        val exit = Su.stream(cmd, timeoutMs = 120_000) { buf, n -> md.update(buf, 0, n) }
        if (exit != 0) return null
        return md.digest().joinToString("") { "%02x".format(it) }
    }
}
