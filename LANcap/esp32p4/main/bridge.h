#pragma once
// Transparent 2-port forwarder: every frame received on one port is sent
// unchanged on the other port, then copied to the monitor.
#include <stdbool.h>
#include <stdint.h>
#include "esp_eth.h"

#define LC_PORT_A 0  // onboard RJ45 (EMAC + IP101)
#define LC_PORT_B 1  // W5500

typedef struct {
    volatile uint32_t rx;        // frames received on this port
    volatile uint32_t rx_bytes;  // wraps at 4 GiB
    volatile uint32_t fwd;       // forwarded to the other port OK
    volatile uint32_t fwd_fail;  // esp_eth_transmit() error on the other port
    volatile uint32_t no_link;   // not forwarded: other port link down
    volatile bool link_up;
} lc_port_stats_t;

// Registers the input path on both handles. Call before esp_eth_start().
esp_err_t bridge_attach(esp_eth_handle_t port_a, esp_eth_handle_t port_b);
// Link state from ETH_EVENT (returns port index or -1 for unknown handle).
int bridge_port_of(esp_eth_handle_t h);
void bridge_set_link(int port, bool up);
const lc_port_stats_t *bridge_stats(int port);
