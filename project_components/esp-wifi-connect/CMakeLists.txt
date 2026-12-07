message("esp-wifi-connect (ZYLZ fork): IDF_VERSION_MAJOR is ${IDF_VERSION_MAJOR}")

if(NOT CONFIG_WZH_PRODUCT)
    set(WIFI_PORTAL_ASSETS
        "assets/wifi_configuration.html"
        "assets/wifi_configuration_done.html")
endif()

if(IDF_VERSION_MAJOR GREATER_EQUAL 6)
    # v6
    message("esp-wifi-connect (ZYLZ fork): idf_component_register for v6 used")

    idf_component_register(
        SRCS
            "wifi_manager.cc"
            "wifi_configuration_ap.cc"
            "wifi_station.cc"
            "ssid_manager.cc"
            "dns_server.cc"
        INCLUDE_DIRS
            "include"
        EMBED_TXTFILES ${WIFI_PORTAL_ASSETS}
        REQUIRES "esp_timer" "esp_http_server" "esp_wifi" "nvs_flash"
    )
else()
    # v5
    message("esp-wifi-connect (ZYLZ fork): idf_component_register for v5 used")

    idf_component_register(
        SRCS
            "wifi_manager.cc"
            "wifi_configuration_ap.cc"
            "wifi_station.cc"
            "ssid_manager.cc"
            "dns_server.cc"
        INCLUDE_DIRS
            "include"
        EMBED_TXTFILES ${WIFI_PORTAL_ASSETS}
        REQUIRES "esp_timer" "esp_http_server" "esp_wifi" "nvs_flash" "json"
    )
endif()
