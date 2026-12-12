package com.homepanel.tab.link

import java.io.InputStream
import java.io.OutputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException

// Link to the wallpad RS485 bus through an EW11 (RS485 -> TCP server). Port of HomePanel/wallpad_link.cpp:
// it listens all the time and sends only the device commands built by the functions at the bottom
// (published Samsung SDS formats), one at a time, in a free bus slot, retried until the device answers.
//
// Samsung SDS wallpad packets (as observed on this home's bus, 9600 8E1):
//   a packet starts with a byte >= 0x80; the last byte is the XOR of the preceding bytes with bit 7 cleared.
//   heating status reply: B0 7C <group> <on 0/1> <set C> <current C> FF <chk>
// The socket is only written by the command sender (sendLoop): nothing else may write to the bus.

const val HEAT_ZONES = 8
const val LIGHT_GROUPS = 8
const val OUTLETS = 8
const val COMMAND_QUEUE = 8

/** Monotonic ms, also counting deep sleep (nanoTime stands still there, so ages would come out too young). The PC's unit
 *  tests have no Android clock (0): nanoTime. */
fun nowMs(): Long = android.os.SystemClock.elapsedRealtime().let { if (it > 0L) it else System.nanoTime() / 1_000_000 }

enum class LinkState { NOT_CONFIGURED, NO_NETWORK, NO_IP, CONNECTING, CONNECTED }

data class HeatZone(val seen: Boolean = false, val on: Boolean = false, val set: Int = 0, val current: Int = 0, val at: Long = 0)
// Gas valve controller. Its AB 41 reply (B0 41 01) did not change when the valve was opened by hand on this
// home's bus, so the valve position is unknown; only a confirmed close command (B0 78) is recorded.
data class GasState(val seen: Boolean = false, val at: Long = 0, val closedAt: Long = 0)
data class LightGroup(val seen: Boolean = false, val count: Int = 0, val bits: Int = 0, val at: Long = 0)
data class OutletState(val seen: Boolean = false, val mode: Int = 0, val watts: Int = 0, val at: Long = 0)
data class VentState(val seen: Boolean = false, val on: Boolean = false, val speed: Int = 0, val automatic: Boolean = false, val at: Long = 0)
data class EnergyState(val seen: Boolean = false, val value: Long = 0, val at: Long = 0)
enum class IntercomPhase { IDLE, RINGING, CALL, BUSY }
data class IntercomState(val seen: Boolean = false, val phase: IntercomPhase = IntercomPhase.IDLE, val ringDoor: Int = 0,
                         val at: Long = 0, val seenAt: Long = 0)
// Entrance switch (AD old / CC new). -1 unknown, 0/1 as named.
data class EntranceState(val seen: Boolean = false, val gasClosed: Int = -1, val away: Int = -1, val lightsAllOff: Int = -1, val at: Long = 0)
// Wallpad clock pushed to the new entrance switch: CC 01 16 YY MM DD HH NN SS ..
data class WallClock(val valid: Boolean = false, val year: Int = 0, val month: Int = 0, val day: Int = 0,
                     val hour: Int = 0, val minute: Int = 0, val second: Int = 0, val at: Long = 0)

enum class CommandState { IDLE, SENDING, DONE, FAILED }
enum class CommandKind { NONE, GAS_CLOSE, HEAT_POWER, HEAT_SET, LIGHT, OUTLET, VENT }
// value: what was asked (on/off, set temperature, vent code). Vent commands use target 0.
data class CommandStatus(val state: CommandState = CommandState.IDLE, val kind: CommandKind = CommandKind.NONE,
                         val target: Int = 0, val attempts: Int = 0, val at: Long = 0, val value: Int = 0,
                         val reason: String = "")   // why it failed: LANcap's word (RS|R|..|fail|<reason>), or ours in the same words:
                                                    // "link" (path lost or changed), "busy" (no free bus slot), "noreply", "timeout" (no RS|R)
data class QueuedCommand(val kind: CommandKind, val target: Int, val value: Int)

data class WallpadSnapshot(
    val state: LinkState = LinkState.NOT_CONFIGURED,
    val rssi: Int = 0,                 // WiFi signal (dBm), 0 when unknown
    val ip: String = "",               // our address
    val packets: Long = 0,             // checksum-valid packets
    val badBytes: Long = 0,            // bytes that did not form a valid packet
    val lastPacketAt: Long = 0,
    val zones: List<HeatZone> = List(HEAT_ZONES) { HeatZone() },
    val gas: GasState = GasState(),
    val lights: List<LightGroup> = List(LIGHT_GROUPS) { LightGroup() },
    val outlets: List<OutletState> = List(OUTLETS) { OutletState() },
    val vent: VentState = VentState(),
    val energy: List<EnergyState> = List(3) { EnergyState() },   // 0 electricity (W), 1 gas, 2 water
    val doorbells: Long = 0, val lastDoorbell: Int = 0,          // An 31 = home door (1), An 32 = common door (2)
    val doorOpens: Long = 0, val lastDoorOpen: Int = 0,
    val intercom: IntercomState = IntercomState(),
    val entrance: EntranceState = EntranceState(),
    val command: CommandStatus = CommandStatus(),
    val queue: List<QueuedCommand> = emptyList(),               // waiting to be sent, oldest first
    val elevatorCalls: Long = 0, val elevatorArrivals: Long = 0,
    val clock: WallClock = WallClock(),
    val rs: Boolean = false,           // LANcap offers the bus (CAPS has rs)
    val rsLive: Boolean = false,       // and it is the path in use (RS|.. lines); otherwise the EW11, if one is set
    val rsState: String = "",          // LANcap's RS|S state: up, quiet, down, off; "" not told yet
    val rsTx: Boolean = false,         // LANcap sends commands (RSBUS_TX)
)

/** Network facts the link needs from Android (ConnectivityManager / WifiManager). */
interface NetworkInfo {
    fun up(): Boolean          // a LAN network (WiFi or Ethernet) is connected
    fun localIp(): String?     // our IPv4 address on it, null if none yet
    fun rssi(): Int            // WiFi signal dBm, 0 when unknown or Ethernet
}

class WallpadLink(private val net: NetworkInfo) {
    companion object {
        const val SILENT_RECONNECT_MS = 30000L   // the bus talks every ~0.8 s; silence = dead TCP
        const val ZONE_STALE_MS = 15000L         // drop heating values not refreshed for this long
        const val DEVICE_STALE_MS = 30000L       // other devices
        const val DOORBELL_REPEAT_MS = 15000L    // the same ring is repeated to every intercom header
        const val RSSI_PERIOD_MS = 5000L
        const val CMD_MAX_ATTEMPTS = 5
        const val CMD_REPLY_MS = 1500L
        const val CMD_TOTAL_MS = 15000L          // no free bus slot or no reply: give up
        // Pacing per device: no device gets commands back to back or without limit (toggle loops).
        const val CMD_SPACING_MS = 1000L
        const val CMD_WINDOW_MS = 60000L
        const val CMD_PER_WINDOW = 8
        const val RS_SILENT_MS = 45000L          // no RS|S (every 30 s) or RS|P for this long: back to the EW11
        const val RS_RESULT_MS = 20000L          // LANcap answers a command within 15 s; after this it is lost
        private val LENGTHS = intArrayOf(4, 5, 8, 6, 7, 9, 10)
    }

    private val lock = Object()
    private var shared = WallpadSnapshot()
    @Volatile private var host = ""
    @Volatile private var port = 8899
    @Volatile private var configGen = 0
    private var thread: Thread? = null

    // Parser state (link thread only).
    private val buf = IntArray(64)
    private var len = 0
    private var queryHead = 0; private var queryCmd = 0; private var queryArg = 0
    private val lastRingAt = LongArray(3)

    // Command sender state (under lock).
    private class QueuedPacket(val bytes: IntArray, val reply1: Int, val reply2: Int, val group: Int)
    private val queuedPackets = ArrayList<QueuedPacket>()
    private var cmdPacket = IntArray(0)
    private var expectReply1 = 0; private var expectReply2 = 0; private var expectGroup = 0xFF   // 0xFF: any group
    @Volatile private var cmdRequested = false
    private var cmdSentAt = 0L
    private var justSent = false   // our packet went out and no wallpad packet followed yet: the next reply is ours
    private var sendSlot = false   // the wallpad just polled a device that does not answer: the bus is free
    private class Pace(val kind: CommandKind, val target: Int, var lastAt: Long = 0, var windowAt: Long = 0, var count: Int = 0)
    private val paces = ArrayList<Pace>()

    // The bus through LANcap (WALLPAD_PROXY.md 7.4). While it is live (LANcap says the bus is up or quiet) the EW11
    // socket stays closed: packets arrive as RS|P pairs and a command goes out as one RS|C line (LANcap finds the bus
    // slot and retries), answered by RS|R. When LANcap's port is down or off, or it says nothing for 45 s, the EW11
    // path is used again (if an address is set). Never both: two senders could meet in the same bus slot.
    @Volatile private var rs = false       // LANcap offers it
    @Volatile private var rsLive = false   // and it is the path in use
    private var rsLastAt = 0L      // the last RS|S or RS|P (under lock)
    private var rsUp = false       // LANcap link up with the rs feature (under lock)
    private var rsId = 0           // id of the command sent last (under lock)
    /** Sends one line to LANcap (LancapLink.send); set once before use. Must not block. */
    @Volatile var rsSend: ((String) -> Boolean)? = null

    /** Start (or re-target) the link. host empty: not configured. */
    fun begin(host: String, port: Int) {
        synchronized(lock) {
            this.host = host.trim(); this.port = port; configGen++
            shared = shared.copy(entrance = EntranceState())
            if (this.host.isEmpty()) shared = shared.copy(state = LinkState.NOT_CONFIGURED)
        }
        if (thread == null) thread = Thread({ linkTask() }, "wallpad").apply { isDaemon = true; priority = Thread.MAX_PRIORITY - 1; start() }
    }

    // The snapshot is immutable (every change makes a new one, lists included): handed out as it is.
    private var pktCount = 0L; private var pktAt = 0L   // under lock
    fun snapshot(): WallpadSnapshot = synchronized(lock) {
        if (shared.packets != pktCount) shared = shared.copy(packets = pktCount, lastPacketAt = pktAt)
        shared
    }
    fun target(): String = if (host.isEmpty()) "" else host

    // ---------------- parsing (package-visible for tests) ----------------
    private fun checksumOk(p: IntArray, n: Int): Boolean {
        var x = 0
        for (i in 0 until n - 1) x = x xor p[i]
        return (x and 0x7F) == p[n - 1]
    }
    private fun bcd3(p: IntArray, o: Int): Long {
        var v = 0L
        for (i in 0 until 3) v = v * 100 + (p[o + i] shr 4) * 10 + (p[o + i] and 15)
        return v
    }
    private fun isIntercom(head: Int) = head in 0xA1..0xA6

    // Wallpad -> device packet: records the query context and the events announced to intercoms and switches.
    private fun wallpadPacket(p: IntArray, n: Int, now: Long) {
        justSent = false   // the wallpad spoke after our packet: a later reply answers its query
        queryHead = p[0]; queryCmd = p[1]; queryArg = if (n > 2) p[2] else 0
        val head = p[0]; val cmd = p[1]
        sendSlot = cmd == 0x5A && head != 0xAE
        if (isIntercom(head) && n == 4) {
            var ic = shared.intercom
            when (cmd) {
                0x31, 0x32 -> {   // doorbell: 31 home door, 32 common door (repeated to every intercom)
                    val door = if (cmd == 0x31) 1 else 2
                    if (lastRingAt[door] == 0L || now - lastRingAt[door] > DOORBELL_REPEAT_MS)
                        shared = shared.copy(doorbells = shared.doorbells + 1, lastDoorbell = door)
                    lastRingAt[door] = now
                    ic = ic.copy(phase = IntercomPhase.RINGING, ringDoor = door, at = now)
                }
                0x3E -> ic = ic.copy(phase = IntercomPhase.IDLE, at = now)                                   // bell off
                0x42 -> if (ic.phase != IntercomPhase.CALL) ic = ic.copy(phase = IntercomPhase.BUSY, at = now)  // other intercom busy
                0x35, 0x36, 0x38 -> ic = ic.copy(phase = IntercomPhase.CALL, at = now)                       // video / accepted / video call
                0x3B -> shared = shared.copy(doorOpens = shared.doorOpens + 1, lastDoorOpen = if (p[2] == 0) 1 else 2)
            }
            shared = shared.copy(intercom = ic)
            return
        }
        var en = shared.entrance
        if (head == 0xAD) {   // old entrance switch
            when {
                cmd == 0x56 && n == 4 && p[2] <= 1 -> en = en.copy(gasClosed = p[2])     // gas state pushed to the switch
                cmd == 0x55 && n == 4 -> en = en.copy(gasClosed = 1)                      // gas close confirmed
                cmd == 0x2F && n == 4 -> shared = shared.copy(elevatorCalls = shared.elevatorCalls + 1)
                cmd == 0x54 && n == 4 -> en = en.copy(lightsAllOff = if (p[2] == 0) 1 else 0)
            }
            shared = shared.copy(entrance = en)
            return
        }
        if (head == 0xCC) {   // new entrance switch
            when {
                cmd == 0x01 && n >= 10 && p[2] == 0x16 -> {   // clock push: YY MM DD HH NN SS
                    if (p[4] in 1..12 && p[5] in 1..31 && p[6] < 24 && p[7] < 60 && p[8] < 60)
                        shared = shared.copy(clock = WallClock(true, p[3], p[4], p[5], p[6], p[7], p[8], now))
                }
                cmd == 0x0B && n >= 5 && p[3] <= 1 -> en = en.copy(gasClosed = if (p[3] == 0) 1 else 0)   // CC 0B 04 YY: 00 closed
                cmd == 0x12 -> shared = shared.copy(elevatorArrivals = shared.elevatorArrivals + 1)
                cmd == 0x10 -> shared = shared.copy(elevatorCalls = shared.elevatorCalls + 1)
                cmd == 0x08 && n >= 5 && p[3] <= 1 -> en = en.copy(away = if (p[3] == 0) 1 else 0)          // 00 set, 01 released
                cmd == 0x13 || cmd == 0x02 -> en = en.copy(gasClosed = 1)
            }
            shared = shared.copy(entrance = en)
        }
    }

    // Device -> wallpad reply (B0 ..), read in the context of the preceding query.
    private fun deviceReply(p: IntArray, n: Int, now: Long) {
        sendSlot = false
        val cmd = shared.command
        // Only a reply that directly follows our own packet counts (an ordinary poll reply has the same shape
        // and must not mark the command done before it was sent).
        val ours = justSent && cmd.attempts > 0
        justSent = false
        // A late reply (another packet came between ours and it, e.g. over a slow WiFi link) still counts when its kind
        // never answers an ordinary poll and it reports exactly what we asked: heating set (B0 7F GR TG SET),
        // heating power (B0 7D GR TG ..) and gas close (B0 78). Polls answer 7C / 41, so these come only after a command.
        val late = cmd.state == CommandState.SENDING && cmd.attempts > 0 && !ours && when (cmd.kind) {
            CommandKind.HEAT_SET -> n == 8 && p[1] == 0x7F && p[2] == cmd.target && p[4] == cmd.value
            CommandKind.HEAT_POWER -> n == 8 && p[1] == 0x7D && p[2] == cmd.target && p[3] == cmd.value
            CommandKind.GAS_CLOSE -> n == 4 && p[1] == 0x78
            else -> false
        }
        if (cmd.state == CommandState.SENDING && (late || (ours && n >= 3 && (p[1] == expectReply1 || p[1] == expectReply2) &&
            (expectGroup == 0xFF || p[2] == expectGroup)))) {
            shared = shared.copy(command = cmd.copy(state = CommandState.DONE, at = now))
            if (cmd.kind == CommandKind.GAS_CLOSE) { shared = shared.copy(gas = GasState(true, now, now)); return }
            // Our own command is not echoed back, so read the reply in its context.
            queryHead = cmdPacket[0]; queryCmd = cmdPacket[1]; queryArg = cmdPacket[2]
        }
        // Heating: B0 7C|7D|7F GR TG SET CUR FF PT (carries its own group id)
        if (n == 8 && (p[1] == 0x7C || p[1] == 0x7D || p[1] == 0x7F) && p[2] in 1..HEAT_ZONES && p[3] <= 1) {
            shared = shared.copy(zones = shared.zones.toMutableList().also { it[p[2] - 1] = HeatZone(true, p[3] == 1, p[4], p[5], now) })
            return
        }
        if (isIntercom(queryHead)) {   // an intercom answers
            var ic = shared.intercom.copy(seen = true, seenAt = now)
            if (p[1] == 0x42 || p[1] == 0x36) ic = ic.copy(phase = IntercomPhase.CALL, at = now)
            shared = shared.copy(intercom = ic)
            return
        }
        when (queryHead) {
            0xAD, 0xCC -> {   // an entrance switch answers
                var en = shared.entrance.copy(seen = true, at = now)
                if (queryHead == 0xAD && queryCmd == 0x52 && p[1] == 0x52 && n == 4) en = en.copy(lightsAllOff = if (p[2] == 0) 1 else 0)
                shared = shared.copy(entrance = en)
            }
            0xAB -> {   // gas valve: AB 41 00 -> B0 41 XX (XX did not follow the valve here); AB 78 (close) -> B0 78
                if (n == 4 && queryCmd == 0x41 && p[1] == 0x41) shared = shared.copy(gas = shared.gas.copy(seen = true, at = now))
                else if (n == 4 && queryCmd == 0x78 && p[1] == 0x78) shared = shared.copy(gas = GasState(true, now, now))
            }
            0xAC -> {   // lights
                val lights = shared.lights.toMutableList()
                if (n == 5 && queryCmd == 0x79 && p[1] == 0x79) {
                    // AC 79 00 GR -> B0 79 RN BM (RN = count<<4 | room); older: AC 79 GR 00 -> B0 79 GR TG
                    val index: Int; val count: Int; val bits: Int
                    if (queryArg == 0) { index = (p[2] and 15) - 1; count = p[2] shr 4; bits = p[3] }
                    else { index = p[2] - 1; count = 1; bits = if (p[3] != 0) 1 else 0 }
                    if (index in 0 until LIGHT_GROUPS && count in 1..8) lights[index] = LightGroup(true, count, bits, now)
                } else if (n == 5 && queryCmd == 0x7A && (p[1] == 0x79 || p[1] == 0x7A)) {
                    // reply to a light command AC 7A GR TG: GR 00 = all lights
                    if (p[2] == 0 && p[3] == 0) {
                        for (i in lights.indices) if (lights[i].seen) lights[i] = lights[i].copy(bits = 0, at = now)
                    } else if (p[2] in 1..LIGHT_GROUPS) {
                        val l = lights[p[2] - 1]
                        if (!l.seen || l.count == 1) lights[p[2] - 1] = LightGroup(true, 1, if (p[3] != 0) 1 else 0, now)
                    }
                }
                shared = shared.copy(lights = lights)
            }
            0xC6 -> {   // outlets: C6 4A GR .. -> B0 4A GR XX WW WW 00 ZZ 00 PT (XX 01 on, 11 standby-cut armed, 10 cut)
                if (n == 10 && p[2] in 1..OUTLETS) {
                    val outlets = shared.outlets.toMutableList()
                    val o = outlets[p[2] - 1]
                    if (queryCmd == 0x4A && p[1] == 0x4A) outlets[p[2] - 1] = OutletState(true, p[3], (p[4] shl 8) or p[5], now)
                    else if (queryCmd == 0x6E && p[1] == 0x6E && o.seen) outlets[p[2] - 1] = o.copy(mode = if (p[3] != 0) 0x01 else 0x10, at = now)
                    else if (queryCmd == 0x4B && p[1] == 0x4B && o.seen) outlets[p[2] - 1] = o.copy(mode = if (p[3] != 0) 0x11 else 0x01, at = now)
                    shared = shared.copy(outlets = outlets)
                }
            }
            0xC2 -> {   // ventilation
                if (n == 6 && queryCmd == 0x4E && p[1] == 0x4E && p[2] <= 3) {
                    // B0 4E XX MM YY: XX 03/02/01 = speed 1/2/3, 00 off; MM 01 auto/night; YY 00 = on
                    val speed = if (p[2] != 0) 4 - p[2] else 0
                    shared = shared.copy(vent = VentState(true, p[4] == 0, speed, p[3] == 1, now))
                } else if (n == 6 && queryCmd == 0x4F && p[1] == 0x4F && shared.vent.seen) {
                    // command reply B0 4F ZZ: 06 off, 05 on, 04 auto, 03/02/01 speed 1/2/3
                    var v = shared.vent
                    when (p[2]) {
                        0x06 -> v = v.copy(on = false)
                        0x05 -> v = v.copy(on = true)
                        0x04 -> v = v.copy(on = true, automatic = true)
                        0x01, 0x02, 0x03 -> v = v.copy(on = true, automatic = false, speed = 4 - p[2])
                    }
                    shared = shared.copy(vent = v.copy(at = now))
                }
            }
            0xAA -> {   // energy meter: AA 6F YY -> B0 6F YY ZZ ZZ ZZ (decimal digits; 00 power W, 01 gas, 02 water)
                if (n == 7 && queryCmd == 0x6F && p[1] == 0x6F && p[2] <= 2)
                    shared = shared.copy(energy = shared.energy.toMutableList().also { it[p[2]] = EnergyState(true, bcd3(p, 3), now) })
            }
        }
    }

    private fun handlePacket(p: IntArray, n: Int) {
        val now = nowMs()
        val packet = p.copyOf(n)
        synchronized(lock) {
            pktCount++; pktAt = now   // not a snapshot copy per packet: put in when a snapshot is asked for
            if (packet[0] == 0xB0) deviceReply(packet, n, now) else wallpadPacket(packet, n, now)
        }
    }

    // Packet length expected from context (outlet packets are 10 bytes, fan 6, meter 7).
    private fun expectedLength(): Int {
        if (len < 2) return 0
        val head = buf[0]; val cmd = buf[1]
        if (head == 0xC6 && (cmd == 0x4A || cmd == 0x4B || cmd == 0x6E)) return 10
        if (head == 0xC2 && (cmd == 0x4E || cmd == 0x4F)) return 6
        if (head == 0xAA && cmd == 0x6F) return 4
        if (head == 0xCC && cmd == 0x01) return 23   // clock push: CC 01 16 YY MM DD HH NN SS U1 00x15... PT
        if (head == 0xB0) {
            if (queryHead == 0xC6 && (cmd == 0x4A || cmd == 0x4B || cmd == 0x6E)) return 10
            if (queryHead == 0xC2 && (cmd == 0x4E || cmd == 0x4F)) return 6
            if (queryHead == 0xAA && cmd == 0x6F) return 7
        }
        return 0
    }
    private fun drop(n: Int) { System.arraycopy(buf, n, buf, 0, len - n); len -= n }
    private fun countBad(n: Int) = synchronized(lock) { shared = shared.copy(badBytes = shared.badBytes + n) }

    // Split the byte stream. A packet is accepted when its checksum is valid and the next byte starts a new
    // packet (or the line went idle, see flushIdle()).
    private fun parse() {
        while (len > 0) {
            if (buf[0] < 0x80) { drop(1); countBad(1); continue }
            val hint = expectedLength()
            if (hint != 0 && len < hint + 1) return   // wait: a shorter prefix could pass the checksum by chance
            if (hint != 0 && buf[hint] >= 0x80 && checksumOk(buf, hint)) { handlePacket(buf, hint); drop(hint); continue }
            var found = false
            for (l in LENGTHS) {
                if (len >= l + 1 && buf[l] >= 0x80 && checksumOk(buf, l)) { handlePacket(buf, l); drop(l); found = true; break }
            }
            if (found) continue
            if (len >= (if (hint > 12) hint + 1 else 13)) { drop(1); countBad(1); continue }
            return   // wait for more bytes
        }
    }
    // The last packet of a burst has no following header byte; accept it on idle.
    internal fun flushIdle() {
        val hint = expectedLength()
        if (hint != 0 && len == hint && buf[0] >= 0x80 && checksumOk(buf, hint)) { handlePacket(buf, hint); len = 0; return }
        for (l in LENGTHS) if (len == l && buf[0] >= 0x80 && checksumOk(buf, l)) { handlePacket(buf, l); len = 0; return }
        if (len >= 24) { countBad(len); len = 0 }
    }
    internal fun feed(b: Int) {
        if (len == buf.size) { countBad(1); drop(1) }
        buf[len++] = b and 0xFF
        parse()
    }

    // ---------------- expiry ----------------
    private var lastExpire = 0L
    private fun expireZones() {
        val now = nowMs()
        if (now - lastExpire < 1000) return
        lastExpire = now
        fun stale(seen: Boolean, at: Long, limit: Long) = seen && now - at > limit
        synchronized(lock) {
            var s = shared
            s = s.copy(zones = s.zones.map { if (stale(it.seen, it.at, ZONE_STALE_MS)) it.copy(seen = false) else it })
            if (stale(s.gas.seen, s.gas.at, DEVICE_STALE_MS)) s = s.copy(gas = s.gas.copy(seen = false))
            s = s.copy(lights = s.lights.map { if (stale(it.seen, it.at, DEVICE_STALE_MS)) it.copy(seen = false) else it })
            s = s.copy(outlets = s.outlets.map { if (stale(it.seen, it.at, DEVICE_STALE_MS)) it.copy(seen = false) else it })
            if (stale(s.vent.seen, s.vent.at, DEVICE_STALE_MS)) s = s.copy(vent = s.vent.copy(seen = false))
            s = s.copy(energy = s.energy.map { if (stale(it.seen, it.at, DEVICE_STALE_MS)) it.copy(seen = false) else it })
            if (stale(s.intercom.seen, s.intercom.seenAt, DEVICE_STALE_MS)) s = s.copy(intercom = s.intercom.copy(seen = false))
            if (stale(s.entrance.seen, s.entrance.at, DEVICE_STALE_MS)) s = s.copy(entrance = s.entrance.copy(seen = false))
            // A ring or call that is no longer refreshed by the wallpad is over.
            if (s.intercom.phase != IntercomPhase.IDLE && now - s.intercom.at > 60000) s = s.copy(intercom = s.intercom.copy(phase = IntercomPhase.IDLE))
            shared = s
        }
    }

    // ---------------- link task ----------------
    private fun publish(state: LinkState, ip: String) = synchronized(lock) {
        if (rsLive) return@synchronized   // the EW11 path's state is not shown while the bus comes through LANcap
        if (shared.state != state || shared.ip != ip) shared = shared.copy(state = state, ip = ip, rssi = if (state < LinkState.NO_IP) 0 else shared.rssi)
    }
    private fun failPending(reason: String = "link") = synchronized(lock) {
        if (shared.command.state == CommandState.SENDING) shared = shared.copy(command = shared.command.copy(state = CommandState.FAILED, at = nowMs(), reason = reason))
        cmdRequested = false
        shared = shared.copy(queue = emptyList()); queuedPackets.clear()   // nothing waits across a link drop
    }

    private fun linkTask() {
        var socket: Socket? = null
        var input: InputStream? = null
        var output: OutputStream? = null
        var lastByte = 0L
        var lastRssi = 0L
        var gen = -1
        var netAt = 0L; var netUp = false; var ip: String? = null
        var timeout = 0
        val chunk = ByteArray(128)
        fun close() { try { socket?.close() } catch (_: Exception) {}; socket = null; input = null; output = null }
        while (true) {
            try {
                expireZones()
                if (gen != configGen) { gen = configGen; close(); ew11Fail() }
                if (rsLive) { close(); Thread.sleep(if (rsTick()) 100 else 500); continue }
                if (host.isEmpty()) { close(); publish(LinkState.NOT_CONFIGURED, ""); Thread.sleep(500); continue }
                // The network is looked at every 250 ms, not on every pass (a pass is ~5 ms while connected).
                if (nowMs() - netAt >= 250 || !netUp || ip == null) { netAt = nowMs(); netUp = net.up(); ip = if (netUp) net.localIp() else null }
                if (!netUp) { ew11Fail(); close(); publish(LinkState.NO_NETWORK, ""); Thread.sleep(500); continue }
                if (ip == null) { ew11Fail(); close(); publish(LinkState.NO_IP, ""); Thread.sleep(500); continue }
                if (nowMs() - lastRssi > RSSI_PERIOD_MS) { lastRssi = nowMs(); val r = net.rssi(); synchronized(lock) { shared = shared.copy(rssi = r) } }
                if (socket != null && nowMs() - lastByte > SILENT_RECONNECT_MS) close()   // EW11 gone
                if (socket == null) {
                    publish(LinkState.CONNECTING, ip)
                    len = 0
                    try {
                        val s = Socket()
                        s.connect(InetSocketAddress(host, port), 3000)
                        s.tcpNoDelay = true
                        s.soTimeout = 5; timeout = 5
                        socket = s; input = s.getInputStream(); output = s.getOutputStream()
                    } catch (e: Exception) { close(); ew11Fail(); Thread.sleep(3000); continue }
                    synchronized(lock) { sendSlot = false; justSent = false; queryHead = 0 }   // nothing from before the reconnect counts
                    lastByte = nowMs()
                }
                publish(LinkState.CONNECTED, ip)
                var toSend: ByteArray? = null
                synchronized(lock) {
                    if (!cmdRequested && shared.queue.isNotEmpty()) startQueuedLocked()
                    if (cmdRequested) {
                        val c = shared.command
                        val waiting = c.state == CommandState.SENDING
                        if (!waiting) cmdRequested = false   // answered (done) by the parser
                        if (waiting && (c.attempts == 0 || nowMs() - cmdSentAt > CMD_REPLY_MS)) {
                            if (c.attempts >= CMD_MAX_ATTEMPTS || nowMs() - c.at > CMD_TOTAL_MS) {
                                shared = shared.copy(command = c.copy(state = CommandState.FAILED, at = nowMs(), reason = if (c.attempts == 0) "busy" else "noreply"))
                                cmdRequested = false
                            } else if (sendSlot && len == 0 && nowMs() - lastByte >= 30) {
                                toSend = ByteArray(cmdPacket.size) { cmdPacket[it].toByte() }
                                justSent = true
                                cmdSentAt = nowMs()
                                sendSlot = false
                                shared = shared.copy(command = c.copy(attempts = c.attempts + 1))
                            }
                        }
                    }
                }
                toSend?.let { output!!.write(it); output!!.flush() }
                // Short waits only while they matter: a command waiting for a free bus slot, or a packet whose end is
                // found by the line going idle (30 ms). Otherwise the bus's own bytes wake the read (it talks all the time).
                // A packet waiting for its end is looked at once, when the 30 ms are over (not every 5 ms).
                val want = if (cmdRequested) 5 else if (len != 0 && nowMs() - lastByte <= 30) (31 - (nowMs() - lastByte)).toInt().coerceIn(1, 31) else 20   // a piece idle did not settle waits for bytes
                if (want != timeout) { socket?.soTimeout = want; timeout = want }
                val n = try { input!!.read(chunk) } catch (_: SocketTimeoutException) { 0 }
                if (n < 0) { close(); Thread.sleep(1000); continue }   // EW11 closed the connection (it may do so again at once: all its places taken)
                if (n > 0) {
                    for (i in 0 until n) feed(chunk[i].toInt() and 0xFF)
                    lastByte = nowMs()
                } else if (len != 0 && nowMs() - lastByte > 30) flushIdle()
            } catch (e: InterruptedException) { return }
            catch (e: Exception) { close(); ew11Fail(); try { Thread.sleep(1000) } catch (_: InterruptedException) { return } }
        }
    }

    // ---------------- commands ----------------
    private fun paceLocked(kind: CommandKind, target: Int): Pace {
        paces.firstOrNull { it.kind == kind && it.target == target }?.let { return it }
        if (paces.size >= 12) paces.remove(paces.minBy { it.lastAt })   // reuse the least recently used slot
        return Pace(kind, target).also { paces.add(it) }
    }
    private fun paceAllowsLocked(kind: CommandKind, target: Int, now: Long): Boolean {
        val p = paceLocked(kind, target)
        if (p.count == 0) return true
        if (now - p.lastAt < CMD_SPACING_MS) return false
        return now - p.windowAt >= CMD_WINDOW_MS || p.count < CMD_PER_WINDOW
    }
    private fun dropQueuedLocked(i: Int) {
        shared = shared.copy(queue = shared.queue.toMutableList().also { it.removeAt(i) }); queuedPackets.removeAt(i)
    }
    // Make queue entry i the running command (lock held, sender free).
    private fun beginLocked(i: Int, now: Long) {
        val q = shared.queue[i]; val k = queuedPackets[i]
        cmdPacket = k.bytes.copyOf()
        expectReply1 = k.reply1; expectReply2 = k.reply2; expectGroup = k.group
        shared = shared.copy(command = CommandStatus(CommandState.SENDING, q.kind, q.target, 0, now, q.value))
        cmdRequested = true
        val p = paceLocked(q.kind, q.target)
        if (p.count == 0 || now - p.windowAt >= CMD_WINDOW_MS) { p.windowAt = now; p.count = 0 }
        p.count++; p.lastAt = now
        dropQueuedLocked(i)
        if (rsLive) {   // handed to LANcap at once: it waits for the bus slot and retries
            rsId = rsId % 99_999_999 + 1
            val line = LancapLink.rsCommand(rsId, cmdPacket.copyOf(cmdPacket.size - 1))
            cmdSentAt = now
            if (line != null && rsSend?.invoke(line) == true) shared = shared.copy(command = shared.command.copy(attempts = 1))
            else { shared = shared.copy(command = shared.command.copy(state = CommandState.FAILED, reason = "link")); cmdRequested = false }
        }
    }
    // Start the oldest queued command its device's pacing allows (lock held, sender free).
    private fun startQueuedLocked() {
        val now = nowMs()
        for (i in shared.queue.indices)
            if (paceAllowsLocked(shared.queue[i].kind, shared.queue[i].target, now)) { beginLocked(i, now); return }
    }

    // Queue one command packet (checksum appended). Only the builders below call this. Never waits: a command is
    // sent at once when the sender is free, otherwise queued (one entry per device, newest value wins; asking
    // again for the value being sent drops the queued one). false only when not connected or the queue is full.
    private fun startCommand(kind: CommandKind, target: Int, value: Int, body: IntArray, reply1: Int, reply2: Int, group: Int): Boolean {
        var x = 0
        for (b in body) x = x xor b
        val packet = QueuedPacket(body + (x and 0x7F), reply1, reply2, group)
        synchronized(lock) {
            if (shared.state != LinkState.CONNECTED) return false
            var slot = shared.queue.indexOfLast { it.kind == kind && it.target == target }
            val c = shared.command
            if (c.state == CommandState.SENDING && c.kind == kind && c.target == target && c.value == value) {
                if (slot >= 0) dropQueuedLocked(slot)   // back to the value being sent: the queued change is cancelled
                return true
            }
            if (slot < 0 && shared.queue.size < COMMAND_QUEUE) {
                shared = shared.copy(queue = shared.queue + QueuedCommand(kind, target, value)); queuedPackets.add(packet)
                slot = shared.queue.size - 1
            } else if (slot >= 0) {
                shared = shared.copy(queue = shared.queue.toMutableList().also { it[slot] = QueuedCommand(kind, target, value) })
                queuedPackets[slot] = packet
            }
            if (slot < 0) return false
            if (c.state != CommandState.SENDING) startQueuedLocked()   // sender free: send now if pacing allows
            return true
        }
    }

    fun closeGas() = startCommand(CommandKind.GAS_CLOSE, 0, 1, intArrayOf(0xAB, 0x78, 0x00), 0x78, 0x78, 0xFF)   // RS485 cannot open the valve
    fun heatingPower(group: Int, on: Boolean): Boolean {
        if (group !in 1..HEAT_ZONES) return false
        val v = if (on) 1 else 0
        return startCommand(CommandKind.HEAT_POWER, group, v, intArrayOf(0xAE, 0x7D, group, v, 0, 0, 0), 0x7D, 0x7D, group)
    }
    fun heatingSet(group: Int, celsius: Int): Boolean {
        if (group !in 1..HEAT_ZONES || celsius !in 10..30) return false
        return startCommand(CommandKind.HEAT_SET, group, celsius, intArrayOf(0xAE, 0x7F, group, celsius, 0, 0, 0), 0x7F, 0x7F, group)
    }
    fun light(group: Int, on: Boolean): Boolean {   // group 0 + off = all lights off
        if (group > LIGHT_GROUPS || group < 0 || (group == 0 && on)) return false
        val v = if (on) 1 else 0
        return startCommand(CommandKind.LIGHT, group, v, intArrayOf(0xAC, 0x7A, group, v), 0x79, 0x7A, group)
    }
    fun outletPower(outlet: Int, on: Boolean): Boolean {
        if (outlet !in 1..OUTLETS) return false
        val v = if (on) 1 else 0
        return startCommand(CommandKind.OUTLET, outlet, v, intArrayOf(0xC6, 0x6E, outlet, v, 0, 0, 0, 0, 0), 0x6E, 0x6E, outlet)
    }
    // 06 off, 05 on, 04 auto, 03/02/01 speed 1/2/3
    fun vent(code: Int): Boolean {
        if (code !in 1..6) return false
        return startCommand(CommandKind.VENT, 0, code, intArrayOf(0xC2, 0x4F, code, 0, 0), 0x4F, 0x4F, 0xFF)
    }

    // ---------------- the bus through LANcap ----------------
    private fun ew11Fail() = synchronized(lock) { if (!rsLive) failPending() }   // an EW11 trouble is not the LANcap path's
    // Use the LANcap path (true) or leave it for the EW11 (lock held). Whatever was being sent is failed: never both.
    private fun rsSetLiveLocked(live: Boolean) {
        if (rsLive == live) return
        rsLive = live
        failPending()
        justSent = false; sendSlot = false; queryHead = 0
        shared = shared.copy(rsLive = live, entrance = EntranceState(),
            state = if (live) LinkState.CONNECTED else if (host.isEmpty()) LinkState.NOT_CONFIGURED else LinkState.CONNECTING)
    }
    /** LANcap's CAPS list has (or no longer has) `rs`. Stays as it is between LANcap sessions. */
    fun rsMode(on: Boolean) = synchronized(lock) {
        if (rs == on) return@synchronized
        rs = on; rsUp = false
        rsSetLiveLocked(false)
        shared = shared.copy(rs = on, rsState = "", rsTx = false)
    }
    /** The LANcap session with `rs` is up (after CAPS) or gone. Cheap: called on every UI tick. */
    fun rsLink(up: Boolean) = synchronized(lock) {
        if (!rs || rsUp == up) return@synchronized
        rsUp = up
        if (!up) { rsSetLiveLocked(false); shared = shared.copy(rsState = "") }
    }
    private fun hexPacket(s: String): IntArray? {
        if (s.length % 2 != 0 || s.length !in 6..48) return null
        val p = IntArray(s.length / 2)
        for (i in p.indices) {
            val hi = Character.digit(s[2 * i], 16); val lo = Character.digit(s[2 * i + 1], 16)
            if (hi < 0 || lo < 0) return null
            p[i] = (hi shl 4) or lo
        }
        return if (p[0] >= 0x80 && checksumOk(p, p.size)) p else null
    }
    /** One RS|.. line from LANcap (the UI thread hands them over in order). */
    fun rsLine(line: String) {
        val f = line.split('|')
        val now = nowMs()
        synchronized(lock) {
            if (!rs || !rsUp || f.size < 3 || f[0] != "RS") return
            when (f[1]) {
                "S" -> {   // RS|S|<up|quiet|down|off>|<packets>|<dropped bytes>|<tx>
                    if (f[2] !in setOf("up", "quiet", "down", "off")) return
                    val live = f[2] == "up" || f[2] == "quiet"
                    rsLastAt = now
                    rsSetLiveLocked(live)
                    shared = shared.copy(rsState = f[2], rsTx = f.getOrNull(5) == "1",
                        badBytes = if (live) f.getOrNull(4)?.toLongOrNull() ?: shared.badBytes else shared.badBytes)
                }
                "P" -> {   // RS|P|<wallpad packet>|<device reply or ->
                    if (!rsLive) return   // the EW11 is feeding the parser
                    val q = hexPacket(f[2]); val r = f.getOrNull(3)?.takeIf { it != "-" }?.let { hexPacket(it) }
                    if (q == null || q[0] == 0xB0 || f.size != 4 || (f[3] != "-" && (r == null || r[0] != 0xB0))) { countBad(1); return }
                    justSent = false; rsLastAt = now
                    handlePacket(q, q.size)
                    if (r != null) handlePacket(r, r.size)
                }
                "R" -> {   // RS|R|<id>|ok|<device reply>  or  RS|R|<id>|fail|<reason>
                    val c = shared.command
                    if (!rsLive || c.state != CommandState.SENDING || f[2].toIntOrNull() != rsId || f.size < 4) return
                    if (f[3] == "ok") {
                        val r = f.getOrNull(4)?.let { hexPacket(it) }
                        if (r != null && r[0] == 0xB0) { justSent = true; deviceReply(r, r.size, now); justSent = false }
                        // LANcap matched the device's answer to our packet: done even if the reply was not one we read
                        if (shared.command.state == CommandState.SENDING) {
                            shared = shared.copy(command = shared.command.copy(state = CommandState.DONE, at = now))
                            if (c.kind == CommandKind.GAS_CLOSE) shared = shared.copy(gas = GasState(true, now, now))
                        }
                    } else if (f[3] == "fail")
                        shared = shared.copy(command = c.copy(state = CommandState.FAILED, at = now, reason = f.getOrElse(4) { "" }.take(12)))
                    rsTick()   // the next queued command goes out now, not at the link task's next look
                }
            }
        }
    }
    // Link task, bus through LANcap: start what pacing held back, give up on an answer that never came.
    // true while something is under way.
    internal fun rsTick(): Boolean = synchronized(lock) {
        if (!rsLive) return@synchronized false
        if (nowMs() - rsLastAt > RS_SILENT_MS) { rsSetLiveLocked(false); shared = shared.copy(rsState = ""); return@synchronized false }
        if (cmdRequested) {
            val c = shared.command
            if (c.state != CommandState.SENDING) cmdRequested = false
            else if (nowMs() - cmdSentAt > RS_RESULT_MS) {
                shared = shared.copy(command = c.copy(state = CommandState.FAILED, at = nowMs(), reason = "timeout")); cmdRequested = false
            }
        }
        if (!cmdRequested && shared.queue.isNotEmpty() && shared.state == LinkState.CONNECTED) startQueuedLocked()
        cmdRequested || shared.queue.isNotEmpty()
    }

    // ---------------- tests only ----------------
    internal fun testSetConnected() = synchronized(lock) { shared = shared.copy(state = LinkState.CONNECTED) }
    internal fun testPendingPacket(): IntArray? = synchronized(lock) {
        if (!cmdRequested && shared.queue.isNotEmpty()) startQueuedLocked()
        if (cmdRequested && shared.command.state == CommandState.SENDING) cmdPacket.copyOf() else null
    }
    internal fun testMarkSent() = synchronized(lock) {
        justSent = true; cmdSentAt = nowMs(); shared = shared.copy(command = shared.command.copy(attempts = shared.command.attempts + 1))
    }
}
