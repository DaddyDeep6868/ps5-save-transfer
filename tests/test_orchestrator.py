import shutil
import sqlite3
import time
from contextlib import closing
from pathlib import Path
from zipfile import ZipFile

from app.backup_manager import BackupManager
from app.config_store import ConfigStore
from app.orchestrator import JobConflictError, TransferOrchestrator
from app.reregion import parse_sfo
from app.stock_client import VENDOR_GARLIC_ROOT, StockClient, StockDownloadResult
from tests.conftest import build_synthetic_sfo, make_decrypted_zip_bytes


def _wait_job(orch: TransferOrchestrator, job_id: str, timeout: float = 5.0) -> list[dict]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        hist = orch.get_job_history(job_id)
        if any(e["type"] in ("done", "error") for e in hist):
            return hist
        time.sleep(0.02)
    raise AssertionError(f"Job {job_id} did not finish in time: {orch.get_job_history(job_id)}")


class _FakeWorker:
    def __init__(self, target_aid_map: dict[str, str] | None = None) -> None:
        self.calls: list[tuple] = []
        self.containers: dict[bytes, tuple[str, str]] = {}

    def ensure_ready(self, on_log=None) -> None:
        self.calls.append(("ensure_ready",))

    def decrypt_container(self, encrypted_file: Path, out_zip: Path, on_log=None, cancel_event=None) -> Path:
        self.calls.append(("decrypt", encrypted_file.name))
        data = encrypted_file.read_bytes()
        if data.startswith(b"ENC|"):
            _, tid, aid, payload = data.split(b"|", 3)
            sfo = build_synthetic_sfo(tid.decode(), aid.decode())
            out_zip.write_bytes(make_decrypted_zip_bytes(sfo, {"chives.json": b"{}", "save.dat": payload}))
            return out_zip
        raise AssertionError(f"Unexpected container bytes in fake decrypt: {data!r}")

    def encrypt_zip(self, decrypted_zip: Path, out_container: Path, target_account_id_hex: str, on_log=None, cancel_event=None) -> Path:
        self.calls.append(("encrypt", out_container.name, target_account_id_hex))
        with ZipFile(decrypted_zip, "r") as zf:
            sfo = parse_sfo(zf.read("sce_sys/param.sfo"))
            payload = zf.read("save.dat")
        out_container.write_bytes(f"ENC|{sfo.title_id}|{target_account_id_hex}|".encode() + payload)
        return out_container

    def resign_container(self, encrypted_file: Path, out_container: Path, target_account_id_hex: str, on_log=None, cancel_event=None) -> Path:
        self.calls.append(("resign", encrypted_file.name, target_account_id_hex))
        _, tid, _, payload = encrypted_file.read_bytes().split(b"|", 3)
        out_container.write_bytes(f"ENC|{tid.decode()}|{target_account_id_hex}|".encode() + payload)
        return out_container


class _FakeSaveMgr:
    def __init__(self, initial_saves: dict[tuple[str, str], dict[str, bytes]] | None = None, fail_import_on: int | None = None) -> None:
        self.saves = initial_saves or {}
        self.fail_import_on = fail_import_on
        self.import_count = 0
        self.unmounted = 0

    def check_health(self) -> dict:
        return {"reachable": True, "users": [{"id": "aaaaaaaa", "name": "Mod"}]}

    def list_users(self) -> list[dict]:
        return [{"id": "aaaaaaaa", "name": "Mod"}]

    def list_user_ps5_saves(self, uid: str, title_id: str | None = None) -> list[dict]:
        out = []
        for (u, tid), slots in self.saves.items():
            if u == uid and (title_id is None or tid == title_id):
                for idx, name in enumerate(slots.keys()):
                    out.append({"idx": idx, "uid": u, "title_id": tid, "save_name": name, "type": "ps5", "backup": False, "usb": False})
        return out

    def backup_user_title(self, uid: str, title_id: str, dest_dir: Path) -> list[Path]:
        dest_dir.mkdir(parents=True, exist_ok=True)
        files = []
        for name, content in self.saves.get((uid, title_id), {}).items():
            p = dest_dir / name
            p.write_bytes(content)
            files.append(p)
        return files

    def import_encrypted_save(self, uid: str, container_path: Path) -> dict:
        self.import_count += 1
        if self.fail_import_on is not None and self.import_count == self.fail_import_on:
            raise RuntimeError("Injected import failure")
        data = container_path.read_bytes()
        _, tid, _, _ = data.split(b"|", 3)
        self.saves.setdefault((uid, tid.decode()), {})[container_path.name] = data
        return {"ok": True}

    def delete_user_saves(self, uid: str, title_id: str, save_names: set[str] | None = None) -> int:
        slots = self.saves.get((uid, title_id), {})
        if save_names is None:
            n = len(slots)
            self.saves[(uid, title_id)] = {}
            return n
        n = 0
        for name in list(slots.keys()):
            if name in save_names:
                del slots[name]
                n += 1
        return n

    def unmount(self) -> None:
        self.unmounted += 1


class _FakeStockClient(StockClient):
    def __init__(self, stock_saves: dict[str, dict[str, bytes]], profile_dir: Path, probe_sequence: list[tuple[bool, str]] | None = None) -> None:
        super().__init__()
        self.stock_saves = stock_saves
        self.profile_dir = profile_dir
        self.browse_calls = 0
        self.upload_calls: list[dict] = []
        self.probe_sequence = list(probe_sequence) if probe_sequence else []

    def probe_stock_console(self, stock_ip: str, timeout: float = 2.0, port: int = 1006) -> tuple[bool, str]:
        if self.probe_sequence:
            if len(self.probe_sequence) > 1:
                return self.probe_sequence.pop(0)
            return self.probe_sequence[0]
        return True, "awake"

    def check_upload_ports_available(self, cmd_port=1004, data_port=1005, disc_port=1006):
        return True, "OK"

    def run_stock_browse_or_download(self, stock_ip, oracle_host, oracle_port, stock_profile_dir, account_id_hex, target_title_id=None, target_user_id_hex="", hardware_id=0, host_id="", system_version="", selection_provider=None, on_event=None, cancel_event=None):
        self.browse_calls += 1
        entries = [
            {"id": 100, "kind": "save", "title": tid, "owner": "18c60ea2", "size": 123}
            for tid in self.stock_saves
        ]
        users = [{"id": "18c60ea2", "name": "StockMain"}]
        selected_tid = target_title_id
        if selection_provider is not None:
            chosen = selection_provider(entries, users)
            if chosen:
                idx = chosen[0] - 100
                selected_tid = list(self.stock_saves.keys())[idx]
        if selected_tid and selected_tid in self.stock_saves:
            out_dir = Path(stock_profile_dir) / "Saves" / "18c60ea2" / selected_tid
            out_dir.mkdir(parents=True, exist_ok=True)
            files = []
            for name, content in self.stock_saves[selected_tid].items():
                p = out_dir / name
                p.write_bytes(content)
                files.append(p)
            return StockDownloadResult(found=True, user_id_hex="18c60ea2", firmware="14230000", files=files, rebooting=True)
        return StockDownloadResult(found=False, user_id_hex="18c60ea2", firmware="14230000", files=[], rebooting=True)

    def run_stock_upload_server(self, staging_dir, metadata_db, manifest_json, oracle_host, oracle_port, display_name="PS5SaveTransfer", system_version="", on_event=None, cancel_event=None, timeout=1800.0):
        assets_files = sorted((Path(staging_dir) / "assets" / str(0x10000)).iterdir())
        uploaded = {p.name: p.read_bytes() for p in assets_files if p.name != "manifest.json"}
        self.upload_calls.append({"files": uploaded})
        return True


def _setup_env(tmp_path: Path, stock_saves: dict, modded_saves: dict, fail_import_on: int | None = None, seed_stock_profile_titles: list[str] | None = None):
    cfg_store = ConfigStore(tmp_path / "config.json")
    cfg = cfg_store.load()
    cfg.stock.ip = "192.168.1.50"
    cfg.stock.user_id_hex = "18c60ea2"
    cfg.modded.ip = "192.168.1.60"
    cfg.modded.user_id_hex = "aaaaaaaa"
    cfg_store.save(cfg)

    profile = tmp_path / "stock_profile"
    meta_dir = profile / "Transfer-Metadata"
    meta_dir.mkdir(parents=True)
    shutil.copyfile(VENDOR_GARLIC_ROOT / "poc" / "templates" / "single-save.db", meta_dir / "metadata.db")
    with closing(sqlite3.connect(meta_dir / "metadata.db")) as conn, conn:
        conn.execute("UPDATE user_info_tbl SET user_id = ?, account_id = ?", (int("18c60ea2", 16), int("5198e6c7ffcf1132", 16)))
        conn.execute("DELETE FROM dir_entry_info_tbl")
        for idx, tid in enumerate(seed_stock_profile_titles or [], 1):
            conn.execute(
                "INSERT INTO dir_entry_info_tbl VALUES (?, ?, 1, 3, 0, '', '', 100, 100, 100, 0)",
                (idx, f"/user/home/18c60ea2/savedata_prospero/{tid}/"),
            )

    bak_mgr = BackupManager(tmp_path / "backups")
    worker = _FakeWorker()
    savemgr = _FakeSaveMgr(modded_saves, fail_import_on=fail_import_on)
    stock = _FakeStockClient(stock_saves, profile)
    orch = TransferOrchestrator(
        config_store=cfg_store,
        backup_manager=bak_mgr,
        stock_client=stock,
        local_worker_factory=lambda *a: worker,
        savemgr_factory=lambda *a: savemgr,
        stock_profile_dir=profile,
        staging_root=tmp_path / "staging",
    )
    return orch, bak_mgr, worker, savemgr, stock


def test_stock_to_modded_cross_region_mirrors_slots_and_cleans_converted(tmp_path: Path) -> None:
    orch, bak_mgr, worker, savemgr, _ = _setup_env(
        tmp_path,
        stock_saves={"PPSA01547": {"sdimg_MAIN": b"ENC|PPSA01547|5198e6c7ffcf1132|NEW_DATA"}},
        modded_saves={
            ("aaaaaaaa", "PPSA38500"): {
                "sdimg_MAIN": b"ENC|PPSA38500|2ce94b4d2e264c29|OLD_DATA",
                "sdimg_EXTRA": b"ENC|PPSA38500|2ce94b4d2e264c29|STALE",
            }
        },
    )
    job_id = orch.start_stock_to_modded("PPSA01547", "PPSA38500")
    hist = _wait_job(orch, job_id)
    assert hist[-1]["type"] == "done"

    # Full title mirror removed sdimg_EXTRA and replaced sdimg_MAIN
    slots = savemgr.saves[("aaaaaaaa", "PPSA38500")]
    assert list(slots.keys()) == ["sdimg_MAIN"]
    assert slots["sdimg_MAIN"] == b"ENC|PPSA38500|2ce94b4d2e264c29|NEW_DATA"

    # Verify-before-touch decrypted once after encrypt
    assert [c[0] for c in worker.calls] == ["ensure_ready", "decrypt", "encrypt", "decrypt"]

    # Converted cleaned; pending_confirmation keeps source + target
    bundle_id = hist[-1]["bundle_id"]
    m = bak_mgr.load_manifest(bundle_id)
    assert m.status == "pending_confirmation"
    assert m.target_existed is True
    assert not (bak_mgr.bundle_dir(bundle_id) / "converted").exists()


def test_stock_to_modded_same_region_uses_resign_fast_path(tmp_path: Path) -> None:
    orch, _, worker, savemgr, _ = _setup_env(
        tmp_path,
        stock_saves={"PPSA01547": {"sdimg_MAIN": b"ENC|PPSA01547|5198e6c7ffcf1132|DATA"}},
        modded_saves={},
    )
    job_id = orch.start_stock_to_modded("PPSA01547", "PPSA01547")
    hist = _wait_job(orch, job_id)
    assert hist[-1]["type"] == "done"
    assert [c[0] for c in worker.calls] == ["ensure_ready", "resign", "decrypt"]
    assert savemgr.saves[("aaaaaaaa", "PPSA01547")]["sdimg_MAIN"] == b"ENC|PPSA01547|2ce94b4d2e264c29|DATA"


def test_stock_to_modded_auto_rollback_on_import_failure(tmp_path: Path) -> None:
    orch, bak_mgr, _, savemgr, _ = _setup_env(
        tmp_path,
        stock_saves={
            "PPSA01547": {
                "sdimg_A": b"ENC|PPSA01547|5198e6c7ffcf1132|A_NEW",
                "sdimg_B": b"ENC|PPSA01547|5198e6c7ffcf1132|B_NEW",
            }
        },
        modded_saves={
            ("aaaaaaaa", "PPSA38500"): {
                "sdimg_OLD": b"ENC|PPSA38500|2ce94b4d2e264c29|ORIG",
            }
        },
        fail_import_on=2,  # fail on second imported file!
    )
    job_id = orch.start_stock_to_modded("PPSA01547", "PPSA38500")
    hist = _wait_job(orch, job_id)
    assert hist[-1]["type"] == "error"
    assert "rolled back cleanly" in hist[-1]["message"]
    assert savemgr.saves[("aaaaaaaa", "PPSA38500")] == {
        "sdimg_OLD": b"ENC|PPSA38500|2ce94b4d2e264c29|ORIG"
    }
    assert bak_mgr.load_manifest(hist[-1]["bundle_id"]).status == "failed"


def test_modded_to_stock_unplayed_skip_guard_and_revert(tmp_path: Path) -> None:
    orch, bak_mgr, _, _, stock = _setup_env(
        tmp_path,
        stock_saves={"PPSA01547": {"sdimg_OLD": b"ENC|PPSA01547|5198e6c7ffcf1132|STOCK_ORIG"}},
        modded_saves={("aaaaaaaa", "PPSA38500"): {"sdimg_MAIN": b"ENC|PPSA38500|2ce94b4d2e264c29|MOD_DATA"}},
        seed_stock_profile_titles=["PPSA01547"],
    )
    # Refuse skip_stock_backup when cached metadata shows PPSA01547 exists
    j_bad = orch.start_modded_to_stock("PPSA38500", "PPSA01547", skip_stock_backup=True)
    h_bad = _wait_job(orch, j_bad)
    assert h_bad[-1]["type"] == "error"
    assert "cannot skip Stock backup" in h_bad[-1]["message"]

    # Allow skip_stock_backup for truly unplayed title (PPSA77777)
    j_unplayed = orch.start_modded_to_stock("PPSA38500", "PPSA77777", skip_stock_backup=True)
    h_unplayed = _wait_job(orch, j_unplayed)
    assert h_unplayed[-1]["type"] == "done"
    assert stock.browse_calls == 0
    assert stock.upload_calls[-1]["files"] == {"sdimg_MAIN": b"ENC|PPSA77777|5198e6c7ffcf1132|MOD_DATA"}

    # Full Modded -> Stock with Stock backup + Revert Stock
    j_full = orch.start_modded_to_stock("PPSA38500", "PPSA01547", skip_stock_backup=False)
    h_full = _wait_job(orch, j_full)
    assert h_full[-1]["type"] == "done"
    assert stock.browse_calls == 1
    assert stock.upload_calls[-1]["files"] == {"sdimg_MAIN": b"ENC|PPSA01547|5198e6c7ffcf1132|MOD_DATA"}
    upload_prompts = [e for e in h_full if e.get("type") == "prompt" and e.get("kind") == "stock_upload"]
    assert len(upload_prompts) == 1
    assert any("Upload or Delete from Console Storage" in s for s in upload_prompts[0]["steps"])
    assert any("UNCHECK Console Settings" in s for s in upload_prompts[0]["steps"])

    bundle_id = h_full[-1]["bundle_id"]
    j_rev = orch.start_revert_backup(bundle_id)
    h_rev = _wait_job(orch, j_rev)
    assert h_rev[-1]["type"] == "done"
    assert stock.upload_calls[-1]["files"] == {"sdimg_OLD": b"ENC|PPSA01547|5198e6c7ffcf1132|STOCK_ORIG"}
    assert bak_mgr.load_manifest(bundle_id).status == "reverted"


def test_stock_to_modded_unplayed_rollback_and_revert_modded(tmp_path: Path) -> None:
    # Unplayed on Modded, fail on 2nd container -> deletes newly created partial slot
    orch, bak_mgr, _, savemgr, _ = _setup_env(
        tmp_path,
        stock_saves={
            "PPSA01547": {
                "sdimg_A": b"ENC|PPSA01547|5198e6c7ffcf1132|A",
                "sdimg_B": b"ENC|PPSA01547|5198e6c7ffcf1132|B",
            }
        },
        modded_saves={},
        fail_import_on=2,
    )
    j1 = orch.start_stock_to_modded("PPSA01547", "PPSA38500")
    h1 = _wait_job(orch, j1)
    assert h1[-1]["type"] == "error"
    assert savemgr.saves.get(("aaaaaaaa", "PPSA38500"), {}) == {}

    # Succeeding Stock -> Modded then Revert Modded restores original save
    savemgr.fail_import_on = None
    savemgr.saves[("aaaaaaaa", "PPSA38500")] = {
        "sdimg_ORIG": b"ENC|PPSA38500|2ce94b4d2e264c29|ORIG"
    }
    j2 = orch.start_stock_to_modded("PPSA01547", "PPSA38500")
    h2 = _wait_job(orch, j2)
    assert h2[-1]["type"] == "done"
    bundle_id = h2[-1]["bundle_id"]
    assert set(savemgr.saves[("aaaaaaaa", "PPSA38500")].keys()) == {"sdimg_A", "sdimg_B"}

    j_rev = orch.start_revert_backup(bundle_id)
    h_rev = _wait_job(orch, j_rev)
    assert h_rev[-1]["type"] == "done"
    assert savemgr.saves[("aaaaaaaa", "PPSA38500")] == {
        "sdimg_ORIG": b"ENC|PPSA38500|2ce94b4d2e264c29|ORIG"
    }
    assert bak_mgr.load_manifest(bundle_id).status == "reverted"


def test_stock_to_modded_waits_for_stock_power_on_and_supports_cancel(tmp_path: Path) -> None:
    orch, bak_mgr, _, savemgr, stock = _setup_env(
        tmp_path,
        stock_saves={"PPSA01547": {"sdimg_MAIN": b"ENC|PPSA01547|5198e6c7ffcf1132|DATA"}},
        modded_saves={("aaaaaaaa", "PPSA38500"): {"sdimg_OLD": b"ENC|PPSA38500|2ce94b4d2e264c29|OLD"}},
    )
    orch.stock_poll_interval = 0.02
    stock.probe_sequence = [(False, "offline"), (False, "standby"), (True, "awake")]

    j_ok = orch.start_stock_to_modded("PPSA01547", "PPSA38500")
    hist = _wait_job(orch, j_ok)
    assert hist[-1]["type"] == "done"
    prompts = [e for e in hist if e.get("type") == "prompt" and e.get("kind") == "stock_power_on"]
    assert [p["state"] for p in prompts] == ["offline", "standby"]
    assert any(e.get("type") == "prompt_clear" for e in hist)
    assert savemgr.saves[("aaaaaaaa", "PPSA38500")]["sdimg_MAIN"] == b"ENC|PPSA38500|2ce94b4d2e264c29|DATA"

    # Now test Cancel while waiting for Stock PS5 to power on (after Modded backup already completed)
    stock.probe_sequence = [(False, "offline")]
    j_cancel = orch.start_stock_to_modded("PPSA01547", "PPSA38500")
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        if any(e.get("kind") == "stock_power_on" for e in orch.get_job_history(j_cancel)):
            break
        time.sleep(0.01)
    assert orch.cancel_job(j_cancel) is True
    h_cancel = _wait_job(orch, j_cancel)
    assert h_cancel[-1]["type"] == "error"
    assert "Canceled" in h_cancel[-1]["message"]
    assert bak_mgr.load_manifest(h_cancel[-1]["bundle_id"]).status == "failed"


def test_single_pass_stock_browse_and_transfer_plus_unsynced_modded_to_stock(tmp_path: Path) -> None:
    orch, bak_mgr, _, savemgr, stock = _setup_env(
        tmp_path,
        stock_saves={"PPSA01547": {"sdimg_MAIN": b"ENC|PPSA01547|5198e6c7ffcf1132|FROM_STOCK"}},
        modded_saves={("aaaaaaaa", "PPSA38500"): {"sdimg_MAIN": b"ENC|PPSA38500|2ce94b4d2e264c29|FROM_MOD"}},
    )
    # Remove Stock metadata.db and user_id_hex to prove neither workflow requires pre-sync!
    (orch.stock_profile_dir / "Transfer-Metadata" / "metadata.db").unlink()
    cfg = orch.config_store.load()
    cfg.stock.user_id_hex = ""
    orch.config_store.save(cfg)

    # 1) Single-pass interactive Stock -> Modded
    j_live = orch.start_stock_browse_and_transfer()
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        if any(e.get("type") == "stock_select" for e in orch.get_job_history(j_live)):
            break
        time.sleep(0.01)
    assert orch.submit_stock_selection(j_live, "PPSA01547", "PPSA38500", 100) is True
    h_live = _wait_job(orch, j_live)
    assert h_live[-1]["type"] == "done"
    assert savemgr.saves[("aaaaaaaa", "PPSA38500")]["sdimg_MAIN"] == b"ENC|PPSA38500|2ce94b4d2e264c29|FROM_STOCK"

    # Restore dummy metadata.db for stage_external_upload after browse
    shutil.copyfile(VENDOR_GARLIC_ROOT / "poc" / "templates" / "single-save.db", orch.stock_profile_dir / "Transfer-Metadata" / "metadata.db")

    # 2) Modded -> Stock works when skip_stock_backup=False even if stock.user_id_hex was empty
    cfg2 = orch.config_store.load()
    cfg2.stock.user_id_hex = ""
    orch.config_store.save(cfg2)
    j_m2s = orch.start_modded_to_stock("PPSA38500", "PPSA01547", skip_stock_backup=False)
    h_m2s = _wait_job(orch, j_m2s)
    assert h_m2s[-1]["type"] == "done"
    assert bak_mgr.load_manifest(h_m2s[-1]["bundle_id"]).target_existed is True

