"""Điểm vào ứng dụng FastAPI: khởi tạo DB, seed mặc định, chạy watchdog và phục vụ REST + WS + SPA."""
from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any

from fastapi import FastAPI
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import FileResponse, JSONResponse
from fastapi.staticfiles import StaticFiles

from .config import settings
from .db import db_ok, init_db
from .routers import (
    alerts,
    auth,
    commands,
    events,
    export,
    firmware,
    gateway,
    nodes,
    ota,
    readings,
    stats,
    thresholds,
    topology,
    ws,
)
from .services.live_hub import hub
from .services.seed import seed_defaults
from .services.watchdog import watchdog

STATIC_DIR = Path(__file__).resolve().parent / "static"


@asynccontextmanager
async def lifespan(_app: FastAPI):
    hub.bind_loop(asyncio.get_running_loop())
    init_db()
    seed_defaults()
    if settings.watchdog_enabled:
        watchdog.start()
    try:
        yield
    finally:
        watchdog.stop()


app = FastAPI(
    title="WSN Zigbee Temperature Monitoring Server",
    description="Hệ thống giám sát nhiệt độ mạng cảm biến không dây Zigbee đa chặng (ESP32-H2 / ESP32-C6)",
    version="1.0.0",
    lifespan=lifespan,
)

if settings.cors_origins:
    app.add_middleware(
        CORSMiddleware,
        allow_origins=settings.cors_origins,
        allow_credentials=True,
        allow_methods=["*"],
        allow_headers=["*"],
    )


@app.get("/healthz", tags=["system"])
def healthz() -> Any:
    ok = db_ok()
    body = {"status": "ok" if ok else "error", "db": ok}
    return JSONResponse(content=body, status_code=200 if ok else 503)


app.include_router(auth.router)
app.include_router(gateway.router)
app.include_router(nodes.router)
app.include_router(readings.router)
app.include_router(alerts.router)
app.include_router(events.router)
app.include_router(topology.router)
app.include_router(thresholds.router)
app.include_router(commands.router)
app.include_router(firmware.router)
app.include_router(ota.router)
app.include_router(stats.router)
app.include_router(export.router)
app.include_router(ws.router)


@app.get("/", include_in_schema=False)
def spa_index():
    index_file = STATIC_DIR / "index.html"
    if index_file.exists():
        return FileResponse(index_file)
    return JSONResponse({"status": "ok", "message": "Dashboard SPA chưa được tạo"})


if STATIC_DIR.exists():
    app.mount("/static", StaticFiles(directory=STATIC_DIR), name="static")
    app.mount("/", StaticFiles(directory=STATIC_DIR, html=True), name="spa_root")
