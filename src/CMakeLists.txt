idf_component_register(SRCS "main.c" "settings.c" "wake.c" "kb.c" "macros.c" "restore.c" "net.c" "web.c" "ha_mqtt.c" "log.c" "payload.c" "quick.c" "update.c"
                    INCLUDE_DIRS "."
                    EMBED_TXTFILES "index.html"
                    PRIV_REQUIRES bt mbedtls json nvs_flash esp_wifi esp_netif esp_event esp_http_server
                                  app_update esp_app_format esp_http_client esp_https_ota esp_timer esp_driver_gpio esp_hw_support lwip mqtt)

# record crash details for the web log
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
