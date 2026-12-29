idf_component_register(
    SRCS "gw_uplink.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client cjson wsn_proto gw_wifi gw_time gw_registry gw_cmd freertos esp_timer
)
