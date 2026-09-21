idf_component_register(SRCS "esp-football.c"
                    INCLUDE_DIRS "."
                    REQUIRES
                        nvs_flash
                        esp_wifi
                        esp_event
                        esp_netif
                        esp_http_client
                        esp_timer
                        lwip
                        cjson
                        esp_lcd
                        driver)
