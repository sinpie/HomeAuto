idf_component_register(
    SRCS "main.c" "bridge.c" "monitor.c" "frame.c" "pkt_summary.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_eth esp_event esp_timer esp_ringbuf
                  esp_driver_spi esp_driver_gpio esp_driver_uart
                  esp_driver_usb_serial_jtag
)
