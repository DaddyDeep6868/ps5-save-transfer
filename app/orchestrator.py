from __future__ import annotations

import asyncio
import json
import shutil
import tempfile
import threading
import uuid
from collections.abc import AsyncIterator, Callable
from pathlib import Path

from app.backup_manager import BackupManager
from app.config_store import ConfigStore
from app.local_worker import LocalWorkerClient
from app.reregion import inspect_decrypted_zip_sfo, reregion_decrypted_zip
from app.savemgr_client import SaveMgrClient
from app.stock_client import StockClient
from app.titles_db import TitlesDB


class JobConflictError(RuntimeError):
    pass


class TransferOrchestrator:
    """Single-job serialized coordinator for Stock ↔ Modded PS5 transfers and reverts."""

    def __init__(
        self,
        config_store: ConfigStore,
        backup_manager: BackupManager,
        stock_client: StockClient,
        local_worker_factory: Callable[[str, int, int, int], LocalWorkerClient],
        savemgr_factory: Callable[[str, int], SaveMgrClient],
        stock_profile_dir: Path,
        staging_root: Path,
        titles_db: TitlesDB | None = None,
    ) -> None:
        self.config_store = config_store
        self.backup_manager = backup_manager
        self.stock_client = stock_client
        self.local_worker_factory = local_worker_factory
        self.savemgr_factory = savemgr_factory
        self.stock_profile_dir = Path(stock_profile_dir)
        self.staging_root = Path(staging_root)
        self.staging_root.mkdir(parents=True, exist_ok=True)
        self.titles_db = titles_db

        self._lock = threading.Lock()
        self._active_job: dict | None = None
        self._cancel_event: threading.Event | None = None
        self._retry_event: threading.Event | None = None
        self._selection_event: threading.Event | None = None
        self._selection_payload: dict | None = None
        self.stock_poll_interval: float = 2.0
        self._history: dict[str, list[dict]] = {}
        self._subscribers: dict[str, list[tuple[asyncio.AbstractEventLoop, asyncio.Queue]]] = {}

    def get_active_job(self) -> dict | None:
        with self._lock:
            return dict(self._active_job) if self._active_job else None

    def get_job_history(self, job_id: str) -> list[dict]:
        with self._lock:
            return list(self._history.get(job_id, []))

    def _emit(self, job_id: str, event: dict) -> None:
        with self._lock:
            self._history.setdefault(job_id, []).append(event)
            if self._active_job and self._active_job["id"] == job_id:
                if event["type"] == "step":
                    self._active_job["current_step"] = event["step"]
                    self._active_job["message"] = event["message"]
                elif event["type"] in ("prompt", "stock_select"):
                    self._active_job["prompt"] = event
                elif event["type"] == "prompt_clear":
                    self._active_job["prompt"] = None
                elif event["type"] in ("done", "error"):
                    self._active_job["status"] = "completed" if event["type"] == "done" else "failed"
                    self._active_job["prompt"] = None
            subs = list(self._subscribers.get(job_id, []))
        for loop, queue in subs:
            loop.call_soon_threadsafe(queue.put_nowait, event)

    async def subscribe(self, job_id: str) -> AsyncIterator[str]:
        loop = asyncio.get_running_loop()
        queue: asyncio.Queue = asyncio.Queue()
        with self._lock:
            backlog = list(self._history.get(job_id, []))
            self._subscribers.setdefault(job_id, []).append((loop, queue))
        try:
            for item in backlog:
                yield f"data: {json.dumps(item)}\n\n"
                if item.get("type") in ("done", "error"):
                    return
            while True:
                item = await queue.get()
                yield f"data: {json.dumps(item)}\n\n"
                if item.get("type") in ("done", "error"):
                    return
        finally:
            with self._lock:
                subs = self._subscribers.get(job_id, [])
                self._subscribers[job_id] = [(l, q) for (l, q) in subs if q is not queue]

    def cancel_job(self, job_id: str) -> bool:
        with self._lock:
            if not self._active_job or self._active_job["id"] != job_id:
                return False
            if self._cancel_event:
                self._cancel_event.set()
            if self._retry_event:
                self._retry_event.set()
            if self._selection_event:
                self._selection_event.set()
            return True

    def trigger_retry(self, job_id: str) -> bool:
        with self._lock:
            if not self._active_job or self._active_job["id"] != job_id:
                return False
            if self._retry_event:
                self._retry_event.set()
            return True

    def submit_stock_selection(
        self,
        job_id: str,
        stock_title_id: str,
        modded_title_id: str,
        entry_id: int,
    ) -> bool:
        with self._lock:
            if not self._active_job or self._active_job["id"] != job_id or self._active_job["status"] != "running":
                return False
            if self._selection_event is None:
                return False
            self._selection_payload = {
                "stock_title_id": stock_title_id.strip().upper(),
                "modded_title_id": modded_title_id.strip().upper(),
                "entry_id": int(entry_id),
            }
            self._selection_event.set()
            return True

    def _begin_job(self, kind: str, summary: str) -> tuple[str, threading.Event]:
        with self._lock:
            if self._active_job and self._active_job["status"] == "running":
                raise JobConflictError(
                    f"Another job is already running: {self._active_job['summary']}"
                )
            job_id = f"job-{uuid.uuid4().hex[:10]}"
            cancel_event = threading.Event()
            self._cancel_event = cancel_event
            self._retry_event = threading.Event()
            self._selection_event = None
            self._selection_payload = None
            self._active_job = {
                "id": job_id,
                "kind": kind,
                "summary": summary,
                "status": "running",
                "current_step": "",
                "message": "Starting...",
                "prompt": None,
                "bundle_id": None,
            }
            self._history[job_id] = []
            return job_id, cancel_event

    def _finish_job_record(self, job_id: str, bundle_id: str | None = None) -> None:
        with self._lock:
            if self._active_job and self._active_job["id"] == job_id:
                if bundle_id:
                    self._active_job["bundle_id"] = bundle_id

    def _resolve_modded_uid(self, savemgr: SaveMgrClient, configured_uid: str) -> str:
        users = savemgr.list_users()
        if not users:
            raise RuntimeError("No users found on modded PS5 via garlic-savemgr")
        if configured_uid:
            for u in users:
                if str(u.get("id", "")).lower() == configured_uid.lower():
                    return str(u["id"]).lower()
            raise RuntimeError(f"Configured modded user ID {configured_uid} not found on modded PS5")
        if len(users) == 1:
            uid = str(users[0]["id"]).lower()
            cfg = self.config_store.load()
            cfg.modded.user_id_hex = uid
            self.config_store.save(cfg)
            return uid
        raise RuntimeError(
            "Multiple users found on modded PS5; select your modded User ID in Settings first."
        )

    def _transform_and_verify(
        self,
        job_id: str,
        worker: LocalWorkerClient,
        containers: list[Path],
        out_dir: Path,
        src_title_id: str,
        dst_title_id: str,
        dst_account_hex: str,
        cancel_event: threading.Event,
    ) -> list[Path]:
        out_dir.mkdir(parents=True, exist_ok=True)
        converted: list[Path] = []
        same_region = src_title_id.upper() == dst_title_id.upper()

        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            for idx, src_file in enumerate(containers, 1):
                dst_file = out_dir / src_file.name
                self._emit(
                    job_id,
                    {
                        "type": "log",
                        "message": f"Transforming {src_file.name} ({idx}/{len(containers)})...",
                    },
                )
                if same_region:
                    worker.resign_container(
                        src_file,
                        dst_file,
                        dst_account_hex,
                        on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}),
                        cancel_event=cancel_event,
                    )
                else:
                    dec_zip = tmp_root / f"{idx}_dec.zip"
                    patched_zip = tmp_root / f"{idx}_patched.zip"
                    worker.decrypt_container(
                        src_file,
                        dec_zip,
                        on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}),
                        cancel_event=cancel_event,
                    )
                    reregion_decrypted_zip(dec_zip, patched_zip, src_title_id, dst_title_id)
                    worker.encrypt_zip(
                        patched_zip,
                        dst_file,
                        dst_account_hex,
                        on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}),
                        cancel_event=cancel_event,
                    )

                # Verify-before-touch: decrypt converted container and verify TITLE_ID + ACCOUNT_ID
                verify_zip = tmp_root / f"{idx}_verify.zip"
                worker.decrypt_container(
                    dst_file,
                    verify_zip,
                    cancel_event=cancel_event,
                )
                info = inspect_decrypted_zip_sfo(verify_zip)
                if info["title_id"].upper() != dst_title_id.upper():
                    raise RuntimeError(
                        f"Verification failed for {src_file.name}: TITLE_ID is {info['title_id']}, expected {dst_title_id}"
                    )
                if info["account_id_canonical"].lower() != dst_account_hex.lower():
                    raise RuntimeError(
                        f"Verification failed for {src_file.name}: ACCOUNT_ID is {info['account_id_canonical']}, expected {dst_account_hex}"
                    )
                converted.append(dst_file)

        return converted

    def _wait_for_stock_online(
        self,
        job_id: str,
        stock_ip: str,
        cancel_event: threading.Event,
    ) -> None:
        awake, state = self.stock_client.probe_stock_console(stock_ip)
        if awake:
            return
        last_state: str | None = None
        while not awake:
            if cancel_event.is_set():
                raise RuntimeError("Canceled while waiting for Stock PS5 to power on")
            if state != last_state:
                last_state = state
                detail = (
                    f"Stock PS5 ({stock_ip}) appears to be in Rest Mode. "
                    if state == "standby"
                    else f"Stock PS5 ({stock_ip}) is not reachable (powered off or asleep). "
                )
                self._emit(
                    job_id,
                    {
                        "type": "prompt",
                        "kind": "stock_power_on",
                        "state": state,
                        "message": (
                            f"{detail}Turn on your Stock PS5 and leave it on the home screen — "
                            "this transfer will resume automatically once it's online (or click Check Now / Cancel)."
                        ),
                    },
                )
            retry_evt = self._retry_event
            if retry_evt is not None:
                retry_evt.wait(timeout=self.stock_poll_interval)
                retry_evt.clear()
            else:
                cancel_event.wait(timeout=self.stock_poll_interval)
            if cancel_event.is_set():
                raise RuntimeError("Canceled while waiting for Stock PS5 to power on")
            awake, state = self.stock_client.probe_stock_console(stock_ip)

        self._emit(job_id, {"type": "prompt_clear"})
        self._emit(job_id, {"type": "log", "message": "Stock PS5 is online — continuing..."})

    def _import_converted_to_modded(
        self,
        job_id: str,
        savemgr: SaveMgrClient,
        modded_uid: str,
        modded_title_id: str,
        converted: list[Path],
        bundle_id: str,
    ) -> None:
        manifest = self.backup_manager.load_manifest(bundle_id)
        bdir = self.backup_manager.bundle_dir(bundle_id)
        try:
            incoming_names = {p.name for p in converted}
            for cfile in converted:
                savemgr.import_encrypted_save(modded_uid, cfile)
            existing_after = savemgr.list_user_ps5_saves(modded_uid, title_id=modded_title_id)
            stale_names = {
                str(e["save_name"])
                for e in existing_after
                if str(e["save_name"]) not in incoming_names
            }
            if stale_names:
                savemgr.delete_user_saves(modded_uid, modded_title_id, save_names=stale_names)
        except Exception as imp_exc:
            self._emit(
                job_id,
                {"type": "log", "message": f"Import failed ({imp_exc}); rolling back Modded PS5..."},
            )
            savemgr.unmount()
            savemgr.delete_user_saves(modded_uid, modded_title_id)
            if manifest.target_existed:
                for orig_file in sorted((bdir / "target").iterdir()):
                    if orig_file.is_file():
                        savemgr.import_encrypted_save(modded_uid, orig_file)
            raise RuntimeError(f"Import failed and rolled back cleanly: {imp_exc}") from imp_exc

    def _title_label_info(self, title_id: str) -> dict:
        if not self.titles_db:
            return {"name": title_id, "region": ""}
        row = self.titles_db.lookup(title_id)
        if not row:
            return {"name": title_id, "region": ""}
        return {"name": row.get("name") or title_id, "region": row.get("region") or ""}

    def _update_stock_config_from_download(self, cfg, res) -> object:
        changed = False
        if res.user_id_hex and res.user_id_hex != cfg.stock.user_id_hex:
            cfg.stock.user_id_hex = res.user_id_hex
            changed = True
        if res.firmware and res.firmware != cfg.stock.firmware:
            cfg.stock.firmware = res.firmware
            changed = True
        if (
            res.resolved_account_id_hex
            and res.resolved_account_id_hex.lower() != cfg.stock.account_id_hex.lower()
        ):
            cfg.stock.account_id_hex = res.resolved_account_id_hex.lower()
            changed = True
        if changed:
            self.config_store.save(cfg)
        return cfg

    def start_pair_stock(
        self,
        stock_ip: str = "",
        host_id: str = "",
        system_version: str = "",
    ) -> str:
        job_id, cancel_event = self._begin_job("pair_stock", "Pair Stock PS5 (No Account ID)")

        def _run() -> None:
            try:
                cfg = self.config_store.load()
                target_ip = stock_ip.strip() or cfg.stock.ip
                if not target_ip or not cfg.modded.ip:
                    raise RuntimeError("Configure both Stock PS5 IP and Modded PS5 IP in Settings first.")
                target_host_id = host_id.strip() or cfg.stock.host_id
                target_fw = system_version.strip() or cfg.stock.firmware
                if not target_host_id or not target_fw:
                    self._emit(job_id, {"type": "step", "step": "discover", "message": "Discovering Stock PS5 identity..."})
                    for c in self.stock_client.discover_consoles(timeout=2.5):
                        if str(c.get("host", "")).strip() == target_ip:
                            target_host_id = str(c.get("host_id", "")).strip()
                            target_fw = str(c.get("firmware", "")).strip()
                            break
                if not target_host_id or not target_fw:
                    raise RuntimeError("Could not discover Stock PS5 host ID/firmware; ensure Stock PS5 is awake and retry.")

                worker = self.local_worker_factory(
                    cfg.modded.ip, cfg.modded.loader_port, cfg.modded.ppr_port, cfg.modded.save_port
                )
                self._emit(job_id, {"type": "step", "step": "worker", "message": "Ensuring local worker on Modded PS5..."})
                worker.ensure_ready(on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}))

                ports_ok, ports_msg = self.stock_client.check_upload_ports_available()
                if not ports_ok:
                    raise RuntimeError(ports_msg)

                self._emit(
                    job_id,
                    {
                        "type": "prompt",
                        "kind": "stock_pair",
                        "message": (
                            f"On your Stock PS5: Settings → System → System Software → Data Transfer → Continue → "
                            f"select 'GarlicTransfer Pairing'. Your Mac will capture this console's pairing key without transferring any data."
                        ),
                    },
                )
                self._emit(job_id, {"type": "step", "step": "pair", "message": "Waiting for Stock PS5 pairing connection..."})
                self.stock_client.run_stock_pairing(
                    stock_ip=target_ip,
                    host_id=target_host_id,
                    system_version=target_fw,
                    oracle_host=cfg.modded.ip,
                    oracle_port=cfg.modded.ppr_port,
                    stock_profile_dir=self.stock_profile_dir,
                    on_event=lambda e: self._emit(job_id, e),
                    cancel_event=cancel_event,
                )
                self._emit(job_id, {"type": "prompt_clear"})

                cfg = self.config_store.load()
                cfg.stock.ip = target_ip
                cfg.stock.host_id = target_host_id
                cfg.stock.firmware = target_fw
                self.config_store.save(cfg)

                self._emit(job_id, {"type": "step", "step": "browse", "message": "Downloading Stock PS5 user list & metadata..."})
                self._wait_for_stock_online(job_id, target_ip, cancel_event)
                res = self.stock_client.run_stock_browse_or_download(
                    stock_ip=target_ip,
                    oracle_host=cfg.modded.ip,
                    oracle_port=cfg.modded.ppr_port,
                    stock_profile_dir=self.stock_profile_dir,
                    account_id_hex="",
                    host_id=target_host_id,
                    system_version=target_fw,
                    hardware_id=cfg.stock.hardware_id,
                    on_event=lambda e: self._emit(job_id, e),
                    cancel_event=cancel_event,
                )
                cfg = self.config_store.load()
                self._update_stock_config_from_download(cfg, res)
                self._emit(
                    job_id,
                    {
                        "type": "done",
                        "message": f"Stock PS5 paired and synced (user {res.user_id_hex or 'pick in Settings'}). Stock PS5 is rebooting.",
                    },
                )
            except Exception as exc:
                self._emit(job_id, {"type": "error", "message": str(exc)})

        threading.Thread(target=_run, daemon=True).start()
        return job_id

    def start_stock_browse_and_transfer(self) -> str:
        job_id, cancel_event = self._begin_job(
            "stock_to_modded", "Browse Stock PS5 & Transfer → Modded (1 Session)"
        )

        def _run() -> None:
            bundle_id: str | None = None
            chosen_info: dict = {}
            try:
                cfg = self.config_store.load()
                if not cfg.stock.ip or not cfg.modded.ip:
                    raise RuntimeError("Configure both Stock PS5 IP and Modded PS5 IP in Settings first.")
                if not cfg.stock.account_id_hex and not self.stock_client.has_pairing_prefix(self.stock_profile_dir):
                    raise RuntimeError("Set a Stock PSN Account ID or Pair Stock PS5 in Settings first.")

                savemgr = self.savemgr_factory(cfg.modded.ip, cfg.modded.savemgr_port)
                worker = self.local_worker_factory(
                    cfg.modded.ip, cfg.modded.loader_port, cfg.modded.ppr_port, cfg.modded.save_port
                )
                self._emit(job_id, {"type": "step", "step": "preflight", "message": "Checking Modded PS5 services..."})
                savemgr.check_health()
                modded_uid = self._resolve_modded_uid(savemgr, cfg.modded.user_id_hex)
                modded_saves = savemgr.list_user_ps5_saves(modded_uid)
                modded_by_tid: dict[str, dict] = {}
                for s in modded_saves:
                    tid = str(s.get("title_id", "")).upper()
                    if not tid:
                        continue
                    tinfo = self._title_label_info(tid)
                    modded_by_tid.setdefault(
                        tid,
                        {
                            "title_id": tid,
                            "name": s.get("title_name") or tinfo["name"],
                            "region": tinfo["region"],
                            "save_count": 0,
                        },
                    )
                    modded_by_tid[tid]["save_count"] += 1
                worker.ensure_ready(on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}))

                self._emit(job_id, {"type": "step", "step": "browse", "message": "Connecting to Stock PS5 to list games..."})
                self._wait_for_stock_online(job_id, cfg.stock.ip, cancel_event)

                sel_evt = threading.Event()
                with self._lock:
                    self._selection_event = sel_evt
                    self._selection_payload = None

                def _select_live(entries: list[dict], users: list[dict]) -> list[int] | None:
                    self._emit(job_id, {"type": "prompt_clear"})
                    want_uid = (cfg.stock.user_id_hex or "").strip().lower()
                    user_map = {str(u.get("id", "")).lower(): u.get("name") or u.get("id") for u in users}
                    enriched_saves = []
                    for e in entries:
                        if e.get("kind") != "save":
                            continue
                        owner = str(e.get("owner", "")).lower()
                        if want_uid and owner != want_uid:
                            continue
                        tid = str(e.get("title", "")).upper()
                        tinfo = self._title_label_info(tid)
                        sib_tids = [s["title_id"] for s in (self.titles_db.siblings(tid) if self.titles_db else [])]
                        suggested_modded = tid if tid in modded_by_tid else next(
                            (st for st in sib_tids if st in modded_by_tid), tid
                        )
                        enriched_saves.append(
                            {
                                "entry_id": int(e["id"]),
                                "title_id": tid,
                                "name": tinfo["name"],
                                "region": tinfo["region"],
                                "owner": owner,
                                "owner_name": user_map.get(owner, owner),
                                "size": int(e.get("size", 0)),
                                "suggested_modded_title_id": suggested_modded,
                                "siblings": self.titles_db.siblings(tid) if self.titles_db else [],
                            }
                        )
                    self._emit(
                        job_id,
                        {
                            "type": "stock_select",
                            "message": "Pick the Stock PS5 game to download and transfer to your Modded PS5 (this session stays open — no extra reboot needed).",
                            "saves": enriched_saves,
                            "modded_games": list(modded_by_tid.values()),
                            "users": users,
                        },
                    )
                    while not sel_evt.is_set():
                        if cancel_event.is_set():
                            return None
                        sel_evt.wait(timeout=0.25)
                    self._emit(job_id, {"type": "prompt_clear"})
                    if cancel_event.is_set():
                        return None
                    with self._lock:
                        payload = dict(self._selection_payload or {})
                    if not payload:
                        return None
                    chosen_info.update(payload)
                    return [int(payload["entry_id"])]

                dl = self.stock_client.run_stock_browse_or_download(
                    stock_ip=cfg.stock.ip,
                    oracle_host=cfg.modded.ip,
                    oracle_port=cfg.modded.ppr_port,
                    stock_profile_dir=self.stock_profile_dir,
                    account_id_hex=cfg.stock.account_id_hex,
                    target_title_id=None,
                    target_user_id_hex=cfg.stock.user_id_hex,
                    hardware_id=cfg.stock.hardware_id,
                    host_id=cfg.stock.host_id,
                    system_version=cfg.stock.firmware,
                    selection_provider=_select_live,
                    on_event=lambda e: self._emit(job_id, e),
                    cancel_event=cancel_event,
                )
                if not chosen_info or not dl.files:
                    raise RuntimeError("No Stock game selected or downloaded")

                stock_title_id = chosen_info["stock_title_id"]
                modded_title_id = chosen_info["modded_title_id"]
                cfg = self._update_stock_config_from_download(self.config_store.load(), dl)

                bundle = self.backup_manager.create_bundle(
                    direction="stock_to_modded",
                    src_title_id=stock_title_id,
                    dst_title_id=modded_title_id,
                    src_account_hex=cfg.stock.account_id_hex,
                    dst_account_hex=cfg.modded.account_id_hex,
                    target_console="modded",
                )
                bundle_id = bundle.id
                self._finish_job_record(job_id, bundle_id=bundle_id)
                bdir = self.backup_manager.bundle_dir(bundle_id)

                source_copies: list[Path] = []
                for p in dl.files:
                    dst = bdir / "source" / p.name
                    shutil.copyfile(p, dst)
                    source_copies.append(dst)
                self.backup_manager.record_files(bundle_id, "source", source_copies)

                self._emit(job_id, {"type": "step", "step": "backup_target", "message": f"Backing up Modded PS5 save ({modded_title_id})..."})
                target_files = savemgr.backup_user_title(modded_uid, modded_title_id, bdir / "target")
                self.backup_manager.record_files(bundle_id, "target", target_files)

                self._emit(job_id, {"type": "step", "step": "transform", "message": "Decrypting, re-regioning, encrypting, and verifying..."})
                converted = self._transform_and_verify(
                    job_id=job_id,
                    worker=worker,
                    containers=source_copies,
                    out_dir=bdir / "converted",
                    src_title_id=stock_title_id,
                    dst_title_id=modded_title_id,
                    dst_account_hex=cfg.modded.account_id_hex,
                    cancel_event=cancel_event,
                )

                self._emit(job_id, {"type": "step", "step": "import_target", "message": f"Importing {modded_title_id} onto Modded PS5..."})
                self._import_converted_to_modded(job_id, savemgr, modded_uid, modded_title_id, converted, bundle_id)

                self.backup_manager.mark_pending_confirmation(bundle_id)
                self._emit(
                    job_id,
                    {
                        "type": "done",
                        "bundle_id": bundle_id,
                        "message": f"Transfer complete ({stock_title_id} → {modded_title_id}, {len(converted)} file(s)). Test the game on Modded PS5, then Confirm Working or Revert.",
                    },
                )
            except Exception as exc:
                if bundle_id:
                    self.backup_manager.mark_failed(bundle_id, str(exc))
                self._emit(job_id, {"type": "error", "bundle_id": bundle_id, "message": str(exc)})
            finally:
                with self._lock:
                    self._selection_event = None
                    self._selection_payload = None

        threading.Thread(target=_run, daemon=True).start()
        return job_id

    def start_sync_stock_profile(self) -> str:
        job_id, cancel_event = self._begin_job("sync_stock", "Sync Stock PS5 Profile")

        def _run() -> None:
            try:
                cfg = self.config_store.load()
                if not cfg.stock.ip or not cfg.modded.ip:
                    raise RuntimeError("Configure both Stock PS5 IP and Modded PS5 IP in Settings first.")
                worker = self.local_worker_factory(
                    cfg.modded.ip, cfg.modded.loader_port, cfg.modded.ppr_port, cfg.modded.save_port
                )
                self._emit(job_id, {"type": "step", "step": "worker", "message": "Ensuring local worker on Modded PS5..."})
                worker.ensure_ready(on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}))

                self._emit(job_id, {"type": "step", "step": "browse", "message": "Browsing Stock PS5 metadata..."})
                self._wait_for_stock_online(job_id, cfg.stock.ip, cancel_event)
                res = self.stock_client.run_stock_browse_or_download(
                    stock_ip=cfg.stock.ip,
                    oracle_host=cfg.modded.ip,
                    oracle_port=cfg.modded.ppr_port,
                    stock_profile_dir=self.stock_profile_dir,
                    account_id_hex=cfg.stock.account_id_hex,
                    target_title_id=None,
                    target_user_id_hex=cfg.stock.user_id_hex,
                    hardware_id=cfg.stock.hardware_id,
                    host_id=cfg.stock.host_id,
                    system_version=cfg.stock.firmware,
                    on_event=lambda e: self._emit(job_id, e),
                    cancel_event=cancel_event,
                )
                cfg = self.config_store.load()
                if res.user_id_hex:
                    cfg.stock.user_id_hex = res.user_id_hex
                if res.firmware:
                    cfg.stock.firmware = res.firmware
                if (
                    res.resolved_account_id_hex
                    and res.resolved_account_id_hex.lower() != cfg.stock.account_id_hex.lower()
                ):
                    cfg.stock.account_id_hex = res.resolved_account_id_hex.lower()
                    self._emit(
                        job_id,
                        {"type": "log", "message": f"Updated Stock canonical Account ID to {cfg.stock.account_id_hex}"},
                    )
                self.config_store.save(cfg)
                self._emit(
                    job_id,
                    {
                        "type": "done",
                        "message": f"Stock PS5 profile synced (user {res.user_id_hex or 'unknown'}). Stock PS5 is rebooting.",
                    },
                )
            except Exception as exc:
                self._emit(job_id, {"type": "error", "message": str(exc)})

        threading.Thread(target=_run, daemon=True).start()
        return job_id

    def start_stock_to_modded(self, stock_title_id: str, modded_title_id: str) -> str:
        job_id, cancel_event = self._begin_job(
            "stock_to_modded", f"Stock ({stock_title_id}) → Modded ({modded_title_id})"
        )

        def _run() -> None:
            bundle_id: str | None = None
            try:
                cfg = self.config_store.load()
                if not cfg.stock.ip or not cfg.modded.ip:
                    raise RuntimeError("Configure both Stock PS5 IP and Modded PS5 IP in Settings first.")

                savemgr = self.savemgr_factory(cfg.modded.ip, cfg.modded.savemgr_port)
                worker = self.local_worker_factory(
                    cfg.modded.ip, cfg.modded.loader_port, cfg.modded.ppr_port, cfg.modded.save_port
                )

                self._emit(job_id, {"type": "step", "step": "preflight", "message": "Checking Modded PS5 services..."})
                savemgr.check_health()
                modded_uid = self._resolve_modded_uid(savemgr, cfg.modded.user_id_hex)
                worker.ensure_ready(on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}))

                bundle = self.backup_manager.create_bundle(
                    direction="stock_to_modded",
                    src_title_id=stock_title_id,
                    dst_title_id=modded_title_id,
                    src_account_hex=cfg.stock.account_id_hex,
                    dst_account_hex=cfg.modded.account_id_hex,
                    target_console="modded",
                )
                bundle_id = bundle.id
                self._finish_job_record(job_id, bundle_id=bundle_id)
                bdir = self.backup_manager.bundle_dir(bundle_id)

                self._emit(job_id, {"type": "step", "step": "backup_target", "message": f"Backing up Modded PS5 save ({modded_title_id})..."})
                target_files = savemgr.backup_user_title(modded_uid, modded_title_id, bdir / "target")
                self.backup_manager.record_files(bundle_id, "target", target_files)

                self._emit(job_id, {"type": "step", "step": "backup_source", "message": f"Downloading Stock PS5 save ({stock_title_id})..."})
                self._wait_for_stock_online(job_id, cfg.stock.ip, cancel_event)
                dl = self.stock_client.run_stock_browse_or_download(
                    stock_ip=cfg.stock.ip,
                    oracle_host=cfg.modded.ip,
                    oracle_port=cfg.modded.ppr_port,
                    stock_profile_dir=self.stock_profile_dir,
                    account_id_hex=cfg.stock.account_id_hex,
                    target_title_id=stock_title_id,
                    target_user_id_hex=cfg.stock.user_id_hex,
                    hardware_id=cfg.stock.hardware_id,
                    host_id=cfg.stock.host_id,
                    system_version=cfg.stock.firmware,
                    on_event=lambda e: self._emit(job_id, e),
                    cancel_event=cancel_event,
                )
                if not dl.found or not dl.files:
                    raise RuntimeError(f"No save found on Stock PS5 for {stock_title_id}")

                cfg = self._update_stock_config_from_download(self.config_store.load(), dl)

                source_copies: list[Path] = []
                for p in dl.files:
                    dst = bdir / "source" / p.name
                    shutil.copyfile(p, dst)
                    source_copies.append(dst)
                self.backup_manager.record_files(bundle_id, "source", source_copies)

                self._emit(job_id, {"type": "step", "step": "transform", "message": "Decrypting, re-regioning, encrypting, and verifying..."})
                converted = self._transform_and_verify(
                    job_id=job_id,
                    worker=worker,
                    containers=source_copies,
                    out_dir=bdir / "converted",
                    src_title_id=stock_title_id,
                    dst_title_id=modded_title_id,
                    dst_account_hex=cfg.modded.account_id_hex,
                    cancel_event=cancel_event,
                )

                self._emit(job_id, {"type": "step", "step": "import_target", "message": "Importing save onto Modded PS5..."})
                self._import_converted_to_modded(job_id, savemgr, modded_uid, modded_title_id, converted, bundle_id)

                self.backup_manager.mark_pending_confirmation(bundle_id)
                self._emit(
                    job_id,
                    {
                        "type": "done",
                        "bundle_id": bundle_id,
                        "message": f"Transfer complete ({len(converted)} file(s)). Test the game on your Modded PS5, then Confirm Working or Revert.",
                    },
                )
            except Exception as exc:
                if bundle_id:
                    self.backup_manager.mark_failed(bundle_id, str(exc))
                self._emit(job_id, {"type": "error", "bundle_id": bundle_id, "message": str(exc)})

        threading.Thread(target=_run, daemon=True).start()
        return job_id

    def _stock_upload_steps(
        self,
        title_id: str,
        display_name: str,
        target_existed: bool,
        is_revert: bool = False,
    ) -> list[str]:
        if target_existed:
            delete_prefix = (
                f"Delete the test save for {title_id} first"
                if is_revert
                else f"Delete the existing save for {title_id} first (already backed up locally)"
            )
            step1 = (
                f"{delete_prefix}: on your Stock PS5 (signed in as your target user), go to "
                "Settings → Saved Data and Game/App Settings → Saved Data (PS5) → "
                "Upload or Delete from Console Storage → Delete → select this game → Delete → OK."
            )
        else:
            step1 = f"No existing save on Stock PS5 for {title_id} — nothing to delete."
        return [
            step1,
            (
                "Open Data Transfer: Settings → System → System Software → Data Transfer → "
                f"Continue → select '{display_name}'. On the Select Data screen, check ONLY "
                "User Data (your saved data), UNCHECK Console Settings, then select Next → Start Transfer."
            ),
            (
                "Do NOT press the Stock PS5 power button if asked to press the source console's "
                "power button — your Mac sends it automatically after 1 second."
            ),
        ]

    def start_modded_to_stock(
        self,
        modded_title_id: str,
        stock_title_id: str,
        skip_stock_backup: bool = False,
    ) -> str:
        job_id, cancel_event = self._begin_job(
            "modded_to_stock", f"Modded ({modded_title_id}) → Stock ({stock_title_id})"
        )

        def _run() -> None:
            bundle_id: str | None = None
            staging_dir = self.staging_root / job_id
            try:
                cfg = self.config_store.load()
                if not cfg.stock.ip or not cfg.modded.ip:
                    raise RuntimeError("Configure both Stock PS5 IP and Modded PS5 IP in Settings first.")

                ports_ok, ports_msg = self.stock_client.check_upload_ports_available()
                if not ports_ok:
                    raise RuntimeError(ports_msg)

                inv = self.stock_client.read_stock_profile_inventory(self.stock_profile_dir)
                if skip_stock_backup:
                    if not inv["synced"]:
                        raise RuntimeError("Stock PS5 profile is not synced yet. Run a Stock backup transfer first or uncheck 'skip Stock backup'.")
                    stock_uid = cfg.stock.user_id_hex or self.stock_client.resolve_user_for_account(
                        self.stock_profile_dir, cfg.stock.account_id_hex
                    )
                    if not stock_uid:
                        raise RuntimeError("Could not resolve Stock PS5 User ID; sync Stock profile first.")
                    cached_has_save = any(
                        s["title_id"].upper() == stock_title_id.upper()
                        and s["owner"].lower() == stock_uid.lower()
                        for s in inv["saves"]
                    )
                    if cached_has_save:
                        raise RuntimeError(
                            f"Cached Stock PS5 metadata shows an existing save for {stock_title_id}; cannot skip Stock backup."
                        )
                else:
                    stock_uid = cfg.stock.user_id_hex or (
                        self.stock_client.resolve_user_for_account(
                            self.stock_profile_dir, cfg.stock.account_id_hex
                        )
                        if inv["synced"]
                        else ""
                    )

                savemgr = self.savemgr_factory(cfg.modded.ip, cfg.modded.savemgr_port)
                worker = self.local_worker_factory(
                    cfg.modded.ip, cfg.modded.loader_port, cfg.modded.ppr_port, cfg.modded.save_port
                )

                self._emit(job_id, {"type": "step", "step": "preflight", "message": "Checking Modded PS5 services..."})
                savemgr.check_health()
                modded_uid = self._resolve_modded_uid(savemgr, cfg.modded.user_id_hex)
                worker.ensure_ready(on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}))

                bundle = self.backup_manager.create_bundle(
                    direction="modded_to_stock",
                    src_title_id=modded_title_id,
                    dst_title_id=stock_title_id,
                    src_account_hex=cfg.modded.account_id_hex,
                    dst_account_hex=cfg.stock.account_id_hex,
                    target_console="stock",
                )
                bundle_id = bundle.id
                self._finish_job_record(job_id, bundle_id=bundle_id)
                bdir = self.backup_manager.bundle_dir(bundle_id)

                target_existed = False
                if skip_stock_backup:
                    self._emit(job_id, {"type": "step", "step": "backup_target", "message": "Skipped Stock backup (unplayed game confirmed)."})
                else:
                    self._emit(job_id, {"type": "step", "step": "backup_target", "message": f"Checking/backing up Stock PS5 save ({stock_title_id})..."})
                    self._wait_for_stock_online(job_id, cfg.stock.ip, cancel_event)
                    dl = self.stock_client.run_stock_browse_or_download(
                        stock_ip=cfg.stock.ip,
                        oracle_host=cfg.modded.ip,
                        oracle_port=cfg.modded.ppr_port,
                        stock_profile_dir=self.stock_profile_dir,
                        account_id_hex=cfg.stock.account_id_hex,
                        target_title_id=stock_title_id,
                        target_user_id_hex=stock_uid or "",
                        hardware_id=cfg.stock.hardware_id,
                        host_id=cfg.stock.host_id,
                        system_version=cfg.stock.firmware,
                        on_event=lambda e: self._emit(job_id, e),
                        cancel_event=cancel_event,
                    )
                    cfg = self._update_stock_config_from_download(self.config_store.load(), dl)
                    if dl.user_id_hex:
                        stock_uid = dl.user_id_hex
                    if not stock_uid:
                        stock_uid = self.stock_client.resolve_user_for_account(
                            self.stock_profile_dir, cfg.stock.account_id_hex
                        ) or ""
                    if not stock_uid:
                        raise RuntimeError("Could not determine Stock PS5 User ID after browsing Stock PS5.")
                    if dl.found and dl.files:
                        target_copies: list[Path] = []
                        for p in dl.files:
                            dst = bdir / "target" / p.name
                            shutil.copyfile(p, dst)
                            target_copies.append(dst)
                        self.backup_manager.record_files(bundle_id, "target", target_copies)
                        target_existed = True

                self._emit(job_id, {"type": "step", "step": "backup_source", "message": f"Backing up Modded PS5 save ({modded_title_id})..."})
                source_files = savemgr.backup_user_title(modded_uid, modded_title_id, bdir / "source")
                if not source_files:
                    raise RuntimeError(f"No save found on Modded PS5 for {modded_title_id} under user {modded_uid}")
                self.backup_manager.record_files(bundle_id, "source", source_files)

                self._emit(job_id, {"type": "step", "step": "transform", "message": "Decrypting, re-regioning, encrypting, and verifying..."})
                self._transform_and_verify(
                    job_id=job_id,
                    worker=worker,
                    containers=source_files,
                    out_dir=bdir / "converted",
                    src_title_id=modded_title_id,
                    dst_title_id=stock_title_id,
                    dst_account_hex=cfg.stock.account_id_hex,
                    cancel_event=cancel_event,
                )

                self._emit(job_id, {"type": "step", "step": "stage", "message": "Staging Stock PS5 upload metadata..."})
                out_db, out_manifest = self.stock_client.stage_external_upload(
                    staging_dir=staging_dir,
                    stock_profile_dir=self.stock_profile_dir,
                    user_id_hex=stock_uid,
                    title_id=stock_title_id,
                    containers_dir=bdir / "converted",
                )

                self._emit(job_id, {"type": "step", "step": "upload_target", "message": "Waiting for Stock PS5 Data Transfer..."})
                upload_steps = self._stock_upload_steps(
                    title_id=stock_title_id,
                    display_name=cfg.upload_display_name,
                    target_existed=target_existed,
                )
                self._emit(
                    job_id,
                    {
                        "type": "prompt",
                        "kind": "stock_upload",
                        "target_existed": target_existed,
                        "display_name": cfg.upload_display_name,
                        "steps": upload_steps,
                        "message": " ".join(upload_steps),
                    },
                )

                self.stock_client.run_stock_upload_server(
                    staging_dir=staging_dir,
                    metadata_db=out_db,
                    manifest_json=out_manifest,
                    oracle_host=cfg.modded.ip,
                    oracle_port=cfg.modded.ppr_port,
                    display_name=cfg.upload_display_name,
                    system_version=cfg.stock.firmware,
                    on_event=lambda e: self._emit(job_id, e),
                    cancel_event=cancel_event,
                )

                self.backup_manager.mark_pending_confirmation(bundle_id)
                self._emit(
                    job_id,
                    {
                        "type": "done",
                        "bundle_id": bundle_id,
                        "message": "Upload complete! Stock PS5 is rebooting. Launch the game to test, then Confirm Working or Revert.",
                    },
                )
            except Exception as exc:
                if bundle_id:
                    self.backup_manager.mark_failed(bundle_id, str(exc))
                self._emit(job_id, {"type": "error", "bundle_id": bundle_id, "message": str(exc)})
            finally:
                shutil.rmtree(staging_dir, ignore_errors=True)

        threading.Thread(target=_run, daemon=True).start()
        return job_id

    def start_revert_backup(self, bundle_id: str) -> str:
        manifest = self.backup_manager.load_manifest(bundle_id)
        job_id, cancel_event = self._begin_job(
            "revert", f"Revert {manifest.target_console.title()} ({manifest.dst_title_id})"
        )

        def _run() -> None:
            staging_dir = self.staging_root / job_id
            try:
                cfg = self.config_store.load()
                bdir = self.backup_manager.bundle_dir(bundle_id)
                target_dir = bdir / "target"

                if manifest.target_console == "modded":
                    savemgr = self.savemgr_factory(cfg.modded.ip, cfg.modded.savemgr_port)
                    self._emit(job_id, {"type": "step", "step": "preflight", "message": "Connecting to Modded PS5..."})
                    savemgr.check_health()
                    modded_uid = self._resolve_modded_uid(savemgr, cfg.modded.user_id_hex)

                    self._emit(job_id, {"type": "step", "step": "revert", "message": f"Restoring Modded PS5 ({manifest.dst_title_id})..."})
                    savemgr.unmount()
                    savemgr.delete_user_saves(modded_uid, manifest.dst_title_id)
                    if manifest.target_existed:
                        restored_files = sorted(p for p in target_dir.iterdir() if p.is_file())
                        if not restored_files:
                            raise RuntimeError("Backup target/ folder is empty; cannot restore")
                        for f in restored_files:
                            savemgr.import_encrypted_save(modded_uid, f)
                else:
                    if not manifest.target_existed:
                        raise RuntimeError("Nothing existed on Stock PS5 before transfer — delete the save on Stock PS5 manually.")
                    ports_ok, ports_msg = self.stock_client.check_upload_ports_available()
                    if not ports_ok:
                        raise RuntimeError(ports_msg)
                    stock_uid = cfg.stock.user_id_hex or self.stock_client.resolve_user_for_account(
                        self.stock_profile_dir, cfg.stock.account_id_hex
                    )
                    if not stock_uid:
                        raise RuntimeError("Stock PS5 User ID missing; sync Stock profile first.")

                    worker = self.local_worker_factory(
                        cfg.modded.ip, cfg.modded.loader_port, cfg.modded.ppr_port, cfg.modded.save_port
                    )
                    worker.ensure_ready(on_log=lambda m: self._emit(job_id, {"type": "log", "message": m}))

                    self._emit(job_id, {"type": "step", "step": "stage", "message": "Staging Stock backup for restore..."})
                    out_db, out_manifest = self.stock_client.stage_external_upload(
                        staging_dir=staging_dir,
                        stock_profile_dir=self.stock_profile_dir,
                        user_id_hex=stock_uid,
                        title_id=manifest.dst_title_id,
                        containers_dir=target_dir,
                    )
                    revert_steps = self._stock_upload_steps(
                        title_id=manifest.dst_title_id,
                        display_name=cfg.upload_display_name,
                        target_existed=True,
                        is_revert=True,
                    )
                    self._emit(
                        job_id,
                        {
                            "type": "prompt",
                            "kind": "stock_upload",
                            "target_existed": True,
                            "display_name": cfg.upload_display_name,
                            "steps": revert_steps,
                            "message": " ".join(revert_steps),
                        },
                    )
                    self.stock_client.run_stock_upload_server(
                        staging_dir=staging_dir,
                        metadata_db=out_db,
                        manifest_json=out_manifest,
                        oracle_host=cfg.modded.ip,
                        oracle_port=cfg.modded.ppr_port,
                        display_name=cfg.upload_display_name,
                        system_version=cfg.stock.firmware,
                        on_event=lambda e: self._emit(job_id, e),
                        cancel_event=cancel_event,
                    )

                self.backup_manager.mark_reverted(bundle_id)
                self._emit(
                    job_id,
                    {
                        "type": "done",
                        "bundle_id": bundle_id,
                        "message": f"Reverted {manifest.target_console.title()} PS5 back to pre-transfer backup.",
                    },
                )
            except Exception as exc:
                self._emit(job_id, {"type": "error", "bundle_id": bundle_id, "message": str(exc)})
            finally:
                shutil.rmtree(staging_dir, ignore_errors=True)

        threading.Thread(target=_run, daemon=True).start()
        return job_id
