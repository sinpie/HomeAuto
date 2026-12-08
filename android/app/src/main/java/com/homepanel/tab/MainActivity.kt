package com.homepanel.tab

import android.content.pm.PackageManager
import android.net.wifi.WifiManager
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
import com.homepanel.tab.core.CallLog
import com.homepanel.tab.core.Config
import com.homepanel.tab.core.PanelController
import com.homepanel.tab.core.PanelHost
import com.homepanel.tab.core.SkyCache
import com.homepanel.tab.link.LancapLink
import com.homepanel.tab.link.VideoLink
import com.homepanel.tab.link.WallpadLink
import com.homepanel.tab.ui.DrawStats
import com.homepanel.tab.ui.MapView
import com.homepanel.tab.ui.MoonRender
import com.homepanel.tab.ui.Painter
import com.homepanel.tab.ui.PanelScreen
import com.homepanel.tab.ui.Screens
import com.homepanel.tab.weather.MapTiles
import com.homepanel.tab.weather.Weather

// The tablet panel. The screen stays on (bright after a touch, dark one minute after the last one); the panel's
// state lives in PanelController, polled every 250 ms on this (main) thread. The links and the weather run on their
// own threads and hand over snapshots only.
class MainActivity : ComponentActivity(), PanelHost {
    private lateinit var controller: PanelController
    private lateinit var debug: DebugServer
    private lateinit var map: MapView
    private var painter: Painter? = null
    private val loop = Handler(Looper.getMainLooper())
    private var multicast: WifiManager.MulticastLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var ticks = 0
    private val framePosted = java.util.concurrent.atomic.AtomicBoolean(false)
    private val tick = object : Runnable { override fun run() {
        // a touch's flash ring is drawn for 160 ms: redraw once it is over, or it stays until the next change
        painter?.let { if (it.flash != null && System.currentTimeMillis() > it.flashUntil) controller.invalidate() }
        controller.tick()
        if (++ticks % 8 == 0 && !(controller.pickerOpen && map.searchOpen)) hideBars()   // the keyboard brings the bars back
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
        wifiLock = getSystemService(WifiManager::class.java)?.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "bus")?.apply { setReferenceCounted(false); acquire() }

        val config = Config(getSharedPreferences("panel", MODE_PRIVATE))
        val net = AndroidNet(this)
        val weather = Weather(net, config)
        val tiles = MapTiles { controller.invalidate() }
        map = MapView(tiles)
        val calls = CallLog(java.io.File(filesDir, "calls").apply { mkdirs() }).apply { load() }
        // a new video picture: redraw on the main thread at once (at most one redraw waiting)
        val video = VideoLink(micAllowed = { checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED }) {
            if (framePosted.compareAndSet(false, true)) loop.post { framePosted.set(false); controller.refresh() }
        }
        // the microphone is used only while this panel has a lobby door call (VideoLink); asked once here, as the call
        // screen has no time for a permission dialog
        if (checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(arrayOf(android.Manifest.permission.RECORD_AUDIO), 1)
        controller = PanelController(WallpadLink(net), LancapLink(net), weather, SkyCache(), config, this, calls, video)
        debug = DebugServer(config.debugPort) { line -> debugLine(line) }
        debug.start()
        controller.start()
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

    override fun onResume() { super.onResume(); controller.resumed(); loop.removeCallbacks(tick); loop.post(tick) }
    override fun onPause() { loop.removeCallbacks(tick); chime.stop(); super.onPause() }   // the tick starts it again on resume
    override fun onDestroy() {
        multicast?.release(); wifiLock?.release(); super.onDestroy()
        // The links, the weather and the debug port run on threads that have no stop. Finished for good (Back on this
        // root screen): end the process, so a relaunch does not start a second LANcap link (the two would replace each
        // other at LANcap over and over), a second EW11 connection and a debug port that cannot bind.
        // (Configuration changes do not recreate this activity: see configChanges in the manifest.)
        if (isFinishing) android.os.Process.killProcess(android.os.Process.myPid())
    }

    override fun setBrightness(percent: Int) {
        // 0 = the backlight's minimum. Never 0.0f: some devices switch the backlight off at 0.
        val v = if (percent <= 0) 0.004f else percent.coerceAtMost(100) / 100f
        window.attributes = window.attributes.apply { screenBrightness = v }
    }
    override fun bridgeOut(line: String) = debug.broadcast(line)
    private val chime = Chime()
    override fun ringtone(on: Boolean) = chime.set(on)

    private fun debugLine(line: String): List<String> {
        val p = painter
        val parts = line.split('|')
        return when {
            line == "AUTOSTART" -> listOf("AUTOSTART|${if (BootReceiver.ready(this)) "ready" else "needs_overlay_permission"}")
            line == "SHOT" -> listOf("ERROR|use: adb exec-out screencap -p > shot.png")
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
                val acted = controller.touchDown(x, y) && p.tap(x, y)
                controller.refresh()
                listOf("TAP|${if (acted) "done" else "ignored"}")
            }
            parts[0] == "PAN" && parts.size == 3 -> {
                map.drag(parts[1].toFloatOrNull() ?: 0f, parts[2].toFloatOrNull() ?: 0f); controller.refresh(); listOf("OK")
            }
            else -> controller.serialLine(line)
        }
    }
}
