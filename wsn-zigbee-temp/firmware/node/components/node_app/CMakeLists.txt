idf_component_register(
    SRCS "node_app.c"
    INCLUDE_DIRS "include"
    REQUIRES wsn_proto wsn_backoff board mcp9808 node_store node_zb node_ota freertos esp_timer
)
