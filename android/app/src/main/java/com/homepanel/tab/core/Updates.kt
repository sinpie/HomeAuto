package com.homepanel.tab.core

import com.homepanel.tab.link.AppUpdate
import com.homepanel.tab.link.VideoLink
import com.homepanel.tab.link.nowMs
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

// The app's own update as the settings page shows it (AppUpdate does the fetching, the activity the installing). LANcap
// tells by itself what it has; a newer build is fetched by itself while nothing else needs LANcap's one video link (a
// call, a recording, the CCTV). Installing waits for the user's press: Android asks on the screen each time, and while
// that question covers the app no call would ring. The same words as on the P4 panel (user request 2026-12-12: one
// version and the same functions on both). Main thread only, like PanelController.
class Updates(val link: AppUpdate, val installed: String, private val installedAt: Long, private val install: (File, Long) -> Unit, private val changed: () -> Unit) {
    companion object {
        const val RETRY_MS = 30_000L           // after a busy LANcap, a call or a broken link
        const val INSTALL_MS = 180_000L        // no answer from Android with the app in front: the panel goes
        const val GIVE_UP_MS = 600_000L        // after an answer that asking again at once would not change
        fun whyText(why: String) = when (why) {
            "call" -> "통화가 와서 멈춤"; "page" -> "녹화·CCTV를 보는 동안 멈춤"; "user", "stop" -> "받다가 멈춤"; "gone", "range" -> "LANcap의 파일이 바뀜"
            "busy" -> "LANcap이 바쁨"; "off" -> "LANcap의 저장 공간을 쓸 수 없음"; "silent" -> "LANcap이 답하지 않음"
            "hash" -> "받은 파일이 손상됨"; "space" -> "저장 공간이 부족함"; "apk" -> "이 앱의 설치 파일이 아님"
            "away" -> "앱이 가려져 멈춤"; "refused", "not LANcap", "hello" -> "LANcap 인증 실패"; else -> "LANcap과 연결이 끊김"
        }
        /** How long after a stop for this reason the download starts by itself again; null: only when the user presses. */
        fun retryAfter(why: String): Long? = when (why) {
            "user", "space", "apk" -> null
            "page" -> 0L
            "gone", "range", "off", "hash", "silent", "refused", "not LANcap", "hello" -> GIVE_UP_MS
            else -> RETRY_MS
        }
        // Build and install times are shown in Korean time whatever the tablet's time zone (the P4's build mark is KST too).
        // The versionCode itself has no zone: minutes since 1970 UTC.
        private val KST = java.util.TimeZone.getTimeZone("Asia/Seoul")
        private fun kst(pattern: String, ms: Long) = SimpleDateFormat(pattern, Locale.KOREA).apply { timeZone = KST }.format(Date(ms))
        /** The build time from a versionCode (minutes since 1970, build.gradle.kts), in KST. */
        fun buildText(code: Long): String = kst("yyyy.MM.dd HH:mm", code * 60_000)
        /** The install time, in KST. */
        fun installText(ms: Long): String = kst("M월 d일 HH:mm", ms)
    }
    private var wanted = false                 // install as soon as the file is there (the user pressed the button)
    private var stoppedAt = 0L                 // when the last download ended without a file
    // From the press to Android's answer: handing the file over, Android's question on the screen, and the install itself.
    // A panel over the app says so (Android 10 shows nothing of its own meanwhile). At the end Android ends this
    // process and starts the new version: about 10 s with the tablet's home screen, which nothing of ours can cover.
    enum class Phase { NONE, PREPARING, ASKING, INSTALLING }
    var phase = Phase.NONE; private set
    private var phaseAt = 0L
    private var dots = 0L
    val installing get() = phase != Phase.NONE
    private fun enter(p: Phase) { phase = p; phaseAt = nowMs(); changed() }
    // What Android said to the last try: shown only while nothing has changed since (another file, another state)
    private var messageAt: Pair<AppUpdate.Offer?, AppUpdate.State>? = null
    var message = ""
        get() = if (messageAt == link.offer to link.state) field else ""
        private set(v) { field = v; messageAt = link.offer to link.state }

    /** free: no call and nothing else that must not be disturbed. linkFree: nobody looks at recordings or the CCTV. */
    fun tick(host: String?, key: String, free: Boolean, linkFree: Boolean) {
        if (installing) {
            if (phase != Phase.ASKING && nowMs() - phaseAt > INSTALL_MS) return installEnded("설치가 끝났는지 알 수 없습니다 · 눌러서 다시 설치")
            val d = (nowMs() - phaseAt) / 500; if (d != dots) { dots = d; changed() }
        }
        if (!free && link.busy()) link.stop("call")
        if (link.busy()) { stoppedAt = 0L; return }
        if (link.state == AppUpdate.State.FAILED && stoppedAt == 0L) stoppedAt = nowMs()
        if (wanted && link.state == AppUpdate.State.READY && free) { wanted = false; startInstall() }
        if (host == null || !free || !linkFree || installing || !link.newer()) return
        val again = when (link.state) {
            AppUpdate.State.IDLE -> true
            AppUpdate.State.FAILED -> retryAfter(link.why)?.let { nowMs() - stoppedAt >= it } ?: false
            else -> false
        }
        if (again) { stoppedAt = 0L; link.download(host, VideoLink.PORT, key) }
    }
    private fun startInstall() {
        val f = link.file() ?: return link.refuse("apk")
        message = ""; enter(Phase.PREPARING)
        install(f, link.offer!!.version)
    }
    /** Android asks the user now (its window covers the app). */
    fun asking() = enter(Phase.ASKING)
    /** The app is in front again: the question was answered. A refusal is told at once (installEnded). */
    fun resumed() { if (phase == Phase.ASKING || phase == Phase.INSTALLING) enter(Phase.INSTALLING) }
    /** Android's answer when nothing was installed: what to show. */
    fun installEnded(text: String) { phase = Phase.NONE; message = text; changed() }
    fun refused() { phase = Phase.NONE; link.refuse("apk") }
    /** The panel's moving dots: which of three is lit. */
    fun dot() = (dots % 3).toInt()

    fun press(host: String?, key: String, free: Boolean) {
        if (!link.newer() || installing) return
        message = ""
        when (link.state) {
            AppUpdate.State.DOWNLOADING -> { wanted = false; link.stop("user") }
            AppUpdate.State.READY -> if (free) startInstall()
            else -> if (host == null) message = "LANcap에 연결되면 받을 수 있습니다"
                else if (free) { wanted = true; link.download(host, VideoLink.PORT, key) }
        }
        changed()
    }
    /** The button's label; empty: nothing to do. */
    fun button(): String = if (!link.newer()) "" else when (link.state) {
        AppUpdate.State.DOWNLOADING -> "중지"
        AppUpdate.State.READY -> "설치"
        else -> "받기"
    }
    /** LANcap said what it has, and it is not newer than this one. */
    fun latest(connected: Boolean) = connected && link.told && !link.newer()
    fun text(connected: Boolean): String {
        if (installing) return if (phase == Phase.INSTALLING) "설치하는 중" else "설치 준비 중"
        if (message.isNotEmpty()) return message
        val o = link.offer
        if (o == null || !link.newer()) return if (!latest(connected)) "업데이트 확인 불가"
            else "최신 버전 · " + installText(installedAt) + "에 설치됨"
        // the same version built again: its build time tells them apart
        val name = if (o.name.isEmpty() || o.name == installed) "${o.name} (빌드 ${buildText(o.version)})".trim() else o.name
        return when (link.state) {
            AppUpdate.State.DOWNLOADING -> "새 버전 $name 받는 중 ${link.percent}%"
            AppUpdate.State.READY -> "새 버전 $name 준비됨 · 눌러서 설치"
            AppUpdate.State.FAILED -> if (link.why == "page" || link.why == "call" || link.why == "user") "새 버전 $name · ${whyText(link.why)}" else "업데이트 실패 · ${whyText(link.why)}"
            AppUpdate.State.IDLE -> "새 버전 $name 있음"
        }
    }
}
