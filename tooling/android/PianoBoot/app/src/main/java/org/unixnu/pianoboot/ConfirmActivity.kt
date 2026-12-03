package org.unixnu.pianoboot

import android.app.Activity
import android.app.AlertDialog
import android.os.Bundle
import android.widget.Toast
import java.util.concurrent.Executors

/**
 * The tiles' confirm-then-do trampoline (a TileService cannot show a dialog): confirm -> gate check ->
 * one-shot write -> read-back -> reboot via su. A closed gate or a failed write aborts before the reboot.
 */
class ConfirmActivity : Activity() {
    private val pool = Executors.newSingleThreadExecutor()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val req = intent.getSerializableExtra(EXTRA_REQ) as? BootFlag.Req ?: BootFlag.Req.ONCE_MACOS
        AlertDialog.Builder(this)
            .setMessage(getString(R.string.tile_confirm, getString(Detector.reqName(req))))
            .setPositiveButton(R.string.ok) { _, _ -> go(req) }
            .setNegativeButton(R.string.cancel) { _, _ -> finish() }
            .setOnCancelListener { finish() }
            .show()
    }

    private fun go(req: BootFlag.Req) {
        pool.execute {
            val script = PianoBootCli.installScripts(this)
            val result = try {
                val snap = Detector.detect(script)
                val now = PianoBootCli.apply(script, snap.gate, req)
                PianoBootCli.reboot()
                getString(R.string.written, BootFlag.hex(now)) + " — " + getString(R.string.rebooting)
            } catch (e: Exception) {
                getString(R.string.write_failed, e.message ?: "?")
            }
            runOnUiThread {
                Toast.makeText(this, result, Toast.LENGTH_LONG).show()
                finish()
            }
        }
    }

    companion object {
        const val EXTRA_REQ = "org.unixnu.pianoboot.extra.REQ"
    }
}
