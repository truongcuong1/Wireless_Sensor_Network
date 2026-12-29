"""Hàng đợi lệnh downlink: tạo lệnh, giao cho gateway (đánh dấu sent), timeout, ghi nhận ack."""
from __future__ import annotations

from datetime import datetime, timedelta
from typing import Any, Optional

from sqlalchemy import select
from sqlalchemy.orm import Session

from ..config import settings
from ..models import Command, Node, OtaJob
from ..serializers import command_dict
from .live_hub import Notifier

MAX_PER_SYNC = 20


def create_command(
    db: Session,
    ctx: Notifier,
    type_: str,
    node_id: Optional[int],
    params: dict[str, Any],
    created_by: Optional[str],
    now: datetime,
) -> Command:
    c = Command(
        type=type_, node_id=node_id, params=params, status="pending",
        detail="", created_by=created_by, created_at=now,
    )
    db.add(c)
    db.flush()
    ctx.push("command", command_dict(c))
    return c


def expire_commands(db: Session, ctx: Notifier, now: datetime) -> int:
    """sent > cmd_timeout_s không có ack → timeout; pending quá lâu (gateway không lấy) → timeout."""
    n = 0
    def _ota_active(c: Command) -> bool:
        if c.type != "ota":
            return False
        job_id = (c.params or {}).get("job_id")
        if not job_id:
            return False
        job = db.get(OtaJob, int(job_id))
        return job is not None and job.state not in ("success", "failed", "aborted")

    sent_before = now - timedelta(seconds=settings.cmd_timeout_s)
    for c in db.execute(
        select(Command).where(Command.status == "sent", Command.sent_at < sent_before)
    ).scalars():
        if _ota_active(c):
            continue  # OTA chạy dài hơn cmd_timeout_s: job tự báo fail nếu lỗi
        c.status = "timeout"
        c.detail = "không nhận được ack từ gateway"
        c.acked_at = now
        ctx.push("command", command_dict(c))
        n += 1
    pend_before = now - timedelta(seconds=settings.cmd_pending_timeout_s)
    for c in db.execute(
        select(Command).where(Command.status == "pending", Command.created_at < pend_before)
    ).scalars():
        if _ota_active(c):
            continue
        c.status = "timeout"
        c.detail = "gateway không lấy lệnh"
        c.acked_at = now
        ctx.push("command", command_dict(c))
        n += 1
    return n


def take_pending(db: Session, ctx: Notifier, now: datetime) -> list[dict[str, Any]]:
    """Trả các lệnh pending cho gateway (chỉ một lần) và đánh dấu sent."""
    rows = db.execute(
        select(Command).where(Command.status == "pending").order_by(Command.id).limit(MAX_PER_SYNC)
    ).scalars().all()
    out = []
    for c in rows:
        c.status = "sent"
        c.sent_at = now
        out.append(
            {"cmd_id": c.id, "type": c.type, "node_id": c.node_id, "params": c.params or {}}
        )
        ctx.push("command", command_dict(c))
    return out


def apply_ack(
    db: Session, ctx: Notifier, cmd_id: int, status: str, detail: str, now: datetime
) -> Optional[Command]:
    c = db.get(Command, cmd_id)
    if c is None:
        return None
    if c.status in ("ok", "fail"):
        return c  # idempotent
    c.status = "ok" if str(status).lower() in ("ok", "success", "done") else "fail"
    c.detail = (detail or "")[:255]
    c.acked_at = now
    if c.status == "ok" and c.type == "set_config" and c.node_id is not None:
        node = db.get(Node, c.node_id)
        if node is not None:
            p = c.params or {}
            for k in ("report_period_s", "sample_period_s", "alert_high_c", "alert_low_c"):
                if p.get(k) is not None:
                    setattr(node, k, p[k])
            ctx.touch(node)
    ctx.push("command", command_dict(c))
    return c
