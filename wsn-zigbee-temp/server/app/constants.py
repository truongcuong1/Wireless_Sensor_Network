"""Hằng số dùng chung."""
FLAG_TEMP_HIGH = 1 << 0
FLAG_TEMP_LOW = 1 << 1
FLAG_SENSOR_ERR = 1 << 2
FLAG_HW_ALERT = 1 << 3
FLAG_LATE = 1 << 4
FLAG_IS_RELAY = 1 << 5

ALERT_TYPES = ("temp_high", "temp_low", "node_offline", "relay_lost", "hw_alert", "sensor_err")

EVENT_TYPES = (
    "gw_boot", "node_joined", "node_left", "node_online", "node_offline", "relay_lost",
    "relay_recovered", "route_changed", "permit_join", "duplicate_dropped", "wifi_reconnect",
    "ota_started", "ota_done", "ota_failed", "ota_aborted", "info",
)

CMD_TYPES = ("set_config", "ping", "permit_join", "identify", "ota", "ota_abort")
