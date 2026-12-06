#pragma once
// Packet monitor: ring buffer -> framed stream (pcap data + text) on USB/UART.
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Installs the output transport, redirects ESP_LOG into framed text,
// creates the ring buffer and the monitor task.
esp_err_t monitor_start(void);

// Called from the bridge (driver RX task). Never blocks; counts drops when full.
void monitor_push(uint8_t port, uint8_t flags, const uint8_t *frame, size_t len);

// Framed text line (thread-safe). Also used by the ESP_LOG hook.
void monitor_text(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
