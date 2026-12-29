idf_component_register(
    SRCS "node_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES app_update esp_partition esp_app_format wsn_proto freertos esp_timer log
)
