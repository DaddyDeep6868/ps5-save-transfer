from __future__ import annotations

import json
import os
import re
import shutil
import socket
import sqlite3
import subprocess
import sys
import threading
import time
from collections.abc import Callable
from contextlib import closing
from dataclasses import dataclass
from pathlib import Path

VENDOR_GARLIC_ROOT = Path(__file__).resolve().parent.parent / "vendor" / "garlic_transfer"
if str(VENDOR_GARLIC_ROOT) not in sys.path:
    sys.path.insert(0, str(VENDOR_GARLIC_ROOT))

from app.reregion import parse_sfo
from poc import dt_discovery, dt_layout, dt_metadata

HEX16_RE = re.compile(r"^[0-9a-fA-F]{16}$")


class StockClientError(RuntimeError):
    pass


@dataclass
class StockDownloadResult:
    found: bool
    user_id_hex: str
    firmware: str
    files: list[Path]
    rebooting: bool = False
    resolved_account_id_hex: str = ""


class StockClient:
    """Wrapper around vendored GarlicTransfer poc/ modules for Stock PS5 operations."""

    def __init__(
        self,
        python_bin: str | None = None,
        vendor_root: Path = VENDOR_GARLIC_ROOT,
    ) -> None:
        self.python_bin = python_bin or sys.executable
        self.vendor_root = Path(vendor_root)

    def _sub_env(self, extra: dict[str, str] | None = None) -> dict[str, str]:
        env = dict(os.environ)
        existing_pp = env.get("PYTHONPATH", "")
        vendor_str = str(self.vendor_root)
        env["PYTHONPATH"] = f"{vendor_str}:{existing_pp}" if existing_pp else vendor_str
        if extra:
            env.update(extra)
        return env

    def discover_consoles(self, timeout: float = 2.5) -> list[dict]:
        return list(dt_discovery.discover("255.255.255.255", timeout))

    def probe_stock_console(
        self,
        stock_ip: str,
        timeout: float = 2.0,
        port: int = 1006,
    ) -> tuple[bool, str]:
        """Check whether the Stock PS5 is awake via DDP SRCH on UDP port 1006."""
        host = stock_ip.strip()
        if not host:
            return False, "offline"
        family = socket.AF_INET6 if ":" in host else socket.AF_INET
        try:
            with socket.socket(family, socket.SOCK_DGRAM) as sock:
                sock.settimeout(timeout)
                sock.sendto(dt_discovery.SRCH, (host, port))
                response, _ = sock.recvfrom(4096)
        except OSError:
            return False, "offline"
        if response.startswith(b"HTTP/1.1 200"):
            return True, "awake"
        if response.startswith(b"HTTP/1.1 620"):
            return False, "standby"
        return False, "offline"

    def check_upload_ports_available(
        self,
        cmd_port: int = 1004,
        data_port: int = 1005,
        disc_port: int = 1006,
    ) -> tuple[bool, str]:
        opened: list[socket.socket] = []
        try:
            udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            udp.bind(("0.0.0.0", disc_port))
            opened.append(udp)

            for port in (cmd_port, data_port):
                tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                tcp.bind(("0.0.0.0", port))
                opened.append(tcp)
            return True, "OK"
        except PermissionError as exc:
            return (
                False,
                f"Permission denied binding Data Transfer ports ({cmd_port}/{data_port}/{disc_port}): {exc}. "
                "Lower net.inet.ip.portrange.reservedhigh below 1004 or run with sufficient privileges.",
            )
        except OSError as exc:
            return (
                False,
                f"Cannot bind Data Transfer ports ({cmd_port}/{data_port}/{disc_port}): {exc}. "
                "Ensure GarlicTransfer or another transfer process is not already running.",
            )
        finally:
            for s in opened:
                try:
                    s.close()
                except OSError:
                    pass

    def read_stock_profile_inventory(self, stock_profile_dir: Path) -> dict:
        stock_profile_dir = Path(stock_profile_dir)
        meta_path = dt_layout.metadata_file(stock_profile_dir)
        if not meta_path.is_file() or meta_path.stat().st_size == 0:
            return {"synced": False, "users": [], "saves": []}

        with closing(sqlite3.connect(f"file:{meta_path.resolve()}?mode=ro", uri=True)) as conn:
            users_rows = conn.execute(
                "SELECT user_id, user_name, account_id, login_id, online_id, target_owner, uuid "
                "FROM user_info_tbl ORDER BY user_name"
            ).fetchall()
            entry_rows = conn.execute(
                "SELECT id, path, actual_size, target_type FROM dir_entry_info_tbl "
                "WHERE target_type = 3 ORDER BY id"
            ).fetchall()

        users = []
        for uid, uname, acct, login_id, online_id, target_owner, uuid_val in users_rows:
            acct_hex = ""
            if acct is not None:
                acct_hex = f"{int(acct) & 0xFFFFFFFFFFFFFFFF:016x}"
            elif isinstance(uuid_val, str) and len(uuid_val.strip()) == 16:
                acct_hex = uuid_val.strip().lower()
            users.append(
                {
                    "id": f"{uid:08x}",
                    "name": uname or login_id or online_id or f"{uid:08x}",
                    "account_id_hex": acct_hex,
                    "target_owner": bool(target_owner),
                }
            )
        saves = []
        for entry_id, save_path, size, _ in entry_rows:
            ident = dt_metadata.optional_save_identity(save_path, is_directory=True)
            if not ident:
                continue
            title_id, owner_uid, _ = ident
            saves.append(
                {
                    "id": entry_id,
                    "title_id": title_id,
                    "owner": owner_uid,
                    "size": size,
                    "path": save_path,
                }
            )
        return {"synced": True, "users": users, "saves": saves}

    def pairing_prefix_path(self, stock_profile_dir: Path) -> Path:
        return dt_layout.metadata_directory(Path(stock_profile_dir)) / "pairing.prefix"

    def has_pairing_prefix(self, stock_profile_dir: Path) -> bool:
        p = self.pairing_prefix_path(stock_profile_dir)
        return p.is_file() and p.stat().st_size == 32

    def detect_account_id_from_sfo_bytes(self, data: bytes, source: str = "param.sfo") -> dict | None:
        parsed = parse_sfo(data)
        aid = parsed.account_id_canonical.lower()
        if not aid or aid == "0000000000000000":
            return None
        return {
            "account_id_hex": aid,
            "decimal": str(int(aid, 16)),
            "title_id": parsed.title_id,
            "source": source,
        }

    def detect_account_ids_from_path(self, path: Path) -> list[dict]:
        """Scan a param.sfo file or PS4 USB backup / saves directory for PSN Account IDs."""
        target = Path(path).expanduser()
        if not target.exists():
            raise FileNotFoundError(f"Path not found: {target}")

        found: dict[str, dict] = {}

        def _add(aid_hex: str, source: str, title_id: str = "") -> None:
            norm = aid_hex.lower()
            if norm == "0000000000000000":
                return
            if norm not in found:
                found[norm] = {
                    "account_id_hex": norm,
                    "decimal": str(int(norm, 16)),
                    "title_id": title_id,
                    "source": source,
                }

        if target.is_file():
            item = self.detect_account_id_from_sfo_bytes(target.read_bytes(), source=str(target))
            if item:
                found[item["account_id_hex"]] = item
            return list(found.values())

        # Scan standard PS4 USB locations and up to depth 3 for 16-hex account dirs or param.sfo files
        candidates = [target, target / "PS4" / "SAVEDATA", target / "SAVEDATA"]
        for cand in candidates:
            if not cand.is_dir():
                continue
            if HEX16_RE.fullmatch(cand.name):
                _add(cand.name, str(cand))
            for child in sorted(cand.iterdir()):
                if child.is_dir() and HEX16_RE.fullmatch(child.name):
                    _add(child.name, str(child))

        base_parts = len(target.resolve().parts)
        for root, dirs, files in os.walk(target):
            root_p = Path(root)
            depth = len(root_p.resolve().parts) - base_parts
            if depth >= 3:
                dirs[:] = []
            for dname in dirs:
                if HEX16_RE.fullmatch(dname):
                    _add(dname, str(root_p / dname))
            for fname in files:
                if fname.lower() == "param.sfo":
                    sfo_p = root_p / fname
                    try:
                        item = self.detect_account_id_from_sfo_bytes(sfo_p.read_bytes(), source=str(sfo_p))
                        if item:
                            _add(item["account_id_hex"], item["source"], item.get("title_id", ""))
                    except Exception:
                        continue

        return list(found.values())

    def resolve_user_for_account(
        self,
        stock_profile_dir: Path,
        account_id_hex: str,
    ) -> str | None:
        target_hex = account_id_hex.strip().lower()
        inv = self.read_stock_profile_inventory(stock_profile_dir)
        if target_hex:
            for u in inv["users"]:
                if u["account_id_hex"].lower() == target_hex:
                    return u["id"]
        owners = [u for u in inv["users"] if u.get("target_owner")]
        if len(owners) == 1:
            return owners[0]["id"]
        if len(inv["users"]) == 1:
            return inv["users"][0]["id"]
        return None

    def run_stock_pairing(
        self,
        stock_ip: str,
        host_id: str,
        system_version: str,
        oracle_host: str,
        oracle_port: int,
        stock_profile_dir: Path,
        on_event: Callable[[dict], None] | None = None,
        cancel_event: threading.Event | None = None,
        duration: int = 180,
    ) -> Path:
        stock_profile_dir = Path(stock_profile_dir)
        prefix_path = self.pairing_prefix_path(stock_profile_dir)
        prefix_path.parent.mkdir(parents=True, exist_ok=True)
        clean_ver = system_version.strip().upper()
        if clean_ver.startswith("0X"):
            clean_ver = clean_ver[2:]
        options = {
            "ps5Ip": stock_ip.strip(),
            "hostId": host_id.strip().lower(),
            "systemVersion": clean_ver,
            "oracleHost": oracle_host.strip(),
            "oraclePort": int(oracle_port),
            "prefixPath": str(prefix_path.resolve()),
            "duration": int(duration),
        }
        proc = subprocess.Popen(
            [self.python_bin, "-u", "-m", "poc.dt_pair", "-"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
            env=self._sub_env(),
        )
        assert proc.stdin is not None
        assert proc.stdout is not None
        proc.stdin.write(json.dumps(options) + "\n")
        proc.stdin.flush()

        paired = False
        last_error: str | None = None
        try:
            for raw_line in proc.stdout:
                if cancel_event and cancel_event.is_set():
                    proc.terminate()
                    raise StockClientError("Stock PS5 pairing canceled")
                line = raw_line.strip()
                if not line:
                    continue
                try:
                    evt = json.loads(line)
                except json.JSONDecodeError:
                    if on_event:
                        on_event({"type": "log", "message": line})
                    continue
                etype = evt.get("type")
                if etype == "status" and on_event:
                    on_event({"type": "log", "message": str(evt.get("message", ""))})
                elif etype == "paired":
                    paired = True
                elif etype == "error":
                    last_error = str(evt.get("message", "Pairing failed"))
            rc = proc.wait(timeout=30)
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()

        if last_error or rc != 0 or not paired:
            raise StockClientError(last_error or f"Stock PS5 pairing failed (code={rc})")
        return prefix_path

    def _run_dt_backend_once(
        self,
        stock_ip: str,
        oracle_host: str,
        oracle_port: int,
        stock_profile_dir: Path,
        decimal_aid: str,
        attempt_hex: str,
        target_title_id: str | None = None,
        target_user_id_hex: str = "",
        hardware_id: int = 0,
        host_id: str = "",
        system_version: str = "",
        approval_prefix_path: Path | None = None,
        selection_provider: Callable[[list[dict], list[dict]], list[int] | None] | None = None,
        on_event: Callable[[dict], None] | None = None,
        cancel_event: threading.Event | None = None,
    ) -> tuple[bool, str, list[int], bool]:
        metadata_only = target_title_id is None and selection_provider is None
        options: dict = {
            "oracleHost": oracle_host,
            "oraclePort": int(oracle_port),
            "clientHost": stock_ip,
            "interface": "",
            "output": str(stock_profile_dir),
            "accountId": decimal_aid,
            "hardware": int(hardware_id),
            "metadataOnly": metadata_only,
            "waitForSelection": not metadata_only,
        }
        if approval_prefix_path and host_id and system_version:
            clean_ver = system_version.strip().upper()
            if clean_ver.startswith("0X"):
                clean_ver = clean_ver[2:]
            options["approvalPrefixPath"] = str(Path(approval_prefix_path).resolve())
            options["hostId"] = host_id.strip().lower()
            options["systemVersion"] = clean_ver

        proc = subprocess.Popen(
            [self.python_bin, "-u", "-m", "poc.dt_backend", "download", "-"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
            env=self._sub_env(),
        )
        assert proc.stdin is not None
        assert proc.stdout is not None

        proc.stdin.write(json.dumps(options) + "\n")
        proc.stdin.flush()

        firmware = ""
        selected_ids: list[int] = []
        captured_entries: list[dict] = []
        captured_users: list[dict] = []
        found = False
        downloaded_done = False
        finish_sent = False
        rebooting = False
        last_error: str | None = None

        def _emit(evt: dict) -> None:
            if on_event:
                on_event(evt)

        try:
            for raw_line in proc.stdout:
                if cancel_event and cancel_event.is_set():
                    proc.terminate()
                    raise StockClientError("Stock PS5 download canceled")
                line = raw_line.strip()
                if not line:
                    continue
                try:
                    evt = json.loads(line)
                except json.JSONDecodeError:
                    _emit({"type": "log", "message": line})
                    continue

                etype = evt.get("type")
                if etype == "log":
                    msg = str(evt.get("message", ""))
                    if "body firmware:" in msg:
                        fw_raw = msg.split("body firmware:")[-1].strip()
                        firmware = fw_raw[2:] if fw_raw.lower().startswith("0x") else fw_raw
                    _emit({"type": "log", "message": msg})
                elif etype == "status":
                    _emit({"type": "log", "message": str(evt.get("message", ""))})
                elif etype == "powerRequired":
                    _emit(
                        {
                            "type": "prompt",
                            "kind": "stock_power_download",
                            "message": "Briefly press the Stock PS5 power button until it beeps, then release.",
                        }
                    )
                elif etype == "entries":
                    captured_entries = list(evt.get("entries", []))
                    captured_users = list(evt.get("users", []))
                    if target_title_id:
                        want = target_title_id.strip().upper()
                        owner_uid = (
                            target_user_id_hex.strip().lower()
                            or (self.resolve_user_for_account(stock_profile_dir, attempt_hex) or "").lower()
                        )
                        matching = [
                            int(e["id"])
                            for e in captured_entries
                            if e.get("kind") == "save"
                            and str(e.get("title", "")).upper() == want
                            and (not owner_uid or str(e.get("owner", "")).lower() == owner_uid)
                        ]
                        selected_ids = matching
                        found = len(matching) > 0
                        if found:
                            _emit(
                                {
                                    "type": "log",
                                    "message": f"Matched Stock save entry {matching} for user {owner_uid or 'any'} ({want})",
                                }
                            )
                elif etype == "ready":
                    if not finish_sent:
                        if selection_provider is not None and not downloaded_done:
                            chosen = selection_provider(captured_entries, captured_users)
                            if chosen:
                                selected_ids = [int(x) for x in chosen]
                                found = True
                                proc.stdin.write(json.dumps({"entryIds": selected_ids}) + "\n")
                                proc.stdin.flush()
                            else:
                                proc.stdin.write(json.dumps({"action": "finish"}) + "\n")
                                proc.stdin.flush()
                                finish_sent = True
                                rebooting = True
                        elif selected_ids and not downloaded_done:
                            proc.stdin.write(json.dumps({"entryIds": selected_ids}) + "\n")
                            proc.stdin.flush()
                        else:
                            proc.stdin.write(json.dumps({"action": "finish"}) + "\n")
                            proc.stdin.flush()
                            finish_sent = True
                            rebooting = True
                elif etype == "downloaded":
                    downloaded_done = True
                    if not finish_sent:
                        proc.stdin.write(json.dumps({"action": "finish"}) + "\n")
                        proc.stdin.flush()
                        finish_sent = True
                        rebooting = True
                elif etype == "done":
                    if evt.get("consoleDisconnected"):
                        rebooting = True
                    break
                elif etype == "error":
                    last_error = str(evt.get("message", "Unknown dt_backend error"))

            rc = proc.wait(timeout=30)
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()

        if last_error or rc != 0:
            raise StockClientError(last_error or f"dt_backend exited with code {rc}")

        return found, firmware, selected_ids, rebooting

    def run_stock_browse_or_download(
        self,
        stock_ip: str,
        oracle_host: str,
        oracle_port: int,
        stock_profile_dir: Path,
        account_id_hex: str,
        target_title_id: str | None = None,
        target_user_id_hex: str = "",
        hardware_id: int = 0,
        host_id: str = "",
        system_version: str = "",
        selection_provider: Callable[[list[dict], list[dict]], list[int] | None] | None = None,
        on_event: Callable[[dict], None] | None = None,
        cancel_event: threading.Event | None = None,
    ) -> StockDownloadResult:
        stock_profile_dir = Path(stock_profile_dir)
        stock_profile_dir.mkdir(parents=True, exist_ok=True)
        canonical_hex = account_id_hex.strip().lower()
        prefix_path = self.pairing_prefix_path(stock_profile_dir)
        use_prefix = (
            not canonical_hex
            and prefix_path.is_file()
            and bool(host_id.strip())
            and bool(system_version.strip())
        )
        if canonical_hex:
            reversed_hex = bytes.fromhex(canonical_hex)[::-1].hex()
            primary_decimal = str(int(canonical_hex, 16))
            reversed_decimal = str(int(reversed_hex, 16))
        else:
            reversed_hex = ""
            primary_decimal = ""
            reversed_decimal = ""

        used_hex = canonical_hex
        try:
            found, firmware, selected_ids, rebooting = self._run_dt_backend_once(
                stock_ip=stock_ip,
                oracle_host=oracle_host,
                oracle_port=oracle_port,
                stock_profile_dir=stock_profile_dir,
                decimal_aid=primary_decimal,
                attempt_hex=canonical_hex,
                target_title_id=target_title_id,
                target_user_id_hex=target_user_id_hex,
                hardware_id=hardware_id,
                host_id=host_id,
                system_version=system_version,
                approval_prefix_path=prefix_path if use_prefix else None,
                selection_provider=selection_provider,
                on_event=on_event,
                cancel_event=cancel_event,
            )
        except StockClientError as exc:
            if not canonical_hex or "0x11" not in str(exc) or reversed_hex == canonical_hex:
                raise
            if on_event:
                on_event(
                    {
                        "type": "log",
                        "message": (
                            f"Stock PS5 returned 0x11 for {canonical_hex} ({primary_decimal}); "
                            f"retrying with byte-reversed Account ID {reversed_hex} ({reversed_decimal})..."
                        ),
                    }
                )
            try:
                found, firmware, selected_ids, rebooting = self._run_dt_backend_once(
                    stock_ip=stock_ip,
                    oracle_host=oracle_host,
                    oracle_port=oracle_port,
                    stock_profile_dir=stock_profile_dir,
                    decimal_aid=reversed_decimal,
                    attempt_hex=reversed_hex,
                    target_title_id=target_title_id,
                    target_user_id_hex=target_user_id_hex,
                    hardware_id=hardware_id,
                    host_id=host_id,
                    system_version=system_version,
                    selection_provider=selection_provider,
                    on_event=on_event,
                    cancel_event=cancel_event,
                )
                used_hex = reversed_hex
            except StockClientError as exc2:
                if "0x11" in str(exc2):
                    raise StockClientError(
                        f"Stock PS5 rejected Data Transfer with 0x11 for both {canonical_hex} ({primary_decimal}) "
                        f"and byte-reversed {reversed_hex} ({reversed_decimal}). "
                        "Use Settings → Pair Stock PS5 / PS4 USB detector, or verify that PSN user is signed in on Stock PS5."
                    ) from exc2
                raise

        resolved_uid = (
            target_user_id_hex.strip().lower()
            or self.resolve_user_for_account(stock_profile_dir, used_hex)
            or ""
        )
        inv = self.read_stock_profile_inventory(stock_profile_dir)
        resolved_aid = used_hex
        for u in inv.get("users", []):
            if u["id"] == resolved_uid and u.get("account_id_hex"):
                resolved_aid = u["account_id_hex"]
                break

        downloaded_files: list[Path] = []
        seen_names: set[str] = set()
        if found and selected_ids:
            for entry_id in selected_ids:
                _, entry = dt_layout.read_manifest_entry(stock_profile_dir, entry_id)
                for item in entry["files"]:
                    p = dt_layout.existing_payload(stock_profile_dir, entry_id, item)
                    if p is None:
                        raise StockClientError(f"Downloaded file missing on disk: {item.get('file')}")
                    if p.name in seen_names:
                        raise StockClientError(
                            f"Duplicate save filename {p.name!r} across multiple Stock entries ({selected_ids})"
                        )
                    seen_names.add(p.name)
                    downloaded_files.append(p)

        return StockDownloadResult(
            found=found,
            user_id_hex=resolved_uid,
            firmware=firmware,
            files=downloaded_files,
            rebooting=rebooting,
            resolved_account_id_hex=resolved_aid,
        )

    def stage_external_upload(
        self,
        staging_dir: Path,
        stock_profile_dir: Path,
        user_id_hex: str,
        title_id: str,
        containers_dir: Path,
    ) -> tuple[Path, Path]:
        staging_dir = Path(staging_dir)
        staging_dir.mkdir(parents=True, exist_ok=True)
        assets_dir = staging_dir / "assets"
        assets_dir.mkdir(parents=True, exist_ok=True)
        out_db = staging_dir / "generated-metadata.db"
        out_manifest = staging_dir / "generated-upload-manifest.json"

        source_meta = dt_layout.metadata_file(Path(stock_profile_dir))
        if not source_meta.is_file():
            raise StockClientError(
                "Stock PS5 profile metadata.db not found; run 'Sync Stock Profile' first."
            )

        dt_metadata.create_external_save(
            output=out_db,
            user_id=user_id_hex.strip().lower(),
            title_id=title_id.strip().upper(),
            image_path=Path(containers_dir),
            assets=assets_dir,
            manifest_output=out_manifest,
            source_metadata=source_meta,
        )
        return out_db, out_manifest

    def run_stock_upload_server(
        self,
        staging_dir: Path,
        metadata_db: Path,
        manifest_json: Path,
        oracle_host: str,
        oracle_port: int,
        display_name: str = "PS5SaveTransfer",
        system_version: str = "",
        on_event: Callable[[dict], None] | None = None,
        cancel_event: threading.Event | None = None,
        timeout: float = 1800.0,
    ) -> bool:
        staging_dir = Path(staging_dir)
        assets_dir = staging_dir / "assets"
        log_file = staging_dir / "dt-source.log"

        env_extra = {
            "DT_METADATA": str(metadata_db),
            "DT_MANIFEST": str(manifest_json),
            "DT_ASSETS": str(assets_dir),
            "DT_UPLOAD_KIND": "save",
            "DT_AUTO_POWER": "1",
            "DT_EXIT_ON_EOF": "1",
            "DT_ORACLE_HOST": oracle_host,
            "DT_ORACLE_PORT": str(int(oracle_port)),
            "DT_HOST_NAME": display_name,
            "DT_LOG": str(log_file),
        }
        if system_version:
            clean_ver = system_version.strip()
            if clean_ver.lower().startswith("0x"):
                clean_ver = clean_ver[2:]
            env_extra["DT_SYSTEM_VERSION"] = clean_ver

        proc = subprocess.Popen(
            [self.python_bin, "-u", "-m", "poc.dt_source"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
            env=self._sub_env(env_extra),
        )
        assert proc.stdout is not None

        completed = False
        gfp5_files_sent = 0
        saw_b3 = False
        reboot_requested = False
        reboot_authenticated = False
        error_msg: str | None = None
        deadline = time.monotonic() + timeout

        def _reader() -> None:
            nonlocal completed, gfp5_files_sent, saw_b3, reboot_requested, reboot_authenticated, error_msg
            assert proc.stdout is not None
            for raw_line in proc.stdout:
                line = raw_line.strip()
                if not line:
                    continue
                if on_event:
                    on_event({"type": "log", "message": line})
                lower = line.lower()
                if "[data] gfp5 file complete" in lower:
                    gfp5_files_sent += 1
                if "cmd=0xb3" in lower:
                    saw_b3 = True
                if "response complete cmd=0xb0" in lower:
                    reboot_requested = True
                if reboot_requested and "response complete cmd=0x93" in lower:
                    reboot_authenticated = True
                if "response complete cmd=0x94" in lower:
                    if saw_b3 and gfp5_files_sent > 0:
                        completed = True
                        return
                    if not reboot_requested:
                        error_msg = (
                            f"Stock PS5 disconnected (0x94) without downloading any save files "
                            f"(files_sent={gfp5_files_sent}, cmd_0xb3={saw_b3}). Make sure the existing save "
                            "is deleted on Stock PS5 first and User Data is selected on the Data Transfer "
                            "screen before starting transfer."
                        )
                        return
                if reboot_authenticated and "[cmd] session ended:" in lower:
                    if gfp5_files_sent > 0:
                        completed = True
                    else:
                        error_msg = "Stock PS5 ended reboot session without downloading any save files."
                    return
                if (
                    saw_b3
                    and gfp5_files_sent > 0
                    and ("session ended:" in lower or "waiting for the next command connection" in lower)
                ):
                    completed = True
                    return
                if "[cmd] session ended:" in lower and not saw_b3 and not reboot_requested:
                    error_msg = (
                        "Stock PS5 closed the connection before any save data was sent. Make sure the "
                        "existing save is deleted on Stock PS5 first and retry Data Transfer."
                    )
                    return

        t = threading.Thread(target=_reader, daemon=True)
        t.start()

        try:
            while t.is_alive():
                if cancel_event and cancel_event.is_set():
                    raise StockClientError("Stock PS5 upload canceled")
                if time.monotonic() > deadline:
                    raise StockClientError("Stock PS5 upload timed out")
                if proc.poll() is not None:
                    break
                t.join(timeout=0.25)

            t.join(timeout=1.0)
            if error_msg and not completed:
                raise StockClientError(f"Stock upload disconnected before completion: {error_msg}")
            if not completed:
                rc = proc.poll()
                raise StockClientError(
                    f"Stock upload source exited unexpectedly (code={rc}) before 0x94 completion"
                )
            return True
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
