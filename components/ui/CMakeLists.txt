# ui drives the display and touch. Public header exposes the i2c_master type.
idf_component_register(
    SRCS "ui.c" "lang.c" "quiet.c" "usage.c" "revision.c" "alarm_next.c" "epmeta.c" "sleep_fade.c" "tone.c" "updcheck.c" "chrono.c" "agenda.c" "lyrics.c" "lyrics_fetch.c" "buttons.c" "fonts/bugne_font_14.c" "fonts/bugne_font_20.c" "fonts/bugne_font_48.c" "fonts/bugne_icons_28.c" "fonts/bugne_icons_20.c" "lv_mem_psram.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_i2c ha_client
    PRIV_REQUIRES esp_lcd esp_lcd_touch esp_driver_spi esp_driver_ledc esp_driver_gpio esp_timer esp_app_format
                  espressif__esp_lcd_ili9341 espressif__esp_lcd_touch_ft5x06
                  espressif__esp_lvgl_port lvgl__lvgl
                  espressif__esp_jpeg
                  http_util esp_http_client esp-tls mbedtls espressif__cjson
                  board net config_store source_sd source_stream source_sendspin podcast audio decode library stats tuner memo playlist ma_client
    WHOLE_ARCHIVE  # keep lv_mem_psram.c: LVGL (a dependency) calls lv_*_core but
                   # nothing here references them, so the linker would drop them.
)
