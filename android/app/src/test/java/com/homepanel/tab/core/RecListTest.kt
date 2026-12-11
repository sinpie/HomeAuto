package com.homepanel.tab.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** The recordings list as LANcap's REC lines build it (WALLPAD_PROXY.md 7.5, LANcap/ebyte/events/rec.c). */
class RecListTest {
    @Test fun statusListAndPages() {
        val r = RecList()
        assertFalse(r.recording()); assertNull(r.nextPage())
        r.line("REC|S|ok|12|16|20301")
        assertTrue(r.recording()); assertEquals(12, r.count); assertEquals(20301L, r.totalMb)
        assertTrue(r.needFirst())
        assertEquals("REC|LIST|0|10", r.nextPage())
        assertNull(r.nextPage())   // one at a time
        for (i in 0 until 10) r.line("REC|L|${1765400000 - i * 100}|${30 + i}|8003|${100 + i}|vabpo")
        r.line("REC|LEND|10|1")
        assertEquals(10, r.items.size); assertTrue(r.more)
        assertEquals("REC|LIST|1765399100|10", r.nextPage())
        r.line("REC|L|1765399000|5|-|9|a"); r.line("REC|LEND|1|0")
        assertFalse(r.more); assertNull(r.nextPage())
        val last = r.items.last()
        assertEquals("", last.station); assertFalse(last.video); assertEquals(1765399000000L, last.atMs)
        assertTrue(r.items.first().opened); assertTrue(r.items.first().answered)
    }

    @Test fun finishedDeletedAndMalformed() {
        val r = RecList()
        r.line("REC|S|ok|1|1|100")
        r.nextPage(); r.line("REC|L|1765400000|10|8003|50|vr"); r.line("REC|LEND|1|0")
        assertTrue(r.items[0].running)
        r.line("REC|N|1765400000|42|8003|300|vaw")   // the same call, finished
        assertEquals(1, r.items.size); assertEquals(42, r.items[0].sec); assertFalse(r.items[0].running)
        r.line("REC|N|1765409999|8|8004|40|va")       // a newer one goes first
        assertEquals(1765409999L, r.items[0].id); assertEquals(2, r.count)
        r.line("REC|L|x|1|8003|1|v"); r.line("REC|L|1|1|80 03|1|v"); r.line("REC|L|1|1|8003|1|VV")
        assertEquals(2, r.items.size)
        r.line("REC|D|1765400000|fail")
        assertEquals(1765400000L, r.deleteFailed); assertEquals(2, r.items.size)
        r.line("REC|D|1765400000|ok")
        assertEquals(1765400000L, r.deleted); assertEquals(1, r.items.size); assertEquals(1, r.count)
        assertEquals("REC|DEL|5", RecList.deleteCommand(5)); assertEquals("REC|LIST|0|10", RecList.listCommand(-3, 99))
    }

    @Test fun notRecordingAndANewLink() {
        val r = RecList()
        r.line("REC|S|err|0|0|0")
        assertFalse(r.recording()); assertFalse(r.needFirst())
        r.line("REC|S|ok|0|0|0"); r.nextPage(); r.line("REC|LEND|0|0")
        assertFalse(r.needFirst())   // nothing there: not asked again and again
        r.reset()
        assertEquals("", r.state); assertFalse(r.recording())
    }

    @Test fun categoryField() {
        assertEquals("office", RecList.item("REC|L|1765400000|10|8005|50|va|office".split('|'))?.kind)
        assertEquals("", RecList.item("REC|L|1765400000|10|8005|50|va".split('|'))?.kind)
        assertNull(RecList.item("REC|L|1765400000|10|8005|50|va|Of fice".split('|')))
        assertEquals(4, doorOfKind("office")); assertEquals(1, doorOfKind("1f")); assertNull(doorOfKind("x"))
    }

    @Test fun recordingOfACall() {
        val r = RecList()
        r.line("REC|S|ok|1|1|100"); r.nextPage(); r.line("REC|L|1765400000|10|8003|50|va"); r.line("REC|LEND|1|0")
        assertEquals(1765400000L, r.forCall(1765400012_000L, "8003", 90_000L)?.id)   // the pad saw it ring 12 s later
        assertNull(r.forCall(1765400012_000L, "8004", 90_000L))
        assertNull(r.forCall(1765400200_000L, "8003", 90_000L))
        // a second ring a minute later has its own recording: each call gets the nearest one
        r.line("REC|N|1765400060|8|8003|40|va")
        assertEquals(1765400000L, r.forCall(1765400005_000L, "8003", 90_000L)?.id)
        assertEquals(1765400060L, r.forCall(1765400062_000L, "8003", 90_000L)?.id)
        assertEquals("REC|L|1|1|123456789012345|1|va".let { RecList.item(it.split('|'))?.station }, "123456789012345")
    }
}
