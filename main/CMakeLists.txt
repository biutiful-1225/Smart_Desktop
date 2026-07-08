idf_component_register(SRCS "main.c" "voice_handler.c" "speaker_tts.c" "ai_coach.c" "focus_stats.c"
                       INCLUDE_DIRS "."
                       REQUIRES lvgl ui esp_lcd driver esp_timer esp_lcd_ili9341 nvs_flash esp_wifi esp_netif lwip esp_http_client json espressif__cjson led_strip esp-sr espressif__esp-dsp freertos mbedtls)