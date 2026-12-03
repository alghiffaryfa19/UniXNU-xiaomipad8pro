package org.unixnu.pianoboot

import android.app.Activity
import android.app.AlertDialog
import android.os.AsyncTask
import android.os.Bundle
import android.view.View
import android.widget.Button
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.util.concurrent.Executors

/**
 * The Settings-style panel: shows the current flag and the detected selector, offers the one-shot
 * (仅下次启动 macOS/Ubuntu) and default (默认系统 Android/macOS/Ubuntu; Windows 预留) writes and an
 * immediate reboot. Every write goes through piano-boot under su and is read back before it is shown.
 * No selector detected: every option disabled (harmless on pad2, which has no UniXNU menu).
 */
class MainActivity : Activity() {
    private lateinit var script: File
    private val pool = Executors.newSingleThreadExecutor()
    private var snapshot: Detector.Snapshot? = null

    private lateinit var statusSelector: TextView
    private lateinit var statusFlag: TextView
    private lateinit var statusPending: TextView
    private lateinit var statusDefault: TextView
    private lateinit var statusResult: TextView
    private lateinit var buttons: Map<BootFlag.Req, Button>
    private lateinit var rebootButton: Button

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        script = PianoBootCli.installScripts(this)
        statusSelector = findViewById(R.id.status_selector)
        statusFlag = findViewById(R.id.status_flag)
        statusPending = findViewById(R.id.status_pending)
        statusDefault = findViewById(R.id.status_default)
        statusResult = findViewById(R.id.status_result)
        buttons = mapOf(
            BootFlag.Req.ONCE_MACOS to findViewById(R.id.once_macos),
            BootFlag.Req.ONCE_UBUNTU to findViewById(R.id.once_ubuntu),
            BootFlag.Req.DEFAULT_ANDROID to findViewById(R.id.default_android),
            BootFlag.Req.DEFAULT_MACOS to findViewById(R.id.default_macos),
            BootFlag.Req.DEFAULT_UBUNTU to findViewById(R.id.default_ubuntu)
        )
        findViewById<Button>(R.id.default_windows).setText(R.string.windows_reserved)
        rebootButton = findViewById(R.id.reboot_now)
        buttons.forEach { (req, b) ->
            b.setOnClickListener { confirm(req) }
        }
        rebootButton.setOnClickListener { confirmReboot() }
    }

    override fun onResume() {
        super.onResume()
        refresh()
    }

    override fun onDestroy() {
        pool.shutdown()
        super.onDestroy()
    }

    private fun refresh() {
        statusSelector.setText(R.string.detecting)
        setWriteEnabled(emptyList())
        pool.execute {
            val snap = try {
                Detector.detect(script)
            } catch (e: Exception) {
                null
            }
            runOnUiThread {
                if (snap != null) {
                    snapshot = snap
                    render(snap)
                } else {
                    statusSelector.text = getString(R.string.write_failed, "detect")
                }
            }
        }
    }

    private fun render(snap: Detector.Snapshot) {
        val g = snap.gate
        statusSelector.text = when (g.kind) {
            BootFlag.SelectorKind.NONE -> getString(R.string.selector_none)
            BootFlag.SelectorKind.V1 -> getString(R.string.selector_v1)
            BootFlag.SelectorKind.V2 -> getString(R.string.selector_v2)
        }
        when (g.status) {
            SelectorGate.GateStatus.NO_ROOT -> statusFlag.text = getString(R.string.no_root)
            SelectorGate.GateStatus.FLAG_UNREADABLE -> statusFlag.text = getString(R.string.flag_unreadable)
            SelectorGate.GateStatus.FLAG_FOREIGN -> statusFlag.text =
                getString(R.string.flag_foreign) + " (" + BootFlag.hex(g.flag ?: 0) + ")"
            else -> statusFlag.text =
                getString(R.string.flag_label) + ": " + BootFlag.hex(g.flag ?: 0)
        }
        val fields = g.flag?.let { BootFlag.decode(it) }
        if (fields == null) {
            statusPending.setText(R.string.pending_none)
            statusDefault.setText(R.string.flag_foreign)
        } else {
            val (once, def) = fields
            statusPending.text = if (once == BootFlag.ONCE_F_NONE) getString(R.string.pending_none)
            else getString(R.string.pending_fmt, getString(Detector.onceName(once)))
            statusDefault.text = getString(R.string.default_fmt, getString(Detector.defName(def)))
        }
        setWriteEnabled(g.offers)
        rebootButton.isEnabled = snap.su
    }

    private fun setWriteEnabled(offers: List<BootFlag.Req>) {
        buttons.forEach { (req, b) -> b.isEnabled = req in offers }
    }

    private fun confirm(req: BootFlag.Req) {
        val msg = if (req.isOnce) getString(R.string.confirm_once, getString(Detector.reqName(req)))
        else getString(R.string.confirm_default, getString(Detector.reqName(req)))
        AlertDialog.Builder(this)
            .setMessage(msg)
            .setPositiveButton(R.string.ok) { _, _ -> write(req) }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun confirmReboot() {
        AlertDialog.Builder(this)
            .setMessage(R.string.confirm_reboot)
            .setPositiveButton(R.string.ok) { _, _ ->
                Toast.makeText(this, R.string.rebooting, Toast.LENGTH_SHORT).show()
                pool.execute { PianoBootCli.reboot() }
            }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun write(req: BootFlag.Req) {
        val snap = snapshot ?: return
        setWriteEnabled(emptyList())
        pool.execute {
            val result = try {
                val now = PianoBootCli.apply(script, snap.gate, req)
                getString(R.string.written, BootFlag.hex(now))
            } catch (e: Exception) {
                getString(R.string.write_failed, e.message ?: "?")
            }
            runOnUiThread {
                statusResult.text = result
                refresh()
            }
        }
    }
}
