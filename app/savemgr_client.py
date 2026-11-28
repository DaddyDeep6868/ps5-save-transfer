from __future__ import annotations

import os
import tempfile
from pathlib import Path
from urllib.parse import quote

import httpx


class SaveMgrError(RuntimeError):
    pass


class SaveMgrClient:
    """User-scoped HTTP client for garlic-savemgr (:8082) on the modded PS5."""

    def __init__(self, host: str, port: int = 8082, timeout: float = 120.0) -> None:
        self.host = host.strip()
        self.port = int(port)
        self.timeout = timeout
        self.base_url = f"http://{self.host}:{self.port}"

    def _client(self) -> httpx.Client:
        return httpx.Client(base_url=self.base_url, timeout=self.timeout)

    def _get_json(self, client: httpx.Client, url: str) -> dict:
        resp = client.get(url)
        resp.raise_for_status()
        data = resp.json()
        if isinstance(data, dict) and data.get("error"):
            raise SaveMgrError(str(data["error"]))
        return data

    def check_health(self) -> dict:
        users = self.list_users()
        return {"reachable": True, "users": users}

    def list_users(self) -> list[dict]:
        with self._client() as client:
            data = self._get_json(client, "/api/users")
        users: list[dict] = []
        for entry in list(data.get("users", [])):
            item = dict(entry)
            aid = str(item.get("account_id", "") or "").strip().lower()
            if len(aid) == 16 and all(ch in "0123456789abcdef" for ch in aid) and aid != "0000000000000000":
                item["account_id"] = aid
            else:
                item.pop("account_id", None)
            users.append(item)
        return users

    def get_current_account(self) -> dict | None:
        try:
            with self._client() as client:
                data = self._get_json(client, "/api/account_current")
        except Exception:
            return None
        uid = str(data.get("user_id", "") or "").strip().lower()
        aid = str(data.get("account_id", "") or "").strip().lower()
        if len(uid) == 8 and len(aid) == 16 and aid != "0000000000000000":
            return {"user_id": uid, "user_name": data.get("user_name") or uid, "account_id": aid}
        return None

    def list_saves(self) -> list[dict]:
        with self._client() as client:
            data = self._get_json(client, "/api/saves")
        saves = list(data.get("saves", []))
        for idx, item in enumerate(saves):
            item["idx"] = idx
        return saves

    def list_user_ps5_saves(self, uid: str, title_id: str | None = None) -> list[dict]:
        uid_norm = uid.strip().lower()
        tid_norm = title_id.strip().upper() if title_id else None
        out = []
        for item in self.list_saves():
            if item.get("type") != "ps5":
                continue
            if item.get("backup") or item.get("usb"):
                continue
            if str(item.get("uid", "")).strip().lower() != uid_norm:
                continue
            if tid_norm and str(item.get("title_id", "")).strip().upper() != tid_norm:
                continue
            out.append(item)
        return out

    def unmount(self) -> None:
        try:
            with self._client() as client:
                client.get("/api/unmount")
        except httpx.HTTPError:
            pass

    def download_raw_save(self, idx: int, dest_path: Path) -> Path:
        dest_path = Path(dest_path)
        dest_path.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(
            prefix=f".{dest_path.name}.", suffix=".tmp", dir=dest_path.parent
        )
        os.close(fd)
        tmp_path = Path(tmp_name)
        try:
            with self._client() as client, client.stream("GET", f"/api/download_raw?idx={idx}") as resp:
                resp.raise_for_status()
                ctype = resp.headers.get("content-type", "").lower()
                if "application/json" in ctype:
                    payload = resp.read()
                    raise SaveMgrError(f"SaveMgr returned JSON error: {payload.decode(errors='replace')}")
                with tmp_path.open("wb") as f_out:
                    for chunk in resp.iter_bytes(chunk_size=1024 * 256):
                        f_out.write(chunk)
                    f_out.flush()
                    os.fsync(f_out.fileno())
            if tmp_path.stat().st_size == 0:
                raise SaveMgrError(f"Downloaded empty save for idx={idx}")
            os.replace(tmp_path, dest_path)
            return dest_path
        finally:
            tmp_path.unlink(missing_ok=True)

    def backup_user_title(self, uid: str, title_id: str, dest_dir: Path) -> list[Path]:
        dest_dir = Path(dest_dir)
        dest_dir.mkdir(parents=True, exist_ok=True)
        saves = self.list_user_ps5_saves(uid, title_id=title_id)
        downloaded: list[Path] = []
        for entry in saves:
            save_name = str(entry["save_name"])
            out_file = dest_dir / save_name
            self.download_raw_save(int(entry["idx"]), out_file)
            downloaded.append(out_file)
        return downloaded

    def import_encrypted_save(self, uid: str, container_path: Path) -> dict:
        uid_norm = uid.strip().lower()
        container_path = Path(container_path)
        size = container_path.stat().st_size
        if size <= 0:
            raise SaveMgrError(f"Cannot import empty save container: {container_path}")

        def _file_iter():
            with container_path.open("rb") as f:
                while chunk := f.read(1024 * 256):
                    yield chunk

        with self._client() as client:
            try:
                resp = client.post(
                    f"/api/import_encrypted?uid={quote(uid_norm)}",
                    content=_file_iter(),
                    headers={"Content-Length": str(size)},
                )
                resp.raise_for_status()
                imp_data = resp.json()
                if imp_data.get("error"):
                    raise SaveMgrError(str(imp_data["error"]))
                if imp_data.get("sfo_zeroed"):
                    raise SaveMgrError("Imported save has a zeroed param.sfo; aborting")

                fin = self._get_json(client, f"/api/import_finish?uid={quote(uid_norm)}")
                if fin.get("sfo_zeroed"):
                    raise SaveMgrError("import_finish reported zeroed param.sfo")
                return fin
            except Exception:
                self.unmount()
                raise

    def delete_user_saves(
        self,
        uid: str,
        title_id: str,
        save_names: set[str] | None = None,
    ) -> int:
        entries = self.list_user_ps5_saves(uid, title_id=title_id)
        if save_names is not None:
            entries = [e for e in entries if e.get("save_name") in save_names]
        # Delete in descending idx order so remaining indices do not shift.
        entries.sort(key=lambda e: int(e["idx"]), reverse=True)
        deleted = 0
        with self._client() as client:
            for entry in entries:
                self._get_json(client, f"/api/delete_save?idx={int(entry['idx'])}")
                deleted += 1
        return deleted
