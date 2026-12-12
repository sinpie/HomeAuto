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
 *  outcome "" (rang, no end seen), "miss" (ended unanswered), "talk" (answered) or "open" (door opened), the last two
 *  with "@here" (this tablet) or "@other" (another panel) appended; none = on the wallpad. at: epoch ms.
 *  clip: the call's recording (c<at>.mp4, CallRecorder), "" = none or removed to keep the clips under CLIPS_MAX.
 *  caller: the calling device's address as LANcap saw it (CALLER|<station>|<ip>, HIST), "" = not known. */
data class CallEntry(val car: Boolean, val at: Long, val door: Int = 0, val station: String = "", val outcome: String = "",
                     val photo: String = "", val time: String = "", val plate: String = "", val kind: String = "",
                     val clip: String = "", val caller: String = "",
                     val rec: Long = 0L)   // made only from LANcap's recording rec (goes with it); 0: a call seen here or in LANcap's history

object CallFormat {
    /** The outcome after a call was answered ("talk") or the door opened ("open") at where ("", "@here", "@other"):
     *  an opened door stays the outcome when the call is answered again later. */
    fun answered(old: String, what: String, where: String): String =
        if (what == "talk" && old.substringBefore('@') == "open") old else what + where
    private fun clean(s: String) = s.filter { it != '\t' && it != '\n' && it != '\r' }
    fun line(e: CallEntry): String = if (e.car) listOf("C", e.at, clean(e.kind), clean(e.time), clean(e.plate)).joinToString("\t")
        else (listOf("V", e.at, e.door, clean(e.station), clean(e.outcome), clean(e.photo), clean(e.clip), clean(e.caller)) +
              (if (e.rec != 0L) listOf(e.rec) else emptyList())).joinToString("\t")
    fun parse(l: String): CallEntry? {
        val f = l.split('\t')
        val at = f.getOrNull(1)?.toLongOrNull() ?: return null
        return when {
            f[0] == "C" && f.size == 5 -> CallEntry(true, at, kind = f[2], time = f[3], plate = f[4])
            f[0] == "V" && f.size in 6..9 -> {   // 6: before clips, 7: before the caller's address, 9: made from a recording
                val door = f[2].toIntOrNull()?.takeIf { it in DOOR_NAMES.indices } ?: return null
                CallEntry(false, at, door, f[3], f[4], f[5], clip = f.getOrElse(6) { "" }, caller = f.getOrElse(7) { "" },
                          rec = f.getOrNull(8)?.toLongOrNull() ?: 0L)
            }
            else -> null
        }
    }
}

class CallLog(private val dir: File?) {
    companion object {
        const val MAX = 2000   // about 22 MB of photos; 1200 clips of 30 s fill CLIPS_MAX first, so that rule applies
        const val RECTHUMB_MAX = 600
        const val CLIPS_MAX = 1L shl 30   // 1 GB of clips: the oldest go first (their photo stays)
        /** The clips to remove (oldest first, by the time in their name) so that the rest fit in max bytes. */
        fun clipsOver(sizes: Map<String, Long>, max: Long): List<String> {
            var total = sizes.values.sum()
            val out = ArrayList<String>()
            for (name in sizes.keys.sortedBy { it.removePrefix("c").removeSuffix(".mp4").toLongOrNull() ?: 0L }) {
                if (total <= max) break
                total -= sizes.getValue(name); out += name
            }
            return out
        }
    }
    private val removedClips = java.util.concurrent.ConcurrentLinkedQueue<String>()   // disk thread -> main thread
    val entries = ArrayList<CallEntry>()   // newest first; main thread only
    private val fresh = LinkedHashMap<String, Bitmap>()   // photos of this run, while (or after) they are written
    private val disk = Executors.newSingleThreadExecutor { r -> Thread(r, "calls").apply { isDaemon = true } }

    fun load() {
        val f = dir?.let { File(it, "calls.txt") } ?: return
        if (!f.exists()) return
        val lines = try { f.readLines().filter { it.isNotEmpty() } } catch (e: Exception) { Log.w("HomePanel", "calls: $e"); return }
        lines.mapNotNullTo(entries) { CallFormat.parse(it) }
        val whole = entries.size == lines.size
        while (entries.size > MAX) entries.removeAt(entries.size - 1)
        // Photos and clips no entry names (a clip written while the app stopped, a .tmp left by a crash) would only
        // fill the storage. Only when every line was read, so a damaged file never takes the photos with it.
        if (whole) {
            val keep = entries.flatMap { listOf(it.photo, it.clip) }.filterTo(HashSet()) { it.isNotEmpty() }
            val d = dir ?: return
            disk.execute {
                d.listFiles { x -> (x.name.startsWith("v") || x.name.startsWith("c")) && x.name != "calls.txt" && x.name != "calls.tmp" &&
                    (x.name.endsWith(".jpg") || x.name.endsWith(".mp4") || x.name.endsWith(".mp4.tmp")) && x.name !in keep }
                    ?.forEach { Log.i("HomePanel", "calls: removed ${it.name}"); it.delete() }
            }
        }
    }
    fun add(e: CallEntry) {
        entries.add(0, e)
        val dropped = ArrayList<String>()
        while (entries.size > MAX) entries.removeAt(entries.size - 1).let { old -> listOf(old.photo, old.clip).filterTo(dropped) { it.isNotEmpty() } }
        save(dropped)
    }
    /** An entry learned later (LANcap's HIST): goes where its time puts it (entries stay newest first). */
    fun insert(e: CallEntry) {
        val i = entries.indexOfFirst { it.at < e.at }.let { if (it < 0) entries.size else it }
        if (i >= MAX) return
        entries.add(i, e)
        val dropped = ArrayList<String>()
        while (entries.size > MAX) entries.removeAt(entries.size - 1).let { old -> listOf(old.photo, old.clip).filterTo(dropped) { it.isNotEmpty() } }
        save(dropped)
    }
    fun replace(old: CallEntry, new: CallEntry) {
        val i = entries.indexOfFirst { it === old }
        if (i < 0) return
        entries[i] = new; save()
    }
    /** Removes an entry (debug CALLDROP: test entries); its photo and clip go with it. */
    fun remove(e: CallEntry) {
        if (!entries.remove(e)) return
        save(listOf(e.photo, e.clip).filter { it.isNotEmpty() })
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
    /** Where the clip of the entry made at `at` goes (CallRecorder writes it; attachClip once it is there). */
    fun clipTarget(at: Long): File? = dir?.let { File(it, "c$at.mp4") }
    fun clipFile(name: String): File? = if (name.isEmpty() || dir == null) null else File(dir, name)
    /** After a clip was written: removes the oldest clips while all of them take over CLIPS_MAX (background). */
    fun pruneClips() {
        val d = dir ?: return
        disk.execute {
            val sizes = d.listFiles { x -> x.name.startsWith("c") && x.name.endsWith(".mp4") }?.associate { it.name to it.length() } ?: return@execute
            for (name in clipsOver(sizes, CLIPS_MAX)) if (File(d, name).delete()) removedClips += name
        }
    }
    /** Main thread: entries whose clip the disk thread removed lose it (called every tick). */
    fun sweepClips() {
        while (true) {
            val name = removedClips.poll() ?: return
            entries.firstOrNull { it.clip == name }?.let { replace(it, it.copy(clip = "")) }
        }
    }
    fun photoFile(name: String): File? = if (name.isEmpty() || dir == null) null else File(dir, name)
    // The first picture of a recording kept on LANcap (RecPlayer thumb), r<id>.jpg: the newest RECTHUMB_MAX are kept.
    fun recThumbName(id: Long) = "r$id.jpg"
    fun saveRecThumb(id: Long, bmp: Bitmap) {
        val name = recThumbName(id); val d = dir ?: return
        fresh[name] = bmp
        while (fresh.size > 8) fresh.remove(fresh.keys.first())
        disk.execute {
            try { File(d, name).outputStream().use { bmp.compress(Bitmap.CompressFormat.JPEG, 85, it) } } catch (x: Exception) { Log.w("HomePanel", "thumb: $x") }
            val all = d.listFiles { x -> x.name.startsWith("r") && x.name.endsWith(".jpg") }?.sortedBy { it.name.drop(1).dropLast(4).toLongOrNull() ?: 0L } ?: return@execute
            all.take(maxOf(0, all.size - RECTHUMB_MAX)).forEach { it.delete() }
        }
    }
    fun hasRecThumb(id: Long) = fresh.containsKey(recThumbName(id)) || (dir != null && File(dir, recThumbName(id)).exists())
    fun dropRecThumb(id: Long) { val name = recThumbName(id); fresh.remove(name); val d = dir ?: return; disk.execute { File(d, name).delete() } }
    /** A photo or thumbnail of this run that is still in memory (main thread). */
    fun freshPhoto(name: String): Bitmap? = fresh[name]
    /** Reads one from the disk (any thread); null: not there (yet) or damaged. */
    fun readPhoto(name: String): Bitmap? = photoFile(name)?.takeIf { it.exists() }?.let { BitmapFactory.decodeFile(it.path) }
    private val toSave = java.util.concurrent.atomic.AtomicReference<List<CallEntry>?>(null)
    private fun save(dropped: List<String> = emptyList()) {
        val d = dir ?: return
        // The text is made on the disk thread, and saves that pile up (a burst of HIST lines) become one write:
        // each task writes the newest list still waiting, the ones after it find nothing left to write.
        toSave.set(entries.toList())
        disk.execute {
            val list = toSave.getAndSet(null)
            try {
                if (list != null) {
                    val text = list.joinToString("") { CallFormat.line(it) + "\n" }
                    val tmp = File(d, "calls.tmp"); tmp.writeText(text); tmp.renameTo(File(d, "calls.txt"))
                }
                dropped.forEach { File(d, it).delete() }
            } catch (x: Exception) {
                if (list != null) toSave.compareAndSet(null, list)   // not written: the next save task tries it again (unless a newer list waits)
                Log.w("HomePanel", "calls: $x")
            }
        }
    }
}
