package com.homepanel.tab.core

import com.homepanel.tab.link.LancapLink
import com.homepanel.tab.link.nowMs

// Giving LANcap a Wi-Fi profile (LANcap/ebyte/WIFI_SETUP.md section 2.1). Two ways:
//  - LANcap is connected (home Wi-Fi): the profile goes over the live link (e.g. before the router's password changes).
//  - LANcap is not: after 3 minutes without home Wi-Fi it opens its setup network "lancap-wifi-setup" (WPA2, fixed
//    address 10.77.0.1). The tablet joins it for the app alone (Android asks the user once), links to 10.77.0.1:8891 with
//    the usual key, sends the profile, then lets the network go: Android goes back to its saved home Wi-Fi.
// WIFI|OK only means "saved, switching": success is LANcap's own WIFI|MODE|sta|<ssid> seen again from the home network.
// The tablet cannot read its saved Wi-Fi password (Android), so the user types it; the name is filled in from what
// LANcap last reported.
// Switched off (ENABLED, user request 2026-12-13): LANcap no longer opens its setup network. Nothing leads here: no row in
// the settings, begin() does nothing, LANcap's MODE/OK/ERR/LAST lines are dropped.
class WifiSetup(private val lancap: LancapLink, private val host: PanelHost, private val config: Config,
                private val notice: (String) -> Unit, private val changed: () -> Unit) {
    enum class Step { IDLE, EDIT, JOINING, LINKING, SENDING, CHECKING, DONE, FAILED }
    data class Seen(val ssid: String, val rssi: Int)
    companion object {
        const val ENABLED = false
        const val SETUP_SSID = "lancap-wifi-setup"
        const val SETUP_HOST = "10.77.0.1"
        const val SETUP_PORT = 8891
        const val JOIN_MS = 75_000L      // then the form unregisters the request, which closes the system dialog
        const val LINK_MS = 25_000L
        const val REPLY_MS = 10_000L
        const val CHECK_MS = 150_000L    // LANcap tries the new profile for 60 s, then the tablet must find it again
        const val MODE_SSID_BYTES = 23   // WIFI|MODE ssid is cut to this many bytes (63-byte lines)

        /** WIFI|... lines other than the plain signal (WIFI|<dBm>): MODE, OK, ERR, LAST. null = not one of these. */
        fun parse(l: String): List<String>? {
            if (!l.startsWith("WIFI|")) return null
            val f = l.substring(5).split('|')
            return if (f[0] in setOf("MODE", "OK", "ERR", "LAST")) f else null
        }
        fun ssidOf(hex: String): String? = LancapLink.fromHex(hex)?.let { b ->
            if (b.isEmpty() || b.size > 32) null else String(b, Charsets.UTF_8)
        }
        /** The ssid LANcap reports (maybe cut to 23 bytes) is the one given. */
        fun sameSsid(reported: ByteArray, given: String): Boolean {
            val g = given.toByteArray(Charsets.UTF_8)
            return if (reported.size >= MODE_SSID_BYTES) g.size >= reported.size && g.copyOf(reported.size).contentEquals(reported)
                   else g.contentEquals(reported)
        }
        /** Scan results as a pick list: one row per name (the strongest signal of its access points), strongest
         *  first; hidden networks, names LANcap cannot take (over 32 bytes) and LANcap's own setup network left out. */
        fun uniqueNetworks(raw: List<Pair<String, Int>>): List<Seen> =
            raw.filter { it.first.isNotBlank() && it.first != SETUP_SSID && it.first.toByteArray(Charsets.UTF_8).size <= 32 }
                .groupBy { it.first }.map { (name, aps) -> Seen(name, aps.maxOf { it.second }) }
                .sortedWith(compareByDescending<Seen> { it.rssi }.thenBy { it.ssid })
        fun failText(reason: String) = when (reason) {
            "wrong_key" -> "비밀번호가 틀렸습니다"
            "not_found" -> "그 이름의 Wi-Fi를 찾지 못했습니다"
            "no_dhcp" -> "Wi-Fi에 붙었지만 주소를 받지 못했습니다"
            "timeout" -> "정해진 시간 안에 연결하지 못했습니다"
            else -> "연결 실패 ($reason)"
        }
        /** WIFI|ERR|<reason> (LANcap refused the profile). */
        fun errText(reason: String) = when (reason) {
            "busy" -> "방금 다른 설정을 받았습니다 · 10초 뒤 다시 보내 주세요"
            "nowifi" -> "LANcap의 Wi-Fi 장치를 쓸 수 없습니다"
            "ssid" -> "LANcap이 Wi-Fi 이름을 받지 않았습니다"
            "psk" -> "LANcap이 비밀번호 형식을 받지 않았습니다"
            "length", "nobegin" -> "전송이 중간에 끊겼습니다 · 다시 보내 주세요"
            else -> "LANcap이 거절했습니다 ($reason)"
        }
    }

    var step = Step.IDLE; private set
    var ssid = ""             // the fields (EDIT)
    var psk = ""
    var showPsk = false
    var message = ""; private set
    var messageBad = false; private set
    var lancapMode = ""; private set      // "sta" / "setup" / "" (not told)
    var lastFail = ""; private set        // LANcap's reason for the last failed profile (WIFI|LAST|fail|..)
    private var viaSetup = false          // sent over the setup network (else over the home link)
    private var stepAt = 0L
    private var sentSsid = ""

    // the name pick list (nearby Wi-Fi)
    var listOpen = false; private set
    var networks: List<Seen> = emptyList(); private set
    var listNote = ""; private set
    var listScroll = 0f                   // design px the pick list is scrolled down
    fun openList() { if (step != Step.EDIT) return; listOpen = true; listScroll = 0f; listNote = "주변 Wi-Fi를 찾는 중"; changed(); host.scanWifi() }
    fun closeList() { if (listOpen) { listOpen = false; changed() } }
    fun pick(name: String) { ssid = name; listOpen = false; changed() }
    /** From the activity: scan results (ssid, dBm), or null with the reason they cannot be shown. */
    fun scanned(raw: List<Pair<String, Int>>?, why: String) {
        if (!listOpen) return
        if (raw == null) { listNote = why; changed(); return }
        val found = uniqueNetworks(raw)
        if (found.isNotEmpty() || networks.isEmpty()) networks = found
        listNote = if (networks.isEmpty()) "찾은 Wi-Fi가 없습니다 · 직접 입력해 주세요" else ""
        changed()
    }
    private var hidden = false            // closed while CHECKING: the result comes as a notice
    val open get() = step != Step.IDLE && !hidden
    val busy get() = step == Step.JOINING || step == Step.LINKING || step == Step.SENDING

    private fun go(s: Step, text: String, bad: Boolean = false) {
        step = s; stepAt = nowMs(); message = text; messageBad = bad
        if (hidden && (s == Step.DONE || s == Step.FAILED)) { hidden = false; step = Step.IDLE; notice(text) }
        changed()
    }
    fun hide() { if (step == Step.CHECKING) { hidden = true; changed() } }

    fun begin() {
        if (!ENABLED) return
        if (hidden) { hidden = false; changed(); return }   // still checking: show it again
        if (busy || step == Step.CHECKING) return
        ssid = config.lancapSsid; psk = ""; showPsk = false; listOpen = false
        go(Step.EDIT, if (lastFail.isNotEmpty()) "지난 시도: ${failText(lastFail)}" else "LANcap이 붙을 집 Wi-Fi를 넣어 주세요", lastFail.isNotEmpty())
    }
    fun edit() { if (step == Step.DONE || step == Step.FAILED) { psk = ""; go(Step.EDIT, "") } }
    fun close() {
        if (viaSetup && step != Step.IDLE) leave()
        hidden = false; listOpen = false; step = Step.IDLE; psk = ""; message = ""; changed()
    }

    fun submit(lancapConnected: Boolean) {
        if (step != Step.EDIT) return
        listOpen = false
        val name = ssid.trim()
        LancapLink.wifiProfileError(name, psk)?.let { go(Step.EDIT, it, true); return }
        ssid = name; sentSsid = name; lastFail = ""
        if (lancapConnected && lancapMode != "setup") {   // over the home link
            viaSetup = false
            if (!send()) go(Step.FAILED, "LANcap에 보내지 못했습니다", true)
            return
        }
        val setupPsk = config.setupPsk
        if (setupPsk.isEmpty()) { go(Step.FAILED, "설정 망 비밀번호가 탭에 없습니다 (android_panel.py config)", true); return }
        viaSetup = true
        go(Step.JOINING, "설정 망에 연결하는 중 · 확인 창에서 '연결' (못 찾으면 'Try again')")
        host.joinSetupWifi(SETUP_SSID, setupPsk)
    }
    private fun send(): Boolean {
        val cmds = LancapLink.wifiCommands(sentSsid, psk) ?: return false
        if (!lancap.sendAll(cmds)) return false
        go(Step.SENDING, "LANcap에 보내는 중")
        return true
    }
    private fun leave() {
        lancap.route = null
        host.leaveSetupWifi()
    }

    /** From the activity (main thread): the setup network is ready (route), or could not be joined (null). */
    fun setupNetwork(route: LancapLink.Route?) {
        if (step != Step.JOINING) { if (route != null) host.leaveSetupWifi(); return }
        if (route == null) { leave(); go(Step.FAILED, "$SETUP_SSID 망을 찾지 못했거나 연결이 거절되었습니다", true); return }
        lancap.route = route
        go(Step.LINKING, "LANcap에 연결하는 중")
    }
    fun setupNetworkLost() {
        if (!viaSetup) return
        if (step == Step.JOINING || step == Step.LINKING || step == Step.SENDING) { leave(); go(Step.FAILED, "설정 망 연결이 끊겼습니다", true) }
    }

    /** A WIFI|MODE/OK/ERR/LAST line from LANcap. */
    fun line(f: List<String>) {
        if (!ENABLED) return
        when (f[0]) {
            "MODE" -> {
                lancapMode = f.getOrElse(1) { "" }
                val raw = f.getOrNull(2)?.let { LancapLink.fromHex(it) }
                if (raw != null && raw.isNotEmpty() && raw.size <= 32) {
                    // a full name (shorter than the cut) is kept to fill in the field next time
                    if (raw.size < MODE_SSID_BYTES) config.lancapSsid = String(raw, Charsets.UTF_8)
                    else if (!sameSsid(raw, config.lancapSsid)) config.lancapSsid = ""   // cut, and not the one kept
                    if (step == Step.CHECKING && lancapMode == "sta" && sameSsid(raw, sentSsid)) {
                        config.lancapSsid = sentSsid
                        go(Step.DONE, "LANcap이 '$sentSsid'에 연결되었습니다")
                    }
                }
                changed()
            }
            "OK" -> if (step == Step.SENDING) {
                psk = ""
                if (viaSetup) leave()
                go(Step.CHECKING, "저장됨 · LANcap이 '$sentSsid'에 연결하는지 확인하는 중 (최대 2분)")
            }
            "ERR" -> if (step == Step.SENDING) {
                if (viaSetup) leave()
                go(Step.FAILED, errText(f.getOrElse(1) { "?" }), true)
            }
            "LAST" -> if (f.getOrNull(1) == "fail") {
                lastFail = f.getOrElse(2) { "?" }
                if (step == Step.EDIT || step == Step.LINKING) { message = "지난 시도: ${failText(lastFail)}"; messageBad = true }
                changed()
            }
        }
    }

    /** Every 250 ms (main thread). */
    fun tick(lancapPeer: String?) {
        val age = nowMs() - stepAt
        when (step) {
            Step.JOINING -> if (age > JOIN_MS) { leave(); go(Step.FAILED, "$SETUP_SSID 망에 연결하지 못했습니다", true) }
            Step.LINKING -> when {
                lancapPeer == SETUP_HOST -> if (!send()) { leave(); go(Step.FAILED, "LANcap에 보내지 못했습니다", true) }
                age > LINK_MS -> { leave(); go(Step.FAILED, "설정 망에서 LANcap에 연결하지 못했습니다 (키 확인)", true) }
            }
            Step.SENDING -> if (age > REPLY_MS) { if (viaSetup) leave(); go(Step.FAILED, "LANcap의 답이 없습니다", true) }
            Step.CHECKING -> if (age > CHECK_MS) go(Step.FAILED,
                if (lastFail.isNotEmpty()) "연결 실패: ${failText(lastFail)}" else "LANcap이 '$sentSsid'에 연결된 것을 확인하지 못했습니다 · 비밀번호를 확인해 주세요", true)
            else -> {}
        }
    }
    fun state() = "WIFISETUP|step|$step|mode|${lancapMode.ifEmpty { "-" }}|last_fail|${lastFail.ifEmpty { "-" }}|setup_psk|${if (config.setupPsk.isEmpty()) "none" else "set"}|msg|${message.ifEmpty { "-" }}"
}
