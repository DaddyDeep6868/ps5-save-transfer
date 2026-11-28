from __future__ import annotations

import hashlib
import os
import shutil
from datetime import datetime, timezone
from pathlib import Path

from fastapi import FastAPI, HTTPException, Query, Request
from fastapi.responses import FileResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles

from app.backup_manager import BackupManager
from app.config_store import ConfigStore
from app.local_worker import LocalWorkerClient
from app.models import (
    AccountDetectPathRequest,
    AppConfig,
    GamePairCreate,
    PairStockRequest,
    RevertRequest,
    SelectStockEntryRequest,
    TransferRequest,
)
from app.orchestrator import JobConflictError, TransferOrchestrator
from app.savemgr_client import SaveMgrClient
from app.stock_client import VENDOR_GARLIC_ROOT, StockClient
from app.titles_db import TitlesDB

REPO_ROOT = Path(__file__).resolve().parent.parent
STATIC_DIR = Path(__file__).resolve().parent / "static"
ELF_PATH = VENDOR_GARLIC_ROOT / "poc" / "local_worker" / "garlic-local-worker.elf"
UNIFIED_ELF_PATH = REPO_ROOT / "ps5_payload" / "dist" / "ps5-save-transfer.elf"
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

    # Recover any leftover interrupted state from an unexpected shutdown
    backup_manager.cleanup_interrupted_bundles()
    if staging_root.is_dir():
        for leftover in staging_root.iterdir():
            if leftover.is_dir():
                shutil.rmtree(leftover, ignore_errors=True)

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
        titles_db=titles_db,
    )

    app = FastAPI(title="PS5 Save Transfer", version="2.0.0")
    app.state.config_store = config_store
    app.state.backup_manager = backup_manager
    app.state.titles_db = titles_db
    app.state.stock_client = stock_client
    app.state.savemgr_factory = savemgr_factory
    app.state.orchestrator = orchestrator
    app.state.stock_profile_dir = stock_profile_dir
    app.state.unified_elf_path = UNIFIED_ELF_PATH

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
                "unified_ready": savemgr_ok and worker_ppr and worker_save,
                "payload_available": app.state.unified_elf_path.is_file(),
            },
            "stock": {
                "ip": cfg.stock.ip,
                "profile_synced": stock_inv["synced"],
                "pairing_prefix_saved": stock_client.has_pairing_prefix(stock_profile_dir),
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
            current_acct = sm.get_current_account() if hasattr(sm, "get_current_account") else None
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
                aid = str(u.get("account_id", "") or "").lower()
                if not aid and current_acct and current_acct.get("user_id") == uid:
                    aid = str(current_acct.get("account_id", "")).lower()
                item = {
                    "id": uid,
                    "name": u.get("name") or uid,
                    "ps5_save_count": len(user_ps5),
                    "title_ids": titles,
                }
                if aid:
                    item["account_id"] = aid
                enriched.append(item)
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

    @app.get("/api/games")
    def games_overview() -> dict:
        cfg = config_store.load()
        inv = stock_client.read_stock_profile_inventory(stock_profile_dir)
        stock_uid = cfg.stock.user_id_hex.lower()
        if not stock_uid and cfg.stock.account_id_hex:
            stock_uid = (
                stock_client.resolve_user_for_account(stock_profile_dir, cfg.stock.account_id_hex) or ""
            ).lower()
        stock_user_obj = next(
            (u for u in inv.get("users", []) if str(u.get("id", "")).lower() == stock_uid),
            None,
        )

        stock_games: list[dict] = []
        for s in inv.get("saves", []):
            owner = str(s.get("owner", "")).lower()
            if stock_uid and owner != stock_uid:
                continue
            tid = str(s.get("title_id", "")).upper()
            meta = titles_db.lookup(tid) or {}
            stock_games.append(
                {
                    "title_id": tid,
                    "name": meta.get("name") or tid,
                    "region": meta.get("region") or "",
                    "size": int(s.get("size", 0)),
                    "owner": owner,
                    "entry_id": int(s.get("id", 0)),
                }
            )

        modded_reachable = False
        modded_uid = cfg.modded.user_id_hex.lower()
        modded_user_obj = None
        modded_games_map: dict[str, dict] = {}
        if cfg.modded.ip:
            try:
                sm = app.state.savemgr_factory(cfg.modded.ip, cfg.modded.savemgr_port)
                m_users = sm.list_users()
                if not modded_uid and len(m_users) == 1:
                    modded_uid = str(m_users[0].get("id", "")).lower()
                modded_user_obj = next(
                    (u for u in m_users if str(u.get("id", "")).lower() == modded_uid),
                    None,
                )
                for s in sm.list_user_ps5_saves(modded_uid) if modded_uid else []:
                    tid = str(s.get("title_id", "")).upper()
                    if not tid:
                        continue
                    meta = titles_db.lookup(tid) or {}
                    bucket = modded_games_map.setdefault(
                        tid,
                        {
                            "title_id": tid,
                            "name": s.get("title_name") or meta.get("name") or tid,
                            "region": meta.get("region") or "",
                            "save_count": 0,
                        },
                    )
                    bucket["save_count"] += 1
                modded_reachable = True
            except Exception:
                modded_reachable = False

        modded_games = sorted(modded_games_map.values(), key=lambda g: (g["name"].lower(), g["title_id"]))
        stock_by_tid = {g["title_id"]: g for g in stock_games}
        modded_by_tid = {g["title_id"]: g for g in modded_games}

        auto_matches: list[dict] = []
        seen_pairs: set[tuple[str, str]] = set()
        for sg in stock_games:
            stid = sg["title_id"]
            if stid in modded_by_tid and (stid, stid) not in seen_pairs:
                seen_pairs.add((stid, stid))
                auto_matches.append(
                    {
                        "stock_title_id": stid,
                        "modded_title_id": stid,
                        "name": sg["name"],
                        "match_type": "same_region",
                    }
                )
            for sib in titles_db.siblings(stid):
                mtid = str(sib.get("title_id", "")).upper()
                if mtid in modded_by_tid and (stid, mtid) not in seen_pairs:
                    seen_pairs.add((stid, mtid))
                    auto_matches.append(
                        {
                            "stock_title_id": stid,
                            "modded_title_id": mtid,
                            "name": sg["name"],
                            "match_type": "cross_region",
                        }
                    )

        return {
            "stock_synced": inv["synced"],
            "stock_user": stock_user_obj,
            "stock_games": stock_games,
            "modded_reachable": modded_reachable,
            "modded_user": modded_user_obj,
            "modded_games": modded_games,
            "auto_matches": auto_matches,
            "game_pairs": [p.model_dump() for p in cfg.game_pairs],
        }

    @app.post("/api/detect-account-id/path")
    def detect_account_path(req: AccountDetectPathRequest) -> dict:
        try:
            detected = stock_client.detect_account_ids_from_path(Path(req.path))
            return {"accounts": detected}
        except FileNotFoundError as exc:
            raise HTTPException(status_code=404, detail=str(exc)) from exc
        except ValueError as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    @app.post("/api/detect-account-id/sfo")
    async def detect_account_sfo(request: Request) -> dict:
        body = await request.body()
        if not body:
            raise HTTPException(status_code=400, detail="Empty param.sfo upload")
        try:
            detected = stock_client.detect_account_id_from_sfo_bytes(body, source="uploaded param.sfo")
        except ValueError as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc
        return {"accounts": [detected] if detected else []}

    @app.get("/api/payload/ps5-save-transfer.elf")
    def download_unified_payload() -> FileResponse:
        elf = Path(app.state.unified_elf_path)
        if not elf.is_file():
            raise HTTPException(status_code=404, detail="Unified ps5-save-transfer.elf has not been built yet")
        return FileResponse(
            elf,
            media_type="application/octet-stream",
            filename="ps5-save-transfer.elf",
        )

    @app.get("/payloads.json")
    def payload_manager_feed(request: Request) -> dict:
        elf = Path(app.state.unified_elf_path)
        if not elf.is_file():
            return {"name": "PS5 Save Transfer (Local)", "payloads": []}
        with elf.open("rb") as fh:
            checksum = hashlib.file_digest(fh, "sha256").hexdigest()
        mtime = datetime.fromtimestamp(elf.stat().st_mtime, tz=timezone.utc).strftime("%Y-%m-%d")
        base = str(request.base_url).rstrip("/")
        return {
            "name": "PS5 Save Transfer (Local)",
            "payloads": [
                {
                    "id": "ps5-save-transfer",
                    "name": "PS5 Save Transfer (Standalone)",
                    "filename": "ps5-save-transfer.elf",
                    "url": f"{base}/api/payload/ps5-save-transfer.elf",
                    "source": "https://github.com/Latif17/ps5-save-transfer",
                    "description": "Standalone PS5 Save Transfer web app on port 8082 (Stock <-> Modded transfer UI, backups/revert, offline PS5 titles.db, built-in PPR key oracle, and native save crypto — no PC/Mac required).",
                    "version": "v3.0.0",
                    "last_update": mtime,
                    "category": "Utilities & Tools",
                    "checksum": checksum,
                    "author": "Latif17",
                }
            ],
        }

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

    @app.post("/api/jobs/pair-stock")
    def start_pair_stock(req: PairStockRequest | None = None) -> dict:
        try:
            payload = req or PairStockRequest()
            job_id = orchestrator.start_pair_stock(
                stock_ip=payload.stock_ip,
                host_id=payload.host_id,
                system_version=payload.system_version,
            )
            return {"job_id": job_id}
        except JobConflictError as exc:
            raise HTTPException(status_code=409, detail=str(exc)) from exc

    @app.post("/api/jobs/stock-browse-transfer")
    def start_stock_browse_transfer() -> dict:
        try:
            job_id = orchestrator.start_stock_browse_and_transfer()
            return {"job_id": job_id}
        except JobConflictError as exc:
            raise HTTPException(status_code=409, detail=str(exc)) from exc

    @app.post("/api/jobs/{job_id}/select")
    def select_stock_entry(job_id: str, req: SelectStockEntryRequest) -> dict:
        if not orchestrator.submit_stock_selection(
            job_id=job_id,
            stock_title_id=req.stock_title_id,
            modded_title_id=req.modded_title_id,
            entry_id=req.entry_id,
        ):
            raise HTTPException(status_code=404, detail="Active waiting Stock selection job not found")
        return {"selected": req.entry_id}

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
