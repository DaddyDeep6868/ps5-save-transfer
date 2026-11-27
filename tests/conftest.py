from __future__ import annotations

import io
import struct
from zipfile import ZIP_STORED, ZipFile


def build_synthetic_sfo(
    title_id: str,
    account_id_hex: str,
    savedata_dir: str = "SAVE0001",
    fmt: str = "ppr",
    extra_utf8: dict[str, str] | None = None,
) -> bytes:
    """Build a minimal valid Sony param.sfo binary matching PS5 SFO layout."""
    entries_spec: list[tuple[str, int, bytes, int]] = []
    aid_le = bytes.fromhex(account_id_hex)[::-1]
    entries_spec.append(("ACCOUNT_ID", 0x0004, aid_le, 8))
    entries_spec.append(("FORMAT", 0x0204, fmt.encode("utf-8") + b"\x00", 8))
    entries_spec.append(("SAVEDATA_DIRECTORY", 0x0204, savedata_dir.encode("utf-8") + b"\x00", 32))
    entries_spec.append(("TITLE_ID", 0x0204, title_id.encode("utf-8") + b"\x00", 12))
    if extra_utf8:
        for k, v in extra_utf8.items():
            enc = v.encode("utf-8") + b"\x00"
            entries_spec.append((k, 0x0204, enc, max(32, len(enc))))

    entries_spec.sort(key=lambda item: item[0])

    key_table = bytearray()
    key_offsets: list[int] = []
    for key, _, _, _ in entries_spec:
        key_offsets.append(len(key_table))
        key_table.extend(key.encode("ascii") + b"\x00")
    while len(key_table) % 4 != 0:
        key_table.append(0)

    data_table = bytearray()
    data_offsets: list[int] = []
    for _, _, val_bytes, max_len in entries_spec:
        data_offsets.append(len(data_table))
        padded = bytearray(max_len)
        padded[: len(val_bytes)] = val_bytes
        data_table.extend(padded)

    header_size = 20
    index_size = 16 * len(entries_spec)
    key_table_offset = header_size + index_size
    data_table_offset = key_table_offset + len(key_table)

    out = bytearray()
    out.extend(b"\x00PSF")
    out.extend(struct.pack("<IIII", 0x00000101, key_table_offset, data_table_offset, len(entries_spec)))
    for idx, (_, fmt_code, val_bytes, max_len) in enumerate(entries_spec):
        out.extend(
            struct.pack(
                "<HHIII",
                key_offsets[idx],
                fmt_code,
                len(val_bytes),
                max_len,
                data_offsets[idx],
            )
        )
    out.extend(key_table)
    out.extend(data_table)
    return bytes(out)


def make_decrypted_zip_bytes(
    sfo_bytes: bytes,
    extra_files: dict[str, bytes] | None = None,
    sfo_path: str = "sce_sys/param.sfo",
) -> bytes:
    buf = io.BytesIO()
    with ZipFile(buf, "w", compression=ZIP_STORED) as zf:
        zf.writestr(sfo_path, sfo_bytes)
        if extra_files:
            for name, payload in extra_files.items():
                zf.writestr(name, payload)
    return buf.getvalue()
