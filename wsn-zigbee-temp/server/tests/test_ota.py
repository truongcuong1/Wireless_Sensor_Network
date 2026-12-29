"""Test OTA: upload firmware, tạo job, gateway tải file, báo tiến độ, huỷ job."""
from __future__ import annotations

import zlib

from fastapi.testclient import TestClient

FW_BYTES = bytes([0xE9]) + bytes(range(256)) * 6  # >1 KiB, giống header ảnh ESP32


def _sync(client: TestClient, gw_headers: dict[str, str], **extra) -> dict:
    payload = {
        "gw_id": "GW-OTA-TEST",
        "gw_epoch_ms": 1_700_000_000_000,
        "nodes": [
            {
                "node_id": 1,
                "ieee": "00124B0000000001",
                "short_addr": 0x1234,
                "role": "leaf",
                "hops": 1,
                "online": True,
            }
        ],
        **extra,
    }
    r = client.post("/api/v1/gateway/sync", json=payload, headers=gw_headers)
    assert r.status_code == 200, r.text
    return r.json()


def test_ota_upload_job_progress_and_abort(
    client: TestClient, admin_headers: dict[str, str], gw_headers: dict[str, str],
    tmp_path, monkeypatch,
):
    from app.config import settings

    monkeypatch.setattr(settings, "firmware_dir", tmp_path / "fw")
    _sync(client, gw_headers)

    up = client.post(
        "/api/v1/firmware?version=1.2.0&filename=node-1.2.0.bin",
        content=FW_BYTES,
        headers=admin_headers,
    )
    assert up.status_code == 201, up.text
    img = up.json()
    assert img["size_bytes"] == len(FW_BYTES)
    assert img["crc32"] == zlib.crc32(FW_BYTES)
    assert img["version"] == "1.2.0"

    dl = client.get(f"/api/v1/firmware/{img['id']}/download", headers=gw_headers)
    assert dl.status_code == 200
    assert dl.content == FW_BYTES
    assert dl.headers["x-firmware-version"] == "1.2.0"

    # Viewer không được tạo job OTA
    viewer_login = client.post(
        "/api/v1/auth/login", json={"username": "viewer", "password": "viewer123"}
    ).json()
    viewer_headers = {"Authorization": f"Bearer {viewer_login['access_token']}"}
    denied = client.post(
        "/api/v1/ota/jobs", json={"node_id": 1, "image_id": img["id"]}, headers=viewer_headers
    )
    assert denied.status_code == 403

    job = client.post(
        "/api/v1/ota/jobs", json={"node_id": 1, "image_id": img["id"]}, headers=admin_headers
    )
    assert job.status_code == 201, job.text
    body = job.json()
    assert body["state"] == "queued"
    assert body["command"]["type"] == "ota"
    assert body["command"]["params"]["image_id"] == img["id"]

    # Lần sync kế tiếp phải giao lệnh ota cho gateway
    sync = _sync(client, gw_headers)
    ota_cmds = [c for c in sync["commands"] if c["type"] == "ota"]
    assert ota_cmds and ota_cmds[0]["cmd_id"] == body["command"]["cmd_id"]

    # Gateway báo tiến độ thành công
    _sync(
        client, gw_headers,
        ota_progress=[
            {
                "job_id": body["id"],
                "image_id": img["id"],
                "node_id": 1,
                "state": "success",
                "offset": len(FW_BYTES),
                "total": len(FW_BYTES),
                "detail": "verified crc32",
            }
        ],
    )
    got = client.get(f"/api/v1/ota/jobs/{body['id']}", headers=admin_headers)
    assert got.status_code == 200
    job_data = got.json()
    assert job_data["state"] == "success"
    assert job_data["progress_bytes"] == len(FW_BYTES)
    assert job_data["percent"] == 100.0

    nodes = client.get("/api/v1/nodes", headers=admin_headers).json()["items"]
    node1 = next(n for n in nodes if n["node_id"] == 1)
    assert node1["fw"] == "1.2.0"

    # Job thứ hai: huỷ trước khi chạy
    job2 = client.post(
        "/api/v1/ota/jobs", json={"node_id": 1, "image_id": img["id"]}, headers=admin_headers
    ).json()
    ab = client.post(f"/api/v1/ota/jobs/{job2['id']}/abort", headers=admin_headers)
    assert ab.status_code == 200, ab.text
    assert ab.json()["state"] == "aborted"
    sync2 = _sync(client, gw_headers)
    assert any(c["type"] == "ota_abort" for c in sync2["commands"])


def test_firmware_rejects_small_file(client: TestClient, admin_headers: dict[str, str]):
    r = client.post(
        "/api/v1/firmware?version=0.0.1&filename=x.bin",
        content=b"too small",
        headers=admin_headers,
    )
    assert r.status_code == 400
