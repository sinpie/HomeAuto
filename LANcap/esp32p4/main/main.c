// LANcap 7-inch board firmware (GUITION JC1060P470C_I_W_Y, ESP32-P4).
// Port A = onboard RJ45 (internal EMAC + IP101), Port B = W5500 over SPI.
// No IP stack: frames go A<->B unchanged, copies go to the monitor stream.
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_eth.h"
#include "esp_mac.h"
#include "esp_idf_version.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "sdkconfig.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
// v6: SPI MAC drivers come from the component registry (main/idf_component.yml).
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
#endif
#include "bridge.h"
#include "monitor.h"

static const char *TAG = "lancap";

#define CHECK(x)                                                                    \
    do {                                                                            \
        esp_err_t err_ = (x);                                                       \
        if (err_ != ESP_OK) {                                                       \
            ESP_LOGE(TAG, "%s failed: %s (line %d)", #x, esp_err_to_name(err_), __LINE__); \
            return err_;                                                            \
        }                                                                           \
    } while (0)

// ---- port A: internal EMAC + IP101 ----------------------------------------

static esp_err_t start_port_a(esp_eth_handle_t *out)
{
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac.smi_gpio.mdc_num = CONFIG_LANCAP_EMAC_MDC_GPIO;
    emac.smi_gpio.mdio_num = CONFIG_LANCAP_EMAC_MDIO_GPIO;
    emac.interface = EMAC_DATA_INTERFACE_RMII;
    emac.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    emac.clock_config.rmii.clock_gpio = CONFIG_LANCAP_EMAC_RMII_CLK_GPIO;
    emac.emac_dataif_gpio.rmii.tx_en_num = CONFIG_LANCAP_EMAC_TXEN_GPIO;
    emac.emac_dataif_gpio.rmii.txd0_num = CONFIG_LANCAP_EMAC_TXD0_GPIO;
    emac.emac_dataif_gpio.rmii.txd1_num = CONFIG_LANCAP_EMAC_TXD1_GPIO;
    emac.emac_dataif_gpio.rmii.crs_dv_num = CONFIG_LANCAP_EMAC_CRSDV_GPIO;
    emac.emac_dataif_gpio.rmii.rxd0_num = CONFIG_LANCAP_EMAC_RXD0_GPIO;
    emac.emac_dataif_gpio.rmii.rxd1_num = CONFIG_LANCAP_EMAC_RXD1_GPIO;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = CONFIG_LANCAP_EMAC_PHY_ADDR;
    phy_cfg.reset_gpio_num = CONFIG_LANCAP_EMAC_PHY_RST_GPIO;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    // v6 removed esp_eth_phy_new_ip101(); the IEEE 802.3 generic PHY driver is used.
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);
#else
    esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_cfg);
#endif
    if (!mac || !phy) {
        ESP_LOGE(TAG, "port A: MAC/PHY create failed");
        return ESP_FAIL;
    }
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    CHECK(esp_eth_driver_install(&cfg, out));
    return ESP_OK;
}

// ---- port B: W5500 ---------------------------------------------------------

static esp_err_t start_port_b(esp_eth_handle_t *out)
{
    esp_err_t e = gpio_install_isr_service(0);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        return e;
    }
    spi_bus_config_t bus = {
        .mosi_io_num = CONFIG_LANCAP_W5500_MOSI_GPIO,
        .miso_io_num = CONFIG_LANCAP_W5500_MISO_GPIO,
        .sclk_io_num = CONFIG_LANCAP_W5500_SCLK_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t dev = {
        .mode = 0,
        .clock_speed_hz = CONFIG_LANCAP_W5500_SPI_MHZ * 1000 * 1000,
        .queue_size = 20,
        .spics_io_num = CONFIG_LANCAP_W5500_CS_GPIO,
    };
    eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &dev);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    w5500.base.int_gpio_num = CONFIG_LANCAP_W5500_INT_GPIO;  // espressif/w5500 v2 layout
#else
    w5500.int_gpio_num = CONFIG_LANCAP_W5500_INT_GPIO;
#endif
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = CONFIG_LANCAP_W5500_PHY_ADDR;
    phy_cfg.reset_gpio_num = CONFIG_LANCAP_W5500_RST_GPIO;
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_cfg);
    if (!mac || !phy) {
        ESP_LOGE(TAG, "port B: MAC/PHY create failed");
        return ESP_FAIL;
    }
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    CHECK(esp_eth_driver_install(&cfg, out));
    return ESP_OK;
}

// ---- MAC / promiscuous -----------------------------------------------------

static bool parse_mac(const char *s, uint8_t m[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 0xFF) {
            return false;
        }
        m[i] = (uint8_t)v[i];
    }
    return true;
}

static esp_err_t configure_port(esp_eth_handle_t h, int port)
{
    uint8_t mac[6];
#if CONFIG_LANCAP_SET_PORT_MAC
    if (!parse_mac(CONFIG_LANCAP_PORT_MAC, mac)) {
        ESP_LOGE(TAG, "LANCAP_PORT_MAC '%s' is not aa:bb:cc:dd:ee:ff", CONFIG_LANCAP_PORT_MAC);
        return ESP_ERR_INVALID_ARG;
    }
    CHECK(esp_eth_ioctl(h, ETH_CMD_S_MAC_ADDR, mac));
#else
    (void)parse_mac;
    if (port == LC_PORT_B) {
        // W5500 has no factory MAC. The bridge never sends its own frames, so any
        // locally administered address works; derive one from the chip's base MAC.
        CHECK(esp_read_mac(mac, ESP_MAC_ETH));
        mac[0] |= 0x02;
        mac[5] ^= 0x01;
        CHECK(esp_eth_ioctl(h, ETH_CMD_S_MAC_ADDR, mac));
    }
#endif
    bool on = true;
    CHECK(esp_eth_ioctl(h, ETH_CMD_S_PROMISCUOUS, &on));
    CHECK(esp_eth_ioctl(h, ETH_CMD_G_MAC_ADDR, mac));
    ESP_LOGI(TAG, "port %c: promiscuous on, own MAC %02x:%02x:%02x:%02x:%02x:%02x (not used for bridging)",
             'A' + port, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return ESP_OK;
}

// ---- events ----------------------------------------------------------------

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    esp_eth_handle_t h = *(esp_eth_handle_t *)data;
    int port = bridge_port_of(h);
    const char *name = port == LC_PORT_A ? CONFIG_LANCAP_PORT_A_NAME
                     : port == LC_PORT_B ? CONFIG_LANCAP_PORT_B_NAME : "?";
    if (id == ETHERNET_EVENT_CONNECTED) {
        eth_speed_t speed = ETH_SPEED_10M;
        eth_duplex_t duplex = ETH_DUPLEX_HALF;
        esp_eth_ioctl(h, ETH_CMD_G_SPEED, &speed);
        esp_eth_ioctl(h, ETH_CMD_G_DUPLEX_MODE, &duplex);
        bridge_set_link(port, true);
        ESP_LOGI(TAG, "LINK %s up %s %s", name, speed == ETH_SPEED_100M ? "100M" : "10M",
                 duplex == ETH_DUPLEX_FULL ? "full" : "half");
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        bridge_set_link(port, false);
        ESP_LOGW(TAG, "LINK %s down", name);
    }
}

static esp_err_t lancap_main(void)
{
    CHECK(monitor_start());
    ESP_LOGI(TAG, "LANcap P4 bridge, ESP-IDF %s", esp_get_idf_version());
    CHECK(esp_event_loop_create_default());
    CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL));

    esp_eth_handle_t a = NULL, b = NULL;
    CHECK(start_port_a(&a));
    CHECK(start_port_b(&b));
    CHECK(configure_port(a, LC_PORT_A));
    CHECK(configure_port(b, LC_PORT_B));
    CHECK(bridge_attach(a, b));
    CHECK(esp_eth_start(a));
    CHECK(esp_eth_start(b));
    ESP_LOGI(TAG, "bridge running: %s <-> %s", CONFIG_LANCAP_PORT_A_NAME, CONFIG_LANCAP_PORT_B_NAME);
    return ESP_OK;
}

void app_main(void)
{
    if (lancap_main() != ESP_OK) {
        ESP_LOGE(TAG, "start failed; bridge NOT running (see errors above)");
    }
}
