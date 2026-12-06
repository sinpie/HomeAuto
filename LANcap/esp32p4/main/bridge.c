#include "bridge.h"
#include <stdlib.h>
#include "monitor.h"
#include "frame.h"

static esp_eth_handle_t s_port[2];
static lc_port_stats_t s_stats[2];

// Runs in the receiving driver's RX task. The driver hands over ownership of
// `buffer` (malloc'ed); it must be freed here. Each port's transmit is only
// ever called from the *other* port's RX task, so no locking is needed.
static esp_err_t on_frame(esp_eth_handle_t h, uint8_t *buffer, uint32_t length, void *priv)
{
    (void)h;
    int in = (int)(intptr_t)priv;
    int out = in ^ 1;
    lc_port_stats_t *st = &s_stats[in];
    st->rx++;
    st->rx_bytes += length;

    uint8_t flags;
    if (!s_stats[out].link_up) {
        st->no_link++;
        flags = LC_F_NO_LINK;
    } else if (esp_eth_transmit(s_port[out], buffer, length) == ESP_OK) {
        st->fwd++;
        flags = LC_F_FWD_OK;
    } else {
        st->fwd_fail++;
        flags = LC_F_FWD_FAIL;
    }
    monitor_push((uint8_t)in, flags, buffer, length);
    free(buffer);
    return ESP_OK;
}

esp_err_t bridge_attach(esp_eth_handle_t port_a, esp_eth_handle_t port_b)
{
    s_port[LC_PORT_A] = port_a;
    s_port[LC_PORT_B] = port_b;
    esp_err_t err = esp_eth_update_input_path(port_a, on_frame, (void *)(intptr_t)LC_PORT_A);
    if (err == ESP_OK) {
        err = esp_eth_update_input_path(port_b, on_frame, (void *)(intptr_t)LC_PORT_B);
    }
    return err;
}

int bridge_port_of(esp_eth_handle_t h)
{
    if (h == s_port[LC_PORT_A]) {
        return LC_PORT_A;
    }
    if (h == s_port[LC_PORT_B]) {
        return LC_PORT_B;
    }
    return -1;
}

void bridge_set_link(int port, bool up)
{
    if (port == LC_PORT_A || port == LC_PORT_B) {
        s_stats[port].link_up = up;
    }
}

const lc_port_stats_t *bridge_stats(int port) { return &s_stats[port & 1]; }
