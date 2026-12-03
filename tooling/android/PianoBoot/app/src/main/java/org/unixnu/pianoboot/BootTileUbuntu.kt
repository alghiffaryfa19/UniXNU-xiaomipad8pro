package org.unixnu.pianoboot

import android.content.Intent
import android.service.quicksettings.TileService

/** QS tile "重启到 Ubuntu": tap -> confirm -> once-ubuntu write -> read-back -> reboot. */
class BootTileUbuntu : TileService() {
    override fun onClick() {
        val intent = Intent(this, ConfirmActivity::class.java)
            .putExtra(ConfirmActivity.EXTRA_REQ, BootFlag.Req.ONCE_UBUNTU)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS)
        startActivityAndCollapse(intent)
    }
}
