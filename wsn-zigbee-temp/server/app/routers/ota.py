"""Router OTA: tạo job cập nhật firmware cho một node và theo dõi tiến độ."""
from __future__ import annotations

from typing import Any

from fastapi import APIRouter, Depends, HTTPException, Query, status
from sqlalchemy import select
from sqlalchemy.orm import Session

from ..deps import CurrentUser, current_user, get_db, require_admin
from ..models import FirmwareImage, Node, OtaJob
from ..routers.firmware import image_path
from ..schemas import OtaJobIn
from ..serializers import command_dict, ota_job_dict
from ..services import command_queue
from ..services.live_hub import Notifier, state_lock
from ..timeutil import utcnow

router = APIRouter(prefix="/api/v1/ota", tags=["ota"])

_TERMINAL = ("success", "failed", "aborted")


@router.post("/jobs", status_code=status.HTTP_201_CREATED)
def create_ota_job(
    body: OtaJobIn,
    user: CurrentUser = Depends(require_admin),
    db: Session = Depends(get_db),
) -> dict[str, Any]:
    node = db.get(Node, body.node_id)
    if node is None:
        raise HTTPException(status_code=404, detail="Không tìm thấy node")
    img = db.get(FirmwareImage, body.image_id)
    if img is None:
        raise HTTPException(status_code=404, detail="Không tìm thấy firmware")
    if not image_path(img.id).exists():
        raise HTTPException(status_code=410, detail="File firmware đã bị xoá khỏi server")

    now = utcnow()
    ctx = Notifier()
    with state_lock:
        job = OtaJob(
            image_id=img.id,
            node_id=node.node_id,
            state="queued",
            progress_bytes=0,
            total_bytes=img.size_bytes,
            detail="",
            created_at=now,
            updated_at=now,
        )
        db.add(job)
        db.flush()
        params = {
            "job_id": job.id,
            "image_id": img.id,
            "version": img.version,
            "size": img.size_bytes,
            "crc32": img.crc32,
        }
        cmd = command_queue.create_command(
            db, ctx, "ota", node.node_id, params, user.username, now
        )
        job.command_id = cmd.id
        db.commit()
    ctx.flush()
    out = ota_job_dict(job)
    out["command"] = command_dict(cmd)
    out["version"] = img.version
    return out


@router.get("/jobs")
def list_ota_jobs(
    limit: int = Query(default=50, ge=1, le=200),
    _user: CurrentUser = Depends(current_user),
    db: Session = Depends(get_db),
) -> dict[str, Any]:
    rows = db.execute(select(OtaJob).order_by(OtaJob.id.desc()).limit(limit)).scalars().all()
    images = {f.id: f.version for f in db.execute(select(FirmwareImage)).scalars().all()}
    items = []
    for job in rows:
        item = ota_job_dict(job)
        item["version"] = images.get(job.image_id, "")
        items.append(item)
    return {"items": items}


@router.get("/jobs/{job_id}")
def get_ota_job(
    job_id: int,
    _user: CurrentUser = Depends(current_user),
    db: Session = Depends(get_db),
) -> dict[str, Any]:
    job = db.get(OtaJob, job_id)
    if job is None:
        raise HTTPException(status_code=404, detail="Không tìm thấy job OTA")
    img = db.get(FirmwareImage, job.image_id)
    out = ota_job_dict(job)
    out["version"] = img.version if img else ""
    return out


@router.post("/jobs/{job_id}/abort")
def abort_ota_job(
    job_id: int,
    user: CurrentUser = Depends(require_admin),
    db: Session = Depends(get_db),
) -> dict[str, Any]:
    job = db.get(OtaJob, job_id)
    if job is None:
        raise HTTPException(status_code=404, detail="Không tìm thấy job OTA")
    if job.state in _TERMINAL:
        raise HTTPException(status_code=409, detail=f"Job đã kết thúc ({job.state})")

    now = utcnow()
    ctx = Notifier()
    with state_lock:
        job.state = "aborted"
        job.detail = "aborted by admin"
        job.updated_at = now
        job.finished_at = now
        if job.command_id:
            command_queue.apply_ack(db, ctx, job.command_id, "fail", "aborted by admin", now)
        command_queue.create_command(
            db, ctx, "ota_abort", job.node_id, {"job_id": job.id}, user.username, now
        )
        db.commit()
    ctx.flush()
    return ota_job_dict(job)
