idf_component_register(
    SRCS "gw_cmd.c"
    INCLUDE_DIRS "include"
    REQUIRES cjson wsn_proto gw_registry gw_zb gw_ota
)
