set(bridge_sources main.cpp update.cpp bluetooth.cpp player.cpp)
if(BRIDGE_TOUCH)
    list(APPEND bridge_sources ui.cpp speaker.cpp)
endif()
idf_component_register(SRCS ${bridge_sources}
    INCLUDE_DIRS "."
    EMBED_TXTFILES "index.html"
    PRIV_REQUIRES app_update esp_app_format esp_http_client mbedtls
                  bt esp_http_server esp_netif esp_wifi esp_timer nvs_flash esp_event esp_psram
                  esp_lcd esp_driver_i2c esp_driver_i2s esp_driver_ledc esp_driver_gpio esp_driver_jpeg)
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_20)
target_compile_definitions(${COMPONENT_LIB} PRIVATE BRIDGE_TOUCH=$<BOOL:${BRIDGE_TOUCH}>)
# Optimise the application while keeping the pinned IDF libraries on their tested defaults.
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
if(NOT "$ENV{INSTALL_COUNTER_HOST}" STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE INSTALL_COUNTER_HOST="$ENV{INSTALL_COUNTER_HOST}")
endif()
