package com.homepanel.tab

import android.content.pm.PackageManager
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiManager
import android.net.wifi.WifiNetworkSpecifier
import com.homepanel.tab.core.WifiSetup
import android.os.PowerManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.homepanel.tab.core.PanelController
import com.homepanel.tab.core.PanelHost
import com.homepanel.tab.link.VideoLink
import com.homepanel.tab.ui.DrawStats
import com.homepanel.tab.ui.MoonRender
import com.homepanel.tab.ui.Painter
import com.homepanel.tab.ui.PanelScreen
import com.homepanel.tab.ui.Screens

// The tablet panel. The screen stays on (bright after a touch, dark one minute after the last one); the panel's
// state lives in PanelController, polled every 250 ms on this (main) thread. The links and the weather run on their
// own threads and hand over snapshots only.
class MainActivity : ComponentActivity(), PanelHost {
    private val core by lazy { PanelCore.get(application) }   // the links and the panel's state: they outlive this activity
    private val controller get() = core.controller
    private val map get() = core.map
    private var painter: Painter? = null
    private val loop = Handler(Looper.getMainLooper())
    private var multicast: WifiManager.MulticastLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var ticks = 0
    private val tick = object : Runnable { override fun run() {
        // a touch's flash ring is drawn for 160 ms: redraw once it is over, or it stays until the next change
        painter?.let { if (it.flash != null && System.currentTimeMillis() > it.flashUntil) controller.invalidate() }
        controller.tick()
        if (++ticks % 8 == 0 && !(controller.pickerOpen && map.searchOpen) && barsShown()) hideBars()   // the keyboard brings the bars back
        loop.postDelayed(this, 250)
    } }
    // Started after boot the display may already be asleep, and setTurnScreenOn alone did not wake it (SM-T500):
    // a short wake lock that turns the screen on; FLAG_KEEP_SCREEN_ON keeps it on from then.
    @Suppress("DEPRECATION")
    private fun wakeScreen() {
        val pm = getSystemService(PowerManager::class.java) ?: return
        if (pm.isInteractive) return
        pm.newWakeLock(PowerManager.SCREEN_BRIGHT_WAKE_LOCK or PowerManager.ACQUIRE_CAUSES_WAKEUP, "homepanel:wake").acquire(3000)
    }
    /** They come back with the keyboard or a dialog: looked at every 2 s, hidden again only when they are there. */
    private fun barsShown() = androidx.core.view.ViewCompat.getRootWindowInsets(window.decorView)?.isVisible(WindowInsetsCompat.Type.statusBars()) != false
    private fun hideBars() = WindowInsetsControllerCompat(window, window.decorView).apply {
        hide(WindowInsetsCompat.Type.systemBars())
        systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
    }
    override fun onWindowFocusChanged(hasFocus: Boolean) { super.onWindowFocusChanged(hasFocus); if (hasFocus) hideBars() }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setShowWhenLocked(true); setTurnScreenOn(true)
        wakeScreen()
        WindowCompat.setDecorFitsSystemWindows(window, false)
        hideBars()
        // LANcap's beacon is a UDP broadcast: WiFi drops those in power save without a multicast lock
        multicast = getSystemService(WifiManager::class.java)?.createMulticastLock("lancap")?.apply { setReferenceCounted(false); acquire() }
        // WiFi power save delays packets by tens of ms: the bus send slot is ~30 ms, so keep the radio awake
        // (held only while needed: PanelController.lowLatency)
        wifiLock = getSystemService(WifiManager::class.java)?.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "bus")?.apply { setReferenceCounted(false); acquire() }

        // the microphone is used only while this panel has a lobby door call (VideoLink); asked once here, as the call
        // screen has no time for a permission dialog
        if (checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(arrayOf(android.Manifest.permission.RECORD_AUDIO), 1)
        installer   // its receiver is there from the start
        core.host = this; core.debugLine = { debugLine(it) }
        val config = controller.config
        config.migrateChime(); chime.customFile = ringFile; chime.tune = config.chimeTune; chime.volume = config.chimeVolume; chime.warm()
        VideoLink.talkGain = (config.talkVolume / 100f).let { it * it }
        core.start()
        val moon = MoonRender(assets)
        setContent {
            val measurer = rememberTextMeasurer(cacheSize = 512)
            val p = painter ?: Painter(resources, measurer, moon).also { painter = it }
            val screens = screensFor(p)
            PanelScreen(controller, p, screens, map)
        }
    }
    private var screens: Screens? = null
    private fun screensFor(p: Painter) = screens ?: Screens(p, controller, map).also { screens = it }

    override fun onResume() { super.onResume(); controller.resumed(); controller.updates?.resumed(); loop.removeCallbacks(tick); loop.post(tick) }
    override fun onPause() { loop.removeCallbacks(tick); chime.stop(); core.recPlayer.close(); controller.updates?.link?.stop("away"); super.onPause() }   // the tick starts it again on resume
    override fun onDestroy() {
        installer.close(); leaveSetupWifi(); multicast?.release(); wifiLock?.release(); super.onDestroy()
        if (core.host === this) { core.host = null; core.debugLine = null }
        // The links, the weather and the debug port run on threads that have no stop. Finished for good (Back on this
        // root screen): end the process. Made again by Android: the next activity goes on with the same PanelCore.
        if (isFinishing) android.os.Process.killProcess(android.os.Process.myPid())
    }

    override fun setBrightness(percent: Int) {
        // 0 = the backlight's minimum. Never 0.0f: some devices switch the backlight off at 0.
        val v = if (percent <= 0) 0.004f else percent.coerceAtMost(100) / 100f
        window.attributes = window.attributes.apply { screenBrightness = v }
    }
    override fun bridgeOut(line: String) = core.debug.broadcast(line)
    private val chime = Chime { resources.openRawResource(R.raw.ring).use { it.readBytes() } }
    override fun ringtone(on: Boolean) = chime.set(on)
    // The user's own ringtone: picked with the system's file picker (no storage permission needed), copied into the
    // app's files (20 MB at most) so it is still there after the original moves.
    private val ringFile by lazy { java.io.File(filesDir, "ringtone") }
    private val pickRing = registerForActivityResult(androidx.activity.result.contract.ActivityResultContracts.OpenDocument()) { uri ->
        if (uri == null) return@registerForActivityResult
        Thread({
            var name = ""
            val ok = try {
                contentResolver.query(uri, arrayOf(android.provider.OpenableColumns.DISPLAY_NAME), null, null, null)?.use { q -> if (q.moveToFirst()) name = q.getString(0) ?: "" }
                val tmp = java.io.File(filesDir, "ringtone.tmp")
                var total = 0L
                contentResolver.openInputStream(uri)?.use { input -> tmp.outputStream().use { out ->
                    val buf = ByteArray(65536)
                    while (true) { val n = input.read(buf); if (n < 0) break; total += n; if (total > 20L * 1024 * 1024) break; out.write(buf, 0, n) }
                } }
                if (total in 1..20L * 1024 * 1024) tmp.renameTo(ringFile) else { tmp.delete(); false }
            } catch (e: Exception) { android.util.Log.w("HomePanel", "ringtone file: $e"); false }
            runOnUiThread {
                if (ok) { controller.config.chimeFile = name.ifEmpty { "음악 파일" }.take(60); controller.setChime(Chime.CUSTOM, controller.config.chimeVolume) }
                else controller.notice("벨소리 파일을 가져오지 못했습니다 (20MB 이하의 음악 파일)")
                controller.refresh()
            }
        }, "ringtone-copy").start()
    }
    override fun pickChimeFile() { try { pickRing.launch(arrayOf("audio/*")) } catch (e: Exception) { controller.notice("파일 선택 화면을 열 수 없습니다") } }
    override fun chimeSetup(tune: Int, volume: Int, preview: Boolean) { chime.tune = tune; chime.volume = volume; if (preview) chime.preview() }

    // The app's own update: Android asks before it installs, and the first time also for "install unknown apps" (its
    // settings page opens, then the install goes on).
    private val installer by lazy { AppInstaller(this, { controller.updates?.asking() }, { controller.updates?.installEnded(it); controller.refresh() }, { controller.updates?.refused(); controller.refresh() }) }
    private var installAfterGrant: Pair<java.io.File, Long>? = null
    private val grantInstall = registerForActivityResult(androidx.activity.result.contract.ActivityResultContracts.StartActivityForResult()) {
        val (apk, version) = installAfterGrant ?: return@registerForActivityResult
        installAfterGrant = null
        if (packageManager.canRequestPackageInstalls()) installer.install(apk, version)
        else { controller.updates?.installEnded("'출처를 알 수 없는 앱'을 허용해야 설치할 수 있습니다"); controller.refresh() }
    }
    override fun installUpdate(apk: java.io.File, version: Long) {
        if (packageManager.canRequestPackageInstalls()) return installer.install(apk, version)
        installAfterGrant = apk to version
        try { grantInstall.launch(android.content.Intent(android.provider.Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, android.net.Uri.parse("package:$packageName"))) }
        catch (e: Exception) { installAfterGrant = null; controller.updates?.installEnded("설치 허용 화면을 열 수 없습니다") }
    }

    // LANcap's Wi-Fi setup network, joined for this app alone (Android 10+: no internet, the user confirms in a system
    // dialog; the tablet leaves its home Wi-Fi meanwhile and goes back to it when this request is released). Only the
    // LANcap link's sockets use it (Route), so nothing else is sent there.
    private var setupRequest: ConnectivityManager.NetworkCallback? = null
    override fun joinSetupWifi(ssid: String, psk: String) {
        leaveSetupWifi()
        val cm = getSystemService(ConnectivityManager::class.java) ?: return controller.wifi.setupNetwork(null)
        val request = try {
            NetworkRequest.Builder()
                .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                .setNetworkSpecifier(WifiNetworkSpecifier.Builder().setSsid(ssid).setWpa2Passphrase(psk).build())
                .build()
        } catch (e: IllegalArgumentException) { android.util.Log.w("HomePanel", "setup wifi request", e); return controller.wifi.setupNetwork(null) }
        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(n: Network) {
                val route = object : com.homepanel.tab.link.LancapLink.Route {
                    override val host = WifiSetup.SETUP_HOST
                    override val port = WifiSetup.SETUP_PORT
                    override fun socket(): java.net.Socket = n.socketFactory.createSocket()   // bound to that network
                }
                loop.post { if (setupRequest === this) controller.wifi.setupNetwork(route) }
            }
            override fun onUnavailable() { android.util.Log.w("HomePanel", "setup wifi unavailable"); loop.post { if (setupRequest === this) { setupRequest = null; controller.wifi.setupNetwork(null) } } }
            override fun onLost(n: Network) { loop.post { if (setupRequest === this) controller.wifi.setupNetworkLost() } }
        }
        setupRequest = cb
        // No timeout here: a request Android times out leaves its "No devices found" dialog behind, and the next request
        // reuses that stale dialog, which then never shows the match. The form gives up itself (JOIN_MS) and unregisters,
        // which closes the dialog.
        try { cm.requestNetwork(request, cb) }
        catch (e: Exception) { android.util.Log.w("HomePanel", "setup wifi requestNetwork", e); setupRequest = null; controller.wifi.setupNetwork(null) }
    }
    private var wifiLockHeld = true
    override fun lowLatency(on: Boolean) {
        if (on == wifiLockHeld) return
        wifiLockHeld = on
        wifiLock?.let { if (on) it.acquire() else it.release() }
    }
    override fun scanWifi() {
        if (checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(android.Manifest.permission.ACCESS_FINE_LOCATION), 2); return   // answer: below
        }
        if (getSystemService(android.location.LocationManager::class.java)?.isLocationEnabled == false)
            return controller.wifi.scanned(null, "탭의 위치 기능을 켜야 주변 Wi-Fi가 보입니다 · 직접 입력할 수도 있습니다")
        val wm = applicationContext.getSystemService(WifiManager::class.java) ?: return controller.wifi.scanned(null, "Wi-Fi를 쓸 수 없습니다")
        fun read() = try { wm.scanResults.map { it.SSID to it.level } } catch (_: SecurityException) { null }
        controller.wifi.scanned(read(), "주변 Wi-Fi 목록을 읽지 못했습니다")   // what the system found lately, at once
        @Suppress("DEPRECATION") val started = wm.startScan()                // Android limits this to 4 per 2 minutes
        if (started) loop.postDelayed({ controller.wifi.scanned(read(), "주변 Wi-Fi 목록을 읽지 못했습니다") }, 4000)
    }
    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode != 2) return
        if (grantResults.firstOrNull() == PackageManager.PERMISSION_GRANTED) scanWifi()
        else controller.wifi.scanned(null, "위치 권한이 없어 주변 Wi-Fi를 볼 수 없습니다 · 직접 입력해 주세요")
    }
    override fun leaveSetupWifi() {
        val cb = setupRequest ?: return
        setupRequest = null
        try { getSystemService(ConnectivityManager::class.java)?.unregisterNetworkCallback(cb) } catch (_: Exception) {}
    }

    /** CIPHER: the library's record cipher against javax.crypto's (same bytes for many lengths), and the time of both for a 20 kB record. */
    private fun cipherTest(): List<String> {
        val rnd = java.util.Random(7); val ke = ByteArray(32).also { rnd.nextBytes(it) }; val km = ByteArray(32).also { rnd.nextBytes(it) }
        val a = com.homepanel.tab.link.VideoLink.RecordCipher(ke, km); val b = com.homepanel.tab.link.VideoLink.RecordCipher(ke, km, native = false)
        var bad = 0; var n = 0
        for (len in (1..200) + listOf(511, 512, 513, 4095, 20000, 65537)) for (seq in longArrayOf(1, 0x1234567, 0xFEDCBA98)) {
            val pt = ByteArray(len).also { rnd.nextBytes(it) }
            ++n; if (!a.seal(pt, seq).contentEquals(b.seal(pt, seq))) ++bad
        }
        val pt = ByteArray(20000)
        fun us(c: com.homepanel.tab.link.VideoLink.RecordCipher): Long { repeat(20) { c.seal(pt, 1) }; val t = System.nanoTime(); repeat(20) { c.seal(pt, 1) }; return (System.nanoTime() - t) / 20_000 }
        return listOf("CIPHER|checked|$n|different|$bad|native_us|${us(a)}|java_us|${us(b)}")
    }
    private fun debugLine(line: String): List<String> {
        val p = painter
        val parts = line.split('|')
        return when {
            line == "AUTOSTART" -> listOf("AUTOSTART|${if (BootReceiver.ready(this)) "ready" else "needs_overlay_permission"}")
            line == "SHOT" -> listOf("ERROR|use: adb exec-out screencap -p > shot.png")
            // debug: the tablet's scan results (needs the location permission): WIFISCAN|<ssid>|<MHz>|<dBm>|<age s>, and
            // asks for a new scan (Android allows 4 per 2 minutes)
            line == "WIFISCAN" -> {
                val wm = applicationContext.getSystemService(WifiManager::class.java)
                @Suppress("DEPRECATION") val started = try { wm?.startScan() } catch (_: Exception) { null }
                val now = android.os.SystemClock.elapsedRealtime()
                val r = try { wm?.scanResults } catch (_: SecurityException) { null }
                (r ?: emptyList()).sortedBy { it.frequency }.map { "WIFISCAN|${it.SSID.replace('|', ' ')}|${it.frequency}|${it.level}|${(now - it.timestamp / 1000) / 1000}|${it.capabilities}" } +
                    "WIFISCAN|done|results|${r?.size ?: -1}|scan_started|$started"
            }
            line == "RECREATE" -> { loop.post { recreate() }; listOf("OK") }   // test: Android making the activity again
            line == "CIPHER" -> cipherTest()
            line == "PERF" -> {
                val rt = Runtime.getRuntime()
                val r = listOf("PERF|draw_us|${DrawStats.lastUs}|max|${DrawStats.maxUs}|frames|${DrawStats.frames}",
                    "PERF|heap_used_kb|${(rt.totalMemory() - rt.freeMemory()) / 1024}|heap_max_kb|${rt.maxMemory() / 1024}") +
                    DrawStats.sections.map { (k, v) -> "PERF|section|$k|max_us|$v" } + "PERF|done"
                DrawStats.maxUs = 0; DrawStats.sections.clear()
                r
            }
            parts[0] == "TAP" && parts.size == 3 && p != null -> {   // design coordinates, through the wake rule like a finger
                val x = parts[1].toFloatOrNull() ?: return listOf("ERROR|tap"); val y = parts[2].toFloatOrNull() ?: return listOf("ERROR|tap")
                var acted = false
                val held = controller.debugTouch { acted = controller.touchDown(x, y) && p.tap(x, y) }
                controller.refresh()
                listOf("TAP|${if (held) "blocked|elevator" else if (acted) "done" else "ignored"}")
            }
            line == "WAKE" -> { controller.resumed(); controller.refresh(); listOf("WAKE|done") }   // bright again, presses nothing
            parts[0] == "PAN" && parts.size == 3 -> {
                map.drag(parts[1].toFloatOrNull() ?: 0f, parts[2].toFloatOrNull() ?: 0f); controller.refresh(); listOf("OK")
            }
            else -> controller.serialLine(line)
        }
    }
}
