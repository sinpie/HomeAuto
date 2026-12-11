package com.homepanel.tab.core

/** One call recording kept on LANcap (WALLPAD_PROXY.md 7.5): id = the epoch second the call started ringing (the same
 *  as HIST|V's), its length, the lobby station, size and flags (v video, a caller's voice, b home side's voice,
 *  p answered on a pad, w on the wallpad, o door opened, r still recording). */
data class RecItem(val id: Long, val sec: Int, val station: String, val kb: Int, val flags: String, val kind: String = "") {
    val video get() = 'v' in flags
    val running get() = 'r' in flags
    val opened get() = 'o' in flags
    val answered get() = 'p' in flags || 'w' in flags
    val atMs get() = id * 1000
}

/** The recordings LANcap holds, as its REC lines tell (newest first). Main thread only. */
class RecList {
    companion object {
        const val PAGE = 10   // REC|LIST asks at most 10
        private val NUM = Regex("""\d{1,12}""")
        private val STATION = Regex("""[A-Za-z0-9?-]{1,15}""")   // LANcap allows 15
        private val FLAGS = Regex("""[a-z-]{1,9}""")
        fun listCommand(before: Long, n: Int) = "REC|LIST|${maxOf(0L, before)}|${n.coerceIn(1, PAGE)}"
        fun deleteCommand(id: Long) = "REC|DEL|$id"
        private val KIND = Regex("""[a-z0-9]{1,8}""")
        /** REC|L / REC|N fields 2..6 (and 7: the caller's category, when LANcap sends it) -> an item, null: malformed. */
        fun item(f: List<String>): RecItem? {
            if ((f.size != 7 && f.size != 8) || (f.size == 8 && !KIND.matches(f[7])) || !NUM.matches(f[2]) || !NUM.matches(f[3]) || !STATION.matches(f[4]) || !NUM.matches(f[5]) || !FLAGS.matches(f[6])) return null
            val id = f[2].toLong()
            if (id <= 0) return null
            return RecItem(id, f[3].toInt(), if (f[4] == "-") "" else f[4], f[5].toInt(), f[6].replace("-", ""), f.getOrElse(7) { "" })
        }
    }

    var state = ""; private set            // "" (no REC|S on this link: LANcap does not record), ok, off, err
    var count = 0; private set              // recordings LANcap holds
    var usedMb = 0L; private set
    var totalMb = 0L; private set
    val items = ArrayList<RecItem>()        // the ones listed so far, newest first
    var more = true; private set            // older ones not listed yet
    var asking = false; private set         // a REC|LIST is out
    var deleted = 0L; private set           // the last id deleted (REC|D ok)
    var deleteFailed = 0L; private set      // the last id LANcap could not delete
    var changes = 0; private set            // bumped on every change (the screen redraws)

    /** LANcap records the calls (REC|S|ok on this link): the pad does not record by itself. */
    fun recording() = state == "ok"

    /** A new link: nothing known until LANcap says REC|S again. */
    fun reset() { state = ""; asking = false; changes++ }

    /** The first page is wanted (after REC|S|ok, or the list was emptied). */
    fun needFirst() = state == "ok" && !asking && items.isEmpty() && more
    /** Asks for the next page; returns the line to send, null: nothing to ask. */
    fun nextPage(): String? {
        if (state != "ok" || asking || !more) return null
        asking = true
        return listCommand(items.lastOrNull()?.id ?: 0L, PAGE)
    }
    /** The line could not be sent. */
    fun notSent() { asking = false }

    /** One REC| line from LANcap; true: it was one. */
    fun line(l: String): Boolean {
        val f = l.split('|')
        if (f.size < 2 || f[0] != "REC") return false
        when (f[1]) {
            "S" -> {
                if (f.size != 6) return true
                val st = f[2].takeIf { it == "ok" || it == "off" || it == "err" } ?: return true
                val wasOk = state == "ok"
                state = st
                count = f[3].toIntOrNull() ?: count
                usedMb = f[4].toLongOrNull() ?: usedMb; totalMb = f[5].toLongOrNull() ?: totalMb
                if (st == "ok" && !wasOk) { items.clear(); more = true; asking = false }   // listed again from the newest
            }
            "L" -> item(f)?.let { put(it) }
            "N" -> item(f)?.let { if (put(it)) count++ }
            "LEND" -> { asking = false; more = f.getOrNull(3) == "1" }
            "D" -> {
                val id = f.getOrNull(2)?.toLongOrNull() ?: return true
                if (f.getOrNull(3) == "ok") { if (items.removeAll { it.id == id }) count = maxOf(0, count - 1); deleted = id }
                else deleteFailed = id
            }
            else -> return true
        }
        changes++
        return true
    }
    /** Adds or replaces (by id), newest first. A finished recording (REC|N) newer than the newest listed goes first. */
    private fun put(it: RecItem): Boolean {
        val i = items.indexOfFirst { o -> o.id == it.id }
        if (i >= 0) { items[i] = it; return false }
        val at = items.indexOfFirst { o -> o.id < it.id }
        if (at >= 0) items.add(at, it)
        else if (!more || asking) items.add(it)   // else older than all listed: its page brings it
        return true
    }

    /** The items a line just added or changed (REC|L, REC|N), for the history. */
    fun itemOf(l: String): RecItem? = l.split('|').let { f -> if (f.getOrNull(1) == "L" || f.getOrNull(1) == "N") item(f) else null }

    /** The recording of the call that rang at atMs from station (HIST_SAME_MS apart at most), null: none. */
    fun forCall(atMs: Long, station: String, within: Long): RecItem? =
        items.filter { (station.isEmpty() || it.station.isEmpty() || it.station == station) && kotlin.math.abs(it.atMs - atMs) < within }
            .minByOrNull { kotlin.math.abs(it.atMs - atMs) }   // the nearest: a second ring a minute later has its own
}
