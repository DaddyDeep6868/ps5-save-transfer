import json
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

import pytest

from app.savemgr_client import SaveMgrClient, SaveMgrError


class _MockSaveMgrState:
    def __init__(self) -> None:
        self.saves = [
            {"title_id": "PPSA38500", "save_name": "sdimg_SLOT0", "type": "ps5", "backup": True, "usb": False, "uid": "aaaaaaaa"},
            {"title_id": "PPSA38500", "save_name": "sdimg_SLOT0", "type": "ps5", "backup": False, "usb": True, "uid": "aaaaaaaa"},
            {"title_id": "PPSA38500", "save_name": "sdimg_OTHER", "type": "ps5", "backup": False, "usb": False, "uid": "bbbbbbbb"},
            {"title_id": "CUSA12345", "save_name": "sdimg_PS4", "type": "ps4", "backup": False, "usb": False, "uid": "aaaaaaaa"},
            {"title_id": "PPSA38500", "save_name": "sdimg_MAIN", "type": "ps5", "backup": False, "usb": False, "uid": "aaaaaaaa"},
            {"title_id": "PPSA38500", "save_name": "sdimg_AUTO", "type": "ps5", "backup": False, "usb": False, "uid": "aaaaaaaa"},
        ]
        self.deleted_indices: list[int] = []
        self.unmounted = 0
        self.zeroed = False
        self.imported_bytes: bytes = b""


def _start_mock_savemgr(state: _MockSaveMgrState) -> tuple[HTTPServer, int]:
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            pass

        def _json(self, obj: dict, code: int = 200) -> None:
            body = json.dumps(obj).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self) -> None:
            parsed = urlparse(self.path)
            qs = parse_qs(parsed.query)
            if parsed.path == "/api/users":
                self._json({"users": [{"id": "aaaaaaaa", "name": "ModUser"}]})
            elif parsed.path == "/api/saves":
                self._json({"saves": state.saves})
            elif parsed.path == "/api/download_raw":
                idx = int(qs["idx"][0])
                payload = f"RAW-{state.saves[idx]['save_name']}".encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
            elif parsed.path == "/api/delete_save":
                idx = int(qs["idx"][0])
                state.deleted_indices.append(idx)
                state.saves.pop(idx)
                self._json({"ok": True})
            elif parsed.path == "/api/import_finish":
                self._json({"ok": True, "title_id": "PPSA38500", "dir_name": "MAIN"})
            elif parsed.path == "/api/unmount":
                state.unmounted += 1
                self._json({"ok": True})
            else:
                self._json({"error": "not found"}, 404)

        def do_POST(self) -> None:
            parsed = urlparse(self.path)
            if parsed.path == "/api/import_encrypted":
                clen = int(self.headers.get("Content-Length", "0"))
                state.imported_bytes = self.rfile.read(clen)
                if state.zeroed:
                    self._json({"sfo_zeroed": True})
                else:
                    self._json({"ok": True, "title_id": "PPSA38500", "dir_name": "MAIN", "exists": True, "match": True})

    srv = HTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, port


def test_savemgr_filters_user_ps5_and_deletes_descending(tmp_path: Path) -> None:
    state = _MockSaveMgrState()
    srv, port = _start_mock_savemgr(state)
    try:
        client = SaveMgrClient("127.0.0.1", port=port)
        saves = client.list_user_ps5_saves("AAAAAAAA", "ppsa38500")
        assert [s["save_name"] for s in saves] == ["sdimg_MAIN", "sdimg_AUTO"]

        backed_up = client.backup_user_title("aaaaaaaa", "PPSA38500", tmp_path / "bak")
        assert [p.name for p in backed_up] == ["sdimg_MAIN", "sdimg_AUTO"]
        assert (tmp_path / "bak" / "sdimg_MAIN").read_bytes() == b"RAW-sdimg_MAIN"

        deleted = client.delete_user_saves("aaaaaaaa", "PPSA38500")
        assert deleted == 2
        assert state.deleted_indices == [5, 4]
        assert client.list_user_ps5_saves("aaaaaaaa", "PPSA38500") == []
        # Other user's save untouched
        assert len(client.list_user_ps5_saves("bbbbbbbb", "PPSA38500")) == 1
    finally:
        srv.shutdown()
        srv.server_close()


def test_savemgr_import_and_unmount_on_zeroed_sfo(tmp_path: Path) -> None:
    state = _MockSaveMgrState()
    srv, port = _start_mock_savemgr(state)
    try:
        client = SaveMgrClient("127.0.0.1", port=port)
        container = tmp_path / "sdimg_MAIN"
        container.write_bytes(b"ENCRYPTED_IMAGE")
        res = client.import_encrypted_save("aaaaaaaa", container)
        assert res["ok"] is True
        assert state.imported_bytes == b"ENCRYPTED_IMAGE"

        state.zeroed = True
        with pytest.raises(SaveMgrError, match="zeroed"):
            client.import_encrypted_save("aaaaaaaa", container)
        assert state.unmounted == 1
    finally:
        srv.shutdown()
        srv.server_close()
