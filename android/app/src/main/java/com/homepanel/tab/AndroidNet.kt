package com.homepanel.tab

import android.content.Context
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.net.NetworkCapabilities
import android.net.wifi.WifiManager
import com.homepanel.tab.link.NetworkInfo
import java.net.Inet4Address

/** Network facts for the links (any thread). up() and localIp() are asked many times a second by the bus thread, so they
 *  are kept from ConnectivityManager's default-network callback instead of asking the system (a binder call) each time. */
class AndroidNet(context: Context) : NetworkInfo {
    private val cm = context.getSystemService(ConnectivityManager::class.java)
    private val wifi = context.applicationContext.getSystemService(WifiManager::class.java)
    @Volatile private var network: Network? = null
    @Volatile private var lan = false        // the default network is WiFi or Ethernet
    @Volatile private var wifiNet = false
    @Volatile private var ip: String? = null

    init {
        cm.registerDefaultNetworkCallback(object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(n: Network) { if (n != network) { network = n; lan = false; wifiNet = false; ip = null } }
            override fun onCapabilitiesChanged(n: Network, caps: NetworkCapabilities) {
                network = n
                wifiNet = caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                lan = wifiNet || caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
            }
            override fun onLinkPropertiesChanged(n: Network, lp: LinkProperties) {
                network = n
                ip = lp.linkAddresses.map { it.address }.firstOrNull { it is Inet4Address && !it.isLoopbackAddress }?.hostAddress
            }
            override fun onLost(n: Network) { if (n == network) { network = null; lan = false; wifiNet = false; ip = null } }
        })
    }

    override fun up(): Boolean = lan
    override fun localIp(): String? = if (lan) ip else null
    @Suppress("DEPRECATION")
    override fun rssi(): Int {
        if (!wifiNet) return 0
        val r = wifi.connectionInfo?.rssi ?: return 0
        return if (r <= -127 || r >= 0) 0 else r
    }
}
