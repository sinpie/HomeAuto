package com.homepanel.tab

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.provider.Settings
import android.util.Log

// Starts the panel when the tablet has booted (and after the app is updated). Android 10+ lets an app open a screen
// from the background only with an exemption: here "display over other apps" (SYSTEM_ALERT_WINDOW), which the user
// turns on once in Settings, or from the PC: adb shell appops set com.homepanel.tab SYSTEM_ALERT_WINDOW allow
class BootReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action != Intent.ACTION_BOOT_COMPLETED && intent.action != Intent.ACTION_MY_PACKAGE_REPLACED) return
        if (!Settings.canDrawOverlays(context)) { Log.w("HomePanel", "auto start: 'display over other apps' is off"); return }
        context.startActivity(Intent(context, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
    }

    companion object {
        fun ready(context: Context) = Settings.canDrawOverlays(context)
    }
}
