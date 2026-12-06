#include "monitor.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/ringbuf.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "bridge.h"
#include "frame.h"
#include "pkt_summary.h"

#if CONFIG_LANCAP_OUT_UART0
#include "driver/uart.h"
#else
#include "driver/usb_serial_jtag.h"
#endif

#define SNAPLEN CONFIG_LANCAP_SNAPLEN
#define TEXT_MAX 240
#define TX_WAIT_MS 20

typedef struct __attribute__((packed)) {
    int64_t ts_us;
    uint16_t orig_len;
    uint16_t cap_len;
    uint8_t port;
    uint8_t flags;
} rec_hdr_t;

static RingbufHandle_t s_rb;
static SemaphoreHandle_t s_tx_lock;
static volatile uint32_t s_mon_drop;   // ring buffer full
static volatile uint32_t s_tx_short;   // transport accepted fewer bytes than a frame
static bool s_ready;

static const char *port_name(int p)
{
    return p == LC_PORT_A ? CONFIG_LANCAP_PORT_A_NAME : CONFIG_LANCAP_PORT_B_NAME;
}

// ---- transport -------------------------------------------------------------

static esp_err_t transport_init(void)
{
#if CONFIG_LANCAP_OUT_UART0
    uart_config_t cfg = {
        .baud_rate = CONFIG_LANCAP_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(UART_NUM_0, 256, 32 * 1024, 0, NULL, 0);
    if (err == ESP_OK) {
        err = uart_param_config(UART_NUM_0, &cfg);
    }
    return err;
#else
    usb_serial_jtag_driver_config_t cfg = {
        .tx_buffer_size = 32 * 1024,
        .rx_buffer_size = 256,
    };
    return usb_serial_jtag_driver_install(&cfg);
#endif
}

// Writes one whole encoded frame under the lock.
static void transport_write(const uint8_t *buf, size_t len)
{
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
#if CONFIG_LANCAP_OUT_UART0
    int w = uart_write_bytes(UART_NUM_0, buf, len);
#else
    int w = usb_serial_jtag_write_bytes(buf, len, pdMS_TO_TICKS(TX_WAIT_MS));
#endif
    xSemaphoreGive(s_tx_lock);
    if (w != (int)len) {
        s_tx_short++;  // PC not reading / link too slow; decoder resyncs on CRC
    }
}

// ---- text ------------------------------------------------------------------

static void send_text(const char *s, size_t n)
{
    uint8_t out[TEXT_MAX + LC_FRAME_OVERHEAD];
    if (n > TEXT_MAX) {
        n = TEXT_MAX;
    }
    size_t m = lc_frame_encode(LC_T_TEXT, (const uint8_t *)s, n, NULL, 0, out, sizeof(out));
    if (m) {
        transport_write(out, m);
    }
}

void monitor_text(const char *fmt, ...)
{
    char line[TEXT_MAX + 1];
    va_list a;
    va_start(a, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);
    if (n < 0) {
        return;
    }
    if (!s_ready) {
        fputs(line, stdout);
        fputc('\n', stdout);
        return;
    }
    send_text(line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

static int log_hook(const char *fmt, va_list a)
{
    char line[TEXT_MAX + 1];
    int n = vsnprintf(line, sizeof(line), fmt, a);
    if (n <= 0) {
        return n;
    }
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        len--;  // the decoder prints one line per text frame
    }
    if (len) {
        send_text(line, len);
    }
    return n;
}

// ---- packets ---------------------------------------------------------------

void monitor_push(uint8_t port, uint8_t flags, const uint8_t *frame, size_t len)
{
    if (!s_rb) {
        return;
    }
    size_t cap = len < SNAPLEN ? len : SNAPLEN;
    void *slot = NULL;
    if (xRingbufferSendAcquire(s_rb, &slot, sizeof(rec_hdr_t) + cap, 0) != pdTRUE) {
        s_mon_drop++;
        return;
    }
    rec_hdr_t h = {
        .ts_us = esp_timer_get_time(),
        .orig_len = (uint16_t)len,
        .cap_len = (uint16_t)cap,
        .port = port,
        .flags = flags,
    };
    memcpy(slot, &h, sizeof(h));
    memcpy((uint8_t *)slot + sizeof(h), frame, cap);
    xRingbufferSendComplete(s_rb, slot);
}

static void print_stats(void)
{
    for (int p = 0; p < 2; p++) {
        const lc_port_stats_t *s = bridge_stats(p);
        monitor_text("STAT %s link=%s rx=%lu bytes=%lu fwd=%lu fail=%lu nolink=%lu",
                     port_name(p), s->link_up ? "up" : "down", (unsigned long)s->rx,
                     (unsigned long)s->rx_bytes, (unsigned long)s->fwd,
                     (unsigned long)s->fwd_fail, (unsigned long)s->no_link);
    }
    monitor_text("STAT monitor ring_drop=%lu tx_short=%lu free_ring=%u",
                 (unsigned long)s_mon_drop, (unsigned long)s_tx_short,
                 (unsigned)xRingbufferGetCurFreeSize(s_rb));
}

static void monitor_task(void *arg)
{
    (void)arg;
    static uint8_t out[LC_FRAME_OVERHEAD + LC_PKT_HDR + SNAPLEN];
    int64_t next_stats = esp_timer_get_time() + (int64_t)CONFIG_LANCAP_STATS_PERIOD_S * 1000000;
    for (;;) {
        size_t sz = 0;
        rec_hdr_t *r = (rec_hdr_t *)xRingbufferReceive(s_rb, &sz, pdMS_TO_TICKS(200));
        if (r) {
            rec_hdr_t h;
            memcpy(&h, r, sizeof(h));
            const uint8_t *data = (const uint8_t *)r + sizeof(h);
            uint8_t ph[LC_PKT_HDR];
            lc_pkt_header(ph, h.port, h.flags, h.ts_us, h.orig_len);
            size_t m = lc_frame_encode(LC_T_PKT, ph, sizeof(ph), data, h.cap_len, out, sizeof(out));
            if (m) {
                transport_write(out, m);
            }
#if CONFIG_LANCAP_SUMMARY_PER_PACKET
            char sum[TEXT_MAX - 32];
            lc_pkt_summary(data, h.cap_len, sum, sizeof(sum));
            const char *fw = (h.flags & LC_F_FWD_OK) ? "" : (h.flags & LC_F_NO_LINK) ? " !NOLINK" : " !FWDFAIL";
            monitor_text("%s> %s%s", port_name(h.port), sum, fw);
#endif
            vRingbufferReturnItem(s_rb, r);
        }
        if (CONFIG_LANCAP_STATS_PERIOD_S > 0 && esp_timer_get_time() >= next_stats) {
            next_stats += (int64_t)CONFIG_LANCAP_STATS_PERIOD_S * 1000000;
            print_stats();
        }
    }
}

esp_err_t monitor_start(void)
{
    s_tx_lock = xSemaphoreCreateMutex();
    s_rb = xRingbufferCreate((size_t)CONFIG_LANCAP_RINGBUF_KB * 1024, RINGBUF_TYPE_NOSPLIT);
    if (!s_tx_lock || !s_rb) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = transport_init();
    if (err != ESP_OK) {
        return err;
    }
    s_ready = true;
    esp_log_set_vprintf(log_hook);
    if (xTaskCreate(monitor_task, "lc_mon", 6144, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
