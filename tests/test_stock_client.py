import json
import shutil
import socket
import sqlite3
import sys
import threading
from contextlib import closing
from pathlib import Path

from app.stock_client import VENDOR_GARLIC_ROOT, StockClient


def test_check_upload_ports_available_and_conflict() -> None:
    client = StockClient()
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind(("0.0.0.0", 0))
    busy_port = sock.getsockname()[1]

    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("0.0.0.0", 0))
    free_a = probe.getsockname()[1]
    probe.close()

    probe2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe2.bind(("0.0.0.0", 0))
    free_b = probe2.getsockname()[1]
    probe2.close()

    try:
        ok, msg = client.check_upload_ports_available(cmd_port=free_a, data_port=free_b, disc_port=free_a)
        assert ok is True, msg

        ok_busy, msg_busy = client.check_upload_ports_available(cmd_port=busy_port, data_port=free_b, disc_port=free_a)
        assert ok_busy is False
        assert str(busy_port) in msg_busy
    finally:
        sock.close()


def test_stage_external_upload_and_inventory(tmp_path: Path) -> None:
    client = StockClient()
    profile = tmp_path / "stock_profile"
    meta_dir = profile / "Transfer-Metadata"
    meta_dir.mkdir(parents=True)
    template = VENDOR_GARLIC_ROOT / "poc" / "templates" / "single-save.db"
    meta_db = meta_dir / "metadata.db"
    shutil.copyfile(template, meta_db)

    stock_aid = int("5198e6c7ffcf1132", 16)
    with closing(sqlite3.connect(meta_db)) as conn, conn:
        conn.execute(
            "UPDATE user_info_tbl SET user_id = ?, account_id = ?, user_name = ?",
            (int("18c60ea2", 16), stock_aid, "StockMain"),
        )
        conn.execute("DELETE FROM dir_entry_info_tbl")
        conn.execute(
            "INSERT INTO dir_entry_info_tbl VALUES (10, '/user/home/18c60ea2/savedata_prospero/PPSA99999/', 1, 3, 0, '', '', 100, 100, 100, 0)"
        )

    inv = client.read_stock_profile_inventory(profile)
    assert inv["synced"] is True
    assert inv["users"][0]["id"] == "18c60ea2"
    assert inv["users"][0]["account_id_hex"] == "5198e6c7ffcf1132"
    assert client.resolve_user_for_account(profile, "5198e6c7ffcf1132") == "18c60ea2"

    # Stage an unplayed title (PPSA01547) with 2 save containers
    containers = tmp_path / "converted"
    containers.mkdir()
    (containers / "sdimg_MAIN").write_bytes(b"ENC_MAIN")
    (containers / "sdimg_SYS").write_bytes(b"ENC_SYS")

    staging = tmp_path / "staging"
    out_db, out_manifest = client.stage_external_upload(
        staging, profile, "18c60ea2", "PPSA01547", containers
    )
    assert out_db.is_file()
    assert out_manifest.is_file()
    manifest = json.loads(out_manifest.read_text())
    files = manifest[str(0x10000)]["files"]
    assert [f["file"] for f in files] == ["sdimg_MAIN", "sdimg_SYS"]


def test_run_stock_browse_or_download_with_mock_subprocess(tmp_path: Path, monkeypatch) -> None:
    profile = tmp_path / "stock_profile"
    meta_dir = profile / "Transfer-Metadata"
    meta_dir.mkdir(parents=True)
    shutil.copyfile(VENDOR_GARLIC_ROOT / "poc" / "templates" / "single-save.db", meta_dir / "metadata.db")
    with closing(sqlite3.connect(meta_dir / "metadata.db")) as conn, conn:
        conn.execute(
            "UPDATE user_info_tbl SET user_id = ?, account_id = ?",
            (int("18c60ea2", 16), int("5198e6c7ffcf1132", 16)),
        )

    fake_script = tmp_path / "fake_dt.py"
    fake_script.write_text(
        """
import json, sys
from pathlib import Path
opts = json.loads(sys.stdin.readline())
assert opts["accountId"] == "5879703060196823346"
print(json.dumps({"type": "log", "message": "Protocol version: 0x140; body firmware: 0x14230000"}), flush=True)
print(json.dumps({"type": "powerRequired", "message": "Press power"}), flush=True)
print(json.dumps({"type": "entries", "entries": [
    {"id": 77, "kind": "save", "title": "PPSA01547", "owner": "18c60ea2"},
    {"id": 156, "kind": "save", "title": "PPSA01547", "owner": "18c60eff"},
]}), flush=True)
print(json.dumps({"type": "ready"}), flush=True)
sel = json.loads(sys.stdin.readline())
assert sel == {"entryIds": [77]}
out = Path(opts["output"])
save_file = out / "Saves" / "18c60ea2" / "PPSA01547" / "sdimg_SLOT0"
save_file.parent.mkdir(parents=True, exist_ok=True)
save_file.write_bytes(b"STOCK_SAVE_BYTES")
m_dir = out / "Transfer-Metadata" / "77"
m_dir.mkdir(parents=True, exist_ok=True)
(m_dir / "manifest.json").write_text(json.dumps({
    "entry_id": 77,
    "files": [{"file": "sdimg_SLOT0", "path": "/user/home/18c60ea2/savedata_prospero/PPSA01547/sdimg_SLOT0", "size": 16, "header": "00"}],
    "77": {"files": [{"file": "sdimg_SLOT0", "path": "/user/home/18c60ea2/savedata_prospero/PPSA01547/sdimg_SLOT0", "size": 16, "header": "00"}], "final_header": "00"},
}))
print(json.dumps({"type": "downloaded", "entryIds": [77]}), flush=True)
fin = json.loads(sys.stdin.readline())
assert fin == {"action": "finish"}
print(json.dumps({"type": "done", "consoleDisconnected": True}), flush=True)
""",
        encoding="utf-8",
    )

    import subprocess as stdlib_subprocess
    real_popen = stdlib_subprocess.Popen

    class _FakePopen:
        def __init__(self, cmd, **kwargs):
            # Redirect -m poc.dt_backend to fake_script
            self.real = real_popen([sys.executable, str(fake_script)], **kwargs)
            self.stdin = self.real.stdin
            self.stdout = self.real.stdout

        def poll(self):
            return self.real.poll()

        def wait(self, timeout=None):
            return self.real.wait(timeout=timeout)

        def terminate(self):
            return self.real.terminate()

        def kill(self):
            return self.real.kill()

    monkeypatch.setattr("app.stock_client.subprocess.Popen", _FakePopen)
    events: list[dict] = []
    client = StockClient(python_bin=sys.executable)
    res = client.run_stock_browse_or_download(
        "192.168.1.50",
        "192.168.1.60",
        9022,
        profile,
        "5198e6c7ffcf1132",
        target_title_id="PPSA01547",
        on_event=events.append,
    )
    assert res.found is True
    assert res.rebooting is True
    assert res.firmware == "14230000"
    assert res.user_id_hex == "18c60ea2"
    assert [p.name for p in res.files] == ["sdimg_SLOT0"]
    assert any(e.get("type") == "prompt" and e.get("kind") == "stock_power_download" for e in events)


def test_run_stock_upload_server_detects_b3_and_94(tmp_path: Path, monkeypatch) -> None:
    fake_source = tmp_path / "fake_source.py"
    fake_source.write_text(
        """
import os
assert os.environ["DT_AUTO_POWER"] == "1"
assert os.environ["DT_UPLOAD_KIND"] == "save"
assert os.environ["DT_SYSTEM_VERSION"] == "14230000"
print("[tcp] source listening on 1004; select PS5SaveTransfer on the PS5", flush=True)
print("[data] GFP5 file complete id=65536 bytes=6291456", flush=True)
print("[cmd] response complete cmd=0xb3", flush=True)
print("[cmd] response complete cmd=0x94", flush=True)
""",
        encoding="utf-8",
    )

    import subprocess as stdlib_subprocess
    real_popen = stdlib_subprocess.Popen

    class _FakePopen:
        def __init__(self, cmd, **kwargs):
            self.real = real_popen([sys.executable, str(fake_source)], **kwargs)
            self.stdin = self.real.stdin
            self.stdout = self.real.stdout

        def poll(self):
            return self.real.poll()

        def wait(self, timeout=None):
            return self.real.wait(timeout=timeout)

        def terminate(self):
            return self.real.terminate()

        def kill(self):
            return self.real.kill()

    monkeypatch.setattr("app.stock_client.subprocess.Popen", _FakePopen)
    client = StockClient(python_bin=sys.executable)
    events: list[dict] = []
    ok = client.run_stock_upload_server(
        tmp_path,
        tmp_path / "meta.db",
        tmp_path / "manifest.json",
        "192.168.1.60",
        9022,
        system_version="0x14230000",
        on_event=events.append,
        cancel_event=threading.Event(),
    )
    assert ok is True
    assert any("cmd=0x94" in e["message"] for e in events)


def test_run_stock_upload_server_fails_on_0x94_without_save_transfer(tmp_path: Path, monkeypatch) -> None:
    fake_source = tmp_path / "fake_source_premature.py"
    fake_source.write_text(
        """
print("[tcp] source listening on 1004; select PS5SaveTransfer on the PS5", flush=True)
print("[data] cmd=0xa0 sub=1 version=0x140 body=8", flush=True)
print("[data] cmd=0xb2 sub=2 version=0x140 body=96", flush=True)
print("[data] cmd=0x92 sub=3 version=0x140 body=4000000", flush=True)
print("[cmd] response complete cmd=0x94", flush=True)
""",
        encoding="utf-8",
    )

    import subprocess as stdlib_subprocess
    real_popen = stdlib_subprocess.Popen

    class _FakePopen:
        def __init__(self, cmd, **kwargs):
            self.real = real_popen([sys.executable, str(fake_source)], **kwargs)
            self.stdin = self.real.stdin
            self.stdout = self.real.stdout

        def poll(self):
            return self.real.poll()

        def wait(self, timeout=None):
            return self.real.wait(timeout=timeout)

        def terminate(self):
            return self.real.terminate()

        def kill(self):
            return self.real.kill()

    monkeypatch.setattr("app.stock_client.subprocess.Popen", _FakePopen)
    client = StockClient(python_bin=sys.executable)
    import pytest
    with pytest.raises(Exception, match="without downloading any save files"):
        client.run_stock_upload_server(
            tmp_path,
            tmp_path / "meta.db",
            tmp_path / "manifest.json",
            "192.168.1.60",
            9022,
            system_version="0x14230000",
            cancel_event=threading.Event(),
        )


def test_probe_stock_console_awake_standby_and_offline() -> None:
    client = StockClient()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]

    replies = [b"HTTP/1.1 620 Standby\n", b"HTTP/1.1 200 Ok\n"]

    def _responder() -> None:
        for payload in replies:
            _, addr = sock.recvfrom(4096)
            sock.sendto(payload, addr)

    t = threading.Thread(target=_responder, daemon=True)
    t.start()
    try:
        assert client.probe_stock_console("127.0.0.1", timeout=1.0, port=port) == (False, "standby")
        assert client.probe_stock_console("127.0.0.1", timeout=1.0, port=port) == (True, "awake")
        t.join(timeout=1.0)
        # No more responder -> timeout -> offline
        assert client.probe_stock_console("127.0.0.1", timeout=0.1, port=port) == (False, "offline")
        assert client.probe_stock_console("", timeout=0.1, port=port) == (False, "offline")
    finally:
        sock.close()


def test_run_stock_browse_retries_byte_reversed_on_0x11(tmp_path: Path, monkeypatch) -> None:
    profile = tmp_path / "stock_profile"
    meta_dir = profile / "Transfer-Metadata"
    meta_dir.mkdir(parents=True)
    shutil.copyfile(VENDOR_GARLIC_ROOT / "poc" / "templates" / "single-save.db", meta_dir / "metadata.db")
    with closing(sqlite3.connect(meta_dir / "metadata.db")) as conn, conn:
        conn.execute(
            "UPDATE user_info_tbl SET user_id = ?, account_id = ?",
            (int("18c60ea2", 16), int("3211cfffc7e69851", 16)),
        )

    calls: list[str] = []

    def fake_once(self, **kwargs):
        calls.append(kwargs["decimal_aid"])
        if len(calls) == 1:
            from app.stock_client import StockClientError
            raise StockClientError("RuntimeError: client rejected Data Transfer with result 0x11.")
        return False, "14.22", [], True

    monkeypatch.setattr(StockClient, "_run_dt_backend_once", fake_once)
    client = StockClient()
    events: list[dict] = []
    res = client.run_stock_browse_or_download(
        "192.168.1.50",
        "192.168.1.60",
        9022,
        profile,
        "5198e6c7ffcf1132",
        on_event=events.append,
    )
    assert calls == ["5879703060196823346", "3607893473977866321"]
    assert res.resolved_account_id_hex == "3211cfffc7e69851"
    assert any("retrying with byte-reversed" in e.get("message", "") for e in events)

    # Both fail with 0x11 -> clear error mentioning both values
    def always_0x11(self, **kwargs):
        from app.stock_client import StockClientError
        raise StockClientError("client rejected Data Transfer with result 0x11")

    monkeypatch.setattr(StockClient, "_run_dt_backend_once", always_0x11)
    import pytest
    with pytest.raises(Exception, match="5879703060196823346.*3607893473977866321"):
        client.run_stock_browse_or_download(
            "192.168.1.50",
            "192.168.1.60",
            9022,
            profile,
            "5198e6c7ffcf1132",
        )


def test_run_stock_upload_server_accepts_reboot_flow_b0_93_b3_94(tmp_path: Path, monkeypatch) -> None:
    fake_source = tmp_path / "fake_source_reboot.py"
    fake_source.write_text(
        """
print("[tcp] source listening on 1004; select PS5SaveTransfer on the PS5", flush=True)
print("[cmd] response complete cmd=0xb0", flush=True)
print("[cmd] response complete cmd=0x93", flush=True)
print("[data] GFP5 file complete id=65536 bytes=6291456", flush=True)
print("[cmd] response complete cmd=0xb3", flush=True)
print("[cmd] response complete cmd=0x94", flush=True)
""",
        encoding="utf-8",
    )

    import subprocess as stdlib_subprocess
    real_popen = stdlib_subprocess.Popen

    class _FakePopen:
        def __init__(self, cmd, **kwargs):
            self.real = real_popen([sys.executable, str(fake_source)], **kwargs)
            self.stdin = self.real.stdin
            self.stdout = self.real.stdout

        def poll(self):
            return self.real.poll()

        def wait(self, timeout=None):
            return self.real.wait(timeout=timeout)

        def terminate(self):
            return self.real.terminate()

        def kill(self):
            return self.real.kill()

    monkeypatch.setattr("app.stock_client.subprocess.Popen", _FakePopen)
    client = StockClient(python_bin=sys.executable)
    ok = client.run_stock_upload_server(
        tmp_path,
        tmp_path / "meta.db",
        tmp_path / "manifest.json",
        "192.168.1.60",
        9022,
        system_version="14230000",
        cancel_event=threading.Event(),
    )
    assert ok is True


def test_detect_account_ids_from_ps4_usb_and_sfo(tmp_path: Path) -> None:
    from tests.conftest import build_synthetic_sfo

    usb = tmp_path / "USB"
    (usb / "PS4" / "SAVEDATA" / "3211cfffc7e69851" / "CUSA00419").mkdir(parents=True)
    sfo_bytes = build_synthetic_sfo("PPSA01547", "2ce94b4d2e264c29")
    sfo_file = usb / "PS4" / "SAVEDATA" / "3211cfffc7e69851" / "param.sfo"
    sfo_file.write_bytes(sfo_bytes)

    client = StockClient()
    by_sfo = client.detect_account_id_from_sfo_bytes(sfo_bytes)
    assert by_sfo is not None
    assert by_sfo["account_id_hex"] == "2ce94b4d2e264c29"
    assert by_sfo["decimal"] == str(int("2ce94b4d2e264c29", 16))

    detected = client.detect_account_ids_from_path(usb)
    aids = {d["account_id_hex"] for d in detected}
    assert aids == {"3211cfffc7e69851", "2ce94b4d2e264c29"}


def test_run_stock_browse_interactive_selection_and_prefix(tmp_path: Path, monkeypatch) -> None:
    profile = tmp_path / "stock_profile"
    meta_dir = profile / "Transfer-Metadata"
    meta_dir.mkdir(parents=True)
    shutil.copyfile(VENDOR_GARLIC_ROOT / "poc" / "templates" / "single-save.db", meta_dir / "metadata.db")
    with closing(sqlite3.connect(meta_dir / "metadata.db")) as conn, conn:
        conn.execute(
            "UPDATE user_info_tbl SET user_id = ?, account_id = ?, uuid = ?",
            (int("18c60ea2", 16), int("3211cfffc7e69851", 16), "3211cfffc7e69851"),
        )
    client = StockClient(python_bin=sys.executable)
    client.pairing_prefix_path(profile).write_bytes(b"\xaa" * 32)
    assert client.has_pairing_prefix(profile) is True

    fake_script = tmp_path / "fake_dt_live.py"
    fake_script.write_text(
        """
import json, sys
from pathlib import Path
opts = json.loads(sys.stdin.readline())
assert opts["approvalPrefixPath"].endswith("pairing.prefix")
assert opts["hostId"] == "78c881d04cc8"
assert opts["systemVersion"] == "14230000"
assert opts["waitForSelection"] is True
print(json.dumps({"type": "entries", "entries": [{"id": 100, "kind": "save", "title": "PPSA01547", "owner": "18c60ea2", "size": 123}], "users": [{"id": "18c60ea2", "name": "L44TXF"}]}), flush=True)
print(json.dumps({"type": "ready"}), flush=True)
sel = json.loads(sys.stdin.readline())
assert sel == {"entryIds": [100]}
out = Path(opts["output"])
save_file = out / "Saves" / "18c60ea2" / "PPSA01547" / "sdimg_SLOT0"
save_file.parent.mkdir(parents=True, exist_ok=True)
save_file.write_bytes(b"LIVE_SAVE")
m_dir = out / "Transfer-Metadata" / "100"
m_dir.mkdir(parents=True, exist_ok=True)
(m_dir / "manifest.json").write_text(json.dumps({
    "entry_id": 100,
    "files": [{"file": "sdimg_SLOT0", "path": "/user/home/18c60ea2/savedata_prospero/PPSA01547/sdimg_SLOT0", "size": 9, "header": "00"}],
    "100": {"files": [{"file": "sdimg_SLOT0", "path": "/user/home/18c60ea2/savedata_prospero/PPSA01547/sdimg_SLOT0", "size": 9, "header": "00"}], "final_header": "00"},
}))
print(json.dumps({"type": "downloaded", "entryIds": [100]}), flush=True)
assert json.loads(sys.stdin.readline()) == {"action": "finish"}
print(json.dumps({"type": "done", "consoleDisconnected": True}), flush=True)
""",
        encoding="utf-8",
    )

    import subprocess as stdlib_subprocess
    real_popen = stdlib_subprocess.Popen

    class _FakePopen:
        def __init__(self, cmd, **kwargs):
            self.real = real_popen([sys.executable, str(fake_script)], **kwargs)
            self.stdin = self.real.stdin
            self.stdout = self.real.stdout

        def poll(self):
            return self.real.poll()

        def wait(self, timeout=None):
            return self.real.wait(timeout=timeout)

        def terminate(self):
            return self.real.terminate()

        def kill(self):
            return self.real.kill()

    monkeypatch.setattr("app.stock_client.subprocess.Popen", _FakePopen)
    res = client.run_stock_browse_or_download(
        "192.168.1.92",
        "192.168.1.50",
        9022,
        profile,
        "",
        host_id="78c881d04cc8",
        system_version="14230000",
        selection_provider=lambda entries, users: [entries[0]["id"]],
    )
    assert res.found is True
    assert [p.name for p in res.files] == ["sdimg_SLOT0"]
