idf_component_register(
    SRCS "gw_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client esp_partition gw_zb gw_registry wsn_proto freertos esp_timer
)
