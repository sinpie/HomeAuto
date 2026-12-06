#pragma once
// Copy this file to local_config.h (ignored by git) and set your home's values.
#define WALLPAD_EW11_HOST "192.168.0.100"  // EW11 IP address on your LAN
#define WALLPAD_EW11_PORT 8899             // EW11 TCP server port

// WiFi (optional). Leave WIFI_SSID empty to use the Ethernet port instead.
// The board's WiFi runs on its ESP32-C6 coprocessor: 2.4 GHz networks only.
#define WIFI_SSID ""
#define WIFI_PASSWORD ""

// Weather location (optional). Without it the location is estimated from the public IP,
// which usually gives the internet provider's city, not your home.
#define WEATHER_PLACE "서울 중구"
#define WEATHER_LAT 37.56f
#define WEATHER_LON 126.99f

// LANcap event receiver (optional). The same token goes into LANcap's own private config;
// leave it empty to keep the receiver off. LANcap connects to this panel's IP on LANCAP_PORT.
#define LANCAP_TOKEN ""
#define LANCAP_PORT 8891
