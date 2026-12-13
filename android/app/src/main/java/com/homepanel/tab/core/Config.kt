package com.homepanel.tab.core

import android.content.SharedPreferences
import com.homepanel.tab.weather.LocationStore

// Settings kept on the tablet (the P4's local_config.h + NVS). Nothing private is in the APK: the EW11 address,
// LANcap key and the configured place are pushed over the localhost debug port (tools/android_config.py) and stay
// in the app's private storage.
class Config(private val p: SharedPreferences) : LocationStore {
    var ew11Host: String get() = p.getString("ew11_host", "") ?: ""; set(v) { p.edit().putString("ew11_host", v.trim()).apply() }
    var ew11Port: Int get() = p.getInt("ew11_port", 8899); set(v) { p.edit().putInt("ew11_port", v).apply() }
    var lancapKey: String get() = p.getString("lancap_key", "") ?: ""; set(v) { p.edit().putString("lancap_key", v.trim().lowercase()).apply() }
    var beaconPort: Int get() = p.getInt("beacon_port", 8892); set(v) { p.edit().putInt("beacon_port", v).apply() }
    var brightness: Int get() = p.getInt("brightness", 80); set(v) { p.edit().putInt("brightness", v).apply() }
    // Idle brightness in percent; 0 = the backlight's minimum (the screen stays on). The screen is never turned off.
    var dimLevel: Int get() = p.getInt("dim_level", 0); set(v) { p.edit().putInt("dim_level", v.coerceIn(0, 100)).apply() }
    // Settings page: seconds without a touch before the screen goes dark, back to the home page then, the visitor
    // chime, recording of lobby calls, and a monthly goal per meter (0 = none; kWh for electricity, m3 for the others)
    var idleSec: Int get() = p.getInt("idle_sec", 60).coerceIn(15, 3600); set(v) { p.edit().putInt("idle_sec", v.coerceIn(15, 3600)).apply() }
    var homeOnIdle: Boolean get() = p.getBoolean("home_on_idle", false); set(v) { p.edit().putBoolean("home_on_idle", v).apply() }
    var chimeOn: Boolean get() = p.getBoolean("chime_on", true); set(v) { p.edit().putBoolean("chime_on", v).apply() }
    var recordOn: Boolean get() = p.getBoolean("record_on", true); set(v) { p.edit().putBoolean("record_on", v).apply() }
    // Ringtone (index of Chime.NAMES), its level and the caller's voice level in percent of the tablet's own volume
    var chimeTune: Int get() = p.getInt("chime_tune", 0); set(v) { p.edit().putInt("chime_tune", v).apply() }
    /** Once: the list lost its second entry (ding dong, 2026-12-11), so a saved choice after it moves up one. */
    fun migrateChime() {
        if (p.getInt("chime_list", 1) >= 2) return
        val t = p.getInt("chime_tune", 0)
        p.edit().putInt("chime_tune", if (t >= 2) t - 1 else 0).putInt("chime_list", 2).apply()
    }
    // the name of the music file the user picked as ringtone (the copy is files/ringtone), "" = none
    var chimeFile: String get() = p.getString("chime_file", "") ?: ""; set(v) { p.edit().putString("chime_file", v).apply() }
    var chimeVolume: Int get() = p.getInt("chime_volume", 100).coerceIn(10, 100); set(v) { p.edit().putInt("chime_volume", v.coerceIn(10, 100)).apply() }
    var talkVolume: Int get() = p.getInt("talk_volume", 100).coerceIn(10, 100); set(v) { p.edit().putInt("talk_volume", v.coerceIn(10, 100)).apply() }
    // Meter k's readings come once a day just after midnight (then "today" is yesterday's use): 1 yes, 0 no, -1 not seen yet
    fun energyPosted(k: Int): Int = p.getInt("energy_posted_$k", -1)
    fun setEnergyPosted(k: Int, v: Boolean) { if (energyPosted(k) != (if (v) 1 else 0)) p.edit().putInt("energy_posted_$k", if (v) 1 else 0).apply() }
    fun energyGoal(k: Int): Int = p.getInt("energy_goal_$k", 0)
    fun setEnergyGoal(k: Int, v: Int) { p.edit().putInt("energy_goal_$k", v.coerceIn(0, 9999)).apply() }
    // LANcap's Wi-Fi setup network password (LANcap SETUP_PSK, pushed by android_panel.py config) and the home Wi-Fi
    // name LANcap last reported (fills in the setup form; the tablet cannot read its own saved Wi-Fi password)
    var setupPsk: String get() = p.getString("setup_psk", "") ?: ""; set(v) { p.edit().putString("setup_psk", v).apply() }
    var lancapSsid: String get() = p.getString("lancap_ssid", "") ?: ""; set(v) { if (v != lancapSsid) p.edit().putString("lancap_ssid", v).apply() }
    // when LANcap's visit history was last asked for and came whole (epoch ms), 0 = never
    var histSyncAt: Long get() = p.getLong("hist_sync_at", 0L); set(v) { p.edit().putLong("hist_sync_at", v).apply() }
    // the app version seen at the last start (versionCode), 0 = none yet: a higher one now means it was just updated
    var seenVersion: Long get() = p.getLong("seen_version", 0L); set(v) { p.edit().putLong("seen_version", v).apply() }
    var debugPort: Int get() = p.getInt("debug_port", 8890); set(v) { p.edit().putInt("debug_port", v).apply() }

    fun setConfiguredPlace(name: String, lat: Double, lon: Double) {
        p.edit().putString("cfg_place", name).putFloat("cfg_lat", lat.toFloat()).putFloat("cfg_lon", lon.toFloat()).apply()
    }

    override fun saved(): Triple<Double, Double, String>? {
        if (!p.contains("loc_lat")) return null
        return Triple(java.lang.Double.longBitsToDouble(p.getLong("loc_lat", 0)), java.lang.Double.longBitsToDouble(p.getLong("loc_lon", 0)), p.getString("loc_place", "") ?: "")
    }
    override fun save(lat: Double, lon: Double, place: String) {
        p.edit().putLong("loc_lat", lat.toRawBits()).putLong("loc_lon", lon.toRawBits()).putString("loc_place", place).apply()
    }
    override fun configured(): Triple<Double, Double, String>? {
        val name = p.getString("cfg_place", "") ?: ""
        if (name.isEmpty()) return null
        return Triple(p.getFloat("cfg_lat", 0f).toDouble(), p.getFloat("cfg_lon", 0f).toDouble(), name)
    }
}
