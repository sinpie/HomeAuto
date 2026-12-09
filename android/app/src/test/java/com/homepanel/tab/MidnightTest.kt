package com.homepanel.tab

import com.homepanel.tab.core.SkyCache
import org.junit.Assert.assertEquals
import org.junit.Test
import java.util.Calendar
import java.util.TimeZone

// SkyCache.localMidnight skips the Calendar when the zone offset does not change; it must give the Calendar's answer.
class MidnightTest {
    private fun byCalendar(utc: Long): Long = Calendar.getInstance().apply {
        timeInMillis = utc * 1000; set(Calendar.HOUR_OF_DAY, 0); set(Calendar.MINUTE, 0); set(Calendar.SECOND, 0); set(Calendar.MILLISECOND, 0)
    }.timeInMillis / 1000

    @Test fun sameAsCalendar() {
        val keep = TimeZone.getDefault()
        try {
            for (zone in listOf("Asia/Seoul", "UTC", "America/New_York", "Australia/Lord_Howe")) {
                TimeZone.setDefault(TimeZone.getTimeZone(zone))
                var t = 1_767_225_600L   // 2026-01-01, then every 37 minutes through the year (both DST changes)
                while (t < 1_798_761_600L) { assertEquals("$zone $t", byCalendar(t), SkyCache.localMidnight(t)); t += 2220 }
            }
        } finally { TimeZone.setDefault(keep) }
    }
}
