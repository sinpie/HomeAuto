package com.homepanel.tab.core

import com.homepanel.tab.link.AppUpdate
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.file.Files

class UpdatesTest {
    private val link = AppUpdate(Files.createTempDirectory("up").toFile(), 29951440) {}
    private val u = Updates(link, "1.0.0", 0L, { _, _ -> }, {})
    private fun offer(build: Long, name: String) {
        link.line("OTA|H|tab|1|${"a".repeat(32)}"); link.line("OTA|H|tab|2|${"b".repeat(32)}"); link.line("OTA|S|tab|$build|1000|$name")
    }
    @Test fun timesAreKoreanWhateverTheZone() {
        val was = java.util.TimeZone.getDefault()
        try {
            java.util.TimeZone.setDefault(java.util.TimeZone.getTimeZone("UTC"))
            assertEquals("2026.12.13 09:34", Updates.buildText(29952034))   // 00:34 UTC
            assertEquals("12월 13일 09:34", Updates.installText(29952034L * 60_000))
        } finally { java.util.TimeZone.setDefault(was) }
    }
    @Test fun whatTheRowSays() {
        assertEquals("업데이트 확인 불가", u.text(true))
        offer(29951440, "1.0.0")
        assertTrue(u.text(true).startsWith("최신 버전")); assertTrue(u.latest(true)); assertEquals("", u.button())
        assertEquals("업데이트 확인 불가", u.text(false))
        offer(29951500, "1.0.1")
        assertEquals("새 버전 1.0.1 있음", u.text(true)); assertEquals("받기", u.button()); assertFalse(u.latest(true))
        offer(29951501, "1.0.0")   // the same version built again
        assertTrue(u.text(true).contains("1.0.0 (빌드 "))
    }
    @Test fun whatAndroidSaidGoesWithTheNextFile() {
        offer(29951500, "1.0.1")
        u.installEnded("설치하지 않았습니다"); assertEquals("설치하지 않았습니다", u.text(true))
        offer(29951440, "1.0.0"); assertTrue(u.text(true).startsWith("최신 버전"))
    }
    @Test fun thePanelStaysUntilAndroidAnswers() {
        offer(29951500, "1.0.1")
        u.resumed(); assertFalse(u.installing)                    // the app in front without an install
        u.asking(); assertTrue(u.installing); u.resumed(); assertEquals(Updates.Phase.INSTALLING, u.phase)
        u.resumed(); assertEquals("설치하는 중", u.text(true))      // back from Google's question
        u.installEnded("설치하지 않았습니다"); assertFalse(u.installing); assertEquals("설치하지 않았습니다", u.text(true))
    }
    @Test fun nothingIsFetchedWhileTheLinkIsNeeded() {
        offer(29951500, "1.0.1")
        u.tick(null, "", true, true); u.tick("127.0.0.1", "0".repeat(64), false, true); u.tick("127.0.0.1", "0".repeat(64), true, false)
        assertEquals(AppUpdate.State.IDLE, link.state)
        u.tick("127.0.0.1", "0".repeat(64), true, true)
        assertTrue(link.state != AppUpdate.State.IDLE)
        link.stop("user")
    }
    @Test fun whenItGoesOnByItself() {
        assertEquals(0L, Updates.retryAfter("page")); assertEquals(Updates.RETRY_MS, Updates.retryAfter("call")); assertEquals(Updates.RETRY_MS, Updates.retryAfter("link"))
        assertEquals(Updates.GIVE_UP_MS, Updates.retryAfter("gone")); assertEquals(Updates.GIVE_UP_MS, Updates.retryAfter("hash"))
        assertNull(Updates.retryAfter("user")); assertNull(Updates.retryAfter("space"))
    }
}
