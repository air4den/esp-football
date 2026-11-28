idf_component_register(SRCS "esp-football.c" "wifi_manager.c" "network_diagnostic.c"
                           "espn_data.c" "espn_client.c" "football_ui.c" "logo_cache.c"
                           "fonts/football_arial_narrow_bold_16.c" "fonts/football_arial_narrow_bold_20.c"
                           "fonts/football_arial_narrow_bold_22.c" "fonts/football_arial_narrow_bold_24.c"
                    INCLUDE_DIRS "."
                    REQUIRES
                        nvs_flash
                        esp_wifi
                        esp_event
                        esp_netif
                        esp_http_client
                        esp_psram
                        mbedtls
                        esp_timer
                        lwip
                        cjson
                        esp_lcd
                        driver)
