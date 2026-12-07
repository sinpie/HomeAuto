package com.homepanel.tab.core

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.util.Log
import java.io.File
import java.util.concurrent.Executors

// The call history of the "방문 호출" page, kept on the tablet across restarts: visitor calls (door rings, with the
// caller's first video picture when LANcap sent video) and car arrivals (CAR| from LANcap), newest first.
// One line per entry in <dir>/calls.txt, photos as <dir>/v<at>.jpg. Disk writes run on one background thread.

/** car: a car arrival (time = "hh:mm" from the complex server, plate = last 4 digits, kind "in" or "?").
 *  Otherwise a visit: door index (DOOR_NAMES), station = the lobby station number from LANcap ("" if not known),
 *  outcome "" (rang), "talk" (answered on the wallpad) or "open" (door opened on the wallpad). at: epoch ms. */
data class CallEntry(val car: Boolean, val at: Long, val door: Int = 0, val station: String = "", val outcome: String = "",
                     val photo: String = "", val time: String = "", val plate: String = "", val kind: String = "")

object CallFormat {
    private fun clean(s: String) = s.filter { it != '\t' && it != '\n' && it != '\r' }
    fun line(e: CallEntry): String = if (e.car) listOf("C", e.at, clean(e.kind), clean(e.time), clean(e.plate)).joinToString("\t")
        else listOf("V", e.at, e.door, clean(e.station), clean(e.outcome), clean(e.photo)).joinToString("\t")
    fun parse(l: String): CallEntry? {
        val f = l.split('\t')
        val at = f.getOrNull(1)?.toLongOrNull() ?: return null
        return when {
            f[0] == "C" && f.size == 5 -> CallEntry(true, at, kind = f[2], time = f[3], plate = f[4])
            f[0] == "V" && f.size == 6 -> {
                val door = f[2].toIntOrNull()?.takeIf { it in DOOR_NAMES.indices } ?: return null
                CallEntry(false, at, door, f[3], f[4], f[5])
            }
            else -> null
        }
    }
}

class CallLog(private val dir: File?) {
    companion object { const val MAX = 100 }
    val entries = ArrayList<CallEntry>()   // newest first; main thread only
    private val fresh = LinkedHashMap<String, Bitmap>()   // photos of this run, while (or after) they are written
    private val disk = Executors.newSingleThreadExecutor { r -> Thread(r, "calls").apply { isDaemon = true } }

    fun load() {
        val f = dir?.let { File(it, "calls.txt") } ?: return
        if (!f.exists()) return
        try { f.readLines().mapNotNullTo(entries) { CallFormat.parse(it) } } catch (e: Exception) { Log.w("HomePanel", "calls: $e") }
        while (entries.size > MAX) entries.removeAt(entries.size - 1)
    }
    fun add(e: CallEntry) {
        entries.add(0, e)
        val dropped = ArrayList<String>()
        while (entries.size > MAX) entries.removeAt(entries.size - 1).photo.takeIf { it.isNotEmpty() }?.let { dropped += it }
        save(dropped)
    }
    fun replace(old: CallEntry, new: CallEntry) {
        val i = entries.indexOfFirst { it === old }
        if (i < 0) return
        entries[i] = new; save()
    }
    /** Store the picture as the entry's photo (JPEG, written in the background); returns the updated entry. */
    fun attachPhoto(e: CallEntry, bmp: Bitmap): CallEntry {
        val name = "v${e.at}.jpg"
        val d = dir ?: return e
        disk.execute { try { File(d, name).outputStream().use { bmp.compress(Bitmap.CompressFormat.JPEG, 85, it) } } catch (x: Exception) { Log.w("HomePanel", "photo: $x") } }
        fresh[name] = bmp
        while (fresh.size > 8) fresh.remove(fresh.keys.first())
        val n = e.copy(photo = name)
        replace(e, n)
        return n
    }
    fun photoFile(name: String): File? = if (name.isEmpty() || dir == null) null else File(dir, name)
    fun loadPhoto(name: String): Bitmap? = fresh[name] ?: photoFile(name)?.takeIf { it.exists() }?.let { BitmapFactory.decodeFile(it.path) }
    private fun save(dropped: List<String> = emptyList()) {
        val d = dir ?: return
        val text = entries.joinToString("") { CallFormat.line(it) + "\n" }
        disk.execute {
            try {
                val tmp = File(d, "calls.tmp"); tmp.writeText(text); tmp.renameTo(File(d, "calls.txt"))
                dropped.forEach { File(d, it).delete() }
            } catch (x: Exception) { Log.w("HomePanel", "calls: $x") }
        }
    }
}
