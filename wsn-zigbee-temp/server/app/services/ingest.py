"""Xử lý POST /gateway/sync: lưu reading idempotent, cập nhật node, sự kiện, ping, ack, trả lệnh pending."""
from __future__ import annotations

from datetime import datetime, timedelta
from typing import Any, Optional

from pydantic import ValidationError
from sqlalchemy import select
from sqlalchemy.orm import Session

from ..config import settings
from ..constants import FLAG_IS_RELAY
from ..models import Event, FirmwareImage, Gateway, Node, OtaJob, Ping, Reading
from ..schemas import CmdAckIn, EventIn, NodeIn, OtaProgressIn, PingIn, ReadingIn, SyncIn
from ..serializers import ping_dict, reading_dict
from ..timeutil import from_ms, to_ms, utcnow
from . import alert_engine, command_queue, node_state
from .live_hub import Notifier, state_lock


def _valid_ms(ms: Optional[int]) -> bool:
    return ms is not None and ms >= settings.min_valid_epoch_ms


def _ts_or_now(ms: Optional[int], now: datetime) -> datetime:
    return from_ms(ms) if _valid_ms(ms) else now


def _norm_role(role: Optional[str], default: str = "leaf") -> str:
    r = (role or "").lower()
    return r if r in ("relay", "leaf") else default


def _parse(model, items: list[Any]):
    ok, bad = [], 0
    for it in items or []:
        try:
            ok.append(model.model_validate(it))
        except ValidationError:
            bad += 1
    return ok, bad


def get_or_create_node(db: Session, node_id: int, now: datetime) -> Node:
    node = db.get(Node, node_id)
    if node is None:
        node = Node(node_id=node_id, role="leaf", online=False, created_at=now, updated_at=now)
        db.add(node)
        db.flush()
    return node


def resolve_parent(db: Session, parent_short: Optional[int]) -> Optional[int]:
    """parent_short → node_id (0 = gateway/coordinator 0x0000). None nếu chưa biết."""
    if parent_short is None:
        return None
    if parent_short == 0:
        return 0
    n = db.execute(select(Node.node_id).where(Node.short_addr == parent_short).limit(1)).scalar_one_or_none()
    return n


def _gw_ago_to_server(ms: int, gw_epoch_ms: Optional[int], gw_ok: bool, now: datetime) -> datetime:
    """Đổi mốc thời gian theo đồng hồ gateway sang giờ server bằng độ lệch tương đối (chống lệch đồng hồ)."""
    if gw_ok and _valid_ms(ms):
        ago = max(0, gw_epoch_ms - ms)  # type: ignore[operator]
        return now - timedelta(milliseconds=ago)
    return now


def _apply_common(node: Node, d, now: datetime) -> None:
    for attr in ("ieee", "short_addr", "parent_short", "hops", "lqi", "rssi", "fw"):
        v = getattr(d, attr, None)
        if v is not None:
            setattr(node, attr, v)
    node.updated_at = now


def _process_events(db, ctx, events: list[EventIn], now: datetime, gw_id: str) -> None:
    for ev in events:
        ts = _ts_or_now(ev.ts_ms, now)
        etype = (ev.type or "info")[:32]
        detail = (ev.detail or "")[:255]
        dup = db.execute(
            select(Event.id).where(
                Event.ts == ts, Event.type == etype, Event.node_id == ev.node_id,  # None → IS NULL
                Event.detail == detail, Event.source == "gateway",
            ).limit(1)
        ).first()
        if dup:
            continue
        node_state.emit_event(db, ctx, etype, ev.node_id, detail, ts, source="gateway")
        # Áp dụng ý nghĩa của sự kiện lên trạng thái node (không phát lại event)
        if ev.node_id is None:
            continue
        node = db.get(Node, ev.node_id)
        if node is None:
            continue
        if etype in ("node_offline", "relay_lost", "node_left"):
            if etype == "relay_lost":
                node.role = "relay"
            node_state.mark_offline(db, ctx, node, now, detail or etype, emit=False)
        elif etype in ("node_online", "relay_recovered"):
            node.last_seen_at = now
            node_state.mark_online(db, ctx, node, now, emit=False)


def _process_nodes(
    db, ctx, nodes: list[NodeIn], now: datetime, gw_epoch_ms: Optional[int], gw_ok: bool,
    gw_route_changed: Optional[set[int]] = None,
) -> None:
    for ni in nodes:
        node = get_or_create_node(db, ni.node_id, now)
        _apply_common(node, ni, now)
        if ni.role:
            node.role = _norm_role(ni.role, node.role)
        for attr in ("report_period_s", "sample_period_s", "alert_high_c", "alert_low_c"):
            v = getattr(ni, attr)
            if v is not None:
                setattr(node, attr, v)
        old_parent = node.parent_node_id
        if ni.parent_node_id is not None:
            node.parent_node_id = ni.parent_node_id
        elif ni.parent_short is not None:
            pn = resolve_parent(db, ni.parent_short)
            if pn is not None:
                node.parent_node_id = pn
        elif ni.hops == 1:
            node.parent_node_id = 0
        if (
            old_parent is not None
            and node.parent_node_id is not None
            and node.parent_node_id != old_parent
            and node.node_id not in (gw_route_changed or set())
        ):
            node_state.emit_event(
                db, ctx, "route_changed", node.node_id,
                f"chuyển tuyến parent {old_parent} -> {node.parent_node_id}", now, source="server",
            )

        fresh = False
        if ni.last_seen_ms and ni.last_seen_ms > 0 and (
            node.gw_last_seen_ms is None or ni.last_seen_ms > node.gw_last_seen_ms
        ):
            node.gw_last_seen_ms = ni.last_seen_ms
            fresh = True
            seen = _gw_ago_to_server(ni.last_seen_ms, gw_epoch_ms, gw_ok, now)
            if node.last_seen_at is None or seen > node.last_seen_at:
                node.last_seen_at = seen
        if ni.online is True and fresh:
            node_state.mark_online(db, ctx, node, now, emit=True)
        elif ni.online is False and node.last_seen_at is not None:
            node_state.mark_offline(db, ctx, node, now, "gateway báo offline", emit=True)
        ctx.touch(node)


def _process_readings(
    db, ctx, readings: list[ReadingIn], now: datetime, gw_route_changed: Optional[set[int]] = None
) -> tuple[int, int]:
    accepted = dups = 0
    readings = sorted(readings, key=lambda r: (r.gw_rx_ms if _valid_ms(r.gw_rx_ms) else 1 << 62))
    for rd in readings:
        exists = db.execute(
            select(Reading.id).where(
                Reading.node_id == rd.node_id, Reading.boot_id == rd.boot_id, Reading.seq == rd.seq
            ).limit(1)
        ).first()
        if exists:
            dups += 1
            continue
        node = get_or_create_node(db, rd.node_id, now)
        rx = _ts_or_now(rd.gw_rx_ms, now)
        r = Reading(
            node_id=rd.node_id, boot_id=rd.boot_id, seq=rd.seq, gw_rx_at=rx,
            node_uptime_ms=rd.node_uptime_ms, temp_c=rd.temp_c, flags=rd.flags or 0,
            retry=rd.retry, period_s=rd.period_s, hops=rd.hops, parent_short=rd.parent_short,
            rssi=rd.rssi, lqi=rd.lqi, created_at=now,
        )
        db.add(r)
        db.flush()
        accepted += 1

        # thông tin nhận dạng/định tuyến luôn cập nhật; số đo hiện tại chỉ khi reading mới nhất
        newest = node.last_reading_at is None or rx >= node.last_reading_at
        if rd.ieee:
            node.ieee = rd.ieee
        if rd.short_addr is not None:
            node.short_addr = rd.short_addr
        if rd.role:
            node.role = _norm_role(rd.role, node.role)
        elif (rd.flags or 0) & FLAG_IS_RELAY:
            node.role = "relay"
        if rd.period_s:
            node.period_s = rd.period_s
        if newest:
            old_parent = node.parent_node_id
            if rd.hops is not None:
                node.hops = rd.hops
            if rd.parent_short is not None:
                node.parent_short = rd.parent_short
            if rd.parent_node_id is not None:
                node.parent_node_id = rd.parent_node_id
            elif rd.parent_short is not None:
                pn = resolve_parent(db, rd.parent_short)
                if pn is not None:
                    node.parent_node_id = pn
            elif rd.hops == 1:
                node.parent_node_id = 0
            if (
                old_parent is not None
                and node.parent_node_id is not None
                and node.parent_node_id != old_parent
                and node.node_id not in (gw_route_changed or set())
            ):
                node_state.emit_event(
                    db, ctx, "route_changed", node.node_id,
                    f"chuyển tuyến parent {old_parent} -> {node.parent_node_id}", now, source="server",
                )
            if rd.rssi is not None:
                node.rssi = rd.rssi
            if rd.lqi is not None:
                node.lqi = rd.lqi
            node.last_temp_c = rd.temp_c
            node.last_flags = rd.flags or 0
            node.last_reading_id = r.id
            node.last_reading_at = rx
        node.last_seen_at = now
        node.updated_at = now
        node_state.mark_online(db, ctx, node, now, emit=True)
        if newest:
            alert_engine.evaluate_reading(db, ctx, node, rd.temp_c, rd.flags or 0, now)
        ctx.push("reading", reading_dict(r))
        ctx.touch(node)
    return accepted, dups


def _process_pings(db, ctx, pings: list[PingIn], now: datetime) -> None:
    for pi in pings:
        ts = _ts_or_now(pi.ts_ms, now)
        dup = db.execute(
            select(Ping.id).where(Ping.ts == ts, Ping.node_id == pi.node_id, Ping.token == pi.token).limit(1)
        ).first()
        if dup:
            continue
        p = Ping(
            ts=ts, node_id=pi.node_id, token=pi.token, rtt_ms=pi.rtt_ms,
            aps_ack_ms=pi.aps_ack_ms, hops=pi.hops, ok=bool(pi.ok),
        )
        db.add(p)
        db.flush()
        ctx.push("ping", ping_dict(p))


_OTA_STATES = ("downloading", "pushing", "success", "failed", "aborted")


def _process_ota_progress(db, ctx, items: list[OtaProgressIn], now: datetime) -> None:
    """Cập nhật job OTA theo báo cáo tiến độ của gateway."""
    for op in items:
        if not op.job_id:
            continue
        job = db.get(OtaJob, op.job_id)
        if job is None:
            continue
        state = (op.state or "pushing").lower()
        if state not in _OTA_STATES:
            continue
        job.state = state
        if op.total:
            job.total_bytes = op.total
        if op.offset:
            job.progress_bytes = max(job.progress_bytes or 0, min(op.offset, job.total_bytes or op.offset))
        job.detail = (op.detail or "")[:255]
        job.updated_at = now
        if state in ("success", "failed", "aborted"):
            job.finished_at = now
            if job.command_id:
                command_queue.apply_ack(
                    db, ctx, job.command_id, "ok" if state == "success" else "fail",
                    job.detail or state, now,
                )
            if state == "success":
                img = db.get(FirmwareImage, job.image_id)
                node = db.get(Node, job.node_id)
                if img is not None and node is not None:
                    node.fw = img.version
                    node.updated_at = now
                    ctx.touch(node)
        ctx.push("ota", {
            "job_id": job.id, "state": job.state,
            "progress_bytes": job.progress_bytes, "total_bytes": job.total_bytes,
        })


def ingest_sync(db: Session, payload: SyncIn, now: Optional[datetime] = None) -> dict[str, Any]:
    """Xử lý một lô sync. Trả về body response theo hợp đồng."""
    now = now or utcnow()
    ctx = Notifier()
    with state_lock:
        try:
            gw_ok = _valid_ms(payload.gw_epoch_ms)
            gw = db.execute(select(Gateway).where(Gateway.gw_id == payload.gw_id)).scalar_one_or_none()
            if gw is None:
                gw = Gateway(gw_id=payload.gw_id, created_at=now)
                db.add(gw)
            gw.last_seen_at = now
            gw.gw_epoch_ok = gw_ok
            gw.uptime_s = payload.uptime_s
            gw.wifi_rssi = payload.wifi_rssi
            if payload.zb:
                gw.pan_id = payload.zb.pan_id
                gw.channel = payload.zb.channel
                gw.permit_join_s = payload.zb.permit_join_s
                gw.nodes_known = payload.zb.nodes_known

            events, bad_e = _parse(EventIn, payload.events)
            nodes, bad_n = _parse(NodeIn, payload.nodes)
            readings, bad_r = _parse(ReadingIn, payload.readings)
            pings, bad_p = _parse(PingIn, payload.pings)
            acks, bad_a = _parse(CmdAckIn, payload.cmd_acks)
            progress, bad_o = _parse(OtaProgressIn, payload.ota_progress)

            # nodes trước để tạo node/relay + quan hệ cha-con; rồi events; cuối cùng readings (dữ liệu mới nhất thắng)
            gw_rc = {ev.node_id for ev in events if ev.type == "route_changed" and ev.node_id is not None}
            _process_nodes(db, ctx, nodes, now, payload.gw_epoch_ms, gw_ok, gw_rc)
            _process_events(db, ctx, events, now, payload.gw_id)
            accepted, dups = _process_readings(db, ctx, readings, now, gw_rc)
            _process_pings(db, ctx, pings, now)
            _process_ota_progress(db, ctx, progress, now)
            for a in acks:
                command_queue.apply_ack(db, ctx, a.cmd_id, a.status, a.detail or "", now)

            command_queue.expire_commands(db, ctx, now)
            commands = command_queue.take_pending(db, ctx, now)

            ctx.finalize(db)
            db.commit()
        except Exception:
            db.rollback()
            raise
    ctx.flush()
    return {
        "ok": True,
        "server_epoch_ms": to_ms(utcnow()),
        "accepted": {
            "readings": accepted,
            "duplicates": dups,
                "rejected": bad_e + bad_n + bad_r + bad_p + bad_a + bad_o,
        },
        "commands": commands,
    }
