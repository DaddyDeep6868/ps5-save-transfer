import io
import json
import socket
import struct
import threading
from pathlib import Path
from zipfile import ZIP_STORED, ZipFile

import pytest

from app.local_worker import LocalWorkerClient, LocalWorkerError


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("unexpected EOF")
        buf.extend(chunk)
    return bytes(buf)


def _read_msg(sock: socket.socket) -> dict:
    size = struct.unpack(">I", _recv_exact(sock, 4))[0]
    return json.loads(_recv_exact(sock, size).decode("utf-8"))


def _send_msg(sock: socket.socket, msg: dict) -> None:
    body = json.dumps(msg).encode("utf-8")
    sock.sendall(struct.pack(">I", len(body)) + body)


class _MockLocalWorkerServer:
    def __init__(self, result_bytes: bytes, fail_error: str | None = None) -> None:
        self.result_bytes = result_bytes
        self.fail_error = fail_error
        self.jobs: list[dict] = []
        self.received_zip: bytes = b""
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        self._stop = False
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self) -> None:
        while not self._stop:
            try:
                self.sock.settimeout(0.2)
                conn, _ = self.sock.accept()
            except TimeoutError:
                continue
            except OSError:
                break
            with conn:
                _send_msg(conn, {"type": "hello", "protocol": "garlic-local-v1", "platform": "ps5"})
                try:
                    job = _read_msg(conn)
                except EOFError:
                    continue
                self.jobs.append(job)
                job_id = job["id"]
                if self.fail_error:
                    _send_msg(conn, {"type": "status", "job_id": job_id, "status": "failed", "error": self.fail_error})
                    continue
                _send_msg(conn, {"type": "log", "job_id": job_id, "msg": "working"})
                _send_msg(conn, {"type": "file_request", "job_id": job_id})
                fdata = _read_msg(conn)
                self.received_zip = _recv_exact(conn, fdata["size"])
                _send_msg(conn, {"type": "result_start", "job_id": job_id, "size": len(self.result_bytes)})
                conn.sendall(self.result_bytes)
                ack = _read_msg(conn)
                assert ack["type"] == "result_ok"
                _send_msg(conn, {"type": "status", "job_id": job_id, "status": "done"})

    def close(self) -> None:
        self._stop = True
        self.sock.close()


def test_local_worker_auto_deploys_when_ports_closed(tmp_path: Path) -> None:
    elf = tmp_path / "garlic-local-worker.elf"
    elf.write_bytes(b"ELF_PAYLOAD")
    deployed_bytes: list[bytes] = []

    ppr_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    save_srv: _MockLocalWorkerServer | None = None

    loader_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    loader_sock.bind(("127.0.0.1", 0))
    loader_sock.listen(1)
    loader_port = loader_sock.getsockname()[1]

    ppr_sock.bind(("127.0.0.1", 0))
    ppr_port = ppr_sock.getsockname()[1]
    ppr_sock.close()  # initially closed!

    save_srv = _MockLocalWorkerServer(b"PK_UNUSED")
    save_port = save_srv.port
    save_srv.close()  # initially closed!

    def loader_thread() -> None:
        nonlocal ppr_sock, save_srv
        conn, _ = loader_sock.accept()
        with conn:
            deployed_bytes.append(conn.recv(1024))
        ppr_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        ppr_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        ppr_sock.bind(("127.0.0.1", ppr_port))
        ppr_sock.listen(2)

        save_srv = _MockLocalWorkerServer(b"PK_UNUSED")
        # Rebind to original save_port
        save_srv.close()
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("127.0.0.1", save_port))
        sock.listen(2)
        save_srv.sock = sock
        save_srv._stop = False
        save_srv.thread = threading.Thread(target=save_srv._serve, daemon=True)
        save_srv.thread.start()

    t = threading.Thread(target=loader_thread, daemon=True)
    t.start()
    try:
        client = LocalWorkerClient("127.0.0.1", elf, loader_port=loader_port, ppr_port=ppr_port, save_port=save_port)
        logs: list[str] = []
        client.ensure_ready(timeout=5.0, on_log=logs.append)
        assert deployed_bytes == [b"ELF_PAYLOAD"]
        assert client.probe_ppr() is True
        assert client.probe_save_helper() is True
    finally:
        loader_sock.close()
        ppr_sock.close()
        if save_srv:
            save_srv.close()


def test_decrypt_encrypt_resign_framing_and_byte_reversal(tmp_path: Path) -> None:
    elf = tmp_path / "worker.elf"
    elf.write_bytes(b"ELF")

    # Prepare mock encrypted container response ZIP
    enc_buf = io.BytesIO()
    with ZipFile(enc_buf, "w", compression=ZIP_STORED) as zf:
        zf.writestr("sdimg_SAVE0", b"\x00" * 0x1200)

    srv = _MockLocalWorkerServer(enc_buf.getvalue())
    try:
        client = LocalWorkerClient("127.0.0.1", elf, save_port=srv.port)
        src_container = tmp_path / "sdimg_SAVE0"
        src_container.write_bytes(b"\x01" * 0x1200)

        # decrypt
        dec_out = tmp_path / "dec.zip"
        logs: list[str] = []
        client.decrypt_container(src_container, dec_out, on_log=logs.append)
        assert srv.jobs[0]["operation"] == "decrypt"
        assert srv.jobs[0]["params"] == {"include_sce_sys": True}
        assert logs == ["working"]

        # encrypt -> verify byte-reversed account_id for 5198e6c7ffcf1132 and explicit savename
        enc_out = tmp_path / "enc_out"
        client.encrypt_zip(dec_out, enc_out, "5198e6c7ffcf1132")
        assert srv.jobs[1]["operation"] == "encrypt"
        assert srv.jobs[1]["params"]["account_id"] == "3211cfffc7e69851"
        assert srv.jobs[1]["params"]["savename"] == "enc_out"
        assert enc_out.read_bytes() == b"\x00" * 0x1200

        # resign -> verify byte-reversed account_id for 2ce94b4d2e264c29
        resigned_out = tmp_path / "resigned_out"
        client.resign_container(src_container, resigned_out, "2ce94b4d2e264c29")
        assert srv.jobs[2]["operation"] == "resign"
        assert srv.jobs[2]["params"]["account_id"] == "294c262e4d4be92c"
        assert resigned_out.read_bytes() == b"\x00" * 0x1200
    finally:
        srv.close()


def test_local_worker_failure_cleans_up_temp(tmp_path: Path) -> None:
    elf = tmp_path / "worker.elf"
    elf.write_bytes(b"ELF")
    srv = _MockLocalWorkerServer(b"unused", fail_error="corrupt pfs")
    try:
        client = LocalWorkerClient("127.0.0.1", elf, save_port=srv.port)
        src = tmp_path / "in.zip"
        src.write_bytes(b"PK\x03\x04dummy")
        out = tmp_path / "out.zip"
        with pytest.raises(LocalWorkerError, match="corrupt pfs"):
            client.run_job("decrypt", src, out, {"include_sce_sys": True})
        assert not out.exists()
        assert list(tmp_path.glob("*.tmp")) == []
    finally:
        srv.close()
