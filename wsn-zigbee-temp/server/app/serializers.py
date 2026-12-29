"""Chuyển model → dict JSON cho REST và WebSocket."""
from __future__ import annotations

from typing import Any, Iterable, Optional

from sqlalchemy import select
from sqlalchemy.orm import Session

from .config import settings
from .constants import FLAG_LATE
from .models import Alert, Command, Event, FirmwareImage, Node, OtaJob, Ping, Reading
from .timeutil import iso, to_ms


def _r(v: Optional[float], nd: int = 2) -> Optional[float]:
    return None if v is None else round(float(v), nd)


def effective_period_s(node: Node) -> int:
    return int(node.report_period_s or node.period_s or settings.default_period_s)


def offline_timeout_s(node: Node) -> int:
    return settings.offline_factor * effective_period_s(node) + settings.offline_margin_s


def open_alert_map(db: Session, node_ids: Optional[Iterable[int]] = None) -> dict[int, list[str]]:
    q = select(Alert.node_id, Alert.type).where(Alert.state == "open")
    if node_ids is not None:
        q = q.where(Alert.node_id.in_(list(node_ids)))
    out: dict[int, list[str]] = {}
    for nid, typ in db.execute(q):
        out.setdefault(nid, []).append(typ)
    return out


def reading_dict(r: Reading) -> dict[str, Any]:
    return {
        "id": r.id,
        "node_id": r.node_id,
        "boot_id": r.boot_id,
        "seq": r.seq,
        "gw_rx_ms": to_ms(r.gw_rx_at),
        "gw_rx_at": iso(r.gw_rx_at),
        "temp_c": _r(r.temp_c),
        "flags": r.flags,
        "late": bool(r.flags & FLAG_LATE),
        "retry": r.retry,
        "period_s": r.period_s,
        "hops": r.hops,
        "parent_short": r.parent_short,
        "rssi": r.rssi,
        "lqi": r.lqi,
        "node_uptime_ms": r.node_uptime_ms,
    }


def node_dict(n: Node, open_alerts: Optional[list[str]] = None) -> dict[str, Any]:
    return {
        "node_id": n.node_id,
        "ieee": n.ieee,
        "short_addr": n.short_addr,
        "role": n.role,
        "parent_short": n.parent_short,
        "parent_node_id": n.parent_node_id,
        "hops": n.hops,
        "lqi": n.lqi,
        "rssi": n.rssi,
        "online": bool(n.online),
        "last_seen_ms": to_ms(n.last_seen_at),
        "last_seen_at": iso(n.last_seen_at),
        "offline_since_ms": to_ms(n.offline_since),
        "period_s": effective_period_s(n),
        "report_period_s": n.report_period_s,
        "sample_period_s": n.sample_period_s,
        "alert_high_c": n.alert_high_c,
        "alert_low_c": n.alert_low_c,
        "fw": n.fw,
        "last_reading": None
        if n.last_reading_at is None
        else {
            "id": n.last_reading_id,
            "temp_c": _r(n.last_temp_c),
            "flags": n.last_flags,
            "gw_rx_ms": to_ms(n.last_reading_at),
        },
        "last_temp_c": _r(n.last_temp_c),
        "open_alerts": sorted(open_alerts or []),
        "alert_count": len(open_alerts or []),
    }


def alert_dict(a: Alert) -> dict[str, Any]:
    return {
        "id": a.id,
        "node_id": a.node_id,
        "type": a.type,
        "severity": a.severity,
        "state": a.state,
        "message": a.message,
        "value": _r(a.value),
        "threshold": _r(a.threshold),
        "opened_ms": to_ms(a.opened_at),
        "opened_at": iso(a.opened_at),
        "closed_ms": to_ms(a.closed_at),
        "closed_at": iso(a.closed_at),
        "acked": bool(a.acked),
        "acked_by": a.acked_by,
        "acked_ms": to_ms(a.acked_at),
    }


def event_dict(e: Event) -> dict[str, Any]:
    return {
        "id": e.id,
        "ts_ms": to_ms(e.ts),
        "ts": iso(e.ts),
        "type": e.type,
        "node_id": e.node_id,
        "detail": e.detail,
        "source": e.source,
    }


def ping_dict(p: Ping) -> dict[str, Any]:
    return {
        "id": p.id,
        "ts_ms": to_ms(p.ts),
        "node_id": p.node_id,
        "token": p.token,
        "rtt_ms": _r(p.rtt_ms, 1),
        "aps_ack_ms": _r(p.aps_ack_ms, 1),
        "hops": p.hops,
        "ok": bool(p.ok),
    }


def command_dict(c: Command) -> dict[str, Any]:
    return {
        "cmd_id": c.id,
        "type": c.type,
        "node_id": c.node_id,
        "params": c.params or {},
        "status": c.status,
        "detail": c.detail,
        "created_by": c.created_by,
        "created_ms": to_ms(c.created_at),
        "sent_ms": to_ms(c.sent_at),
        "acked_ms": to_ms(c.acked_at),
    }


def firmware_dict(f: FirmwareImage) -> dict[str, Any]:
    return {
        "id": f.id,
        "version": f.version,
        "filename": f.filename,
        "size_bytes": f.size_bytes,
        "crc32": f.crc32,
        "sha256": f.sha256,
        "notes": f.notes,
        "uploaded_by": f.uploaded_by,
        "uploaded_at": iso(f.uploaded_at),
    }


def ota_job_dict(j: OtaJob) -> dict[str, Any]:
    return {
        "id": j.id,
        "image_id": j.image_id,
        "node_id": j.node_id,
        "command_id": j.command_id,
        "state": j.state,
        "progress_bytes": j.progress_bytes,
        "total_bytes": j.total_bytes,
        "percent": round(100.0 * j.progress_bytes / j.total_bytes, 1)
        if j.total_bytes
        else 0.0,
        "detail": j.detail,
        "created_ms": to_ms(j.created_at),
        "updated_ms": to_ms(j.updated_at),
        "finished_ms": to_ms(j.finished_at),
    }
