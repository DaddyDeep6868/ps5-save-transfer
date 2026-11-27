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
