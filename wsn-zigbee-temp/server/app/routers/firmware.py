"""Router quản lý firmware OTA: upload .bin, liệt kê, tải về cho gateway."""
from __future__ import annotations

import hashlib
import zlib
from typing import Any

from fastapi import APIRouter, Depends, HTTPException, Query, Request, status
from fastapi.responses import FileResponse
from sqlalchemy import select
from sqlalchemy.orm import Session

from ..config import settings
from ..deps import CurrentUser, current_user, gateway_auth, get_db, require_admin
from ..models import FirmwareImage
from ..serializers import firmware_dict
from ..timeutil import utcnow

router = APIRouter(prefix="/api/v1/firmware", tags=["firmware"])


def image_path(image_id: int):
    return settings.firmware_dir / f"{image_id}.bin"


@router.post("", status_code=status.HTTP_201_CREATED)
async def upload_firmware(
    request: Request,
    version: str = Query(..., min_length=1, max_length=32),
    filename: str = Query(default="firmware.bin", max_length=128),
    notes: str = Query(default="", max_length=255),
    user: CurrentUser = Depends(require_admin),
    db: Session = Depends(get_db),
) -> dict[str, Any]:
    """Upload raw firmware bytes (application/octet-stream), not multipart."""
    body = await request.body()
    if len(body) < 1024:
        raise HTTPException(status_code=400, detail="File firmware quá nhỏ")
    if len(body) > settings.firmware_max_bytes:
        raise HTTPException(status_code=413, detail="File firmware vượt quá giới hạn 1 MiB")

    crc = zlib.crc32(body) & 0xFFFFFFFF
    sha = hashlib.sha256(body).hexdigest()
    now = utcnow()
    img = FirmwareImage(
        version=version.strip(),
        filename=filename,
        size_bytes=len(body),
        crc32=crc,
        sha256=sha,
        notes=notes,
        uploaded_by=user.username,
        uploaded_at=now,
    )
    db.add(img)
    db.flush()

    settings.firmware_dir.mkdir(parents=True, exist_ok=True)
    image_path(img.id).write_bytes(body)
    db.commit()
    db.refresh(img)
    return firmware_dict(img)


@router.get("")
def list_firmware(
    limit: int = Query(default=50, ge=1, le=200),
    _user: CurrentUser = Depends(current_user),
    db: Session = Depends(get_db),
) -> dict[str, Any]:
    rows = db.execute(
        select(FirmwareImage).order_by(FirmwareImage.id.desc()).limit(limit)
    ).scalars().all()
    return {"items": [firmware_dict(f) for f in rows]}


@router.get("/{image_id}/download", dependencies=[Depends(gateway_auth)])
def download_firmware(image_id: int, db: Session = Depends(get_db)) -> FileResponse:
    img = db.get(FirmwareImage, image_id)
    if img is None:
        raise HTTPException(status_code=404, detail="Không tìm thấy firmware")
    path = image_path(img.id)
    if not path.exists():
        raise HTTPException(status_code=410, detail="File firmware đã bị xoá khỏi server")
    return FileResponse(
        path,
        media_type="application/octet-stream",
        filename=img.filename or f"firmware-{img.id}.bin",
        headers={
            "X-Firmware-Version": img.version,
            "X-Firmware-Crc32": f"{img.crc32:08x}",
        },
    )
