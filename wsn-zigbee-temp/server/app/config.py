"""Cấu hình server, đọc từ biến môi trường (và file .env nếu có)."""
from __future__ import annotations

import os
from pathlib import Path

from dotenv import load_dotenv

BASE_DIR = Path(__file__).resolve().parent.parent  # thư mục server/
load_dotenv(BASE_DIR / ".env")


def _str(name: str, default: str) -> str:
    v = os.environ.get(name)
    return v if v not in (None, "") else default


def _int(name: str, default: int) -> int:
    try:
        return int(os.environ.get(name, default))
    except (TypeError, ValueError):
        return default


def _float(name: str, default: float) -> float:
    try:
        return float(os.environ.get(name, default))
    except (TypeError, ValueError):
        return default


def _bool(name: str, default: bool) -> bool:
    v = os.environ.get(name)
    if v is None or v == "":
        return default
    return v.strip().lower() in ("1", "true", "yes", "on")


class Settings:
    def __init__(self) -> None:
        self.database_url = _str(
            "DATABASE_URL",
            "mysql+pymysql://wsn_user:wsn_pass@127.0.0.1:3306/wsn_zigbee?charset=utf8mb4",
        )
        self.gateway_api_key = _str("GATEWAY_API_KEY", "change-me-gateway-key")
        self.jwt_secret = _str("JWT_SECRET", "change-me-jwt-secret-please-use-32+chars")
        self.jwt_expire_min = _int("JWT_EXPIRE_MIN", 720)
        self.admin_username = _str("ADMIN_USER", _str("ADMIN_USERNAME", "admin"))
        self.admin_password = _str("ADMIN_PASSWORD", "admin123")
        self.viewer_username = _str("VIEWER_USER", _str("VIEWER_USERNAME", "viewer"))
        self.viewer_password = _str("VIEWER_PASSWORD", "viewer123")
        # Ngưỡng nhiệt mặc định (°C) khi chưa có bản ghi thresholds
        self.default_high_c = _float("DEFAULT_HIGH_C", 35.0)
        self.default_low_c = _float("DEFAULT_LOW_C", 10.0)
        self.hysteresis_c = _float("HYSTERESIS_C", 0.5)
        # Chu kỳ gửi mặc định khi node chưa báo period_s
        self.default_period_s = _int("DEFAULT_PERIOD_S", 30)
        self.offline_factor = _int("OFFLINE_FACTOR", 3)  # node_offline = factor*period + margin
        self.offline_margin_s = _int("OFFLINE_MARGIN_S", 15)
        self.watchdog_enabled = _bool("WATCHDOG_ENABLED", True)
        self.watchdog_interval_s = _float("WATCHDOG_INTERVAL_S", 10.0)
        self.cmd_timeout_s = _int("CMD_TIMEOUT_S", 60)  # sent mà không có ack
        self.cmd_pending_timeout_s = _int("CMD_PENDING_TIMEOUT_S", 600)  # pending mà gateway không lấy
        self.min_valid_epoch_ms = 1577836800000  # 2020-01-01 UTC
        self.cors_origins = [o.strip() for o in _str("CORS_ORIGINS", "").split(",") if o.strip()]
        # OTA firmware storage (raw .bin files uploaded from the dashboard)
        self.firmware_dir = Path(_str("FIRMWARE_DIR", str(BASE_DIR / "data" / "firmware")))
        self.firmware_max_bytes = _int("FIRMWARE_MAX_BYTES", 1024 * 1024)


settings = Settings()
