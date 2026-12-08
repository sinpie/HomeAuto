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
    // LANcap's Wi-Fi setup network password (LANcap SETUP_PSK, pushed by android_panel.py config) and the home Wi-Fi
    // name LANcap last reported (fills in the setup form; the tablet cannot read its own saved Wi-Fi password)
    var setupPsk: String get() = p.getString("setup_psk", "") ?: ""; set(v) { p.edit().putString("setup_psk", v).apply() }
    var lancapSsid: String get() = p.getString("lancap_ssid", "") ?: ""; set(v) { if (v != lancapSsid) p.edit().putString("lancap_ssid", v).apply() }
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
