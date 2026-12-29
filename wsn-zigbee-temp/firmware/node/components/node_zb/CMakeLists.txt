idf_component_register(
    SRCS "node_zb.c"
    INCLUDE_DIRS "include"
    REQUIRES wsn_proto node_ota board freertos esp_timer nvs_flash esp_pm
)
