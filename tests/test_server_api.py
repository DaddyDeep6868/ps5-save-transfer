from pathlib import Path

from fastapi.testclient import TestClient

from app.server import create_app


def test_server_endpoints_config_titles_backups_and_lock(tmp_path: Path) -> None:
    app = create_app(data_dir=tmp_path / "data")
    client = TestClient(app)

    res_home = client.get("/")
    assert res_home.status_code == 200
    assert "PS5 Save Transfer" in res_home.text

    res_cfg = client.get("/api/config")
    assert res_cfg.status_code == 200
    cfg = res_cfg.json()
    assert cfg["stock"]["account_id_hex"] == "5198e6c7ffcf1132"
    assert cfg["modded"]["account_id_hex"] == "2ce94b4d2e264c29"
    assert cfg["keep_last_confirmed"] == 1

    res_pair = client.post(
        "/api/game-pairs",
        json={"label": "Test", "stock_title_id": "PPSA01234", "modded_title_id": "PPSA05678"},
    )
    assert res_pair.status_code == 200
    pair_id = res_pair.json()["id"]
    assert client.delete(f"/api/game-pairs/{pair_id}").status_code == 200

    res_search = client.get("/api/titles/search?q=PPSA01547")
    assert res_search.status_code == 200
    assert any(r["title_id"] == "PPSA01547" for r in res_search.json()["results"])

    res_sibs = client.get("/api/titles/PPSA01547/siblings")
    assert res_sibs.status_code == 200
    assert any(s["title_id"] == "PPSA38500" for s in res_sibs.json()["siblings"])

    bak_mgr = app.state.backup_manager
    b = bak_mgr.create_bundle(
        "stock_to_modded", "PPSA01547", "PPSA38500", "5198e6c7ffcf1132", "2ce94b4d2e264c29", "modded"
    )
    bak_mgr.mark_pending_confirmation(b.id)
    assert len(client.get("/api/backups").json()["bundles"]) == 1
    assert client.post(f"/api/backups/{b.id}/confirm").status_code == 200
    assert client.delete(f"/api/backups/{b.id}").status_code == 200

    # Verify 409 lock behavior when a job is already marked running
    orch = app.state.orchestrator
    with orch._lock:
        orch._active_job = {
            "id": "job-busy",
            "kind": "transfer",
            "summary": "Busy",
            "status": "running",
            "current_step": "step1",
            "message": "working",
            "prompt": None,
            "bundle_id": None,
        }
    res_conflict = client.post(
        "/api/jobs/transfer",
        json={
            "direction": "stock_to_modded",
            "stock_title_id": "PPSA01547",
            "modded_title_id": "PPSA38500",
        },
    )
    assert res_conflict.status_code == 409


def test_modded_users_endpoint_lists_save_counts_and_titles(tmp_path: Path) -> None:
    app = create_app(data_dir=tmp_path / "data")
    client = TestClient(app)

    # Without IP configured
    res_empty = client.get("/api/modded/users")
    assert res_empty.status_code == 200
    assert res_empty.json()["reachable"] is False

    class _FakeSaveMgr:
        def list_users(self):
            return [
                {"id": "1111aaaa", "name": "Guest"},
                {"id": "2222bbbb", "name": "MainMod"},
                {"id": "3333cccc", "name": "Alt"},
            ]

        def list_saves(self):
            return [
                {"uid": "2222bbbb", "title_id": "PPSA38500", "type": "ps5", "backup": False, "usb": False},
                {"uid": "2222bbbb", "title_id": "PPSA38500", "type": "ps5", "backup": False, "usb": False},
                {"uid": "2222bbbb", "title_id": "PPSA38500", "type": "ps5", "backup": True, "usb": False},
                {"uid": "3333cccc", "title_id": "CUSA12345", "type": "ps4", "backup": False, "usb": False},
            ]

    app.state.savemgr_factory = lambda host, port: _FakeSaveMgr()
    res = client.get("/api/modded/users?ip=192.168.1.60&port=8082")
    assert res.status_code == 200
    data = res.json()
    assert data["reachable"] is True
    assert len(data["users"]) == 3
    by_id = {u["id"]: u for u in data["users"]}
    assert by_id["1111aaaa"]["ps5_save_count"] == 0
    assert by_id["2222bbbb"]["ps5_save_count"] == 2
    assert by_id["2222bbbb"]["title_ids"] == ["PPSA38500"]
    assert by_id["3333cccc"]["ps5_save_count"] == 0


def test_job_retry_endpoint(tmp_path: Path) -> None:
    app = create_app(data_dir=tmp_path / "data")
    client = TestClient(app)

    assert client.post("/api/jobs/nonexistent/retry").status_code == 404

    orch = app.state.orchestrator
    job_id, _ = orch._begin_job("transfer", "Waiting")
    assert client.post(f"/api/jobs/{job_id}/retry").status_code == 200
    assert orch._retry_event.is_set() is True


def test_games_overview_account_detect_and_startup_recovery(tmp_path: Path) -> None:
    import sqlite3
    from contextlib import closing
    from app.backup_manager import BackupManager
    from tests.conftest import build_synthetic_sfo

    data_dir = tmp_path / "data"
    bak_mgr = BackupManager(data_dir / "backups")
    stale = bak_mgr.create_bundle("modded_to_stock", "PPSA38500", "PPSA01547", "2ce94b4d2e264c29", "3211cfffc7e69851", "stock")
    (data_dir / "staging" / "job-leftover").mkdir(parents=True)
    (data_dir / "staging" / "job-leftover" / "temp.bin").write_bytes(b"123")

    app = create_app(data_dir=data_dir)
    assert bak_mgr.load_manifest(stale.id).status == "failed"
    assert not (data_dir / "staging" / "job-leftover").exists()

    client = TestClient(app)
    # Seed Stock metadata with PPSA01547 and Modded with PPSA38500 (cross-region sibling)
    import shutil
    from app.stock_client import VENDOR_GARLIC_ROOT
    meta_dir = data_dir / "stock_profile" / "Transfer-Metadata"
    meta_dir.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(VENDOR_GARLIC_ROOT / "poc" / "templates" / "single-save.db", meta_dir / "metadata.db")
    with closing(sqlite3.connect(meta_dir / "metadata.db")) as conn, conn:
        conn.execute("UPDATE user_info_tbl SET user_id = ?, account_id = ?, user_name = ?", (int("1e4fdf1a", 16), int("3211cfffc7e69851", 16), "L44TXF"))
        conn.execute("DELETE FROM dir_entry_info_tbl")
        conn.execute("INSERT INTO dir_entry_info_tbl VALUES (100, '/user/home/1e4fdf1a/savedata_prospero/PPSA01547/', 1, 3, 0, '', '', 1024, 1024, 1024, 0)")

    cfg = app.state.config_store.load()
    cfg.modded.ip = "192.168.1.50"
    cfg.modded.user_id_hex = "19acb988"
    cfg.stock.user_id_hex = "1e4fdf1a"
    app.state.config_store.save(cfg)

    class _FakeSaveMgr:
        def list_users(self):
            return [{"id": "19acb988", "name": "ModMain", "account_id": "2ce94b4d2e264c29"}]

        def list_saves(self):
            return [{"uid": "19acb988", "title_id": "PPSA38500", "title_name": "GTA6", "type": "ps5", "backup": False, "usb": False}]

        def list_user_ps5_saves(self, uid):
            return self.list_saves()

        def get_current_account(self):
            return None

    app.state.savemgr_factory = lambda host, port: _FakeSaveMgr()
    games_res = client.get("/api/games")
    assert games_res.status_code == 200
    gdata = games_res.json()
    assert gdata["stock_synced"] is True
    assert [g["title_id"] for g in gdata["stock_games"]] == ["PPSA01547"]
    assert [g["title_id"] for g in gdata["modded_games"]] == ["PPSA38500"]
    assert any(
        m["stock_title_id"] == "PPSA01547" and m["modded_title_id"] == "PPSA38500" and m["match_type"] == "cross_region"
        for m in gdata["auto_matches"]
    )

    # Account ID detection via SFO bytes and USB path
    sfo = build_synthetic_sfo("PPSA01547", "3211cfffc7e69851")
    det_sfo = client.post("/api/detect-account-id/sfo", content=sfo)
    assert det_sfo.status_code == 200
    assert det_sfo.json()["accounts"][0]["account_id_hex"] == "3211cfffc7e69851"

    usb_dir = tmp_path / "usb_scan" / "PS4" / "SAVEDATA" / "deadbeef01020304"
    usb_dir.mkdir(parents=True)
    det_path = client.post("/api/detect-account-id/path", json={"path": str(tmp_path / "usb_scan")})
    assert det_path.status_code == 200
    assert det_path.json()["accounts"][0]["account_id_hex"] == "deadbeef01020304"

    # Unified ELF download endpoint
    fake_elf = tmp_path / "fake.elf"
    fake_elf.write_bytes(b"\x7fELF" + b"\x00" * 16)
    app.state.unified_elf_path = fake_elf
    elf_res = client.get("/api/payload/ps5-save-transfer.elf")
    assert elf_res.status_code == 200
    assert elf_res.content.startswith(b"\x7fELF")

    feed_res = client.get("/payloads.json")
    assert feed_res.status_code == 200
    feed = feed_res.json()
    assert feed["payloads"][0]["id"] == "ps5-save-transfer"
    assert len(feed["payloads"][0]["checksum"]) == 64
    assert feed["payloads"][0]["url"].endswith("/api/payload/ps5-save-transfer.elf")
