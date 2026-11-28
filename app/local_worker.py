from __future__ import annotations

import json
import os
import shutil
import socket
import struct
import tempfile
import threading
import time
import uuid
from collections.abc import Callable
from pathlib import Path
from typing import Literal
from zipfile import ZipFile

from app.reregion import canonical_to_sfo_hex, pack_classic_stored_zip

PROTOCOL = "garlic-local-v1"
PLATFORM = "ps5"
LOADER_PORT = 9021
PPR_PORT = 9022
SAVE_PORT = 9023
MAX_GREETING_BYTES = 8192
MAX_MESSAGE_BYTES = 64 * 1024
MAX_JOB_BYTES = 8191
MAX_ARCHIVE_BYTES = 0xFFFFFFFF
CHUNK_BYTES = 64 * 1024


class LocalWorkerError(RuntimeError):
    pass


def _is_worker_greeting(message: object) -> bool:
    return (
        isinstance(message, dict)
        and message.get("type") == "hello"
        and message.get("protocol") == PROTOCOL
        and message.get("platform") == PLATFORM
    )


def _recv_exact(sock: socket.socket, size: int) -> bytes:
    chunks: list[bytes] = []
    remaining = size
    while remaining > 0:
        chunk = sock.recv(remaining)
        if not chunk:
            raise LocalWorkerError("Local PS5 helper disconnected before the job finished")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def _read_message(sock: socket.socket) -> dict:
    raw_len = _recv_exact(sock, 4)
    size = struct.unpack(">I", raw_len)[0]
    if not size or size > MAX_MESSAGE_BYTES:
        raise LocalWorkerError("Invalid local helper message size")
    body = _recv_exact(sock, size)
    try:
        msg = json.loads(body.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise LocalWorkerError(f"Invalid local helper message: {exc}") from exc
    if not isinstance(msg, dict) or not isinstance(msg.get("type"), str):
        raise LocalWorkerError("Invalid local helper message object")
    return msg


def _send_message(sock: socket.socket, message: dict) -> None:
    body = json.dumps(message).encode("utf-8")
    if len(body) > MAX_JOB_BYTES:
        raise LocalWorkerError("Local helper job parameters are too large")
    sock.sendall(struct.pack(">I", len(body)) + body)


class LocalWorkerClient:
    """Python client for GarlicTransfer's garlic-local-worker.elf (9021/9022/9023)."""

    def __init__(
        self,
        host: str,
        elf_path: Path,
        loader_port: int = LOADER_PORT,
        ppr_port: int = PPR_PORT,
        save_port: int = SAVE_PORT,
    ) -> None:
        self.host = host.strip()
        self.elf_path = Path(elf_path)
        self.loader_port = int(loader_port)
        self.ppr_port = int(ppr_port)
        self.save_port = int(save_port)

    def probe_ppr(self, timeout: float = 1.5) -> bool:
        if not self.host:
            return False
        try:
            with socket.create_connection((self.host, self.ppr_port), timeout=timeout):
                return True
        except OSError:
            return False

    def probe_save_helper(self, timeout: float = 1.5) -> bool:
        if not self.host:
            return False
        try:
            with socket.create_connection((self.host, self.save_port), timeout=timeout) as sock:
                sock.settimeout(timeout)
                hello = _read_message(sock)
                return _is_worker_greeting(hello)
        except (OSError, LocalWorkerError):
            return False

    def deploy_elf(self, timeout: float = 15.0) -> None:
        if not self.host:
            raise LocalWorkerError("Modded PS5 IP address is not configured")
        if not self.elf_path.is_file():
            raise LocalWorkerError(f"Local worker ELF missing: {self.elf_path}")
        payload = self.elf_path.read_bytes()
        with socket.create_connection((self.host, self.loader_port), timeout=timeout) as sock:
            sock.settimeout(timeout)
            sock.sendall(payload)

    def ensure_ready(
        self,
        timeout: float = 15.0,
        on_log: Callable[[str], None] | None = None,
    ) -> None:
        if self.probe_ppr(timeout=1.0) and self.probe_save_helper(timeout=1.0):
            return
        if on_log:
            on_log(f"Deploying garlic-local-worker.elf to {self.host}:{self.loader_port}...")
        self.deploy_elf(timeout=timeout)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.probe_ppr(timeout=0.8) and self.probe_save_helper(timeout=0.8):
                if on_log:
                    on_log(
                        f"Local worker ready on {self.host}:{self.ppr_port}/{self.save_port}"
                    )
                return
            time.sleep(0.2)
        raise LocalWorkerError(
            f"Deployed local worker to {self.host}:{self.loader_port}, "
            f"but ports {self.ppr_port}/{self.save_port} did not answer in time"
        )

    def run_job(
        self,
        operation: Literal["decrypt", "encrypt", "resign"],
        input_zip: Path,
        result_zip: Path,
        params: dict,
        on_log: Callable[[str], None] | None = None,
        cancel_event: threading.Event | None = None,
        connect_timeout: float = 5.0,
        job_timeout: float = 1800.0,
    ) -> Path:
        if operation not in ("decrypt", "encrypt", "resign"):
            raise LocalWorkerError(f"Unsupported local save operation: {operation}")
        input_zip = Path(input_zip)
        result_zip = Path(result_zip)
        size = input_zip.stat().st_size
        if size < 1 or size > MAX_ARCHIVE_BYTES:
            raise LocalWorkerError("Input ZIP must be non-empty and smaller than 4 GiB")
        if cancel_event and cancel_event.is_set():
            raise LocalWorkerError("Local save operation canceled")

        job_id = str(uuid.uuid4())
        result_zip.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(
            prefix=f".{result_zip.name}.", suffix=".tmp", dir=result_zip.parent
        )
        os.close(fd)
        tmp_path = Path(tmp_name)

        try:
            with socket.create_connection((self.host, self.save_port), timeout=connect_timeout) as sock:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                sock.settimeout(job_timeout)

                hello = _read_message(sock)
                if not _is_worker_greeting(hello):
                    raise LocalWorkerError("PS5 did not send compatible garlic-local-v1 greeting")

                _send_message(sock, {"type": "job", "id": job_id, "operation": operation, "params": params})
                input_sent = False
                result_received = False

                while True:
                    if cancel_event and cancel_event.is_set():
                        raise LocalWorkerError("Local save operation canceled")
                    msg = _read_message(sock)
                    if msg.get("job_id") != job_id:
                        raise LocalWorkerError("Local helper returned a mismatched job ID")
                    mtype = msg.get("type")

                    if mtype == "log":
                        text = msg.get("msg", "")
                        if on_log and isinstance(text, str):
                            on_log(text)
                    elif mtype == "file_request":
                        if input_sent or result_received:
                            raise LocalWorkerError("Unexpected duplicate file_request")
                        input_sent = True
                        _send_message(sock, {"type": "file_data", "job_id": job_id, "size": size})
                        with input_zip.open("rb") as f_in:
                            while chunk := f_in.read(CHUNK_BYTES):
                                if cancel_event and cancel_event.is_set():
                                    raise LocalWorkerError("Local save operation canceled")
                                sock.sendall(chunk)
                    elif mtype == "result_start":
                        if not input_sent or result_received:
                            raise LocalWorkerError("Unexpected result_start")
                        res_size = msg.get("size")
                        if not isinstance(res_size, int) or res_size < 1 or res_size > MAX_ARCHIVE_BYTES:
                            raise LocalWorkerError("Invalid local helper result archive size")
                        result_received = True
                        remaining = res_size
                        with tmp_path.open("wb") as f_out:
                            while remaining > 0:
                                if cancel_event and cancel_event.is_set():
                                    raise LocalWorkerError("Local save operation canceled")
                                chunk = sock.recv(min(remaining, CHUNK_BYTES))
                                if not chunk:
                                    raise LocalWorkerError("Local PS5 helper disconnected during result")
                                f_out.write(chunk)
                                remaining -= len(chunk)
                            f_out.flush()
                            os.fsync(f_out.fileno())
                        _send_message(sock, {"type": "result_ok", "job_id": job_id})
                    elif mtype == "status":
                        status = msg.get("status")
                        if status == "failed":
                            raise LocalWorkerError(msg.get("error") or f"Local worker {operation} failed")
                        if status == "running":
                            continue
                        if status == "done":
                            if not result_received:
                                raise LocalWorkerError("Local helper finished without sending result archive")
                            os.replace(tmp_path, result_zip)
                            return result_zip
                        raise LocalWorkerError(f"Unexpected local helper status: {status!r}")
                    else:
                        raise LocalWorkerError(f"Unexpected local helper message type: {mtype!r}")
        finally:
            tmp_path.unlink(missing_ok=True)

    def decrypt_container(
        self,
        encrypted_file: Path,
        out_zip: Path,
        on_log: Callable[[str], None] | None = None,
        cancel_event: threading.Event | None = None,
    ) -> Path:
        encrypted_file = Path(encrypted_file)
        with tempfile.TemporaryDirectory() as tmp:
            input_zip = Path(tmp) / "input.zip"
            pack_classic_stored_zip([(encrypted_file.name, encrypted_file)], input_zip)
            return self.run_job(
                "decrypt",
                input_zip,
                out_zip,
                {"include_sce_sys": True},
                on_log=on_log,
                cancel_event=cancel_event,
            )

    def _extract_single_encrypted(self, result_zip: Path, out_container: Path) -> Path:
        out_container = Path(out_container)
        out_container.parent.mkdir(parents=True, exist_ok=True)
        with ZipFile(result_zip, "r") as zf:
            items = [i for i in zf.infolist() if not i.is_dir()]
            if len(items) != 1:
                raise LocalWorkerError(
                    f"Expected exactly 1 encrypted save image in result ZIP, found {len(items)}"
                )
            fd, tmp_name = tempfile.mkstemp(
                prefix=f".{out_container.name}.", suffix=".tmp", dir=out_container.parent
            )
            os.close(fd)
            tmp_path = Path(tmp_name)
            try:
                with zf.open(items[0], "r") as src, tmp_path.open("wb") as dst:
                    shutil.copyfileobj(src, dst, length=0x200000)
                if tmp_path.stat().st_size < 0x1000 or tmp_path.open("rb").read(2) == b"PK":
                    raise LocalWorkerError("Local worker returned invalid encrypted save image")
                os.replace(tmp_path, out_container)
            finally:
                tmp_path.unlink(missing_ok=True)
        return out_container

    def encrypt_zip(
        self,
        decrypted_zip: Path,
        out_container: Path,
        target_account_id_hex: str,
        on_log: Callable[[str], None] | None = None,
        cancel_event: threading.Event | None = None,
    ) -> Path:
        sfo_aid = canonical_to_sfo_hex(target_account_id_hex)
        with tempfile.TemporaryDirectory() as tmp:
            result_zip = Path(tmp) / "encrypted.zip"
            self.run_job(
                "encrypt",
                Path(decrypted_zip),
                result_zip,
                {"account_id": sfo_aid, "savename": Path(out_container).name},
                on_log=on_log,
                cancel_event=cancel_event,
            )
            return self._extract_single_encrypted(result_zip, out_container)

    def resign_container(
        self,
        encrypted_file: Path,
        out_container: Path,
        target_account_id_hex: str,
        on_log: Callable[[str], None] | None = None,
        cancel_event: threading.Event | None = None,
    ) -> Path:
        encrypted_file = Path(encrypted_file)
        sfo_aid = canonical_to_sfo_hex(target_account_id_hex)
        with tempfile.TemporaryDirectory() as tmp:
            input_zip = Path(tmp) / "input.zip"
            result_zip = Path(tmp) / "resigned.zip"
            pack_classic_stored_zip([(encrypted_file.name, encrypted_file)], input_zip)
            self.run_job(
                "resign",
                input_zip,
                result_zip,
                {"account_id": sfo_aid},
                on_log=on_log,
                cancel_event=cancel_event,
            )
            return self._extract_single_encrypted(result_zip, out_container)
