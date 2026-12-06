package com.homepanel.tab

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.wifi.WifiManager
import com.homepanel.tab.link.NetworkInfo
import java.net.Inet4Address

/** Network facts for the links, from ConnectivityManager / WifiManager (any thread). */
class AndroidNet(context: Context) : NetworkInfo {
    private val cm = context.getSystemService(ConnectivityManager::class.java)
    private val wifi = context.applicationContext.getSystemService(WifiManager::class.java)

    override fun up(): Boolean {
        val caps = cm.getNetworkCapabilities(cm.activeNetwork ?: return false) ?: return false
        return caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) || caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
    }
    override fun localIp(): String? {
        val lp = cm.getLinkProperties(cm.activeNetwork ?: return null) ?: return null
        return lp.linkAddresses.map { it.address }.firstOrNull { it is Inet4Address && !it.isLoopbackAddress }?.hostAddress
    }
    @Suppress("DEPRECATION")
    override fun rssi(): Int {
        val caps = cm.getNetworkCapabilities(cm.activeNetwork ?: return 0) ?: return 0
        if (!caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) return 0
        val r = wifi.connectionInfo?.rssi ?: return 0
        return if (r <= -127 || r >= 0) 0 else r
    }
}
