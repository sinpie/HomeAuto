package com.homepanel.tab.core

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.setValue
import com.homepanel.tab.astro.Astro
import com.homepanel.tab.astro.AzAlt
import com.homepanel.tab.astro.Eclipse
import com.homepanel.tab.astro.EclipseKind
import com.homepanel.tab.astro.LunarShadow
import com.homepanel.tab.astro.SkyPass
import com.homepanel.tab.astro.SolarCover
import com.homepanel.tab.astro.computePass
import com.homepanel.tab.link.CommandKind
import com.homepanel.tab.link.CommandState
import com.homepanel.tab.link.EnergyState
import com.homepanel.tab.link.EntranceState
import com.homepanel.tab.link.GasState
import com.homepanel.tab.link.HeatZone
import com.homepanel.tab.link.LancapLink
import com.homepanel.tab.link.NativeCodecs
import com.homepanel.tab.link.VideoLink
import com.homepanel.tab.link.LightGroup
import com.homepanel.tab.link.LinkState
import com.homepanel.tab.link.OutletState
import com.homepanel.tab.link.VentState
import com.homepanel.tab.link.WallpadLink
import com.homepanel.tab.link.WallpadSnapshot
import com.homepanel.tab.link.nowMs
import com.homepanel.tab.weather.PlaceResult
import com.homepanel.tab.weather.SearchState
import com.homepanel.tab.weather.Weather
import com.homepanel.tab.weather.WeatherData
import com.homepanel.tab.weather.WeatherState
import java.util.Calendar
import kotlin.math.abs
import kotlin.math.roundToLong

// The panel's state and behaviour (port of the non-drawing part of HomePanel/app.cpp). Runs on the main thread:
// tick() every 250 ms copies the link/weather snapshots (the tasks never touch the UI), the UI reads the fields
// below and calls the action methods. `version` changes whenever something on screen changed (the P4's dirty flag),
// so the screen is recomposed only then.
// Unknown values are shown as unknown; no command is assumed to succeed.

enum class Page(val title: String) { HOME("홈"), WEATHER("날씨"), BOILER("보일러"), CONTROL("제어"), ENERGY("에너지"), CALLS("방문 호출"), CCTV("CCTV"), SETTINGS("설정") }

// 0..2 = the panels' RING|<n> doors; 3 = a lobby station LANcap has no index for (INTERCOM_DOORS)
// 0 the flat's own door (bus), 1 and 2 the lobby doors LANcap numbers (RING|n), 3 a lobby station not known,
// 4 the management office, 5 any other video call (another flat) -- the last two from LANcap's category field
val DOOR_NAMES = listOf("현관", "1층 현관", "지하주차장 문", "공동현관", "관리소", "영상통화")
/** LANcap's caller category (HIST|V, REC|L/N last field) -> door index, null: not given or unknown. */
fun doorOfKind(k: String?): Int? = when (k) { "1f" -> 1; "b1" -> 2; "office" -> 4; "other" -> 5; else -> null }
// Heating rooms = wallpad heating groups 1..4 (group 1 living room confirmed by a set-temperature sweep; 2-4 named by the owner).
val ROOM_NAMES = listOf("거실", "안방", "컴퓨터방", "아이방")
val WEEKDAYS = listOf("일", "월", "화", "수", "목", "금", "토")

data class RoomView(val known: Boolean, val on: Boolean, val set: Int, val current: Int)
data class Ring(val door: Int, val at: Long)

class Elevator {
    var floor = 0; var dir = 0; var callDir = 0           // callDir: direction of the call pressed (1 up, -1 down)
    var calling = false; var pending = false
    var requestedAt = 0L; var arrivedAt = 0L; var failedAt = 0L; var busCallAt = 0L
    var snapshot = false; var floorAt = 0L; var changedAt = 0L   // floor seen by LANcap at floorAt; changedAt: floor/direction last changed
    fun copyFrom(o: Elevator) { floor = o.floor; dir = o.dir; callDir = o.callDir; calling = o.calling; pending = o.pending
        requestedAt = o.requestedAt; arrivedAt = o.arrivedAt; failedAt = o.failedAt; busCallAt = o.busCallAt
        snapshot = o.snapshot; floorAt = o.floorAt; changedAt = o.changedAt }
    fun same(o: Elevator) = floor == o.floor && dir == o.dir && callDir == o.callDir && calling == o.calling && pending == o.pending &&
        arrivedAt == o.arrivedAt && failedAt == o.failedAt && busCallAt == o.busCallAt && snapshot == o.snapshot && changedAt == o.changedAt
}
class Office { var calling = false; var pending = false; var requestedAt = 0L; var startedAt = 0L; var failedAt = 0L }

enum class CardKind { GAS, LIGHT, VENT, OUTLET, METER, ENTRANCE }
data class ControlCard(val kind: CardKind, val index: Int)

/** Sky right now (demo: the replay time), shared by the home card and the weather page. */
class SkyNow(val t: Long, val demo: Boolean, val lat: Double, val lon: Double, val event: Eclipse?,
             val sun: AzAlt, val moon: AzAlt, val age: Double, val illum: Double,
             val cover: SolarCover?, val shadow: LunarShadow?, val planets: List<AzAlt>)

interface PanelHost {
    fun setBrightness(percent: Int)       // window brightness; 100 also wakes the screen (visitor call)
    fun bridgeOut(line: String)           // to the USB-bridge equivalent (debug port client), e.g. "CMD|E|call"
    fun ringtone(on: Boolean)             // visitor-call chime; called every tick, acts on a change
    fun chimeSetup(tune: Int, volume: Int, preview: Boolean) {}   // which ringtone, how loud (10..100), play it once
    fun pickChimeFile() {}                // the system's file picker for a music file; then setChime(Chime.CUSTOM, ..)
    fun joinSetupWifi(ssid: String, psk: String)   // LANcap's setup network for the app alone: answer with wifi.setupNetwork()
    fun leaveSetupWifi()
    fun pickerClosed() {}                 // the location map is off the screen: its tiles can go
    fun lowLatency(on: Boolean)           // WiFi without power save (bus timing); called every tick, acts on a change
    fun installUpdate(apk: java.io.File, version: Long) {}   // Android's installer: answer with updates.installEnded() or refused()
    fun scanWifi()                        // nearby Wi-Fi names: answer with wifi.scanned() (maybe twice: cached, fresh)
}

class PanelController(val wallpadLink: WallpadLink, val lancap: LancapLink, val weatherSvc: Weather, val sky: SkyCache,
                      val config: Config, private val host: PanelHost, val calls: CallLog, val video: VideoLink,
                      private val energyFile: java.io.File? = null,
                      val recPlayer: com.homepanel.tab.link.RecPlayer = com.homepanel.tab.link.RecPlayer({}, { _, _, _ -> }),
                      updateLink: com.homepanel.tab.link.AppUpdate? = null, installedName: String = "", installedAt: Long = 0L) {
    companion object {
        const val NOTICE_RAW_MAX = 80
        const val ENERGY_REFRESH_MS = 30 * 60_000L
        const val ENERGY_HISTORY_MONTHS = 36     // month figures asked for and kept (yearly and seasonal views)
        const val ENERGY_GAP_MS = 11_000L        // between two ENERGY requests (LANcap asks the server once per 10 s)
        const val IDLE_DIM_MS = 60_000L
        const val GHOST_MS = 3_000L
        const val DIM_SHADE = 0.88f     // black over the picture while dark
        const val GHOST_RADIUS = 40f    // design px
        const val UPDATED_MS = 20_000L
        const val REPLY_TIMEOUT_MS = 6000L; const val NOTICE_MS = 4000L; const val RING_SHOW_MS = 60000L
        const val VIDEO_RING_SHOW_MS = 180000L   // a lobby call: LANcap ends it (DOOR|end); LANcap's own limit is 180 s
        const val AUTO_HANGUP_MS = 10000L        // after RES|OPEN|SENT (the real wallpad hangs up about 2.5 s after opening)
        const val OPEN_GAP_MS = 3000L            // LANcap takes one OPEN per 3 s (else RES|OPEN|DENY|toosoon)
        const val ANSWER_WAIT_MS = 10000L        // no RES for ANSWER or OPEN within this: give up
        const val LINK_LOST_MS = 6000L           // LANcap holds the call 5 s for a reconnect
        const val REJOIN_WAIT_MS = 3000L         // after a reconnect during a call: RES|ANSWER|OK within this, else it is over
        const val VIDEO_RETRY_MS = 2000L
        const val ANSWER_VIDEO_MS = 3000L        // ANSWER waits for the video link (it carries the voice) this long
        const val CCTV_LATE_MS = 4000L
        const val HOME_DOOR = 0                  // our own door's bell (the bus): LANcap neither records nor lists it
        const val HIST_SAME_MS = 90_000L         // a HIST visit this close to one seen here (same station) is that call
        private val CALLER_ADDR = Regex("""[0-9A-Fa-f.:]{2,39}""")
        const val WATCH_IDLE_MS = 300_000L      // a recording or the CCTV being watched keeps the screen on this long
        const val REC_KEEP_MS = 60_000L         // the recordings link stays this long after the last look at them
        const val REC_RETRY_MS = 10_000L
        const val REC_SKIP_S = 10
        const val CAPTURE_WAIT_MS = 20000L       // after the popup is closed the video runs on only for the photo
        const val DEMO_HOME_FLOOR = 12
        const val SNAPSHOT_FRESH_MS = 30000L
        const val ZONE_STALE_MS = 15000L
        const val DEMO_LUNAR_PEAK = 1772537760L   // 2026-03-03 total lunar eclipse (UTC)
        const val DEMO_SOLAR_PEAK = 2072306905L   // 2035-09-02 solar eclipse, deep partial in central Korea (UTC)
        const val COUNTDOWN_S = 7 * 86400L        // countdown shown from a week before the start
        private val ELEV_LINE = Regex("""ELEV\|(-?\d+)\|(-?\d+)\|(\d+)""")
        private val CAR_LINE = Regex("""CAR\|(in|\?)\|(\d{2}:\d{2})\|(\d{4})""")
        fun formatFloor(floor: Int) = when { floor == 0 -> "--"; floor < 0 -> "B${-floor}"; else -> "$floor" }
    }

    var version by mutableIntStateOf(0); private set
    @Volatile private var dirty = true

    // ---------- idle dimming and wake touch ----------
    // The screen is always on: bright, or dark. After IDLE_DIM_MS (1 min) without a touch it goes dark: backlight at
    // config.dimLevel (0 = minimum) and the picture darkened (DIM_SHADE) so OLED panels do not burn in. A touch on the dim screen only wakes it
    // (nothing is pressed); afterwards touches act. A touch within GHOST_RADIUS of the wake touch, within GHOST_MS of
    // waking, is taken as a ghost touch (the panel repeating the same point) and ignored.
    var dimmed = false; private set
    private var lastTouchAt = nowMs()
    private var wokeAt = 0L
    private var wakeX = 0f; private var wakeY = 0f
    var ghostTouches = 0L; private set
    var wakeTouches = 0L; private set
    /** A touch began at design (x, y). false: it only woke the screen or was a ghost: do not act on it. */
    fun touchDown(x: Float, y: Float): Boolean {
        val now = nowMs()
        lastTouchAt = now
        if (dimmed) {
            dimmed = false; wokeAt = now; wakeX = x; wakeY = y; ++wakeTouches
            host.setBrightness(brightness); dirty = true
            return false
        }
        if (wokeAt != 0L && now - wokeAt < GHOST_MS && kotlin.math.hypot(x - wakeX, y - wakeY) < GHOST_RADIUS) { ++ghostTouches; return false }
        wokeAt = 0L
        return true
    }
    /** The app came to the front (screen turned on): bright, and the idle minute starts now. */
    fun resumed() {
        lastTouchAt = nowMs(); wokeAt = 0L
        if (dimmed) { dimmed = false; host.setBrightness(brightness); dirty = true }
    }
    private fun checkIdle() {
        if (dimmed || activeRing >= 0) return
        // watching a recording or the CCTV: the screen stays on for 5 minutes without a touch (then dark, and C0)
        val watching = recPlaying() || (page == Page.CCTV && recPlayer.cctvAsked != 0)
        val idle = if (watching) maxOf(config.idleSec * 1000L, WATCH_IDLE_MS) else config.idleSec * 1000L
        if (nowMs() - lastTouchAt > idle) {
            dimmed = true; host.setBrightness(config.dimLevel); dirty = true
            if (config.homeOnIdle && !pickerOpen && !wifi.open && !gasConfirm && talk == Talk.NONE) page = Page.HOME
        }
    }
    fun invalidate() { dirty = true }   // any thread
    /** After a touch (main thread): redraw now, not at the next tick. */
    fun refresh() { dirty = true; publish() }
    private fun publish() { if (dirty) { dirty = false; version++ } }

    // ---------- state ----------
    val elev = Elevator()
    val office = Office()
    val rings = ArrayList<Ring>()   // newest first, at most 8
    var activeRing = -1; private set
    var activeRingAt = 0L; private set
    var totalRings = 0; var seenRings = 0
    val lastRingAt = LongArray(4)
    // The call on screen, when LANcap told its lobby station (DOOR|ring|<station>): video and the history entry.
    var ringStation = ""; private set
    var ringVideo = false; private set          // LANcap video was asked for this call
    var ringPhoto = false; private set          // the call's entry has its picture
    private var ringEntry: CallEntry? = null    // history entry of the call on screen (or of the video still running)
    private var ringId = ""                     // LANcap's id of the last lobby call shown here
    private var ringVideoTries = 0              // times the ringing call's broken video link was made again
    private var ringFromLancap = false          // the call on screen came from LANcap (RING|n or DOOR|ring)
    private var clipFor = 0L                    // the entry (at) whose call is or was recorded (one clip per call)
    private var seenClip = 0
    private var videoEntry: CallEntry? = null   // the entry the running video's first picture goes to
    private var videoStartedAt = 0L
    private var seenCapture = 0
    var videoHost = ""                          // debug override for the video address (host:port), "" = LANcap
    private val demoCalls = ArrayList<CallEntry>()
    fun callEntries(): List<CallEntry> = if (demo) demoCalls else calls.entries
    var page = Page.HOME; private set
    var brightness = 80; private set
    var gasConfirm = false; private set
    var demoGasDoneAt = 0L; private set
    var demo = false; private set
    private var bridge = false; private var lastBridge = 0L
    var lancapLive = false; private set
    private var lastLancap = 0L
    var wallpadAddr = ""; private set          // the wallpad's IP on the apartment network (from LANcap)
    var lancapRssi = 0; private set            // LANcap's own Wi-Fi signal in dBm (WIFI|<dBm> from LANcap), 0 = not known
    var noticeText = ""; private set
    private var noticeAt = 0L
    var wallpad = WallpadSnapshot(); private set
    var rooms = List(4) { RoomView(false, false, 0, 0) }; private set
    private val demoRooms = mutableListOf(RoomView(true, true, 24, 22), RoomView(true, false, 18, 25), RoomView(true, false, 23, 23), RoomView(true, true, 27, 23))
    private var demoDevices = demoSample()
    var weather = WeatherData(); private set
    var skyLat = 0.0; private set
    var skyLon = 0.0; private set
    var skyPlace = ""; private set
    var eclipses: List<Eclipse> = emptyList(); private set

    fun usbBridge() = bridge && nowMs() - lastBridge < 8000   // the debug-port bridge (tools/ha_bridge.py)
    fun online() = usbBridge() || (lancapLive && nowMs() - lastLancap < 30000)
    fun elevStale() = elev.snapshot && nowMs() - elev.floorAt > SNAPSHOT_FRESH_MS
    fun recent(at: Long, span: Long) = at != 0L && nowMs() - at < span
    fun skyReady() = SkyCache.clockReady() && (skyLat != 0.0 || skyLon != 0.0)
    fun minuteStamp(): Long = if (SkyCache.clockReady()) System.currentTimeMillis() / 60000 else nowMs() / 60000
    private var shownMinute = 0L

    fun notice(text: String) { noticeText = text; noticeAt = nowMs(); dirty = true }
    private fun commandBusy() = notice("월패드 명령을 보낼 수 없습니다 · 연결 끊김 또는 대기 명령이 많음")
    fun noticeVisible() = noticeAt != 0L

    /** When door last rang (epoch ms, 0 = never), from the call history, so it survives a restart of the app. */
    fun lastRingEpoch(door: Int): Long = callEntries().firstOrNull { !it.car && it.door == door }?.at ?: 0L
    /** "방금" / "n분 전" / "n시간 전" / "n일 전" for an epoch ms time (0: "기록 없음"). */
    fun formatAgoEpoch(at: Long): String {
        if (at == 0L) return "기록 없음"
        val s = maxOf(0L, (System.currentTimeMillis() - at) / 1000)
        return when { s < 60 -> "방금"; s < 3600 -> "${s / 60}분 전"; s < 86400 -> "${s / 3600}시간 전"; else -> "${s / 86400}일 전" }
    }
    fun formatAgo(at: Long): String {
        if (at == 0L) return "기록 없음"
        val s = (nowMs() - at) / 1000
        return when { s < 60 -> "방금"; s < 3600 -> "${s / 60}분 전"; else -> "${s / 3600}시간 전" }
    }
    private fun clearLiveState() { elev.copyFrom(Elevator()); office.calling = false; office.pending = false; office.failedAt = 0; office.requestedAt = 0 }

    // ---------- demo ----------
    private var saved: Triple<List<Ring>, LongArray, Pair<Int, Int>>? = null
    fun setDemo(on: Boolean) {
        // the call history while in demo is the demo's own: restored afterwards
        if (on && !demo) { saved = Triple(rings.toList(), lastRingAt.copyOf(), totalRings to seenRings); demoCalls.clear() }
        if (on != demo) { stopCallVideo(); ringEntry = null; activeRing = -1; ringStation = "" }
        if (!on && demo) lancap.redial()   // LANcap's lines were dropped meanwhile (CAPS, readings, a call): a new link sends its state again
        if (!on && demo) saved?.let { rings.clear(); rings.addAll(it.first); it.second.copyInto(lastRingAt); totalRings = it.third.first; seenRings = it.third.second }
        demo = on; bridge = false; lancapLive = false; clearLiveState()
        if (demo) { elev.floor = 1; demoDevices = demoSample(); demoRooms.clear(); demoRooms.addAll(listOf(RoomView(true, true, 24, 22), RoomView(true, false, 18, 25), RoomView(true, false, 23, 23), RoomView(true, true, 27, 23))) }
        elev.snapshot = false
        refreshRooms()
        host.bridgeOut("SYNC")
        dirty = true
    }
    private fun demoSample() = WallpadSnapshot(
        gas = GasState(true, 1, 0),
        lights = List(8) { when (it) { 0 -> LightGroup(true, 3, 0b011, 1); 1 -> LightGroup(true, 2, 0, 1); else -> LightGroup() } },
        outlets = List(8) { when (it) { 0 -> OutletState(true, 0x01, 85, 1); 1 -> OutletState(true, 0x11, 3, 1); else -> OutletState() } },
        vent = VentState(true, true, 2, false, 1),
        energy = listOf(EnergyState(true, 1234, 1), EnergyState(true, 1250, 1), EnergyState(true, 456, 1)),
        entrance = EntranceState(true, 1, 0, 0, 1))
    fun devices(): WallpadSnapshot = if (demo) demoDevices else wallpad

    fun addRing(door: Int, station: String = "", fromLancap: Boolean = false) {
        val e = CallEntry(false, System.currentTimeMillis(), door, station)
        if (talk != Talk.NONE) {
            // This panel is in a call (its video link carries the voice): another bell (the home door on the bus, a
            // second lobby call) is only written down, the call on screen stays.
            if (demo) demoCalls.add(0, e) else calls.add(e)
            rings.add(0, Ring(door, nowMs())); while (rings.size > 8) rings.removeAt(rings.size - 1)
            ++totalRings; lastRingAt[door] = nowMs()
            notice("${DOOR_NAMES[door]} 호출 · 통화 중이라 기록만 남깁니다"); dirty = true
            return
        }
        stopCallVideo()
        ringFromLancap = fromLancap
        if (demo) demoCalls.add(0, e) else calls.add(e)
        ringVideoTries = 0
        ringEntry = e; ringStation = station; ringVideo = false; ringPhoto = false; ringSilenced = false
        rings.add(0, Ring(door, nowMs()))
        while (rings.size > 8) rings.removeAt(rings.size - 1)
        ++totalRings
        lastRingAt[door] = nowMs()
        activeRing = door; activeRingAt = nowMs()
        dimmed = false; lastTouchAt = nowMs(); wokeAt = 0L
        host.setBrightness(100)   // wake the screen for a visitor call
        dirty = true
    }
    fun dismissRing() {
        activeRing = -1; ringStation = ""; ringEntry = null
        talk = Talk.NONE; hangupAt = 0L; openPending = false; talkError = ""; answerQueuedAt = 0L
        lastTouchAt = nowMs(); if (!dimmed) host.setBrightness(brightness); dirty = true
        // else it runs on until the first picture (the photo) and the clip's end
        if ((video.capture != null || videoEntry == null) && !video.recording()) stopCallVideo()
    }
    fun testRing() { if (demo) addRing(totalRings % 3) }

    // ---------- lobby calls and car arrivals from LANcap (receive only) ----------
    private fun startCallVideo() {
        val e = ringEntry ?: return
        if (videoEntry === e && video.active()) return   // the same call again
        val override = videoHost.split(':')
        val host = if (videoHost.isNotEmpty()) override[0] else if (lancapStatus.connected) lancapStatus.peer else ""
        val port = if (videoHost.isNotEmpty()) override.getOrNull(1)?.toIntOrNull() ?: VideoLink.PORT else VideoLink.PORT
        if (host.isEmpty() || config.lancapKey.length != 64) return
        recPlayer.close(); recOpenTry = 0L   // LANcap keeps one video link per address: the call's replaces the recordings'
        updates?.link?.stop("call")
        // the call's first 30 s as a clip, once per call (a link made again during the call does not record again), only while
        // LANcap is not recording. Always on: no setting (user 2026-12-16; LANcap records every call itself)
        val clipTo = if (!demo && !recs.recording() && clipFor != e.at && e.clip.isEmpty()) calls.clipTarget(e.at)?.also { clipFor = e.at } else null
        video.start(host, port, config.lancapKey, clipTo)
        videoEntry = e; videoStartedAt = nowMs(); seenCapture = video.captureSerial; ringVideo = true; dirty = true
    }
    private fun stopCallVideo() { if (videoEntry != null || video.active()) { video.stop(); videoEntry = null; dirty = true } }
    private fun updateEntry(e: CallEntry?, change: (CallEntry) -> CallEntry): CallEntry? {
        if (e == null) return null
        val n = change(e)
        if (demo) { val i = demoCalls.indexOfFirst { it === e }; if (i >= 0) demoCalls[i] = n } else calls.replace(e, n)
        if (ringEntry === e) ringEntry = n
        if (videoEntry === e) videoEntry = n
        return n
    }
    /** The visit entry of the lobby call from station st: the one ringing, else its latest within 10 min. */
    private fun stationEntry(st: String): CallEntry? = if (ringStation == st) ringEntry
        else calls.entries.firstOrNull { !it.car && it.station == st && System.currentTimeMillis() - it.at < 600000 }
    /** Station field of a DOOR line: LANcap's station number, or "?" when it could not read the caller's number. */
    private fun stationOf(s: String?) = s?.takeIf { it == "?" || (it.isNotEmpty() && it.length <= 12 && it.all(Char::isLetterOrDigit)) }
    private fun doorLine(l: String) {
        val f = l.split('|')
        if (l == "DOOR|idle") {   // sent once after connecting when LANcap has no call: close a lobby call left from before
            if (talk != Talk.NONE || (activeRing >= 0 && ringFromLancap)) { dismissRing(); rejoinAt = 0L; linkLostAt = 0L }
            return
        }
        val st = stationOf(f.getOrNull(2)) ?: return
        val by = f.getOrNull(3) ?: ""
        when (f[1]) {
            "ring" -> {
                // the call's id is at the end (by): LANcap repeats the line on every connect, and a call closed or timed
                // out here must not ring again (nor be written down twice) because the link was made again
                if (by.isNotEmpty() && by == ringId && activeRing < 0 && talk == Talk.NONE) return
                if (by.isNotEmpty()) ringId = by
                // LANcap sends RING|<n> (a listed station) just before DOOR|ring: that call gets the station.
                // Only a RING from LANcap: a home-door bell from the bus a moment earlier is another call.
                if (activeRing >= 0 && ringFromLancap && ringStation.isEmpty() && nowMs() - activeRingAt < 3000 && ringEntry?.car == false) {
                    ringStation = st; updateEntry(ringEntry) { it.copy(station = st) }
                } else if (talk != Talk.NONE) { if (ringStation != st) addRing(3, st, true); return }
                else if (!(activeRing >= 0 && ringStation == st)) addRing(3, st, true)
                startCallVideo()
            }
            "talk", "open" -> {
                val ours = by == "panel" && talk != Talk.NONE && ringStation == st
                val where = if (by == "wallpad") "" else if (ours) "@here" else "@other"
                updateEntry(stationEntry(st)) { it.copy(outcome = CallFormat.answered(it.outcome, f[1], where)) }
                if (ours) return   // our own answer or door, echoed
                if (activeRing >= 0 && ringStation == st) {   // answered elsewhere: the call is that device's now
                    dismissRing()
                    notice(if (by == "wallpad") (if (f[1] == "open") "월패드에서 문을 열었습니다" else "월패드에서 호출을 받았습니다") else "다른 단말에서 호출을 받았습니다")
                }
            }
            "end" -> {   // nobody answered (as the P4 panel shows it): "받지 않음"
                updateEntry(stationEntry(st)) { if (it.outcome.isEmpty()) it.copy(outcome = "miss") else it }
                if (activeRing >= 0 && ringStation == st) dismissRing()
            }
        }
        dirty = true
    }
    // ---------- answering a lobby call on this panel (LANcap intercom relay, approved 2026-12-08) ----------
    // ANSWER|<station> -> RES|ANSWER|OK: LANcap relays the call to this panel (voice on the video link). OPEN -> RES|OPEN|SENT:
    // the lobby station's TCP took the open command (whether the door opened is not known). The panel hangs up by itself
    // AUTO_HANGUP_MS after the last SENT (the user's rule: ending the call is the panel's job, not LANcap's).
    enum class Talk { NONE, ANSWERING, TALKING }
    @Volatile var talk = Talk.NONE; private set   // also read by the microphone's thread
    var ringing = false; private set          // the chime is on
    private var ringSilenced = false          // answer pressed for the call on screen: no more chime for it
    var talkError = ""; private set           // why the last answer or open failed, shown in the call popup
    var hangupAt = 0L; private set            // nowMs() of the automatic HANGUP, 0 = none
    var openPending = false; private set      // OPEN sent, no reply yet
    private var answerSentAt = 0L
    private var openSentAt = 0L
    private var linkLostAt = 0L               // LANcap link down during the call
    private var talkSession = 0L              // LancapLink.sessions when LANcap last confirmed the call
    private var rejoinAt = 0L                 // the link was made again during the call: RES|ANSWER|OK expected
    private var videoRetryAt = 0L
    private var hangupShown = -1L             // countdown second on screen

    /** Seconds left before the automatic hang up, -1 = none. */
    fun hangupSecondsLeft(): Long = if (hangupAt == 0L) -1 else maxOf(0L, (hangupAt - nowMs() + 999) / 1000)
    /** Only a lobby door with a RING number (1F, parking) opens; other callers (e.g. the guard room) only talk. */
    fun doorOpenable() = activeRing == 1 || activeRing == 2
    fun canOpenDoor() = talk == Talk.TALKING && doorOpenable() && !openPending && nowMs() - openSentAt >= OPEN_GAP_MS
    /** The call on screen can be answered here: a known station, and LANcap relays calls (CAPS, when it says). */
    fun canAnswer() = activeRing >= 0 && LancapLink.answerCommand(ringStation) != null && lancapCaps?.contains("relay") != false
    var lancapCaps: Set<String>? = null; private set   // CAPS|1|<list> of this link, null = not told (older LANcap)
    var lancapStat = ""; private set                    // STAT|<uptime_s>|<wallpad>|<broker> as it came, "" = none
    var histAdded = 0; private set                      // entries learned from HIST on this run
    private var histAskedAt = 0L                        // and when (epoch ms)
    private var histAsked = -1L                         // the session HIST was asked in
    private var answerQueuedAt = 0L                     // answer pressed, waiting for the video link
    // ---------- real-time energy (ELOG from LANcap, CAPS elog) ----------
    val elog = EnergyLog().also { log -> try { energyFile?.takeIf { it.exists() }?.let { EnergyStats.loadMonths(log, it.readText()) } } catch (e: Exception) { android.util.Log.w("HomePanel", "energy months: $e") } }
    var energyView = 2                                  // the report's view (monthly first, user request): 0 summary, 1 daily, 2 monthly, 3 yearly and seasons
        set(v) { field = v.coerceIn(0, 3); dirty = true }
    private var energyNextAt = 0L                       // no ENERGY request before this (nowMs)
    private var energyEmptyRun = 0                      // history months in a row the server had nothing for
    private val energyTried = HashSet<Int>()            // months asked in this session (a failed one waits for the next)
    private val energySaver = java.util.concurrent.Executors.newSingleThreadExecutor { r -> Thread(r, "energy").apply { isDaemon = true } }
    private fun saveEnergyMonths() {
        val f = energyFile ?: return
        val text = EnergyStats.monthsText(elog)
        energySaver.execute { try { val tmp = java.io.File(f.path + ".tmp"); tmp.writeText(text); tmp.renameTo(f) } catch (e: Exception) { android.util.Log.w("HomePanel", "energy months: $e") } }
    }
    /** How far the month history is: months held of ENERGY_HISTORY_MONTHS, and whether more are being asked. */
    fun energyHistory(): Pair<Int, Boolean> = elog.monthUse.count { e -> e.value.any { !it.isNaN() } } to (energyAsk.isNotEmpty() || energyWaiting.isNotEmpty())
    private val noticeRaw = ArrayDeque<String>()       // NOTICE lines as received (debug: NOTICES), until the notice page
    private val demoElog by lazy { demoEnergy() }
    fun energyLog() = if (demo) demoElog else elog
    var elogState = ""; private set                     // "" not asked, wait, ok, fail:<why>
    private var elogAsked = -1L
    private var capsSession = -1L                       // the session lancapCaps is from
    private var rsSubbed = -1L    // the session RS|SUB|1 went out in (asked again each tick until the queue took it)
    private fun rsSubscribe() { if (rsSubbed != lancap.sessions && lancap.send(LancapLink.rsSubCommand(true))) rsSubbed = lancap.sessions }
    private var rsSession = -1L   // the LANcap session whose CAPS had `rs` (the bus comes through it)
    fun elogSupported() = demo || lancapCaps?.let { "elog" in it || "eday" in it || "energy" in it } == true
    var energySel = 0                                   // the meter on the energy page (0 electricity .. 4 heating)
        set(v) { field = v.coerceIn(0, EnergyItems.COUNT - 1); dirty = true }
    private val energyAsk = ArrayDeque<String>()        // ENERGY requests, one at a time (LANcap asks the server once per 10 s)
    private var energyWaiting = ""; private var energySentAt = 0L; private var energyBusyRetry = false
    private var energyRetried = false                   // the request waiting was already sent again after FAIL|busy
    private var energyRefreshAt = 0L                    // nowMs() of the last check for missing day starts and months, 0 = due
    /** On a new link (CAPS): the readings since the newest held, the day starts, this and last month's figures. */
    private fun askElog() {
        if (demo || elogAsked == lancap.sessions) return
        val caps = lancapCaps ?: return
        elogAsked = lancap.sessions
        if ("elog" in caps && lancap.send("ELOG|${elog.newest()}")) elogState = "wait"
        energyAsk.clear(); energyWaiting = ""; energyBusyRetry = false; energyRetried = false
        energyTried.clear()    // a history month that failed is asked again on a new link
        energyRefreshAt = 0L   // the day starts and the month figures: at the next tick
        if (page == Page.ENERGY) dirty = true
    }
    /** What the month chart lacks, asked on a new link and every ENERGY_REFRESH_MS after (the link stays up for days:
     *  LANcap sends new readings by itself, but not a new day's start or a new month's figures). */
    private fun energyRefresh(now: Long) {
        val caps = lancapCaps ?: return
        if (demo || !SkyCache.clockReady() || (energyRefreshAt != 0L && now - energyRefreshAt < ENERGY_REFRESH_MS)) return
        energyRefreshAt = now
        val c = Calendar.getInstance()
        val today = c.get(Calendar.YEAR) * 10000 + (c.get(Calendar.MONTH) + 1) * 100 + c.get(Calendar.DAY_OF_MONTH)
        if ("eday" in caps && elog.newestDay() < today) lancap.send("EDAY|${elog.newestDay()}")
        if ("energy" in caps) {
            // this month and last month first, then the history, newest first, each month once (kept on the tablet):
            // it stops where the server has nothing
            fun ym() = c.get(Calendar.YEAR) * 100 + c.get(Calendar.MONTH) + 1
            fun line(ym: Int) = "ENERGY|${ym / 100}|${"%02d".format(ym % 100)}"
            fun wanted(ym: Int) = elog.needsMonth(ym, System.currentTimeMillis()) && line(ym) != energyWaiting && line(ym) !in energyAsk
            val front = ArrayList<String>()
            if (wanted(ym())) front += line(ym())
            c.add(Calendar.MONTH, -1)
            if (wanted(ym())) front += line(ym())
            energyAsk.addAll(0, front)
            energyEmptyRun = 0
            for (i in 2..ENERGY_HISTORY_MONTHS) {
                c.add(Calendar.MONTH, -1)
                if (ym() !in energyTried && wanted(ym())) energyAsk += line(ym())
            }
        }
    }
    /** Test: the check for missing day starts and months is due now. */
    fun energyRefreshDue() { energyRefreshAt = 0L }
    /** Every tick: the next ENERGY request once the one before answered (END/FAIL) or after 15 s. */
    private fun energyTick() {
        val now = nowMs()
        energyRefresh(now)
        if (energyWaiting.isNotEmpty() && now - energySentAt < (if (energyBusyRetry) 10_000L else 15_000L)) return
        if (energyWaiting.isNotEmpty() && energyBusyRetry) { energyBusyRetry = false; energyRetried = true; if (lancap.send(energyWaiting)) { energySentAt = now; return } }
        energyWaiting = ""; energyRetried = false
        val next = energyAsk.firstOrNull() ?: return
        // the history is asked slowly (this month and last month at once, as before)
        val cal = Calendar.getInstance(); val lastYm = EnergyStats.prevMonth(cal.get(Calendar.YEAR) * 100 + cal.get(Calendar.MONTH) + 1)
        if (now < energyNextAt && (next.split('|').let { (it[1] + it[2]).toIntOrNull() } ?: 0) < lastYm) return
        energyAsk.removeFirst()
        if (lancap.send(next)) { energyWaiting = next; energySentAt = now; energyNextAt = now + ENERGY_GAP_MS }
    }
    private fun energyLine(l: String) {
        val f = l.split('|')
        val want = energyWaiting.split('|').let { if (it.size == 3) (it[1] + it[2]).toIntOrNull() else null }
        if (want == null || f.getOrNull(1)?.toIntOrNull() != want) return   // not the month asked for (a late answer)
        when (f.getOrNull(2)) {
            "END" -> { energyWaiting = ""; energyMonthDone(want, true) }
            // busy: once more after 10 s, then the next refresh
            "FAIL" -> if (f.getOrNull(3) == "busy" && !energyRetried) { energyBusyRetry = true; energySentAt = nowMs() } else { energyWaiting = ""; energyMonthDone(want, false) }
            else -> {
                val m = EnergyLines.month(l) ?: return
                elog.setMonth(m.ym, m.item, m.use, m.read)
            }
        }
        if (page == Page.ENERGY) dirty = true
    }
    /** A month's answer is over. A past month the server had nothing for (no item, or every reading 0) is kept as
     *  empty; after two such months, or two failures, in a row the older ones are not asked (empty ones for good). */
    private fun energyMonthDone(ym: Int, answered: Boolean) {
        energyTried += ym
        val c = Calendar.getInstance(); val cur = c.get(Calendar.YEAR) * 100 + c.get(Calendar.MONTH) + 1
        val read = elog.monthRead[ym]
        val has = answered && read != null && read.any { !it.isNaN() && it != 0.0 }
        if (ym >= EnergyStats.prevMonth(cur)) { if (has) saveEnergyMonths(); return }
        if (has) { energyEmptyRun = 0; saveEnergyMonths(); return }
        if (answered) elog.setMonthEmpty(ym)
        if (++energyEmptyRun >= 2) {
            if (answered) for (q in energyAsk) q.split('|').let { f -> (f[1] + f[2]).toIntOrNull()?.let { elog.setMonthEmpty(it) } }
            energyAsk.clear()
        }
        if (answered) saveEnergyMonths()
    }
    /** ELOG|S|.. a reading (also pushed live), ELOG|END|<n>, ELOG|FAIL|<why>. */
    private fun elogLine(l: String) {
        when {
            l.startsWith("ELOG|S|") -> { val s = EnergyItems.parse(l, System.currentTimeMillis() / 1000) ?: return; if (elog.add(s) && page == Page.ENERGY) dirty = true }
            l.startsWith("ELOG|END|") -> { elogState = "ok"; dirty = true }
            l.startsWith("ELOG|FAIL|") -> { elogState = "fail:" + l.substring(10).filter { it.isLetterOrDigit() }.take(16); dirty = true }
        }
    }
    /** Demo: 36 h of 10-minute readings; the "server" updates electricity hourly, water hourly, hot water every 2 h,
     *  gas every 3 h, heating once a day. */
    private fun demoEnergy(): EnergyLog {
        val log = EnergyLog()
        val now = System.currentTimeMillis() / 1000 / 600 * 600
        val v = doubleArrayOf(65900.0, 91.0, 2195.0, 1480.0, 13.6)
        for (t in (now - 36 * 3600)..now step 600) {
            val hour = ((t + 9 * 3600) / 3600 % 24).toInt()
            if (t % 3600 == 0L) {
                v[0] += when (hour) { in 0..5 -> 0.25; in 6..8 -> 0.9; in 18..22 -> 1.4; else -> 0.55 }
                v[2] += if (hour in 6..23) 0.08 else 0.0
            }
            if (t % 7200 == 0L) v[3] += if (hour in 6..23) 0.06 else 0.0
            if (t % 10800 == 0L) v[1] += 0.12
            if (t % 86400 == 0L) v[4] += 0.04
            log.add(EnergySample(t, v.map { Math.round(it * 100) / 100.0 }.toDoubleArray()))
        }
        // day starts for the last 45 days (about 13 kWh, 0.3 m3 gas, 1.3 m3 water, 0.5 m3 hot water a day; weekends a
        // little more) and 30 months of month figures with the seasons in them
        val perDay = doubleArrayOf(13.0, 0.3, 1.3, 0.5, 0.04)
        val newest = log.samples.last().v
        val c = Calendar.getInstance()
        val ym = c.get(Calendar.YEAR) * 100 + c.get(Calendar.MONTH) + 1
        val start = DoubleArray(5) { newest[it] - perDay[it] * 0.5 }   // today's start
        var monthStart = start.copyOf()
        for (i in 0 until 45) {
            val key = c.get(Calendar.YEAR) * 10000 + (c.get(Calendar.MONTH) + 1) * 100 + c.get(Calendar.DAY_OF_MONTH)
            log.addDay(key, DoubleArray(5) { Math.round(start[it] * 100) / 100.0 })
            if (key / 100 == ym) monthStart = start.copyOf()
            c.add(Calendar.DAY_OF_MONTH, -1)
            val wd = c.get(Calendar.DAY_OF_WEEK); val weekend = wd == Calendar.SATURDAY || wd == Calendar.SUNDAY
            for (k in 0 until 5) start[k] -= perDay[k] * (0.8 + 0.4 * ((i * 7 + k) % 5) / 4) * (if (weekend) 1.25 else 1.0)
        }
        // month m's share of a year for each meter: electricity peaks in August and January, gas, hot water and
        // heating in winter, water stays level
        fun season(k: Int, m: Int): Double = when (k) {
            0 -> doubleArrayOf(1.15, 1.05, 0.9, 0.85, 0.85, 0.95, 1.2, 1.35, 1.0, 0.85, 0.9, 1.1)[m - 1]
            2 -> doubleArrayOf(0.95, 0.95, 1.0, 1.0, 1.05, 1.05, 1.1, 1.1, 1.0, 1.0, 0.95, 0.95)[m - 1]
            3 -> doubleArrayOf(1.4, 1.3, 1.1, 0.9, 0.8, 0.7, 0.6, 0.6, 0.8, 1.0, 1.2, 1.4)[m - 1]
            else -> doubleArrayOf(2.4, 2.1, 1.5, 0.7, 0.3, 0.15, 0.1, 0.1, 0.2, 0.7, 1.5, 2.2)[m - 1]
        }
        val read = monthStart.copyOf()   // the reading at this month's start, going back month by month
        for (k in 0 until 5) log.setMonth(ym, k, newest[k] - monthStart[k], newest[k])
        var m = ym
        for (i in 1..30) {
            m = EnergyStats.prevMonth(m)
            for (k in 0 until 5) {
                val use = Math.round(perDay[k] * 30.4 * season(k, m % 100) * (1.0 - 0.03 * (i / 12)) * 100) / 100.0
                log.setMonth(m, k, use, Math.round(read[k] * 100) / 100.0)
                read[k] -= use
            }
        }
        return log
    }

    fun answerCall() {
        if (demo || talk != Talk.NONE || activeRing < 0) return
        ringSilenced = true
        LancapLink.answerCommand(ringStation) ?: run { talkError = "이 호출은 국번을 몰라 받을 수 없습니다"; dirty = true; return }
        if (lancapCaps?.contains("relay") == false) { talkError = "LANcap 통화 중계가 꺼져 있습니다"; dirty = true; return }
        if (!lancapStatus.connected && !lancap.status().connected) { talkError = "LANcap에 연결되지 않았습니다"; dirty = true; return }
        // The voice goes over the video link: LANcap refuses an answer without one (FAIL|novideo), so ANSWER goes out
        // once that link is up (checkTalk), within ANSWER_VIDEO_MS.
        talk = Talk.ANSWERING; answerSentAt = 0L; answerQueuedAt = nowMs(); talkError = ""; linkLostAt = 0L; talkSession = lancap.sessions; rejoinAt = 0L
        if (!video.active()) startCallVideo()
        sendQueuedAnswer()
        lastTouchAt = nowMs(); dirty = true
    }
    private fun sendQueuedAnswer() {
        if (answerQueuedAt == 0L || video.state != VideoLink.State.LIVE) return
        answerQueuedAt = 0L
        val cmd = LancapLink.answerCommand(ringStation)
        if (cmd == null || !lancap.send(cmd)) { endTalk("LANcap에 연결되지 않았습니다"); return }
        answerSentAt = nowMs(); talkSession = lancap.sessions
    }
    fun openDoor() {
        if (!canOpenDoor()) return
        if (!lancap.send(LancapLink.OPEN_COMMAND)) { talkError = "LANcap에 연결되지 않았습니다"; dirty = true; return }
        openPending = true; openSentAt = nowMs(); talkError = ""; dirty = true
    }
    /** Ends this panel's call (if any) and closes the popup. */
    fun hangUp() {
        if (talk != Talk.NONE && answerQueuedAt == 0L) lancap.send(LancapLink.HANGUP_COMMAND)   // nothing was sent yet: nothing to end
        dismissRing()
    }
    private fun resLine(l: String) {
        val f = l.split('|')
        val why = f.getOrNull(3) ?: ""
        when (f.getOrNull(1)) {
            "ANSWER" -> {
                if (talk == Talk.NONE) return
                when (f.getOrNull(2)) {
                    "OK" -> {
                        if (talk == Talk.ANSWERING) updateEntry(ringEntry) { it.copy(outcome = CallFormat.answered(it.outcome, "talk", "@here")) }
                        talk = Talk.TALKING; talkError = ""; linkLostAt = 0L; talkSession = lancap.sessions; rejoinAt = 0L
                    }
                    "LOST" -> { endTalk(if (why == "wallpad") "월패드가 통화를 가져갔습니다" else "다른 단말이 통화를 가져갔습니다") }
                    "FAIL" -> endTalk(answerFailText(why))
                    else -> return
                }
            }
            "OPEN" -> {
                if (talk != Talk.TALKING) return
                openPending = false
                when (f.getOrNull(2)) {
                    "SENT" -> {
                        hangupAt = nowMs() + AUTO_HANGUP_MS; hangupShown = -1L
                        updateEntry(ringEntry) { it.copy(outcome = CallFormat.answered(it.outcome, "open", "@here")) }
                    }
                    "DENY" -> talkError = if (why == "toosoon") "잠시 뒤 다시 누르세요" else "문을 열 수 없습니다 ($why)"
                    else -> return
                }
            }
            else -> return
        }
        dirty = true
    }
    private fun callLost() { ringId = ""; dismissRing(); notice("연결이 끊겨 통화가 끝났습니다") }
    private fun endTalk(error: String) { talk = Talk.NONE; hangupAt = 0L; openPending = false; answerQueuedAt = 0L; talkError = error; dirty = true }
    private fun answerFailText(why: String) = when (why) {
        "off" -> "LANcap 통화 중계가 꺼져 있습니다"
        "nocall", "gone" -> "호출이 이미 끝났습니다"
        "busy", "sides", "kill" -> "다른 단말이 통화 중입니다"
        "wallpad" -> "월패드가 통화를 받았습니다"
        "timeout" -> "공동현관이 응답하지 않습니다"
        else -> "통화를 받을 수 없습니다 ($why)"
    }
    private fun checkTalk() {
        val now = nowMs()
        if (answerQueuedAt != 0L) {
            sendQueuedAnswer()
            if (answerQueuedAt != 0L && now - answerQueuedAt > ANSWER_VIDEO_MS) endTalk("영상 연결이 안 되어 받을 수 없습니다")
        }
        if (talk == Talk.ANSWERING && answerSentAt != 0L && now - answerSentAt > ANSWER_WAIT_MS) {
            // A late RES|ANSWER|OK would leave the caller connected to nobody: tell LANcap this panel gave up
            // (HANGUP from a panel without the call is ignored there).
            lancap.send(LancapLink.HANGUP_COMMAND)
            endTalk("LANcap 응답이 없습니다")
        }
        if (openPending && now - openSentAt > ANSWER_WAIT_MS) { openPending = false; talkError = "문 열기 응답이 없습니다"; dirty = true }
        if (talk != Talk.NONE) {
            // LANcap keeps the call when the link comes back within 5 s (and repeats RES|ANSWER|OK); after that it is gone
            if (lancapStatus.connected) linkLostAt = 0L
            else if (linkLostAt == 0L) linkLostAt = now
            else if (now - linkLostAt > LINK_LOST_MS) { callLost(); return }
            // The link was made again: LANcap says RES|ANSWER|OK again if it kept the call. If not, the call ended while
            // the link was down (its DOOR|end was missed): close it here.
            if (lancapStatus.connected && lancap.sessions != talkSession) {
                if (rejoinAt == 0L) rejoinAt = now
                else if (now - rejoinAt > REJOIN_WAIT_MS) { callLost(); return }
            }
            // The video link carries the voice: after a drop it is made again for the call
            if (!video.active() && now - videoRetryAt > VIDEO_RETRY_MS) { videoRetryAt = now; startCallVideo() }
        }
        if (hangupAt != 0L) {
            if (now - hangupAt >= 0) { hangUp(); notice("문을 연 뒤 통화를 끊었습니다"); return }
            val left = hangupSecondsLeft()
            if (left != hangupShown) { hangupShown = left; dirty = true }
        }
    }

    /** CALLER|<station>|<address>: who called (right after DOOR|ring, also when LANcap repeats a call on connect). */
    private fun callerLine(l: String) {
        val f = l.split('|')
        val st = stationOf(f.getOrNull(1)) ?: return
        val ip = f.getOrNull(2)?.takeIf { CALLER_ADDR.matches(it) } ?: return
        updateEntry(stationEntry(st)?.takeIf { it.caller.isEmpty() }) { it.copy(caller = ip) }
        dirty = true
    }
    /** HIST|<since epoch s> once per link, when LANcap keeps a history (CAPS hist): calls while this panel was off. */
    private fun askHistory() {
        if (demo || lancapCaps?.contains("hist") != true || histAsked == lancap.sessions || !SkyCache.clockReady()) return
        // since the last time the whole answer came: the newest entry may be one seen live after a gap
        val now = System.currentTimeMillis()
        val from = config.histSyncAt.takeIf { it in 1..now } ?: calls.entries.firstOrNull()?.at ?: 0L
        val since = if (from == 0L) 0L else maxOf(0L, from / 1000 - 600)
        if (lancap.send("HIST|$since")) { histAsked = lancap.sessions; histAskedAt = now }
    }
    /** HIST|V|<epoch>|<station>|<miss|talk|open>|<by>|<address>, HIST|C|<epoch>|<in|?>|<4 digits>, HIST|END|<n>.
     *  An entry this panel already has (same call) only gets what it lacks; epoch 0 (LANcap's clock was not set) is
     *  skipped, as its time is not known. */
    private fun histLine(l: String) {
        if (demo) return
        val f = l.split('|')
        if (f.getOrNull(1) == "END") { if (histAskedAt != 0L && histAsked == lancap.sessions) config.histSyncAt = histAskedAt; return }
        val at = (f.getOrNull(2)?.toLongOrNull() ?: return) * 1000
        if (at <= 0L || at > System.currentTimeMillis() + 600_000) return
        when (f.getOrNull(1)) {
            "V" -> {
                if (f.size != 7 && f.size != 8) return   // 8: the caller's category at the end
                val st = stationOf(f[3]) ?: return
                val ip = f[6].takeIf { CALLER_ADDR.matches(it) } ?: ""
                val outcome = when (f[4]) {
                    "miss" -> "miss"
                    "talk", "open" -> f[4] + when (f[5]) { "wallpad" -> ""; else -> "@other" }
                    else -> ""
                }
                val kindDoor = doorOfKind(f.getOrNull(7))
                // an entry made from a recording with no station ("-") is the same call too
                val same = calls.entries.filter { !it.car && it.door != HOME_DOOR && (it.station == st || it.station.isEmpty()) && kotlin.math.abs(it.at - at) < HIST_SAME_MS }
                    .minByOrNull { kotlin.math.abs(it.at - at) }
                if (same != null) {
                    val door = if (same.door == 3 && kindDoor != null) kindDoor else same.door
                    if ((same.caller.isEmpty() && ip.isNotEmpty()) || (same.outcome.isEmpty() && outcome.isNotEmpty()) || door != same.door || same.rec != 0L)
                        updateEntry(same) { it.copy(caller = it.caller.ifEmpty { ip }, outcome = it.outcome.ifEmpty { outcome }, door = door,
                                                    station = it.station.ifEmpty { st }, rec = 0L) }   // the call on screen keeps pointing at it
                    return
                }
                val door = kindDoor ?: calls.entries.firstOrNull { !it.car && it.station == st }?.door ?: 3
                calls.insert(CallEntry(false, at, door, st, outcome, caller = ip))
            }
            "C" -> {
                if (f.size != 5 || (f[3] != "in" && f[3] != "?") || !(f[4].length == 4 && f[4].all(Char::isDigit))) return
                if (calls.entries.any { it.car && it.plate == f[4] && kotlin.math.abs(it.at - at) < 180_000 }) return
                val c = Calendar.getInstance().apply { timeInMillis = at }
                val hm = "%02d:%02d".format(c.get(Calendar.HOUR_OF_DAY), c.get(Calendar.MINUTE))
                calls.insert(CallEntry(true, at, time = hm, plate = f[4], kind = f[3]))
            }
            else -> return
        }
        ++histAdded; ++totalRings; dirty = true
    }
    private fun carLine(l: String) {
        val m = CAR_LINE.matchEntire(l) ?: return
        calls.add(CallEntry(true, System.currentTimeMillis(), time = m.groupValues[2], plate = m.groupValues[3], kind = m.groupValues[1]))
        ++totalRings; dirty = true
    }
    private fun checkCallVideo() {
        if (video.captureSerial != seenCapture) {
            seenCapture = video.captureSerial
            val bmp = video.capture
            val e = videoEntry
            if (bmp != null && e != null && e.photo.isEmpty() && !demo) {
                val n = calls.attachPhoto(e, bmp)
                if (ringEntry === e) ringEntry = n
                videoEntry = n
                if (ringEntry === n) ringPhoto = true
            }
            dirty = true
        }
        if (video.clipSerial != seenClip) {
            seenClip = video.clipSerial
            val f = video.clip
            val at = f?.name?.removePrefix("c")?.removeSuffix(".mp4")?.toLongOrNull()
            val e = if (at == null) null else (listOfNotNull(ringEntry, videoEntry) + calls.entries).firstOrNull { !it.car && it.at == at }
            if (e != null) { updateEntry(e) { it.copy(clip = f!!.name) }; calls.pruneClips() } else f?.delete()
            dirty = true
        }
        calls.sweepClips()
        // still ringing and the picture's link broke: made again (while talking, checkTalk does it)
        if (activeRing >= 0 && talk == Talk.NONE && ringVideo && video.broken && !video.active() && ringVideoTries < 5 && nowMs() - videoRetryAt > VIDEO_RETRY_MS) {
            videoRetryAt = nowMs(); ++ringVideoTries; startCallVideo()
        }
        if (videoEntry != null && activeRing < 0 && !video.recording() && (video.capture != null || !video.active() || nowMs() - videoStartedAt > CAPTURE_WAIT_MS)) stopCallVideo()
    }

    // ---------- call recordings kept on LANcap (WALLPAD_PROXY.md 7.5) ----------
    val recs = RecList()
    var recOpen = 0L; private set              // the recording in the player popup, 0 = none
    private var recPlayAt = -1                 // play it from this second once the link is up, -1 = nothing waiting
    private var recPausedS = 0                 // where it was paused (stopped by the user)
    var recConfirmDelete = false
    private var recLookAt = 0L                 // the last time the recordings were looked at (the link stays a while)
    private var recOpenTry = 0L
    private val recTried = HashSet<Long>()     // thumbnails asked for (once each, again only after busy/call)
    private val recNoThumb = HashSet<Long>()
    private val recHaveThumb = HashSet<Long>()     // known to be on disk (not looked up again each tick)
    private val recDecodeFails = HashMap<Long, Int>()
    private val recThumbsIn = java.util.concurrent.ConcurrentLinkedQueue<Triple<Long, android.graphics.Bitmap?, String>>()
    private var recSeen = 0
    private var recPlaySeen = -1L
    private var recSecond = -1
    /** From the playback link's thread. */
    fun recThumbArrived(id: Long, b: android.graphics.Bitmap?, why: String) { recThumbsIn.add(Triple(id, b, why)) }
    /** The recording of a call in the history, null: none (or LANcap does not record). */
    fun recFor(e: CallEntry): RecItem? = if (e.car || e.door == HOME_DOOR) null else recs.forCall(e.at, e.station, HIST_SAME_MS)
    /** The history entry of a recording (its door name, caller), null: none. */
    fun recEntry(r: RecItem): CallEntry? = callEntries().filter { !it.car && it.door != HOME_DOOR && (r.station.isEmpty() || it.station.isEmpty() || it.station == r.station) && kotlin.math.abs(it.at - r.atMs) < HIST_SAME_MS }
        .minByOrNull { kotlin.math.abs(it.at - r.atMs) }
    fun recNoPicture(id: Long) = id in recNoThumb
    // ---------- the complex's CCTV (LANcap 7.7, user 2026-12-12) ----------
    // CCTV|S|<one character per channel: 1 live, 0 no answer, - not checked yet>; never received: no CCTV (menu hidden).
    // Only live channels are shown. The pictures come over the playback link (C<ch> / J / Q); LANcap stores none.
    var cctvLive: String? = null; private set
    var cctvCh = 0                                  // the channel chosen on the page
    private var cctvSentAt = 0L
    private var cctvGoneAt = 0L                     // the page is shown but LANcap (no longer) offers CCTV, since when
    private var cctvLateShown = false
    /** The picture on screen is not live: none came for CCTV_LATE_MS (they come about twice a second). */
    fun cctvLate() = recPlayer.cctvFrame != null && nowMs() - recPlayer.cctvFrameAt > CCTV_LATE_MS
    fun cctvChannels(): List<Int> = cctvLive?.mapIndexedNotNull { i, ch -> if (ch == '1') i + 1 else null } ?: emptyList()
    fun cctvVisible() = cctvLive != null && !demo
    fun cctvPick(ch: Int) { if (ch in cctvChannels() && ch != cctvCh) { cctvCh = ch; cctvSentAt = 0L; dirty = true } }
    fun cctvRetry() { cctvSentAt = 0L; dirty = true }
    private fun cctvLine(l: String) {
        val v = l.substringAfter("CCTV|S|", "")
        if (v.isEmpty() || v.length > 8 || v.any { it != '0' && it != '1' && it != '-' }) return
        cctvLive = v
        if (cctvCh !in cctvChannels()) cctvCh = cctvChannels().firstOrNull() ?: 0
        if (page == Page.CCTV && !cctvVisible()) go(Page.HOME)
        dirty = true
    }
    /** The CCTV page's pictures: asked for while it is shown (again every 30 s; LANcap ends a viewing after 60 s without C). */
    private fun checkCctv(now: Long) {
        val pl = recPlayer
        val watching = page == Page.CCTV && !dimmed && activeRing < 0 && talk == Talk.NONE && cctvCh in cctvChannels()
        // a new link without CCTV|S (an older LANcap, or it was switched off): not a page without a menu entry
        if (page != Page.CCTV || cctvVisible()) cctvGoneAt = 0L
        else if (cctvGoneAt == 0L) cctvGoneAt = now
        else if (lancapStatus.connected && now - cctvGoneAt > 5000) { cctvGoneAt = 0L; go(Page.HOME) }
        val late = watching && cctvLate()
        if (late != cctvLateShown) { cctvLateShown = late; dirty = true }
        if (!pl.ready()) return
        if (!watching) { if (pl.cctvAsked != 0) { pl.cctv(0); dirty = true }; return }   // left the page: C0 at once (the link may stay a while)
        if (pl.playing != 0L || pl.asked != 0L) return
        // an ended viewing (gone, off, busy...) is asked again after 10 s, not on every tick
        val again = if (pl.cctvAsked == cctvCh) 30_000L else if (pl.cctvEnded.isEmpty() || pl.cctvEnded == "timeout") 0L else 10_000L
        if (now - cctvSentAt >= again) { pl.cctv(cctvCh); cctvSentAt = now }
    }
    private fun recLine(l: String) {
        val before = recs.deleted; val failed = recs.deleteFailed
        recs.line(l)
        recs.itemOf(l)?.let { recToHistory(it) }
        if (recs.deleted != before) {
            calls.dropRecThumb(recs.deleted); recHaveThumb -= recs.deleted
            // a visit known only from that recording goes with it (as on the P4, user 2026-12-12)
            calls.entries.filter { !it.car && it.rec == recs.deleted }.forEach { calls.remove(it) }
            if (recOpen == recs.deleted) { closeRec(); notice("녹화를 지웠습니다") }
        }
        if (recs.deleteFailed != failed && recs.deleteFailed == recOpen) notice("녹화를 지우지 못했습니다")
        dirty = true
    }
    /** A recording is a visit like any other (user 2026-12-11: where it is kept does not matter): a call the history
     *  does not have (rang while this pad was off, beyond HIST's 200) gets an entry from it; a known one gets the door
     *  from the category. */
    private fun recToHistory(r: RecItem) {
        if (demo || r.id <= 0) return
        val kindDoor = doorOfKind(r.kind)
        val e = recEntry(r)
        if (e != null) {
            if (e.door == 3 && kindDoor != null) { updateEntry(e) { it.copy(door = kindDoor) }; dirty = true }
            return
        }
        if (r.atMs > System.currentTimeMillis() + 600_000) return
        val outcome = when {
            r.running -> ""
            r.opened -> "open" + (if ('p' in r.flags) "@other" else "")
            'p' in r.flags -> "talk@other"
            'w' in r.flags -> "talk"
            else -> "miss"
        }
        val door = kindDoor ?: calls.entries.firstOrNull { !it.car && r.station.isNotEmpty() && it.station == r.station }?.door ?: 3
        calls.insert(CallEntry(false, r.atMs, door, r.station, outcome, rec = r.id))
        ++histAdded; dirty = true
    }
    /** The history page shows calls older than the recordings listed so far: the next page of them. */
    fun recNeedOlder(oldestShownMs: Long) {
        val last = recs.items.lastOrNull() ?: return
        if (recs.more && oldestShownMs < last.atMs) recMore()
    }
    private fun recHost(): String? = if (lancapStatus.connected) lancapStatus.peer else null
    /** Opens the player on recording id and plays it from the start. */
    fun openRec(id: Long) {
        if (activeRing >= 0) return
        recOpen = id; recConfirmDelete = false; recPausedS = 0; recLookAt = nowMs()
        if (recPlayer.ready()) { recPlayer.play(id, 0); recPlayAt = -1 } else recPlayAt = 0
        dirty = true
    }
    fun closeRec() { if (recOpen != 0L) { recPlayer.stop(); recOpen = 0L; recPlayAt = -1; recConfirmDelete = false; dirty = true } }
    fun recPlaying() = recOpen != 0L && (recPlayer.playing == recOpen || recPlayer.asked == recOpen || recPlayAt >= 0)
    /** Where the open recording is, seconds. */
    fun recPosition(): Float = if (recPlayer.playing == recOpen || (recPlayer.endedId == recOpen && recPlayer.ended != "end")) recPlayer.positionMs() / 1000f
        else if (recPlayer.endedId == recOpen && recPlayer.ended == "end") (recs.items.firstOrNull { it.id == recOpen }?.sec ?: 0).toFloat() else recPausedS.toFloat()
    fun recToggle() {
        if (recOpen == 0L) return
        recLookAt = nowMs()
        if (recPlaying()) { recPausedS = recPosition().toInt(); recPlayer.stop(); recPlayAt = -1 }
        else {
            val len = recs.items.firstOrNull { it.id == recOpen }?.sec ?: 0
            val from = if (recPlayer.endedId == recOpen && recPlayer.ended == "end") 0 else recPosition().toInt()
            recSeek(if (len > 0 && from >= len - 1) 0 else from)
        }
        dirty = true
    }
    fun recSeek(sec: Int) {
        if (recOpen == 0L) return
        val len = recs.items.firstOrNull { it.id == recOpen }?.sec ?: 0
        val s = sec.coerceIn(0, maxOf(0, len - 1))
        recPausedS = s; recLookAt = nowMs()
        if (recPlayer.ready()) { recPlayer.play(recOpen, s); recPlayAt = -1 } else recPlayAt = s
        dirty = true
    }
    fun recSkip(d: Int) = recSeek(recPosition().toInt() + d)
    /** The recording before (-1, newer) or after (+1, older) the open one in the list. */
    fun recNeighbor(d: Int): RecItem? {
        val i = recs.items.indexOfFirst { it.id == recOpen }
        return if (i < 0) null else recs.items.getOrNull(i + d)
    }
    fun deleteRec() {
        val id = recOpen
        if (id == 0L) return
        recConfirmDelete = false
        if (!lancap.send(RecList.deleteCommand(id))) notice("LANcap에 연결되지 않았습니다")
        dirty = true
    }
    /** The grid wants the next page (it showed the last listed ones). */
    fun recMore() { if (!demo) recs.nextPage()?.let { if (!lancap.send(it)) recs.notSent() } }
    private fun checkRecs() {
        val now = nowMs()
        if (demo) return
        if (recs.needFirst() && lancapStatus.connected) recMore()
        while (true) {   // thumbnails from the playback link
            val (id, b, why) = recThumbsIn.poll() ?: break
            if (b != null) { calls.saveRecThumb(id, b); recHaveThumb += id }
            else if (why == "busy" || why == "call" || why == "") recTried.remove(id)
            else if (why == "decode" && (recDecodeFails.merge(id, 1, Int::plus) ?: 0) < 3) recTried.remove(id)   // the decoder, not the recording
            else recNoThumb += id
            dirty = true
        }
        val cctv = page == Page.CCTV && cctvVisible()   // also when LANcap does not record
        val looking = !dimmed && (page == Page.CALLS || recOpen != 0L || cctv)
        if (looking) recLookAt = now
        // not while the call's link runs (the photo, the pad's own clip): a second link from this address would end it
        val want = (recs.recording() || cctv) && activeRing < 0 && talk == Talk.NONE && !video.active() && (looking || now - recLookAt < REC_KEEP_MS) && recLookAt != 0L
        if (activeRing >= 0 && recOpen != 0L) closeRec()   // a call first: LANcap cuts the playback anyway
        if (dimmed && recOpen != 0L) closeRec()   // the screen went dark: nobody is watching
        if (want) updates?.link?.stop("page")   // one video link: what the user looks at goes first, the download goes on later
        if (!want) { if (recPlayer.isOpen()) recPlayer.close(); recOpenTry = 0L }   // closed by us (a call, left the page): no pause before the next one
        else if (!recPlayer.isOpen() && now - recOpenTry > REC_RETRY_MS) {
            val h = recHost()
            if (h != null && config.lancapKey.length == 64) { recOpenTry = now; recPlayer.open(h, VideoLink.PORT, config.lancapKey) }
        }
        if (!recPlayer.isOpen()) recTried.clear()   // asked on a link that is gone: no answer will come
        checkCctv(now)
        if (recOpen != 0L && recs.more && recs.items.lastOrNull()?.id == recOpen) recMore()   // "older" needs the next page
        if (recPlayer.ready()) {
            if (recOpen != 0L && recPlayAt >= 0) { recPlayer.play(recOpen, recPlayAt); recPlayAt = -1 }
            if (!recPlayer.busy() && recOpen == 0L) {   // thumbnails of the listed ones (T is refused while playing)
                for (it in recs.items) {
                    if (!it.video || it.running || it.id in recTried || it.id in recNoThumb || it.id in recHaveThumb) continue
                    if (calls.hasRecThumb(it.id)) { recHaveThumb += it.id; continue }
                    recTried += it.id; recPlayer.thumb(it.id)
                }
            }
        }
        // (a new picture redraws by itself: RecPlayer's onChange)
        val sig = recPlayer.playing.hashCode() + recPlayer.ended.hashCode() + recPlayer.state.ordinal
        if (sig != recSeen || recs.changes.toLong() != recPlaySeen) { recSeen = sig; recPlaySeen = recs.changes.toLong(); dirty = true }
        if (recOpen != 0L && recPlayer.playing == recOpen) { val s = recPosition().toInt(); if (s != recSecond) { recSecond = s; dirty = true } }   // the time moves
    }

    // ---------- the app's own update (Updates) ----------
    val updates: Updates? = updateLink?.let { Updates(it, installedName, installedAt, { f, v -> host.installUpdate(f, v) }) { dirty = true } }
    fun updating() = updates?.link?.busy() == true
    private fun updateFree() = !demo && activeRing < 0 && talk == Talk.NONE && !video.active()
    fun pressUpdate() {
        val u = updates ?: return
        if (demo) return notice("체험 모드에서는 업데이트하지 않습니다")
        if (updateFree()) { recPlayer.close(); recLookAt = 0L }   // its link is not kept for a return to the recordings
        u.press(recHost(), config.lancapKey, updateFree())
    }

    // ---------- navigation ----------
    fun navPages(): List<Page> = Page.entries.filter { (it != Page.CONTROL || controlVisible()) && (it != Page.CCTV || cctvVisible()) }
    fun go(p: Page) {
        if (p == Page.ENERGY) { energyView = 2; dirty = true }   // the energy menu always opens on the monthly view (user request 2026-12-11)
        if (p == Page.CCTV && cctvCh !in cctvChannels()) cctvCh = cctvChannels().firstOrNull() ?: 0
        if (p != page) { page = p; dirty = true }; if (p == Page.CALLS) seeCalls()
    }
    fun seeCalls() { if (seenRings != totalRings) { seenRings = totalRings; dirty = true } }

    // ---------- elevator / office ----------
    // dir: 1 = up call, -1 = down call. Through LANcap (encrypted "CALL|U"/"CALL|D"; the state changes only on its
    // answer: ELEV|..|1 = accepted, ELEVERR = refused or failed) or, if present, the USB bridge.
    /** Runs a debug touch (TAP): it presses everything like a finger except the elevator call, which is the neighbours'
     *  elevator too (test touches really called it on 2026-12-12). Returns whether a call was held back. */
    fun debugTouch(block: () -> Unit): Boolean {
        debugTouch = true; elevatorHeld = false
        try { block() } finally { debugTouch = false }
        return elevatorHeld
    }
    private var debugTouch = false
    private var elevatorHeld = false
    fun callElevator(dir: Int) {
        if (debugTouch && !demo) { elevatorHeld = true; return }
        if (demo) {
            elev.callDir = dir
            if (elev.floor == DEMO_HOME_FLOOR) elev.arrivedAt = nowMs() else elev.calling = true
        } else {
            if (!online()) { notice("엘리베이터에 연결되어 있지 않습니다"); return }
            if (elev.calling || elev.pending) return
            if (usbBridge()) {
                if (elev.floor == 0) return
                host.bridgeOut("CMD|E|call")
            } else if (!lancap.send(if (dir > 0) "CALL|U" else "CALL|D")) {
                notice("LANcap에 연결되어 있지 않아 호출하지 못했습니다"); return
            }
            elev.callDir = dir
            elev.pending = true; elev.requestedAt = nowMs()
        }
        dirty = true
    }
    fun elevatorCallable() = demo || (online() && (if (usbBridge()) elev.floor != 0 else true))
    fun callOffice() {
        if (demo) { office.calling = true; office.startedAt = nowMs() }
        else {
            if (!usbBridge()) { if (online()) notice("관리실 호출은 USB 브리지로만 보냅니다 · LANcap은 수신만 함"); return }
            if (office.calling || office.pending) return
            host.bridgeOut("CMD|O|call")
            office.pending = true; office.requestedAt = nowMs()
        }
        dirty = true
    }

    // ---------- wallpad devices ----------
    // Through LANcap a pair is sent again only every 5 s, so its own bus state (packets within 5 s = up) is used.
    fun wallpadLive() = !demo && wallpad.state == LinkState.CONNECTED &&
        (if (wallpad.rsLive) wallpad.rsState == "up" else wallpad.lastPacketAt != 0L && nowMs() - wallpad.lastPacketAt < 5000)
    fun wallpadStatusText(): String {
        if (demo) return "체험 모드"
        return when (wallpad.state) {
            LinkState.NOT_CONFIGURED -> when {   // no EW11 address: the bus can only come through LANcap
                wallpad.rsState == "down" -> "LANcap RS485 포트 열리지 않음"
                wallpad.rsState == "off" -> "LANcap RS485 꺼짐"
                wallpad.rs -> "LANcap RS485 연결 중"
                else -> "RS485 연결 없음 (LANcap 또는 EW11)"
            }
            LinkState.NO_NETWORK -> "WiFi 연결 중"
            LinkState.NO_IP -> "네트워크 주소 받는 중"
            LinkState.CONNECTING -> "월패드 연결 중"
            LinkState.CONNECTED -> if (wallpadLive()) "월패드 연결됨" else "월패드 신호 없음"
        }
    }
    fun linkStatusText(): String {   // header: which links are up (RS485 = EW11 bus, LAN = LANcap); both = the whole wallpad
        if (demo) return wallpadStatusText()
        val rs = wallpadLive(); val lan = lancapLive
        return when { rs && lan -> "월패드 연결됨"; rs -> "RS485 연결됨"; lan -> "LAN 연결됨"; else -> wallpadStatusText() }
    }
    /** Where the bus comes from, for the screens: LANcap, the EW11's address, or not set. */
    fun busSourceText() = if (wallpad.rsLive) "LANcap" else config.ew11Host.ifEmpty { "-.-.-.-" }
    fun heatingCount() = rooms.count { it.known && it.on }
    fun anyRoomKnown() = rooms.any { it.known }

    private var roomSignature = 0L
    private fun refreshRooms() {
        var sig = if (demo) 1L else 2L
        rooms = List(4) { i ->
            if (demo) demoRooms[i] else {
                val z: HeatZone = wallpad.zones[i]
                val fresh = z.seen && nowMs() - z.at < ZONE_STALE_MS
                RoomView(fresh, fresh && z.on, if (fresh) z.set else 0, if (fresh) z.current else 0)
            }
        }
        for (r in rooms) { sig = sig * 131 + (if (r.known) 2 else 0) + (if (r.on) 1 else 0); sig = sig * 131 + r.set; sig = sig * 131 + r.current }
        sig = sig * 131 + wallpad.state.ordinal
        sig = sig * 131 + wallpad.rsState.hashCode() + (if (wallpad.rs) 1 else 0) + (if (wallpad.rsTx) 2 else 0) + (if (wallpad.rsLive) 4 else 0)
        sig = sig * 131 + deviceSignature()
        if (page == Page.CONTROL && !controlVisible()) { page = Page.HOME; gasConfirm = false }
        if (sig != roomSignature) { roomSignature = sig; dirty = true }
    }
    private fun deviceSignature(): Long {
        val d = devices()
        val figures = page == Page.CONTROL   // watts and meter readings move all the time and are shown only there
        var s = 7L
        fun mix(v: Long) { s = s * 131 + v }
        mix(if (d.gas.seen) 1 else 0); mix(if (d.gas.closedAt != 0L) 1 + (nowMs() - d.gas.closedAt) / 60000 else 0)
        // the cards show "failed" / "done" for a while only (commandFor): redrawn when that is over
        val c = wallpad.command; val age = nowMs() - c.at
        mix(if (c.state == CommandState.FAILED && age < 5000) 1 else if (c.state == CommandState.DONE && age < 2500) 2 else 0)
        mix(wallpad.command.hashCode().toLong()); mix(wallpad.queue.hashCode().toLong())
        for (l in d.lights) mix((if (l.seen) 1L else 0L) + l.count * 2 + l.bits * 32L); for (o in d.outlets) mix((if (o.seen) 1L else 0L) + o.mode * 2L + (if (figures) o.watts * 512L else 0L))
        mix((if (d.vent.seen) 1L else 0L) + (if (d.vent.on) 1L else 0L) * 2 + (if (d.vent.automatic) 1L else 0L) * 4 + d.vent.speed * 8L)
        for (e in d.energy) { mix((if (e.seen) 1L else 0L)); if (figures) mix(e.value) }
        mix((if (d.entrance.seen) 1L else 0L) + (d.entrance.gasClosed + 1) * 2L + (d.entrance.away + 1) * 8L + (d.entrance.lightsAllOff + 1) * 32L)
        mix((if (d.intercom.seen) 1L else 0L) + d.intercom.phase.ordinal * 2L)
        mix(if (d.clock.valid) d.clock.minute.toLong() else 99)
        return s
    }

    /** State of the device command addressed to (kind, target), for card feedback. */
    fun commandFor(kind: CommandKind, target: Int, alsoKind: CommandKind = CommandKind.NONE): CommandState {
        if (demo) return CommandState.IDLE
        if (wallpad.queue.any { (it.kind == kind || it.kind == alsoKind) && it.target == target }) return CommandState.SENDING
        val c = wallpad.command
        if ((c.kind != kind && c.kind != alsoKind) || c.target != target) return CommandState.IDLE
        return when {
            c.state == CommandState.SENDING -> CommandState.SENDING
            c.state == CommandState.FAILED && nowMs() - c.at < 5000 -> CommandState.FAILED
            c.state == CommandState.DONE && nowMs() - c.at < 2500 -> CommandState.DONE
            else -> CommandState.IDLE
        }
    }
    /** Newest value asked for (kind, target): queued, being sent, or done within 10 s (the bus polls each heating zone
     *  again only after several seconds, so the report lags the reply). Taps build on it. */
    fun requested(kind: CommandKind, target: Int): Int? {
        if (demo) return null
        wallpad.queue.lastOrNull { it.kind == kind && it.target == target }?.let { return it.value }
        val c = wallpad.command
        if (c.kind != kind || c.target != target) return null
        if (c.state == CommandState.SENDING || (c.state == CommandState.DONE && nowMs() - c.at < 10000)) return c.value
        return null
    }
    /** Why the last device command failed, for the card (LANcap says why; the EW11 path knows less). */
    fun commandFailText() = when (wallpad.command.reason) {
        "link", "replaced" -> "연결 끊김"; "tx", "off", "down" -> "명령 꺼짐"; "busy", "full" -> "버스 혼잡"; "form" -> "허용 안 됨"
        else -> "응답 없음"
    }
    private fun sent(ok: Boolean) { if (!ok) commandBusy(); wallpad = wallpadLink.snapshot(); dirty = true }
    fun ventRequested(v0: VentState): VentState {
        val code = requested(CommandKind.VENT, 0) ?: return v0
        return when (code) {
            0x06 -> v0.copy(on = false); 0x05 -> v0.copy(on = true); 0x04 -> v0.copy(on = true, automatic = true)
            else -> v0.copy(on = true, automatic = false, speed = 4 - code)
        }
    }

    fun controlCards(): List<ControlCard> {
        val d = devices()
        val out = ArrayList<ControlCard>()
        if (d.gas.seen) out.add(ControlCard(CardKind.GAS, 0))
        d.lights.forEachIndexed { i, l -> if (l.seen) out.add(ControlCard(CardKind.LIGHT, i)) }
        if (d.vent.seen) out.add(ControlCard(CardKind.VENT, 0))
        d.outlets.forEachIndexed { i, o -> if (o.seen) out.add(ControlCard(CardKind.OUTLET, i)) }
        d.energy.forEachIndexed { i, e -> if (e.seen) out.add(ControlCard(CardKind.METER, i)) }
        if (d.entrance.seen) out.add(ControlCard(CardKind.ENTRANCE, 0))
        return out
    }
    fun controlVisible() = controlCards().isNotEmpty()

    // boiler
    fun heatingPowerTap(i: Int) {
        val r = rooms[i]; if (!r.known) return
        val on = requested(CommandKind.HEAT_POWER, i + 1)?.let { it != 0 } ?: r.on
        if (demo) demoRooms[i] = demoRooms[i].copy(on = !r.on) else sent(wallpadLink.heatingPower(i + 1, !on))
        refreshRooms(); dirty = true
    }
    fun heatingStep(i: Int, up: Boolean) {
        val r = rooms[i]; if (!r.known) return
        val base = requested(CommandKind.HEAT_SET, i + 1) ?: r.set   // keeps counting from the last tap
        val t = (base + if (up) 1 else -1).coerceIn(10, 30)
        if (demo) demoRooms[i] = demoRooms[i].copy(set = t)
        else if (t != base) sent(wallpadLink.heatingSet(i + 1, t))
        refreshRooms(); dirty = true
    }
    // control cards
    fun askGasClose() { gasConfirm = true; dirty = true }
    fun gasConfirmAnswer(close: Boolean) {
        gasConfirm = false
        if (close) { if (demo) { demoGasDoneAt = nowMs(); demoDevices = demoDevices.copy(gas = demoDevices.gas.copy(closedAt = nowMs())) } else sent(wallpadLink.closeGas()) }
        dirty = true
    }
    fun lightTap(index: Int) {
        val g = devices().lights[index]
        val mask = (1 shl g.count) - 1
        val on = requested(CommandKind.LIGHT, index + 1)?.let { it != 0 } ?: ((g.bits and mask) != 0)
        if (demo) demoDevices = demoDevices.copy(lights = demoDevices.lights.toMutableList().also { it[index] = g.copy(bits = if (on) 0 else mask) })
        else sent(wallpadLink.light(index + 1, !on))
        refreshRooms(); dirty = true
    }
    fun outletTap(index: Int) {
        val o = devices().outlets[index]
        val on = requested(CommandKind.OUTLET, index + 1)?.let { it != 0 } ?: (o.mode != 0x10)
        if (demo) demoDevices = demoDevices.copy(outlets = demoDevices.outlets.toMutableList().also { it[index] = o.copy(mode = if (on) 0x10 else 0x01) })
        else sent(wallpadLink.outletPower(index + 1, !on))
        refreshRooms(); dirty = true
    }
    // Next ventilation step: speed 1 -> 2 -> 3 -> auto -> speed 1 (codes 03, 02, 01, 04).
    private fun nextVentCode(v: VentState) = if (!v.on || v.automatic) 0x03 else when (v.speed) { 1 -> 0x02; 2 -> 0x01; else -> 0x04 }
    fun ventTap(speedButton: Boolean) {
        val v = ventRequested(devices().vent)
        val code = if (speedButton) nextVentCode(v) else if (v.on) 0x06 else 0x05
        if (demo) {
            val dv = demoDevices.vent
            demoDevices = demoDevices.copy(vent = when (code) {
                0x06 -> dv.copy(on = false); 0x05 -> dv.copy(on = true); 0x04 -> dv.copy(on = true, automatic = true)
                else -> dv.copy(on = true, automatic = false, speed = 4 - code)
            })
        } else sent(wallpadLink.vent(code))
        refreshRooms(); dirty = true
    }

    // ---------- settings ----------
    fun setChime(tune: Int, volume: Int) {
        val n = com.homepanel.tab.Chime.NAMES.size
        config.chimeTune = ((tune % n) + n) % n; config.chimeVolume = volume
        host.chimeSetup(config.chimeTune, config.chimeVolume, config.chimeOn && activeRing < 0)
        dirty = true
    }
    fun pickChimeFile() = host.pickChimeFile()
    fun setTalkVolume(v: Int) { config.talkVolume = v; VideoLink.talkGain = (config.talkVolume / 100f).let { it * it }; dirty = true }
    /** Meter k is posted once a day just after midnight, so what shows as today's use is yesterday's. Learned from
     *  the readings and kept; until a day has shown it, from today's readings so far. */
    fun energyPosted(k: Int): Boolean {
        if (demo) return false
        val now = System.currentTimeMillis() / 1000
        val seen = EnergyStats.postedDaily(elog, k, SkyCache.localMidnight(now), now)
        if (seen.second) config.setEnergyPosted(k, seen.first)
        return when (config.energyPosted(k)) { 1 -> true; 0 -> false; else -> seen.first }
    }
    fun setDimLevel(v: Int) { config.dimLevel = v.coerceIn(0, 50); dirty = true }
    fun energyGoal(k: Int): Int = if (k in 0..3) config.energyGoal(k) else 0
    /** A monthly goal set here: kept, and shared with the other panels (SET|egoal|<5 goals>, a household value). */
    fun setEnergyGoal(k: Int, v: Int) {
        config.setEnergyGoal(k, v)
        shareSetting("egoal", (0 until EnergyItems.COUNT).joinToString("|") { config.energyGoal(it).toString() })
        dirty = true
    }
    fun setBrightnessLevel(v: Int) {
        val b = v.coerceIn(10, 100)
        if (b != brightness) { brightness = b; config.brightness = b; if (activeRing < 0 && !dimmed) host.setBrightness(b); dirty = true }
    }
    fun applyConfig() {
        wallpadLink.rsSend = lancap::send
        wallpadLink.begin(config.ew11Host, config.ew11Port)
        lancap.begin(config.beaconPort, config.lancapKey)
        dirty = true
    }

    // ---------- location picker ----------
    var pickerOpen = false; private set
    var pickerWaitIp = false
    var pickerStart: Triple<Double, Double, Int>? = null; private set   // lat, lon, zoom to open at
    var pickerGen = 0; private set
    private var pickerOpenedOnNone = true   // opened with nothing saved (then any OK is a real pick)
    fun openPicker() {
        val (la, lo) = weatherSvc.location().let { it.first to it.second }
        val none = la == 0.0 && lo == 0.0
        pickerStart = if (none) Triple(37.5665, 126.978, 11) else Triple(la, lo, 13)   // nothing known: Seoul
        // Starts at the saved location (user rule 2026-12-07: the location is shared with every panel, so OK without
        // moving must keep it). Only with nothing saved does it move to the IP estimate once that arrives.
        pickerWaitIp = none; pickerOpenedOnNone = none
        pickerOpen = true; pickerGen++
        weatherSvc.requestIpLocation()
        searchState = SearchState.IDLE; searchResults = emptyList()
        dirty = true
    }
    fun closePicker() { pickerOpen = false; dirty = true; host.pickerClosed() }
    fun pickLocation(lat: Double, lon: Double) {
        val l = ((lon + 180) % 360 + 360) % 360 - 180
        // OK with the map still on the location it opened at: change and share nothing. Compared with where it opened, not
        // with the saved value now: if another panel's location arrived meanwhile, OK must not put the old one back.
        val start = pickerStart
        if (!pickerOpenedOnNone && start != null && abs(start.first - lat) < 1e-5 && abs(start.second - l) < 1e-5) {
            closePicker(); return
        }
        weatherSvc.setLocation(lat, l)
        shareSetting("loc", "%.5f|%.5f".format(java.util.Locale.ROOT, lat, l))
        closePicker()
    }

    // ---------- shared settings ----------
    // Settings that are not this device's own (brightness and dimming are) are shared by all panels through LANcap:
    // a change made here is sent as SET|key|value; LANcap keeps the newest value and passes it to the other panels
    // (and to a panel when it connects). A value received is applied here and not sent back. Shared now: the weather
    // location ("loc": lat|lon; each panel looks the place name up itself).
    // lancap.send only queues the line: it is dropped if the link breaks first, or may sit in a dead link's buffer. So a
    // share stays pending until LANcap sends a line more than 1 s after it was queued on the same link (it pings every
    // 10 s); if the link drops first it is sent again on the next one (LANcap passes an unchanged value to no one).
    // One line per setting: two changes made while LANcap is away must not drop the first.
    private val shares = LinkedHashMap<String, String>()   // key -> SET line, not confirmed sent yet
    val pendingShare: String? get() = shares.values.joinToString(";").ifEmpty { null }
    private var shareQueuedAt = 0L
    private var shareLink = ""   // the link it was queued on ("" = not queued)
    private fun shareTry() {
        if (shares.isEmpty()) return
        val s = lancap.status()
        if (s.connected && lancap.sendAll(shares.values.toList())) { shareQueuedAt = nowMs(); shareLink = s.peer } else shareLink = ""
    }
    private fun shareSetting(key: String, value: String) {
        shares[key] = "SET|$key|$value"
        shareTry()
    }
    private fun applySetting(l: String) {
        val p = l.split('|')
        when (p.getOrNull(1)) {
            "loc" -> {
                val la = p.getOrNull(2)?.toDoubleOrNull() ?: return; val lo = p.getOrNull(3)?.toDoubleOrNull() ?: return
                if (la !in -90.0..90.0 || lo !in -180.0..180.0) return
                val (cla, clo, _) = weatherSvc.location()
                if (kotlin.math.abs(cla - la) < 1e-4 && kotlin.math.abs(clo - lo) < 1e-4) return
                shares.remove("loc")   // the newest value is the one LANcap has
                weatherSvc.setLocation(la, lo)
                dirty = true
            }
            "egoal" -> {   // SET|egoal|<electricity>|<gas>|<water>|<hot water>|<heating>, 0..9999 (0 = none)
                val g = (0 until EnergyItems.COUNT).map { p.getOrNull(2 + it)?.toIntOrNull()?.takeIf { v -> v in 0..9999 } ?: return }
                if (p.size != 2 + EnergyItems.COUNT) return
                shares.remove("egoal")
                g.forEachIndexed { k, v -> config.setEnergyGoal(k, v) }
                dirty = true
            }
        }
    }
    var searchState = SearchState.IDLE; private set
    var searchResults: List<PlaceResult> = emptyList(); private set
    fun search(query: String) { if (query.isBlank()) return; weatherSvc.search(query.trim()); searchState = SearchState.BUSY; searchResults = emptyList(); dirty = true }
    fun clearSearch() { searchState = SearchState.IDLE; searchResults = emptyList(); dirty = true }
    var ipLocation: Pair<Double, Double>? = null; private set
    var ipFailed = false; private set
    fun requestIp() { weatherSvc.requestIpLocation(); pickerWaitIp = true; dirty = true }

    // ---------- weather helpers ----------
    fun weatherStatusText(): String = when (weatherSvc.state) {
        WeatherState.WAIT_NETWORK -> "인터넷 연결 대기"
        WeatherState.LOCATING -> "위치 확인 중"
        WeatherState.FETCHING -> "날씨 받는 중"
        WeatherState.ERROR -> weatherSvc.error
        else -> ""
    }
    fun weatherError() = weatherSvc.error
    /** Index of today in weather.days (the forecast may be from yesterday until the next fetch). */
    fun todayIndex(): Int {
        if (weather.firstNoon == 0L) return 0
        val now = System.currentTimeMillis() / 1000
        val noon = SkyCache.localMidnight(now) + 12 * 3600
        return ((noon - weather.firstNoon) / 86400.0).roundToLong().toInt().coerceIn(0, maxOf(0, weather.days.size - 1))
    }
    /** Sunrise/sunset within +-30 minutes of a local time in minutes: 0 none, 1 sunrise, 2 sunset. */
    fun twilightAt(minuteOfDay: Int): Int {
        val d = weather.days.getOrNull(todayIndex()) ?: return 0
        if (d.sunrise == 0 || d.sunset == 0) return 0
        if (kotlin.math.abs(minuteOfDay - d.sunrise) <= 30) return 1
        if (kotlin.math.abs(minuteOfDay - d.sunset) <= 30) return 2
        return 0
    }
    fun twilightNow(): Int { if (!SkyCache.clockReady()) return 0; val c = Calendar.getInstance(); return twilightAt(c.get(Calendar.HOUR_OF_DAY) * 60 + c.get(Calendar.MINUTE)) }
    /** Worst weather and average temperature over today's hours [from, to). null: the forecast does not cover today. */
    fun summarize(from: Int, to: Int): Pair<Int, Int>? {
        var worst = -1; var code = 0; var sum = 0; var n = 0
        val base = todayIndex() * 24
        for (h in from + base until minOf(to + base, weather.hours.size)) {
            val w = weather.hours[h]
            if (Weather.severity(w.code) > worst) { worst = Weather.severity(w.code); code = w.code }
            sum += w.temp; ++n
        }
        if (n == 0) return null
        return code to (sum + (if (sum >= 0) n / 2 else -n / 2)) / n
    }
    fun isDayHour(hourOfDay: Int): Boolean {
        val d = weather.days.getOrNull(todayIndex())
        val m = hourOfDay * 60 + 30
        return if (d != null && d.sunrise != 0 && d.sunset != 0) m >= d.sunrise && m < d.sunset else hourOfDay in 7..17
    }
    fun conditionText() = if (!weather.isDay && weather.code <= 1) "맑은 밤" else Weather.text(weather.code)   // "맑은 밤" after sunset

    // ---------- sky ----------
    fun demoSkyTime(): Pair<String, Long> {
        val ms = (nowMs() % 24000).toInt()
        return if (ms < 12000) "개기월식" to DEMO_LUNAR_PEAK + (ms - 6000).toLong() * (170 * 60) / 6000
        else "부분일식" to DEMO_SOLAR_PEAK + (ms - 18000).toLong() * (80 * 60) / 6000
    }
    fun eclipseName(e: Eclipse) = if (e.solar) when (e.kind) { EclipseKind.TOTAL -> "개기일식"; EclipseKind.ANNULAR -> "금환일식"; else -> "부분일식" }
        else when (e.kind) { EclipseKind.TOTAL -> "개기월식"; EclipseKind.PARTIAL -> "부분월식"; else -> "반영월식" }
    /** The eclipse to announce now: from a week before its start until its end (lunar: moon up at maximum). */
    fun activeEclipse(now: Long): Eclipse? {
        val e = eclipses.firstOrNull { it.end > now && (it.solar || it.visible) } ?: return null
        return if (e.start - now <= COUNTDOWN_S) e else null
    }
    private var demoEvents: Pair<Pair<Double, Double>, List<Eclipse?>>? = null
    private fun demoEvent(t: Long): Eclipse? {
        if (demoEvents?.first != (skyLat to skyLon))
            demoEvents = (skyLat to skyLon) to listOf(Astro.eclipseNear(DEMO_LUNAR_PEAK, false, skyLat, skyLon), Astro.eclipseNear(DEMO_SOLAR_PEAK, true, skyLat, skyLon))
        return demoEvents!!.second[if (t < (DEMO_LUNAR_PEAK + DEMO_SOLAR_PEAK) / 2) 0 else 1]
    }
    private var skyCached: SkyNow? = null
    fun skyNow(): SkyNow {
        val t = if (demo) demoSkyTime().second else System.currentTimeMillis() / 1000
        skyCached?.let { if (it.t == t && it.demo == demo && it.lat == skyLat && it.lon == skyLon) return it }
        val sun = Astro.sunAzAlt(t, skyLat, skyLon)
        val s = SkyNow(t, demo, skyLat, skyLon, if (demo) demoEvent(t) else activeEclipse(t), sun, Astro.moonAzAlt(t, skyLat, skyLon),
            Astro.moonAge(t), Astro.moonIllumination(t),
            Astro.solarCover(t, skyLat, skyLon)?.takeIf { sun.alt > -1 }, Astro.lunarShadow(t), Astro.planetsAzAlt(t, skyLat, skyLon))
        skyCached = s
        return s
    }
    /** The eclipse of the home card now (null: none near) and the time it goes by; without the rest of skyNow. */
    fun skyEvent(): Pair<Eclipse?, Long> = if (demo) skyNow().let { it.event to it.t } else (System.currentTimeMillis() / 1000).let { activeEclipse(it) to it }
    /** The pass a body is on at time t (else its next one): from the weather thread for now, computed here for demo times. */
    private val keptPasses = HashMap<String, SkyPass>()
    fun passFor(moon: Boolean, t: Long): SkyPass? {
        fun fits(p: SkyPass?, la: Double, lo: Double, slack: Long) = p != null && p.valid && la == skyLat && lo == skyLon && p.from <= t && t <= p.set + slack
        if (!demo) {
            val (sun, mn, loc) = sky.passes()
            val p = if (moon) mn else sun
            if (fits(p, loc.first, loc.second, 180)) return p   // just after the set the next pass is about to come
        }
        val prefix = "$moon|$skyLat|$skyLon|"
        for ((k, p) in keptPasses) if (p.valid && p.from <= t && t <= p.set && k.startsWith(prefix)) return p
        if (keptPasses.size > 8) keptPasses.clear()
        val p = computePass(moon, t, skyLat, skyLon)
        keptPasses[prefix + t] = p
        return p
    }

    // ---------- bridge lines (debug port bridge or LANcap) ----------
    fun bridgeLine(l: String, fromLancap: Boolean) {
        if (fromLancap && l.startsWith("OTA|")) { updates?.link?.line(l); return }   // in demo too
        if (fromLancap && l.startsWith("SET|")) { applySetting(l); return }   // shared settings apply in demo too
        if (demo) return
        // Liveness: every LANcap line counts (each one is authenticated), while the bridge is live only on its PING.
        if (fromLancap) { lastLancap = nowMs(); if (!lancapLive) dirty = true; lancapLive = true }
        if (l == "PING") { if (!fromLancap) { lastBridge = nowMs(); if (!bridge) dirty = true; bridge = true }; return }
        if (!online()) return
        val before = Elevator().also { it.copyFrom(elev) }
        val officeBefore = listOf(office.calling, office.pending, office.failedAt)
        val elevM = if (l.startsWith("ELEV|")) ELEV_LINE.matchEntire(l) else null
        val a = elevM?.groupValues?.get(1)?.toIntOrNull(); val b = elevM?.groupValues?.get(2)?.toIntOrNull(); val c = elevM?.groupValues?.get(3)?.toIntOrNull()
        val elevOk = a != null && b != null && c != null && a in -9..199 && b in -1..1 && c in 0..2
        when {
            elevOk && fromLancap -> {
                if (usbBridge() && (elev.pending || (elev.calling && elev.busCallAt == 0L))) return
                // LANcap sees the floor while the wallpad's elevator screen is open, and a call the moment it is made
                // (floor 0 = unknown). 2 = stopped at our floor after a call; else the call expires (checkTimeouts).
                if (a != 0) {
                    if (!elev.snapshot || elev.floor != a || elev.dir != b) elev.changedAt = nowMs()   // the caption ages from the last change
                    elev.floor = a!!; elev.dir = b!!; elev.floorAt = nowMs(); elev.snapshot = true
                }
                if (c == 1 && !elev.calling) {
                    if (!elev.pending) elev.callDir = 0   // a call made elsewhere (wallpad): direction unknown
                    elev.calling = true; elev.pending = false; elev.busCallAt = nowMs()
                }
                if (c == 2) { elev.dir = 0; if (elev.calling) elev.arrivedAt = nowMs(); elev.calling = false; elev.busCallAt = 0 }
            }
            fromLancap && WifiSetup.parse(l) != null -> { wifi.line(WifiSetup.parse(l)!!); return }   // MODE/OK/ERR/LAST
            fromLancap && l.startsWith("WIFI|") -> {   // LANcap's Wi-Fi signal, dBm (-100..-1)
                val v = l.substring(5).toIntOrNull()
                if (v != null && v in -100..-1 && v != lancapRssi) { lancapRssi = v; if (page == Page.SETTINGS) dirty = true }
                return
            }
            fromLancap && l.startsWith("WALLPAD|") -> {
                val p = l.substring(8).split('.')
                if (p.size == 4 && p.all { it.toIntOrNull() in 0..255 && it.all(Char::isDigit) }) {
                    val addr = p.joinToString(".") { it.toInt().toString() }
                    if (addr != wallpadAddr) { wallpadAddr = addr; dirty = true }
                }
                return
            }
            !fromLancap && usbBridge() && elevOk -> {
                elev.snapshot = false
                if (c == 2 && a != 0) elev.arrivedAt = nowMs()
                elev.floor = a!!; elev.dir = b!!; elev.calling = c == 1; elev.busCallAt = 0
                if (c != 0) elev.pending = false
            }
            !fromLancap && usbBridge() && l == "ELEVERR" -> { elev.pending = false; elev.calling = false; elev.busCallAt = 0; elev.failedAt = nowMs() }
            fromLancap && l.startsWith("ELEVLAST|") -> {   // ELEVLAST|<epoch>|<floor>|<dir>: the last move LANcap saw (0 = none)
                val f = l.split('|')
                val at = f.getOrNull(1)?.toLongOrNull() ?: return; val fl = f.getOrNull(2)?.toIntOrNull() ?: return; val d = f.getOrNull(3)?.toIntOrNull() ?: return
                if (at <= 0L || fl == 0 || fl !in -9..199 || d !in -1..1 || !SkyCache.clockReady()) return
                val ago = (System.currentTimeMillis() / 1000 - at).coerceAtLeast(0L)
                if (ago > 30L * 86400) return
                elev.floor = fl; elev.dir = d; elev.snapshot = true; elev.floorAt = nowMs()
                elev.changedAt = nowMs() - ago * 1000
                dirty = true; return
            }
            fromLancap && l == "ELEVERR" -> {   // LANcap refused or lost our call; a call already made stays as it is
                if (elev.pending) { elev.pending = false; elev.failedAt = nowMs() } else return
            }
            l == "OFFICE|0" || l == "OFFICE|1" -> {
                val on = l.endsWith("1")
                if (on && !office.calling) office.startedAt = nowMs()
                office.calling = on; if (on) office.pending = false
            }
            l == "OFFICEERR" -> { office.pending = false; office.failedAt = nowMs() }
            l.length == 6 && l.startsWith("RING|") && l[5] in '0'..'2' -> { addRing(l[5] - '0', fromLancap = fromLancap); return }
            l.startsWith("DOOR|") -> { doorLine(l); return }
            fromLancap && l.startsWith("RES|") -> { resLine(l); return }
            fromLancap && l.startsWith("CALLER|") -> { callerLine(l); return }
            fromLancap && l.startsWith("ELOG|") -> { elogLine(l); return }
            fromLancap && l.startsWith("EDAY|") -> {
                EnergyLines.day(l)?.let { (d, v) -> if (elog.addDay(d, v) && page == Page.ENERGY) dirty = true }
                return
            }
            fromLancap && l.startsWith("ENERGY|") -> { energyLine(l); return }
            fromLancap && l.startsWith("HIST|") -> { histLine(l); return }
            fromLancap && l.startsWith("REC|") -> { recLine(l); return }
            fromLancap && l.startsWith("CCTV|") -> { cctvLine(l); return }
            fromLancap && l.startsWith("NOTICE|") -> { noticeRaw.addLast(l); while (noticeRaw.size > NOTICE_RAW_MAX) noticeRaw.removeFirst(); return }
            fromLancap && l.startsWith("CAPS|") -> {   // CAPS|<version>|<feature>,<feature>..
                // a second CAPS line in the same session adds to the first (the list may outgrow one 63-byte line)
                val got = l.split('|').getOrNull(2)?.split(',')?.filter { it.isNotEmpty() }?.toSet() ?: emptySet()
                val before = lancapCaps
                if (capsSession != lancap.sessions) { recs.reset(); cctvLive = null }   // CCTV|S follows when LANcap has it   // a new link: REC|S follows when LANcap records
                if (before != null && capsSession == lancap.sessions) { if (!before.containsAll(got)) { elogAsked = -1L; histAsked = -1L; energyRefreshAt = 0L }; lancapCaps = before + got }
                else lancapCaps = got
                capsSession = lancap.sessions; dirty = true
                // The bus through LANcap when it has the feature (WALLPAD_PROXY.md 7.4); otherwise the EW11, if one is set.
                val rs = "rs" in lancapCaps!!
                wallpadLink.rsMode(rs)
                if (rs) { rsSession = lancap.sessions; wallpadLink.rsLink(true); rsSubscribe() }
                askHistory(); askElog(); return
            }
            fromLancap && l.startsWith("RS|") -> { wallpadLink.rsLine(l); return }
            fromLancap && l.startsWith("STAT|") -> { val v = l.substring(5).take(40); if (v != lancapStat) { lancapStat = v; if (page == Page.SETTINGS) dirty = true }; return }
            l.startsWith("CAR|") -> { carLine(l); return }
            else -> return
        }
        if (!before.same(elev) || officeBefore != listOf(office.calling, office.pending, office.failedAt)) dirty = true
    }

    // ---------- loop ----------
    private var lastDemoTick = 0L
    private fun demoTick() {
        if (!demo || nowMs() - lastDemoTick < 1200) return
        lastDemoTick = nowMs()
        if (elev.calling) {
            elev.dir = if (elev.floor < DEMO_HOME_FLOOR) 1 else -1
            elev.floor += elev.dir
            if (elev.floor == 0) elev.floor += elev.dir   // no floor 0
            if (elev.floor == DEMO_HOME_FLOOR) { elev.calling = false; elev.dir = 0; elev.arrivedAt = nowMs() }
            dirty = true
        }
        if (office.calling && nowMs() - office.startedAt > 5000) { office.calling = false; dirty = true }
    }
    private var staleShown = false; private var ageShown = 0L
    private fun checkTimeouts() {
        val now = nowMs()
        // Through LANcap an answer can take longer (it waits for the wallpad's own connection, up to ~8 s, plus the call).
        if (elev.pending && now - elev.requestedAt > (if (usbBridge()) REPLY_TIMEOUT_MS else 14000)) { elev.pending = false; elev.failedAt = now; dirty = true }
        if (office.pending && now - office.requestedAt > REPLY_TIMEOUT_MS) { office.pending = false; office.failedAt = now; dirty = true }
        if (elev.failedAt != 0L && now - elev.failedAt > NOTICE_MS) { elev.failedAt = 0; dirty = true }
        if (office.failedAt != 0L && now - office.failedAt > NOTICE_MS) { office.failedAt = 0; dirty = true }
        if (elev.arrivedAt != 0L && now - elev.arrivedAt > 5000) { elev.arrivedAt = 0; dirty = true }
        if (elev.busCallAt != 0L && now - elev.busCallAt > 180000) {   // no arrival seen
            elev.busCallAt = 0
            if (!demo && !usbBridge() && elev.calling) { elev.calling = false; dirty = true }
        }
        val ageMin = if (elev.snapshot) (nowMs() - elev.changedAt) / 60000 else 0
        if (elevStale() != staleShown || ageMin != ageShown) { staleShown = elevStale(); ageShown = ageMin; dirty = true }
        if (activeRing >= 0 && nowMs() - activeRingAt > (if (ringStation.isNotEmpty()) VIDEO_RING_SHOW_MS else RING_SHOW_MS)) hangUp()
        checkCallVideo()
        checkRecs()
        updates?.tick(recHost(), config.lancapKey, updateFree(), !recPlayer.isOpen())
        checkTalk()
        ringing = activeRing >= 0 && !ringSilenced   // rings until answer / open pressed, closed or ended
        host.ringtone(ringing && config.chimeOn)
        if (noticeAt != 0L && now - noticeAt > 3000) { noticeAt = 0; dirty = true }
        if ((bridge || lancapLive) && !online()) { bridge = false; lancapLive = false; clearLiveState(); dirty = true }
        else {
            if (bridge && nowMs() - lastBridge >= 8000) { bridge = false; dirty = true }
            if (lancapLive && nowMs() - lastLancap >= 30000) { lancapLive = false; dirty = true }
        }
        if (minuteStamp() != shownMinute) { shownMinute = minuteStamp(); dirty = true }   // clock, uptime and "N분 전" labels
    }

    private var lancapShown = ""
    private var addrMissingAt = 0L
    private var graceShown = false
    private var seenBells = 0L; private var seenOpens = 0L; private var seenCalls = 0L; private var seenArrivals = 0L
    private var weatherSignature = 0L
    private var eclipseSig = 0
    private var shownSecond = 0L
    private var lastSkyFrame = 0L
    private var shownPackets = 0L; private var shownLines = 0L; private var settingsTick = 0L; private var wasPending = false
    private var ipShown: Pair<Double, Double>? = null; private var ipFailedShown = false
    var lancapStatus = lancap.status(); private set
    // WiFi power save delays packets to the tablet (0.1~1 s): the bus command slot needs it off, the dark idle screen
    // does not. Off only while dark with nothing going on; "on"/"off" = debug override (WIFILOCK).
    var wifiAwake = true; private set
    var wifiLockMode = "auto"
    private fun needWifiAwake() = !dimmed || activeRing >= 0 || talk != Talk.NONE || wifi.busy ||
        wallpad.command.state == CommandState.SENDING || wallpad.queue.isNotEmpty() || elev.pending
    val wifi = WifiSetup(lancap, host, config, { notice(it) }) { dirty = true }
    private var lancapGoneAt = 0L
    /** LANcap enabled but not connected for 3 minutes: LANcap may be in its Wi-Fi setup network (WifiSetup). */
    fun lancapMissingLong() = lancapGoneAt != 0L && nowMs() - lancapGoneAt > 180_000

    /** Called every 250 ms on the main thread. */
    fun tick() {
        checkTimeouts()
        checkIdle()
        demoTick()
        wallpad = wallpadLink.snapshot()
        val lcs = lancap.status(); lancapStatus = lcs
        if (lcs.connected || !lcs.enabled) lancapGoneAt = 0 else if (lancapGoneAt == 0L) lancapGoneAt = nowMs()
        wifi.tick(if (lcs.connected) lcs.peer else null)
        wifiAwake = when (wifiLockMode) { "on" -> true; "off" -> false; else -> needWifiAwake() }
        host.lowLatency(wifiAwake)
        val lcSig = if (lcs.connected) lcs.peer else ""
        if (shares.isNotEmpty()) {   // a change not yet confirmed sent (made offline, or its link broke)
            if (lcSig != shareLink) shareTry()   // new link (or none): queue it again
            else if (lcSig.isNotEmpty() && lcs.lastAt - shareQueuedAt > 1000) { shares.clear(); shareLink = "" }   // LANcap spoke after it
        }
        if (lcSig != lancapShown) { lancapShown = lcSig; wallpadAddr = ""; lancapRssi = 0; lancapCaps = null; lancapStat = ""; updates?.link?.newSession(); elogState = ""; energyAsk.clear(); energyWaiting = ""; energyBusyRetry = false; if (page == Page.SETTINGS) dirty = true }   // new or lost link: an old address no longer holds
        // The bus through LANcap lives with the session that offered it: a new session subscribes again at its CAPS.
        wallpadLink.rsLink(lcs.connected && rsSession == lancap.sessions && lancapCaps?.contains("rs") == true)
        if (lcs.connected && lancap.linesLost) lancap.resync()   // the app stood still for long: ask for everything again
        // Lines still queued from a link that is gone are dropped too (they would mark LANcap live again).
        // Up to 32 lines a tick (128/s): LANcap may send a burst (connect: PING, WALLPAD, WIFI, settings; a call).
        if (lcs.connected) { energyTick(); askHistory(); if (rsSession == lancap.sessions && lancapCaps?.contains("rs") == true) rsSubscribe() }   // history: once per session, as soon as the clock is known
        // (a link made since `lcs` was read: its first lines, CAPS among them, wait for the next tick)
        if (lcs.connected || !lancap.status().connected)
            repeat(32) { val l = lancap.pop() ?: return@repeat; if (lcs.connected) bridgeLine(l, true) }
        if (!demo && !lcs.connected && lancapLive) {   // link gone: everything from it shows "-" at once
            lancapLive = false; wallpadAddr = ""; lancapRssi = 0
            if (!usbBridge()) {
                val callLost = elev.pending; val dir = elev.callDir
                clearLiveState()
                if (callLost) { elev.callDir = dir; elev.failedAt = nowMs() }   // the answer can't come now: show the failure
            }
            dirty = true
        }
        // No wallpad address while LANcap is connected: ask again by reconnecting, every 60 s (never during a call).
        if (lcs.connected && wallpadAddr.isEmpty() && !elev.pending && !elev.calling && activeRing < 0 && talk == Talk.NONE) {
            if (addrMissingAt == 0L) addrMissingAt = nowMs()
            else if (nowMs() - addrMissingAt > 60000) { lancap.redial(); addrMissingAt = nowMs() }
        } else addrMissingAt = 0
        val grace = wallpad.command.state == CommandState.DONE && nowMs() - wallpad.command.at < 10000
        if (grace != graceShown) { graceShown = grace; dirty = true }
        if (!demo) {
            if (wallpad.doorbells != seenBells) addRing(if (wallpad.lastDoorbell == 1) 0 else 1)   // home door / common door
            if (wallpad.elevatorCalls != seenCalls) {
                if (!elev.pending) elev.callDir = 0   // not our call: direction unknown
                elev.calling = true; elev.pending = false; elev.busCallAt = nowMs(); dirty = true
            }
            if (wallpad.elevatorArrivals != seenArrivals) { elev.calling = false; elev.dir = 0; elev.arrivedAt = nowMs(); dirty = true }
            if (wallpad.doorOpens != seenOpens) dirty = true
        }
        seenBells = wallpad.doorbells; seenOpens = wallpad.doorOpens; seenCalls = wallpad.elevatorCalls; seenArrivals = wallpad.elevatorArrivals
        refreshRooms()
        val wx = weatherSvc.copy()
        val wsig = wx.fetchedAt * 31 + weatherSvc.state.ordinal + weatherSvc.error.hashCode()
        if (wsig != weatherSignature) { weather = wx; weatherSignature = wsig; dirty = true }
        val (la, lo, place) = weatherSvc.location()
        if (la != skyLat || lo != skyLon || place != skyPlace) { skyLat = la; skyLon = lo; skyPlace = place; dirty = true }
        val found = sky.eclipses()
        if (found.hashCode() != eclipseSig) { eclipses = found; eclipseSig = found.hashCode(); dirty = true }
        if (pickerOpen) {
            val ip = weatherSvc.ipLocation()
            if (ip != ipShown) { ipShown = ip; ipLocation = ip; dirty = true }
            if (weatherSvc.ipFailed != ipFailedShown) { ipFailedShown = weatherSvc.ipFailed; ipFailed = ipFailedShown; dirty = true }
            if (searchState != SearchState.IDLE) {
                val (st, r) = weatherSvc.searchResults()
                if (st != searchState || r != searchResults) { searchState = st; searchResults = if (st == SearchState.DONE) r else emptyList(); dirty = true }
            }
        }
        val settingsDue = page == Page.SETTINGS && nowMs() - settingsTick > 1000
        if (settingsDue && (weatherSvc.locationPending() || wasPending)) { dirty = true; settingsTick = nowMs() }
        wasPending = weatherSvc.locationPending()
        if (settingsDue && wallpad.packets / 10 != shownPackets / 10) { shownPackets = wallpad.packets; dirty = true; settingsTick = nowMs() }
        if (settingsDue && lcs.lines != shownLines) { shownLines = lcs.lines; dirty = true; settingsTick = nowMs() }
        // demo: the replayed eclipse moves; eclipse countdown: redraw every second
        if (demo && !pickerOpen && skyReady() && nowMs() - lastSkyFrame > 200 && (page == Page.WEATHER || (page == Page.HOME && skyNow().event != null))) { lastSkyFrame = nowMs(); dirty = true }
        val sec = System.currentTimeMillis() / 1000
        if (!demo && (page == Page.WEATHER || page == Page.HOME) && !pickerOpen && skyReady() && sec != shownSecond) {
            shownSecond = sec
            if (activeEclipse(sec) != null && (!dimmed || sec % 60 == 0L)) dirty = true   // dark: the countdown shows no seconds
        }
        publish()
    }

    /** The first start of a newer version says so (Android starts the app again by itself after an update). */
    private fun tellUpdated() {
        val u = updates ?: return
        val before = config.seenVersion
        if (u.link.current == before) return
        config.seenVersion = u.link.current
        if (before in 1 until u.link.current) { notice("업데이트했습니다 · 버전 ${u.installed} (빌드 ${Updates.buildText(u.link.current)})"); noticeAt += UPDATED_MS - NOTICE_MS }   // longer than other notices
    }
    fun start() {
        tellUpdated()
        brightness = config.brightness
        host.setBrightness(brightness)
        lastTouchAt = nowMs()
        applyConfig()
        weatherSvc.sky = sky
        weatherSvc.begin()
        dirty = true; publish()
    }

    // ---------- debug port (serial protocol equivalent) ----------
    /** One line from the debug port (localhost only). Returns the reply lines. */
    fun serialLine(line: String): List<String> {
        val out = ArrayList<String>()
        when {
            line == "NET" -> {
                val lc = lancap.status()
                out += "NET|mode|android"
                out += "NET|lancap|enabled|${if (lc.enabled) 1 else 0}|beacon|${config.beaconPort}|connected|${if (lc.connected) 1 else 0}|peer|${lc.peer.ifEmpty { "0.0.0.0" }}|lines|${lc.lines}|rejected|${lc.rejected}|ago_ms|${if (lc.lastAt != 0L) nowMs() - lc.lastAt else 0}|sessions|${lancap.sessions}|caps|${lancapCaps?.sorted()?.joinToString(",") ?: "-"}|stat|${lancapStat.ifEmpty { "-" }}|hist_added|$histAdded"
                out += "NET|state|${wallpad.state.ordinal}|${wallpad.state}|packets|${wallpad.packets}|bad|${wallpad.badBytes}"
                out += "NET|ip|${wallpad.ip}|rssi|${wallpad.rssi}|ew11|${config.ew11Host}:${config.ew11Port}"
                out += "NET|rs|${if (wallpad.rs) 1 else 0}|live|${if (wallpad.rsLive) 1 else 0}|state|${wallpad.rsState.ifEmpty { "-" }}|tx|${if (wallpad.rsTx) 1 else 0}"
                out += "NET|done"
            }
            line == "DEV" -> {
                val w = wallpad
                out += "DEV|gas|${if (w.gas.seen) 1 else 0}|closed_ms_ago|${if (w.gas.closedAt != 0L) nowMs() - w.gas.closedAt else 0}"
                out += "DEV|command|state|${w.command.state.ordinal}|kind|${w.command.kind.ordinal}|target|${w.command.target}|value|${w.command.value}|attempts|${w.command.attempts}|queued|${w.queue.size}|reason|${w.command.reason.ifEmpty { "-" }}"
                w.queue.forEachIndexed { i, q -> out += "DEV|queue|$i|kind|${q.kind.ordinal}|target|${q.target}|value|${q.value}" }
                w.zones.forEachIndexed { i, z -> if (z.seen) out += "DEV|heat|${i + 1}|on|${if (z.on) 1 else 0}|set|${z.set}|current|${z.current}" }
                w.lights.forEachIndexed { i, l -> if (l.seen) out += "DEV|light|${i + 1}|${l.count}|%02X".format(l.bits) }
                w.outlets.forEachIndexed { i, o -> if (o.seen) out += "DEV|outlet|${i + 1}|%02X|${o.watts}".format(o.mode) }
                out += "DEV|vent|${if (w.vent.seen) 1 else 0}|${if (w.vent.on) 1 else 0}|${w.vent.speed}|${if (w.vent.automatic) 1 else 0}"
                w.energy.forEachIndexed { i, e -> if (e.seen) out += "DEV|energy|$i|${e.value}" }
                out += "DEV|intercom|${if (w.intercom.seen) 1 else 0}|${w.intercom.phase.ordinal}|bells|${w.doorbells}|opens|${w.doorOpens}"
                out += "DEV|entrance|${if (w.entrance.seen) 1 else 0}|gas|${w.entrance.gasClosed}|away|${w.entrance.away}|alloff|${w.entrance.lightsAllOff}"
                out += "DEV|elevator|calls|${w.elevatorCalls}|arrivals|${w.elevatorArrivals}|clock|${if (w.clock.valid) 1 else 0}"
                out += "DEV|done"
            }
            line == "ASSETS" -> out += "ASSETS|ok"
            line.startsWith("DEMO|") -> { setDemo(line.substring(5).trim() == "1"); out += "DEMO|${if (demo) 1 else 0}" }   // debug: the settings page's demo switch
            line == "NOTICE|LIST" -> out += if (lancap.send(LancapLink.NOTICE_LIST_COMMAND)) "SENT" else "NOT_SENT"   // debug until the notice page exists
            line.startsWith("NOTICE|GET|") -> { val f = line.split('|'); val cmd = if (f.size == 4) LancapLink.noticeGetCommand(f[2], f[3]) else null
                out += if (cmd != null && lancap.send(cmd)) "SENT" else "NOT_SENT" }
            line == "NOTICES" -> { out += noticeRaw; out += "NOTICES|${noticeRaw.size}" }   // the raw NOTICE lines received, newest last
            line == "EMONTHS" -> {   // the month figures held (the report's history), newest first
                for (ym in elog.monthRead.keys.sortedDescending()) out += "EMONTHS|$ym|" + (0 until EnergyItems.COUNT).joinToString("|") { k -> elog.monthUse[ym]?.get(k)?.takeIf { !it.isNaN() }?.toString() ?: "-" }
                out += "EMONTHS|held|${energyHistory().first}|asking|${energyAsk.size}|waiting|${energyWaiting.ifEmpty { "-" }}"
            }
            line == "REC" -> {   // recordings on LANcap: state, listed, the player
                out += "REC|state|${recs.state.ifEmpty { "-" }}|count|${recs.count}|used_mb|${recs.usedMb}|total_mb|${recs.totalMb}|listed|${recs.items.size}|more|${recs.more}|asking|${recs.asking}|self_record|${!recs.recording()}"
                out += "REC|player|${recPlayer.state}|why|${recPlayer.why.ifEmpty { "-" }}|open|$recOpen|playing|${recPlayer.playing}|pos_ms|${recPlayer.positionMs()}|len_s|${recPlayer.lengthS}|frames|${recPlayer.frames}|voice|${recPlayer.voiceFrames}|ended|${recPlayer.ended.ifEmpty { "-" }}|records|${recPlayer.records}|thumbs_tried|${recTried.size}|none|${recNoThumb.size}"
                for (it in recs.items.take(10)) out += "REC|item|${it.id}|${it.sec}|${it.station.ifEmpty { "-" }}|${it.kb}|${it.flags.ifEmpty { "-" }}|thumb|${calls.hasRecThumb(it.id)}"
            }
            line.startsWith("RECLINE|") -> { recLine(line.substring(8)); out += "OK" }   // test: as if LANcap sent it
            line.startsWith("CCTVLINE|") -> { cctvLine(line.substring(9)); out += "OK" }   // test: CCTVLINE|CCTV|S|0100
            line == "CCTV" -> out += "CCTV|live|${cctvLive ?: "-"}|ch|$cctvCh|asked|${recPlayer.cctvAsked}|showing|${recPlayer.cctvCh}|frames|${recPlayer.cctvFrames}|bad|${recPlayer.cctvBad}|ended|${recPlayer.cctvEnded.ifEmpty { "-" }}|player|${recPlayer.state}"
            line == "UPDATE" || line == "UPDATE|PRESS" -> {   // the app's update; PRESS: the settings button
                val u = updates
                if (line == "UPDATE|PRESS") pressUpdate()
                out += if (u == null) "UPDATE|off" else "UPDATE|${u.link.state}|installed|${u.link.current}|offer|${u.link.offer?.version ?: 0}|told|${u.link.told}|size|${u.link.offer?.size ?: 0}|percent|${u.link.percent}|why|${u.link.why.ifEmpty { "-" }}|installing|${u.installing}|heard|${u.link.heard}|heard_ms|${if (u.link.heardAt == 0L) -1 else nowMs() - u.link.heardAt}|lancap_ms|${nowMs() - lancapStatus.lastAt}|text|${u.text(lancapStatus.connected)}"
            }
            line == "UPDATE|SHOW" -> { updates?.asking(); updates?.resumed(); out += "OK" }   // test: the panel shown while Android installs
            line == "UPDATE|HIDE" -> { updates?.installEnded(""); out += "OK" }
            line.startsWith("CALLDROP|") -> {   // test cleanup: drop the visit entries of station <s> (CALLDROP|<station>)
                val st = line.substring(9)
                val gone = calls.entries.filter { !it.car && st.isNotEmpty() && it.station == st }
                gone.forEach { calls.remove(it) }; dirty = true
                out += "CALLDROP|${gone.size}"
            }
            line.startsWith("RECOPEN|") -> { line.substring(8).toLongOrNull()?.let { go(Page.CALLS); openRec(it) }; out += "OK" }
            line == "ELOG" -> out += "ELOG|state|${elogState.ifEmpty { "-" }}|samples|${elog.samples.size}|newest|${elog.newest()}|days|${elog.days.size}|supported|${elogSupported()}"
            line == "STATE" -> out += "STATE|page|$page|demo|$demo|elev|${elev.floor}|dir|${elev.dir}|calling|${elev.calling}|pending|${elev.pending}|ring|$activeRing|weather|${weatherSvc.state}|place|$skyPlace|wallpad_addr|$wallpadAddr|lancap_rssi|$lancapRssi|bridge|${usbBridge()}|lancap|$lancapLive|dimmed|$dimmed|wakes|$wakeTouches|ghosts|$ghostTouches|ring_station|${ringStation.ifEmpty { "-" }}|video|${video.state}|frames|${video.frames}|photo|$ringPhoto|calls|${callEntries().size}|ringtone|$ringing|talk|$talk|hangup_s|${hangupSecondsLeft()}|talk_error|${talkError.ifEmpty { "-" }}|wifi_lock|$wifiAwake|elev_age_s|${if (elev.snapshot) (nowMs() - elev.changedAt) / 1000 else -1}|goals|${(0 until EnergyItems.COUNT).joinToString(",") { config.energyGoal(it).toString() }}|share_pending|${pendingShare ?: "-"}"
            line.startsWith("LANCAPHOST|") -> {   // test only: LANcap at host:port (a fake one over adb reverse), empty = beacons
                val v = line.substring(11).trim().split(':')
                lancap.testPeer = if (v.size == 2 && v[1].toIntOrNull() in 1..65535) v[0] to v[1].toInt() else null
                out += "LANCAPHOST|${lancap.testPeer?.let { "${it.first}:${it.second}" } ?: "beacon"}"
            }
            // debug: the Wi-Fi setup form without typing: WIFISETUP (state), WIFISETUP|open|ssid|psk|submit|close|forget|<value>
            line == "WIFISETUP" -> out += wifi.state()
            line.startsWith("WIFILOCK") -> {   // debug: WIFILOCK|on/off/auto (measuring), WIFILOCK = state
                line.substringAfter('|', "").takeIf { it in setOf("on", "off", "auto") }?.let { wifiLockMode = it }
                out += "WIFILOCK|mode|$wifiLockMode|held|$wifiAwake"
            }
            line.startsWith("WIFISETUP|") -> {
                val f = line.split('|')
                val value = line.substringAfter('|').substringAfter('|', "")   // the rest, '|' included
                when (f[1]) {
                    "open" -> wifi.begin()
                    "ssid" -> wifi.ssid = value
                    "psk" -> wifi.psk = value
                    "submit" -> wifi.submit(lancap.status().connected)
                    "close" -> wifi.close()
                    "forget" -> config.lancapSsid = ""   // the remembered home Wi-Fi name (test data)
                }
                out += wifi.state()
            }
            line.startsWith("VIDEOHOST|") -> { videoHost = line.substring(10).trim(); out += "VIDEOHOST|${videoHost.ifEmpty { "lancap" }}" }
            line == "CALLS" -> {
                for (e in callEntries().take(8)) out += "CALLS|" + CallFormat.line(e).replace('\t', '|')
                out += "CALLS|video|${video.state}|records|${video.records}|rejected|${video.rejected}|end|${video.endReason.ifEmpty { "-" }}"
                out += "CALLS|decoder|${video.decoderKind}|forced_app|${VideoLink.forceAppDecoder}|codecs|${NativeCodecs.loaded}|no_picture|${video.noPicture}" +
                    "|voice_in|${video.voiceIn}|voice_out|${video.voiceOut}|mic|${video.mic}|clip|${video.clipState}|encoder|${video.clipEncoder}" +
                    "|clip_bytes|${video.clip?.length() ?: 0}"
            }
            // debug: VIDEOSOFT|1 decodes pictures with the app's H.263 decoder even where the tablet has one (next call)
            line.startsWith("VIDEOSOFT|") -> { VideoLink.forceAppDecoder = line.substring(10).trim() == "1"; out += "VIDEOSOFT|${if (VideoLink.forceAppDecoder) 1 else 0}" }
            line.startsWith("PAGE|") -> Page.entries.firstOrNull { it.name == line.substring(5) }?.let { go(it); out += "OK" }
            line.startsWith("CONFIG|") -> out += configLine(line)
            else -> bridgeLine(line, false)
        }
        publish()
        return out
    }
    // CONFIG|setup|<hex>, CONFIG|dim|<percent>, CONFIG|ew11|<host>|<port>, CONFIG|lancap|<64 hex>|<beacon port>, CONFIG|place|<name>|<lat>|<lon>, CONFIG|show
    private fun configLine(line: String): String {
        val p = line.split('|')
        when (p.getOrNull(1)) {
            "ew11" -> { config.ew11Host = p.getOrElse(2) { "" }; config.ew11Port = p.getOrNull(3)?.toIntOrNull() ?: 8899 }
            "lancap" -> { config.lancapKey = p.getOrElse(2) { "" }; config.beaconPort = p.getOrNull(3)?.toIntOrNull() ?: 8892 }
            "place" -> { config.setConfiguredPlace(p.getOrElse(2) { "" }, p.getOrNull(3)?.toDoubleOrNull() ?: 0.0, p.getOrNull(4)?.toDoubleOrNull() ?: 0.0); weatherSvc.useConfigured() }
            "setup" -> {   // not taken while WifiSetup is off. CONFIG|setup|<hex of LANcap's SETUP_PSK> (hex: the password may hold '|'), empty = none
                if (!WifiSetup.ENABLED) return "ERROR|off"
                val v = LancapLink.fromHex(p.getOrElse(2) { "" })?.toString(Charsets.US_ASCII) ?: return "ERROR|config"
                config.setupPsk = v; return "OK"
            }
            "dim" -> { config.dimLevel = p.getOrNull(2)?.toIntOrNull() ?: 0; if (dimmed) host.setBrightness(config.dimLevel); return "OK" }
            "show" -> return "CONFIG|ew11|${if (config.ew11Host.isEmpty()) "none" else "set"}|${config.ew11Port}|lancap_key|${if (config.lancapKey.length == 64) "set" else "none"}|beacon|${config.beaconPort}|dim|${config.dimLevel}"
            else -> return "ERROR|config"
        }
        applyConfig()
        return "OK"
    }
}
