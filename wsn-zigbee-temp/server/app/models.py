"""Models SQLAlchemy 2.x — portable MySQL 8 / SQLite. sql/schema.sql được sinh từ file này (tools/gen_schema.py)."""
from __future__ import annotations

from datetime import datetime
from typing import Any, Optional

from sqlalchemy import (
    JSON,
    BigInteger,
    Boolean,
    DateTime,
    Float,
    ForeignKey,
    Index,
    Integer,
    SmallInteger,
    String,
    UniqueConstraint,
)
from sqlalchemy.dialects import mysql
from sqlalchemy.orm import Mapped, mapped_column

from .db import Base

# DATETIME(3) trên MySQL; DateTime thường trên SQLite
DT3 = DateTime().with_variant(mysql.DATETIME(fsp=3), "mysql")
# BIGINT AUTO_INCREMENT trên MySQL; INTEGER PK trên SQLite (để tự tăng)
BigPK = BigInteger().with_variant(Integer, "sqlite")

_MYSQL_OPTS = {
    "mysql_engine": "InnoDB",
    "mysql_charset": "utf8mb4",
    "mysql_collate": "utf8mb4_unicode_ci",
}


class Gateway(Base):
    __tablename__ = "gateways"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(Integer, primary_key=True, autoincrement=True)
    gw_id: Mapped[str] = mapped_column(String(64), unique=True, nullable=False)
    last_seen_at: Mapped[Optional[datetime]] = mapped_column(DT3)
    uptime_s: Mapped[Optional[int]] = mapped_column(BigInteger)
    wifi_rssi: Mapped[Optional[int]] = mapped_column(SmallInteger)
    pan_id: Mapped[Optional[int]] = mapped_column(Integer)
    channel: Mapped[Optional[int]] = mapped_column(SmallInteger)
    permit_join_s: Mapped[Optional[int]] = mapped_column(Integer)
    nodes_known: Mapped[Optional[int]] = mapped_column(Integer)
    gw_epoch_ok: Mapped[bool] = mapped_column(Boolean, default=True, nullable=False)
    created_at: Mapped[datetime] = mapped_column(DT3, nullable=False)


class Node(Base):
    __tablename__ = "nodes"
    __table_args__ = (_MYSQL_OPTS,)

    node_id: Mapped[int] = mapped_column(Integer, primary_key=True, autoincrement=False)
    ieee: Mapped[Optional[str]] = mapped_column(String(32))
    short_addr: Mapped[Optional[int]] = mapped_column(Integer)
    role: Mapped[str] = mapped_column(String(16), default="leaf", nullable=False)
    parent_short: Mapped[Optional[int]] = mapped_column(Integer)
    parent_node_id: Mapped[Optional[int]] = mapped_column(Integer)  # 0 = gateway, NULL = chưa biết
    hops: Mapped[Optional[int]] = mapped_column(SmallInteger)
    lqi: Mapped[Optional[int]] = mapped_column(SmallInteger)
    rssi: Mapped[Optional[int]] = mapped_column(SmallInteger)
    online: Mapped[bool] = mapped_column(Boolean, default=False, nullable=False)
    last_seen_at: Mapped[Optional[datetime]] = mapped_column(DT3)  # giờ server khi có dữ liệu mới
    gw_last_seen_ms: Mapped[Optional[int]] = mapped_column(BigInteger)  # last_seen_ms gateway báo
    offline_since: Mapped[Optional[datetime]] = mapped_column(DT3)
    period_s: Mapped[Optional[int]] = mapped_column(Integer)  # period_s trong reading
    report_period_s: Mapped[Optional[int]] = mapped_column(Integer)
    sample_period_s: Mapped[Optional[int]] = mapped_column(Integer)
    alert_high_c: Mapped[Optional[float]] = mapped_column(Float)
    alert_low_c: Mapped[Optional[float]] = mapped_column(Float)
    fw: Mapped[Optional[str]] = mapped_column(String(32))
    last_temp_c: Mapped[Optional[float]] = mapped_column(Float)
    last_flags: Mapped[Optional[int]] = mapped_column(Integer)
    last_reading_id: Mapped[Optional[int]] = mapped_column(BigPK)
    last_reading_at: Mapped[Optional[datetime]] = mapped_column(DT3)
    created_at: Mapped[datetime] = mapped_column(DT3, nullable=False)
    updated_at: Mapped[datetime] = mapped_column(DT3, nullable=False)


class Reading(Base):
    __tablename__ = "readings"
    __table_args__ = (
        UniqueConstraint("node_id", "boot_id", "seq", name="uq_readings_node_boot_seq"),
        _MYSQL_OPTS,
    )

    id: Mapped[int] = mapped_column(BigPK, primary_key=True, autoincrement=True)
    node_id: Mapped[int] = mapped_column(
        Integer, ForeignKey("nodes.node_id", ondelete="CASCADE"), nullable=False
    )
    boot_id: Mapped[int] = mapped_column(BigInteger, nullable=False)
    seq: Mapped[int] = mapped_column(BigInteger, nullable=False)
    gw_rx_at: Mapped[datetime] = mapped_column(DT3, nullable=False)  # UTC
    node_uptime_ms: Mapped[Optional[int]] = mapped_column(BigInteger)
    temp_c: Mapped[Optional[float]] = mapped_column(Float)
    flags: Mapped[int] = mapped_column(Integer, default=0, nullable=False)
    retry: Mapped[Optional[int]] = mapped_column(SmallInteger)
    period_s: Mapped[Optional[int]] = mapped_column(Integer)
    hops: Mapped[Optional[int]] = mapped_column(SmallInteger)
    parent_short: Mapped[Optional[int]] = mapped_column(Integer)
    rssi: Mapped[Optional[int]] = mapped_column(SmallInteger)
    lqi: Mapped[Optional[int]] = mapped_column(SmallInteger)
    created_at: Mapped[datetime] = mapped_column(DT3, nullable=False)  # giờ server khi lưu


Index("ix_readings_node_id_id", Reading.node_id, Reading.id.desc())
Index("ix_readings_node_rx", Reading.node_id, Reading.gw_rx_at)
Index("ix_readings_rx", Reading.gw_rx_at)


class Alert(Base):
    __tablename__ = "alerts"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(BigPK, primary_key=True, autoincrement=True)
    node_id: Mapped[int] = mapped_column(
        Integer, ForeignKey("nodes.node_id", ondelete="CASCADE"), nullable=False
    )
    type: Mapped[str] = mapped_column(String(24), nullable=False)
    severity: Mapped[str] = mapped_column(String(12), nullable=False)  # info|warning|high|critical
    state: Mapped[str] = mapped_column(String(8), default="open", nullable=False)  # open|closed
    message: Mapped[str] = mapped_column(String(255), default="", nullable=False)
    value: Mapped[Optional[float]] = mapped_column(Float)
    threshold: Mapped[Optional[float]] = mapped_column(Float)
    opened_at: Mapped[datetime] = mapped_column(DT3, nullable=False)
    closed_at: Mapped[Optional[datetime]] = mapped_column(DT3)
    acked: Mapped[bool] = mapped_column(Boolean, default=False, nullable=False)
    acked_by: Mapped[Optional[str]] = mapped_column(String(64))
    acked_at: Mapped[Optional[datetime]] = mapped_column(DT3)


Index("ix_alerts_state_id", Alert.state, Alert.id.desc())
Index("ix_alerts_node_type_state", Alert.node_id, Alert.type, Alert.state)


class Event(Base):
    __tablename__ = "events"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(BigPK, primary_key=True, autoincrement=True)
    ts: Mapped[datetime] = mapped_column(DT3, nullable=False)
    type: Mapped[str] = mapped_column(String(32), nullable=False)
    node_id: Mapped[Optional[int]] = mapped_column(Integer)
    detail: Mapped[str] = mapped_column(String(255), default="", nullable=False)
    source: Mapped[str] = mapped_column(String(16), default="gateway", nullable=False)  # gateway|server


Index("ix_events_ts", Event.ts)
Index("ix_events_node_ts", Event.node_id, Event.ts)


class Ping(Base):
    __tablename__ = "pings"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(BigPK, primary_key=True, autoincrement=True)
    ts: Mapped[datetime] = mapped_column(DT3, nullable=False)
    node_id: Mapped[int] = mapped_column(Integer, nullable=False)
    token: Mapped[Optional[int]] = mapped_column(BigInteger)
    rtt_ms: Mapped[Optional[float]] = mapped_column(Float)
    aps_ack_ms: Mapped[Optional[float]] = mapped_column(Float)
    hops: Mapped[Optional[int]] = mapped_column(SmallInteger)
    ok: Mapped[bool] = mapped_column(Boolean, default=True, nullable=False)


Index("ix_pings_node_ts", Ping.node_id, Ping.ts)
Index("ix_pings_ts", Ping.ts)


class Command(Base):
    __tablename__ = "commands"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(BigPK, primary_key=True, autoincrement=True)  # = cmd_id
    type: Mapped[str] = mapped_column(String(24), nullable=False)
    node_id: Mapped[Optional[int]] = mapped_column(Integer)
    params: Mapped[Optional[Any]] = mapped_column(JSON)
    status: Mapped[str] = mapped_column(String(10), default="pending", nullable=False)
    detail: Mapped[str] = mapped_column(String(255), default="", nullable=False)
    created_by: Mapped[Optional[str]] = mapped_column(String(64))
    created_at: Mapped[datetime] = mapped_column(DT3, nullable=False)
    sent_at: Mapped[Optional[datetime]] = mapped_column(DT3)
    acked_at: Mapped[Optional[datetime]] = mapped_column(DT3)


Index("ix_commands_status", Command.status, Command.id)


class Threshold(Base):
    __tablename__ = "thresholds"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(Integer, primary_key=True, autoincrement=True)
    node_id: Mapped[Optional[int]] = mapped_column(Integer, unique=True)  # NULL = mặc định chung
    high_c: Mapped[float] = mapped_column(Float, nullable=False)
    low_c: Mapped[float] = mapped_column(Float, nullable=False)
    updated_at: Mapped[datetime] = mapped_column(DT3, nullable=False)
    updated_by: Mapped[Optional[str]] = mapped_column(String(64))


class User(Base):
    __tablename__ = "users"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(Integer, primary_key=True, autoincrement=True)
    username: Mapped[str] = mapped_column(String(64), unique=True, nullable=False)
    password_hash: Mapped[str] = mapped_column(String(255), nullable=False)
    role: Mapped[str] = mapped_column(String(10), nullable=False)  # admin|viewer
    active: Mapped[bool] = mapped_column(Boolean, default=True, nullable=False)
    created_at: Mapped[datetime] = mapped_column(DT3, nullable=False)
    last_login_at: Mapped[Optional[datetime]] = mapped_column(DT3)


class FirmwareImage(Base):
    """Firmware .bin uploaded by an admin, downloaded by the gateway for OTA."""
    __tablename__ = "firmware_images"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(BigPK, primary_key=True, autoincrement=True)
    version: Mapped[str] = mapped_column(String(32), nullable=False)
    filename: Mapped[str] = mapped_column(String(128), default="firmware.bin", nullable=False)
    size_bytes: Mapped[int] = mapped_column(BigInteger, nullable=False)
    crc32: Mapped[int] = mapped_column(BigInteger, nullable=False)
    sha256: Mapped[str] = mapped_column(String(64), default="", nullable=False)
    notes: Mapped[str] = mapped_column(String(255), default="", nullable=False)
    uploaded_by: Mapped[Optional[str]] = mapped_column(String(64))
    uploaded_at: Mapped[datetime] = mapped_column(DT3, nullable=False)


Index("ix_firmware_version", FirmwareImage.version)


class OtaJob(Base):
    """One OTA update of one node; progress is reported by the gateway."""
    __tablename__ = "ota_jobs"
    __table_args__ = (_MYSQL_OPTS,)

    id: Mapped[int] = mapped_column(BigPK, primary_key=True, autoincrement=True)
    image_id: Mapped[int] = mapped_column(
        Integer, ForeignKey("firmware_images.id", ondelete="RESTRICT"), nullable=False
    )
    node_id: Mapped[int] = mapped_column(
        Integer, ForeignKey("nodes.node_id", ondelete="CASCADE"), nullable=False
    )
    command_id: Mapped[Optional[int]] = mapped_column(BigPK)
    state: Mapped[str] = mapped_column(String(16), default="queued", nullable=False)
    progress_bytes: Mapped[int] = mapped_column(BigInteger, default=0, nullable=False)
    total_bytes: Mapped[int] = mapped_column(BigInteger, default=0, nullable=False)
    detail: Mapped[str] = mapped_column(String(255), default="", nullable=False)
    created_at: Mapped[datetime] = mapped_column(DT3, nullable=False)
    updated_at: Mapped[datetime] = mapped_column(DT3, nullable=False)
    finished_at: Mapped[Optional[datetime]] = mapped_column(DT3)


Index("ix_ota_jobs_node_state", OtaJob.node_id, OtaJob.state)
Index("ix_ota_jobs_state_id", OtaJob.state, OtaJob.id.desc())
