package com.homepanel.tab

import android.Manifest
import android.app.Application
import android.content.Context
import android.content.pm.PackageManager
import android.os.Handler
import android.os.Looper
import com.homepanel.tab.core.CallLog
import com.homepanel.tab.core.Config
import com.homepanel.tab.core.PanelController
import com.homepanel.tab.core.PanelHost
import com.homepanel.tab.core.SkyCache
import com.homepanel.tab.link.AppUpdate
import com.homepanel.tab.link.LancapLink
import com.homepanel.tab.link.RecPlayer
import com.homepanel.tab.link.VideoLink
import com.homepanel.tab.link.WallpadLink
import com.homepanel.tab.ui.MapView
import com.homepanel.tab.weather.MapTiles
import com.homepanel.tab.weather.Weather
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

// The controller and everything with a thread of its own: one per process, not per activity. Android may make the activity
// again in the same process (a configuration change the manifest does not list, a stopped activity taken away); a second
// LANcap link would then replace the first one at LANcap over and over, and the bus would have two senders.
class PanelCore private constructor(app: Application) {
    companion object {
        private var made: PanelCore? = null
        fun get(app: Application): PanelCore = made ?: PanelCore(app).also { made = it }   // main thread
    }
    /** The activity on screen; the controller's calls go to it (none while there is no activity). */
    var host: PanelHost? = null
    /** A debug port line, answered by the activity on screen. */
    var debugLine: ((String) -> List<String>)? = null
    private val forward = object : PanelHost {
        override fun setBrightness(percent: Int) { host?.setBrightness(percent) }
        override fun bridgeOut(line: String) { host?.bridgeOut(line) }
        override fun ringtone(on: Boolean) { host?.ringtone(on) }
        override fun chimeSetup(tune: Int, volume: Int, preview: Boolean) { host?.chimeSetup(tune, volume, preview) }
        override fun pickChimeFile() { host?.pickChimeFile() }
        override fun joinSetupWifi(ssid: String, psk: String) { host?.joinSetupWifi(ssid, psk) }
        override fun leaveSetupWifi() { host?.leaveSetupWifi() }
        override fun pickerClosed() { tiles.release() }
        override fun lowLatency(on: Boolean) { host?.lowLatency(on) }
        override fun installUpdate(apk: File, version: Long) { host?.installUpdate(apk, version) }
        override fun scanWifi() { host?.scanWifi() }
    }
    private val main = Handler(Looper.getMainLooper())
    private val framePosted = AtomicBoolean(false)
    /** A new picture: redraw on the main thread at once (at most one redraw waiting). */
    private fun frame() { if (framePosted.compareAndSet(false, true)) main.post { framePosted.set(false); controller.refresh() } }

    val config = Config(app.getSharedPreferences("panel", Context.MODE_PRIVATE))
    private val tiles = MapTiles { controller.invalidate() }
    val map = MapView(tiles)
    // the microphone only while a call was answered here (security review 2026-12-12); asked for every 30 ms of voice, so
    // the cheap part first
    private val video = VideoLink(micAllowed = {
        controller.talk != PanelController.Talk.NONE && app.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
    }) { frame() }
    // recordings kept on LANcap, played over a link of their own; a picture or a thumbnail redraws like a call's
    val recPlayer: RecPlayer = RecPlayer({ frame() }) { id, b, why -> controller.recThumbArrived(id, b, why); frame() }
    val controller: PanelController
    val debug = DebugServer { line -> debugLine?.invoke(line) ?: listOf("ERROR|no screen") }
    init {
        val net = AndroidNet(app)
        val me = app.packageManager.getPackageInfo(app.packageName, 0)
        val calls = CallLog(File(app.filesDir, "calls").apply { mkdirs() }).apply { load() }
        controller = PanelController(WallpadLink(net), LancapLink(net), Weather(net, config), SkyCache(), config, forward, calls, video, File(app.filesDir, "energy_months.txt"), recPlayer,
            AppUpdate(File(app.filesDir, "update"), me.longVersionCode) { frame() }, me.versionName ?: "", me.lastUpdateTime)
    }
    private var started = false
    /** With a screen there: the links, the weather and the debug port start once. */
    fun start() {
        if (started) { forward.setBrightness(controller.brightness); return }
        started = true
        debug.start(); controller.start()
    }
}
