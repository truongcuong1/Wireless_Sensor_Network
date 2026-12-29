"""Schema Pydantic: bản tin gateway (khoan dung) và body REST dashboard."""
from __future__ import annotations

from typing import Any, Literal, Optional

from pydantic import BaseModel, ConfigDict, Field, model_validator


class _Lenient(BaseModel):
    model_config = ConfigDict(extra="ignore")


# ---------------------------------------------------------------- gateway sync
class ZbIn(_Lenient):
    pan_id: Optional[int] = None
    channel: Optional[int] = None
    permit_join_s: Optional[int] = None
    nodes_known: Optional[int] = None


class ReadingIn(_Lenient):
    node_id: int = Field(ge=1, le=65535)
    ieee: Optional[str] = None
    short_addr: Optional[int] = None
    role: Optional[str] = None
    boot_id: int
    seq: int
    node_uptime_ms: Optional[int] = None
    temp_c: Optional[float] = None
    flags: int = 0
    retry: Optional[int] = None
    period_s: Optional[int] = None
    hops: Optional[int] = None
    parent_short: Optional[int] = None
    parent_node_id: Optional[int] = None
    rssi: Optional[int] = None
    lqi: Optional[int] = None
    gw_rx_ms: Optional[int] = None


class NodeIn(_Lenient):
    node_id: int = Field(ge=1, le=65535)
    ieee: Optional[str] = None
    short_addr: Optional[int] = None
    role: Optional[str] = None
    parent_short: Optional[int] = None
    parent_node_id: Optional[int] = None
    hops: Optional[int] = None
    lqi: Optional[int] = None
    rssi: Optional[int] = None
    online: Optional[bool] = None
    last_seen_ms: Optional[int] = None
    report_period_s: Optional[int] = None
    sample_period_s: Optional[int] = None
    alert_high_c: Optional[float] = None
    alert_low_c: Optional[float] = None
    fw: Optional[str] = None


class EventIn(_Lenient):
    ts_ms: Optional[int] = None
    type: str
    node_id: Optional[int] = None
    detail: Optional[str] = ""


class PingIn(_Lenient):
    ts_ms: Optional[int] = None
    node_id: int
    token: Optional[int] = None
    rtt_ms: Optional[float] = None
    aps_ack_ms: Optional[float] = None
    hops: Optional[int] = None
    ok: bool = True


class CmdAckIn(_Lenient):
    cmd_id: int
    status: str = "ok"
    detail: Optional[str] = ""


class OtaProgressIn(_Lenient):
    job_id: int = 0
    image_id: Optional[int] = None
    node_id: Optional[int] = None
    state: str = "pushing"          # downloading|pushing|success|failed|aborted
    offset: Optional[int] = 0
    total: Optional[int] = 0
    detail: Optional[str] = ""


class SyncIn(_Lenient):
    """Các mảng để dạng list[Any] rồi validate từng phần tử, để 1 phần tử hỏng không làm hỏng cả lô."""

    gw_id: str = "GW"
    gw_epoch_ms: Optional[int] = None
    uptime_s: Optional[int] = None
    wifi_rssi: Optional[int] = None
    zb: Optional[ZbIn] = None
    readings: list[Any] = Field(default_factory=list)
    nodes: list[Any] = Field(default_factory=list)
    events: list[Any] = Field(default_factory=list)
    pings: list[Any] = Field(default_factory=list)
    cmd_acks: list[Any] = Field(default_factory=list)
    ota_progress: list[Any] = Field(default_factory=list)


# ---------------------------------------------------------------- REST dashboard
class LoginIn(BaseModel):
    username: str
    password: str


class ConfigIn(BaseModel):
    """Tập con bất kỳ của set_config.params."""

    report_period_s: Optional[int] = Field(default=None, ge=5, le=3600)
    sample_period_s: Optional[int] = Field(default=None, ge=2, le=600)
    alert_high_c: Optional[float] = Field(default=None, ge=-55, le=150)
    alert_low_c: Optional[float] = Field(default=None, ge=-55, le=150)

    @model_validator(mode="after")
    def _check(self):
        if all(v is None for v in (self.report_period_s, self.sample_period_s, self.alert_high_c, self.alert_low_c)):
            raise ValueError("Cần ít nhất một tham số cấu hình")
        if self.alert_high_c is not None and self.alert_low_c is not None and self.alert_low_c >= self.alert_high_c:
            raise ValueError("alert_low_c phải nhỏ hơn alert_high_c")
        return self


class PingCmdIn(BaseModel):
    count: int = Field(default=5, ge=1, le=50)


class IdentifyIn(BaseModel):
    seconds: int = Field(default=10, ge=1, le=120)


class PermitJoinIn(BaseModel):
    seconds: int = Field(ge=0, le=600)
    target: Literal["gateway", "node"] = "gateway"
    node_id: Optional[int] = None

    @model_validator(mode="after")
    def _check(self):
        if self.target == "node" and self.node_id is None:
            raise ValueError("target=node cần node_id")
        return self


class OtaJobIn(BaseModel):
    node_id: int = Field(ge=1, le=65535)
    image_id: int = Field(ge=1)


class ThresholdIn(BaseModel):
    node_id: Optional[int] = None  # null = mặc định chung
    high_c: float = Field(ge=-55, le=150)
    low_c: float = Field(ge=-55, le=150)

    @model_validator(mode="after")
    def _check(self):
        if self.low_c >= self.high_c:
            raise ValueError("low_c phải nhỏ hơn high_c")
        return self


class ThresholdsPut(BaseModel):
    """PUT /thresholds nhận 1 ngưỡng (node_id,high_c,low_c) hoặc nhiều qua `items`."""

    node_id: Optional[int] = None
    high_c: Optional[float] = None
    low_c: Optional[float] = None
    items: Optional[list[ThresholdIn]] = None
    push_to_nodes: bool = False  # bổ sung: đồng thời tạo lệnh set_config alert_high/low
