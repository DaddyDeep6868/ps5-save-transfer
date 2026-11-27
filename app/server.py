from __future__ import annotations

import os
from pathlib import Path

from fastapi import FastAPI, HTTPException, Query
from fastapi.responses import FileResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles

from app.backup_manager import BackupManager
from app.config_store import ConfigStore
from app.local_worker import LocalWorkerClient
from app.models import AppConfig, GamePairCreate, RevertRequest, TransferRequest
from app.orchestrator import JobConflictError, TransferOrchestrator
from app.savemgr_client import SaveMgrClient
from app.stock_client import VENDOR_GARLIC_ROOT, StockClient
from app.titles_db import TitlesDB

REPO_ROOT = Path(__file__).resolve().parent.parent
STATIC_DIR = Path(__file__).resolve().parent / "static"
ELF_PATH = VENDOR_GARLIC_ROOT / "poc" / "local_worker" / "garlic-local-worker.elf"
TITLES_DB_PATH = REPO_ROOT / "vendor" / "re_region" / "titles.db"


def create_app(data_dir: Path | None = None) -> FastAPI:
    root_data = Path(data_dir or os.environ.get("PS5_TRANSFER_DATA_DIR") or (REPO_ROOT / "data"))
    root_data.mkdir(parents=True, exist_ok=True)

    config_store = ConfigStore(root_data / "config.json")
    backup_manager = BackupManager(root_data / "backups")
    titles_db = TitlesDB(TITLES_DB_PATH)
    stock_profile_dir = root_data / "stock_profile"
    staging_root = root_data / "staging"
    stock_client = StockClient()

    def worker_factory(host: str, loader_port: int, ppr_port: int, save_port: int) -> LocalWorkerClient:
        return LocalWorkerClient(
            host=host,
            elf_path=ELF_PATH,
            loader_port=loader_port,
            ppr_port=ppr_port,
            save_port=save_port,
        )

    def savemgr_factory(host: str, port: int) -> SaveMgrClient:
        return SaveMgrClient(host=host, port=port)

    orchestrator = TransferOrchestrator(
        config_store=config_store,
        backup_manager=backup_manager,
        stock_client=stock_client,
        local_worker_factory=worker_factory,
        savemgr_factory=savemgr_factory,
        stock_profile_dir=stock_profile_dir,
        staging_root=staging_root,
    )

    app = FastAPI(title="PS5 Save Transfer", version="1.0.0")
    app.state.config_store = config_store
    app.state.backup_manager = backup_manager
    app.state.titles_db = titles_db
    app.state.stock_client = stock_client
    app.state.savemgr_factory = savemgr_factory
    app.state.orchestrator = orchestrator
    app.state.stock_profile_dir = stock_profile_dir

    app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")

    @app.get("/")
    def index() -> FileResponse:
        return FileResponse(STATIC_DIR / "index.html")

    @app.get("/api/health")
    def health() -> dict:
        cfg = config_store.load()
        savemgr_ok = False
        savemgr_users: list[dict] = []
        worker_ppr = False
        worker_save = False
        if cfg.modded.ip:
            try:
                info = savemgr_factory(cfg.modded.ip, cfg.modded.savemgr_port).check_health()
                savemgr_ok = bool(info.get("reachable"))
                savemgr_users = info.get("users", [])
            except Exception:
                pass
            worker = worker_factory(
                cfg.modded.ip, cfg.modded.loader_port, cfg.modded.ppr_port, cfg.modded.save_port
            )
            worker_ppr = worker.probe_ppr(timeout=0.5)
            worker_save = worker.probe_save_helper(timeout=0.5)

        stock_inv = stock_client.read_stock_profile_inventory(stock_profile_dir)
        pending = [
            m.model_dump()
            for m in backup_manager.list_manifests()
            if m.status == "pending_confirmation"
        ]
        return {
            "modded": {
                "ip": cfg.modded.ip,
                "savemgr_reachable": savemgr_ok,
                "users": savemgr_users,
                "worker_ppr_ready": worker_ppr,
                "worker_save_ready": worker_save,
            },
            "stock": {
                "ip": cfg.stock.ip,
                "profile_synced": stock_inv["synced"],
                "user_id_hex": cfg.stock.user_id_hex,
                "users": stock_inv["users"],
                "save_count": len(stock_inv["saves"]),
            },
            "active_job": orchestrator.get_active_job(),
            "pending_confirmations": pending,
        }

    @app.get("/api/config")
    def get_config() -> dict:
        return config_store.load().model_dump()

    @app.put("/api/config")
    def put_config(cfg: AppConfig) -> dict:
        return config_store.save(cfg).model_dump()

    @app.post("/api/game-pairs")
    def add_game_pair(req: GamePairCreate) -> dict:
        return config_store.add_game_pair(req).model_dump()

    @app.delete("/api/game-pairs/{pair_id}")
    def delete_game_pair(pair_id: str) -> dict:
        if not config_store.delete_game_pair(pair_id):
            raise HTTPException(status_code=404, detail="Game pair not found")
        return {"deleted": pair_id}

    @app.post("/api/discover")
    def discover() -> dict:
        return {"consoles": stock_client.discover_consoles(timeout=2.5)}

    @app.get("/api/modded/users")
    def modded_users(ip: str = Query(default=""), port: int = Query(default=0)) -> dict:
        cfg = config_store.load()
        target_ip = ip.strip() or cfg.modded.ip
        target_port = port if port > 0 else cfg.modded.savemgr_port
        if not target_ip:
            return {"reachable": False, "error": "Enter Modded PS5 IP first.", "users": []}
        try:
            sm = app.state.savemgr_factory(target_ip, target_port)
            users = sm.list_users()
            saves = sm.list_saves()
            enriched = []
            for u in users:
                uid = str(u.get("id", "")).lower()
                user_ps5 = [
                    s
                    for s in saves
                    if s.get("type") == "ps5"
                    and not s.get("backup")
                    and not s.get("usb")
                    and str(s.get("uid", "")).lower() == uid
                ]
                titles = sorted({str(s.get("title_id", "")).upper() for s in user_ps5 if s.get("title_id")})
                enriched.append(
                    {
                        "id": uid,
                        "name": u.get("name") or uid,
                        "ps5_save_count": len(user_ps5),
                        "title_ids": titles,
                    }
                )
            return {"reachable": True, "users": enriched}
        except Exception as exc:
            return {"reachable": False, "error": str(exc), "users": []}

    @app.get("/api/modded/saves")
    def modded_saves() -> dict:
        cfg = config_store.load()
        if not cfg.modded.ip:
            return {"reachable": False, "users": [], "saves": []}
        try:
            sm = app.state.savemgr_factory(cfg.modded.ip, cfg.modded.savemgr_port)
            users = sm.list_users()
            uid = cfg.modded.user_id_hex or (users[0]["id"] if len(users) == 1 else "")
            saves = sm.list_user_ps5_saves(uid) if uid else []
            return {"reachable": True, "users": users, "uid": uid, "saves": saves}
        except Exception as exc:
            return {"reachable": False, "error": str(exc), "users": [], "saves": []}

    @app.get("/api/stock/saves")
    def stock_saves() -> dict:
        return stock_client.read_stock_profile_inventory(stock_profile_dir)

    @app.get("/api/titles/search")
    def search_titles(q: str = Query(default=""), limit: int = Query(default=25, ge=1, le=100)) -> dict:
        return {"results": titles_db.search(q, limit=limit)}

    @app.get("/api/titles/{title_id}/siblings")
    def title_siblings(title_id: str) -> dict:
        current = titles_db.lookup(title_id)
        siblings = titles_db.siblings(title_id)
        return {"current": current, "siblings": siblings}

    @app.post("/api/jobs/sync-stock")
    def start_sync_stock() -> dict:
        try:
            job_id = orchestrator.start_sync_stock_profile()
            return {"job_id": job_id}
        except JobConflictError as exc:
            raise HTTPException(status_code=409, detail=str(exc)) from exc

    @app.post("/api/jobs/transfer")
    def start_transfer(req: TransferRequest) -> dict:
        try:
            if req.direction == "stock_to_modded":
                job_id = orchestrator.start_stock_to_modded(
                    stock_title_id=req.stock_title_id,
                    modded_title_id=req.modded_title_id,
                )
            else:
                job_id = orchestrator.start_modded_to_stock(
                    modded_title_id=req.modded_title_id,
                    stock_title_id=req.stock_title_id,
                    skip_stock_backup=req.skip_stock_backup,
                )
            return {"job_id": job_id}
        except JobConflictError as exc:
            raise HTTPException(status_code=409, detail=str(exc)) from exc
        except ValueError as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    @app.post("/api/jobs/revert")
    def start_revert(req: RevertRequest) -> dict:
        try:
            job_id = orchestrator.start_revert_backup(req.bundle_id)
            return {"job_id": job_id}
        except FileNotFoundError as exc:
            raise HTTPException(status_code=404, detail=str(exc)) from exc
        except JobConflictError as exc:
            raise HTTPException(status_code=409, detail=str(exc)) from exc

    @app.post("/api/jobs/{job_id}/cancel")
    def cancel_job(job_id: str) -> dict:
        if not orchestrator.cancel_job(job_id):
            raise HTTPException(status_code=404, detail="Active job not found")
        return {"canceled": job_id}

    @app.post("/api/jobs/{job_id}/retry")
    def retry_job(job_id: str) -> dict:
        if not orchestrator.trigger_retry(job_id):
            raise HTTPException(status_code=404, detail="Active job not found")
        return {"retried": job_id}

    @app.get("/api/jobs/active")
    def active_job() -> dict:
        return {"job": orchestrator.get_active_job()}

    @app.get("/api/jobs/{job_id}/events")
    async def job_events(job_id: str) -> StreamingResponse:
        return StreamingResponse(
            orchestrator.subscribe(job_id),
            media_type="text/event-stream",
            headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"},
        )

    @app.get("/api/backups")
    def list_backups() -> dict:
        return backup_manager.list_bundles()

    @app.post("/api/backups/{bundle_id}/confirm")
    def confirm_backup(bundle_id: str) -> dict:
        cfg = config_store.load()
        try:
            return backup_manager.confirm_bundle(bundle_id, keep_last_confirmed=cfg.keep_last_confirmed)
        except FileNotFoundError as exc:
            raise HTTPException(status_code=404, detail=str(exc)) from exc
        except ValueError as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    @app.delete("/api/backups/{bundle_id}")
    def delete_backup(bundle_id: str) -> dict:
        if not backup_manager.delete_bundle(bundle_id):
            raise HTTPException(status_code=404, detail="Backup bundle not found")
        return {"deleted": bundle_id}

    return app


app = create_app()
