package com.homepanel.tab.link

import com.homepanel.tab.core.WifiSetup
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

// LANcap Wi-Fi profile lines (LANcap/ebyte/WIFI_SETUP.md section 2.1).
class WifiSetupTest {
    @Test fun piecesFitALineAndJoinBack() {
        val ssid = "우리집-Wi-Fi_5G-거실"   // UTF-8, 24 bytes
        val psk = "p|ss w0rd with bars|and spaces~~~~" // '|' must survive (hex)
        val c = LancapLink.wifiCommands(ssid, psk)!!
        assertEquals("WIFI|BEGIN", c.first())
        c.forEach { assertTrue(it, it.length < LancapLink.LINE) }
        val s = c.filter { it.startsWith("WIFI|SSID|") }.joinToString("") { it.substring(10) }
        val k = c.filter { it.startsWith("WIFI|PSK|") }.joinToString("") { it.substring(9) }
        c.filter { it.startsWith("WIFI|SSID|") || it.startsWith("WIFI|PSK|") }.forEach { assertTrue(it.substringAfterLast('|').length <= LancapLink.WIFI_PIECE) }
        assertEquals(ssid, String(LancapLink.fromHex(s)!!, Charsets.UTF_8))
        assertEquals(psk, String(LancapLink.fromHex(k)!!, Charsets.US_ASCII))
        assertEquals("WIFI|APPLY|${ssid.toByteArray().size}|${psk.length}", c.last())
    }
    @Test fun longestProfileFitsTheQueue() {
        val c = LancapLink.wifiCommands("a".repeat(32), "b".repeat(63))!!
        assertEquals(1 + 2 + 3 + 1, c.size)   // the link's command queue holds 12
        assertNotNull(LancapLink.wifiCommands("x", "0123456789abcdef".repeat(4)))   // 64 hex PSK
    }
    @Test fun refusesBadProfiles() {
        assertNull(LancapLink.wifiCommands("", "password"))
        assertNull(LancapLink.wifiCommands("a".repeat(33), "password"))
        assertNull(LancapLink.wifiCommands("home", ""))         // open network
        assertNull(LancapLink.wifiCommands("home", "short"))
        assertNull(LancapLink.wifiCommands("home", "z".repeat(64)))   // 64 but not hex
        assertNull(LancapLink.wifiCommands("home", "비밀번호비밀번호"))   // not ASCII
    }
    @Test fun statusLines() {
        assertEquals(listOf("MODE", "sta", "686f6d65"), WifiSetup.parse("WIFI|MODE|sta|686f6d65"))
        assertEquals(listOf("OK"), WifiSetup.parse("WIFI|OK"))
        assertEquals(listOf("LAST", "fail", "wrong_key"), WifiSetup.parse("WIFI|LAST|fail|wrong_key"))
        assertNull(WifiSetup.parse("WIFI|-52"))   // the signal line stays with the old handler
        assertNull(WifiSetup.parse("WIFI|SET|00"))
    }
    @Test fun scanListOneRowPerName() {
        val raw = listOf("home" to -70, "home" to -48, "" to -30, "lancap-wifi-setup" to -40, "cafe" to -60,
            "home_5G" to -55, "x".repeat(33) to -20, "cafe" to -80)
        val l = WifiSetup.uniqueNetworks(raw)
        assertEquals(listOf("home", "home_5G", "cafe"), l.map { it.ssid })
        assertEquals(-48, l[0].rssi)
    }
    @Test fun reportedNameIsCutTo23Bytes() {
        val long = "a-very-long-network-name-30b"
        assertTrue(WifiSetup.sameSsid(long.toByteArray().copyOf(23), long))
        assertFalse(WifiSetup.sameSsid("home".toByteArray(), "home2"))
        assertTrue(WifiSetup.sameSsid("home".toByteArray(), "home"))
    }
}
