package com.homepanel.tab

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageInstaller
import android.content.pm.PackageManager
import android.os.Build
import android.util.Log
import androidx.core.content.ContextCompat
import java.io.File

// Hands a downloaded APK to Android (PackageInstaller session). Android shows its own question, checks that the file is
// signed with the installed app's key, replaces the app and starts it again (BootReceiver, MY_PACKAGE_REPLACED).
class AppInstaller(private val activity: MainActivity, private val asking: () -> Unit, private val ended: (String) -> Unit, private val refused: () -> Unit) {
    private companion object { const val ACTION = "com.homepanel.tab.INSTALL_STATUS" }
    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (val st = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE)) {
                PackageInstaller.STATUS_PENDING_USER_ACTION -> {
                    @Suppress("DEPRECATION") val ask = intent.getParcelableExtra<Intent>(Intent.EXTRA_INTENT)
                    try { asking(); activity.startActivity(ask!!) } catch (e: Exception) { Log.w("HomePanel", "install question: $e"); ended("설치 화면을 열 수 없습니다") }
                }
                PackageInstaller.STATUS_SUCCESS -> ended("")
                else -> {
                    Log.w("HomePanel", "install: status $st ${intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE)}")
                    ended(when (st) {
                        PackageInstaller.STATUS_FAILURE_ABORTED -> "설치하지 않았습니다 · 눌러서 다시 설치"
                        PackageInstaller.STATUS_FAILURE_STORAGE -> "저장 공간이 부족해 설치하지 못했습니다"
                        PackageInstaller.STATUS_FAILURE_CONFLICT, PackageInstaller.STATUS_FAILURE_INVALID, PackageInstaller.STATUS_FAILURE_INCOMPATIBLE -> "설치할 수 없는 파일입니다 (서명이 다르거나 손상됨)"
                        PackageInstaller.STATUS_FAILURE_BLOCKED -> "태블릿이 설치를 막았습니다"
                        else -> "설치하지 못했습니다"
                    })
                }
            }
        }
    }
    init { ContextCompat.registerReceiver(activity, receiver, IntentFilter(ACTION), ContextCompat.RECEIVER_NOT_EXPORTED) }
    fun close() { try { activity.unregisterReceiver(receiver) } catch (_: Exception) {} }

    /** Our own app, the version LANcap named. (The signature is Android's to check, at install.) */
    private fun ours(apk: File, version: Long): Boolean {
        val info = activity.packageManager.getPackageArchiveInfo(apk.path, 0) ?: return false
        return info.packageName == activity.packageName && info.longVersionCode == version
    }
    fun install(apk: File, version: Long) {
        Thread({
            val pi = activity.packageManager.packageInstaller
            var id = -1
            try {
                if (!ours(apk, version)) { activity.runOnUiThread { refused() }; return@Thread }
                for (s in pi.mySessions) try { pi.abandonSession(s.sessionId) } catch (_: Exception) {}   // left from a try that was never answered
                val params = PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL).apply {
                    setAppPackageName(activity.packageName); setSize(apk.length())
                    setInstallReason(PackageManager.INSTALL_REASON_USER)
                }
                id = pi.createSession(params)
                pi.openSession(id).use { s ->
                    s.openWrite("app", 0, apk.length()).use { out -> apk.inputStream().use { it.copyTo(out, 65536) }; s.fsync(out) }
                    // mutable: Android adds the status to it. Explicit (our package), so no other app can be meant.
                    val flags = PendingIntent.FLAG_UPDATE_CURRENT or (if (Build.VERSION.SDK_INT >= 31) PendingIntent.FLAG_MUTABLE else 0)
                    s.commit(PendingIntent.getBroadcast(activity, id, Intent(ACTION).setPackage(activity.packageName), flags).intentSender)
                }
            } catch (e: Exception) {
                Log.w("HomePanel", "install: $e")
                if (id >= 0) try { pi.abandonSession(id) } catch (_: Exception) {}
                activity.runOnUiThread { ended("설치하지 못했습니다") }
            }
        }, "install").start()
    }
}
