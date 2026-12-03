package org.unixnu.pianoboot

import java.io.InputStream
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException

/** One finished command. */
data class CmdResult(val exit: Int, val stdout: String, val stderr: String) {
    val ok: Boolean get() = exit == 0
}

/**
 * Root access through `su`, the way every other root tool on this device works. Nothing here invents
 * bytes: the callers run the bundled piano-boot script, which owns the bootflag protocol.
 */
object Su {
    /** True when `su -c id -u` runs as root. */
    fun available(): Boolean = try {
        val r = run("id -u", timeoutMs = 10_000)
        r.ok && r.stdout.trim() == "0"
    } catch (e: Exception) {
        false
    }

    /** Run a shell command as root. Every operand is single-quoted before it reaches su. */
    fun run(cmd: String, timeoutMs: Long = 60_000): CmdResult {
        val p = ProcessBuilder("su", "-c", quote("sh", listOf("-c", cmd)))
            .redirectErrorStream(false)
            .start()
        val out = StringBuilder()
        val err = StringBuilder()
        val tOut = Thread { drain(p.inputStream, out) }
        val tErr = Thread { drain(p.errorStream, err) }
        tOut.start(); tErr.start()
        if (!p.waitFor(timeoutMs, TimeUnit.MILLISECONDS)) {
            p.destroy()
            throw TimeoutException("su command timed out: $cmd")
        }
        tOut.join(5_000); tErr.join(5_000)
        return CmdResult(p.exitValue(), out.toString(), err.toString())
    }

    /** Stream a command's stdout as root, chunk by chunk (used for the boot partition scan). */
    fun stream(cmd: String, timeoutMs: Long = 120_000, onChunk: (ByteArray, Int) -> Unit): Int {
        val p = ProcessBuilder("su", "-c", quote("sh", listOf("-c", cmd)))
            .redirectErrorStream(false)
            .start()
        try {
            val ins: InputStream = p.inputStream
            val buf = ByteArray(1 shl 20)
            while (true) {
                val n = ins.read(buf)
                if (n < 0) break
                if (n > 0) onChunk(buf, n)
            }
            if (!p.waitFor(timeoutMs, TimeUnit.MILLISECONDS)) {
                p.destroy()
                throw TimeoutException("su stream timed out: $cmd")
            }
            return p.exitValue()
        } finally {
            p.destroy()
        }
    }

    private fun drain(ins: InputStream, sb: StringBuilder) {
        val buf = ByteArray(8192)
        while (true) {
            val n = ins.read(buf)
            if (n < 0) break
            sb.append(String(buf, 0, n, Charsets.UTF_8))
        }
    }

    /** sh single-quote an operand ('..', embedded ' escaped) — the same rule piano-boot uses under su. */
    fun quote(prog: String, args: List<String>): String =
        (listOf(prog) + args).joinToString(" ") { a -> "'" + a.replace("'", "'\\''") + "'" }
}
