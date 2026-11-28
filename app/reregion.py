from __future__ import annotations

import os
import re
import shutil
import stat
import struct
import tempfile
from dataclasses import dataclass
from pathlib import Path, PurePosixPath, PureWindowsPath
from zipfile import ZIP_STORED, ZipFile, ZipInfo

SFO_MAGIC = b"\x00PSF"
FMT_BYTES = 0x0004
FMT_UTF8 = 0x0204
FMT_INT = 0x0404

PPSA_RE = re.compile(r"^PPSA\d{5}$")
CLASSIC_ZIP_SIZE = 0xFFFFFFFF
CLASSIC_ZIP_ENTRIES = 0xFFFF


def canonical_to_sfo_hex(canonical_hex: str) -> str:
    """Convert canonical 16-hex numeric Account ID to SFO little-endian byte hex."""
    cleaned = canonical_hex.strip().lower()
    if cleaned.startswith("0x"):
        cleaned = cleaned[2:]
    raw = bytes.fromhex(cleaned)
    if len(raw) != 8:
        raise ValueError("Account ID must be 8 bytes (16 hex digits)")
    return raw[::-1].hex()


def sfo_bytes_to_canonical(raw8: bytes) -> str:
    """Convert 8 little-endian SFO ACCOUNT_ID bytes to canonical 16-hex string."""
    if len(raw8) != 8:
        raise ValueError("ACCOUNT_ID field must be 8 bytes")
    val = int.from_bytes(raw8, "little")
    return f"{val:016x}"


@dataclass
class SfoEntry:
    key: str
    fmt: int
    used_len: int
    max_len: int
    value_bytes: bytearray
    value: str | int | bytes
    index_pos: int
    data_pos: int
    dirty: bool = False


@dataclass
class SfoData:
    entries: list[SfoEntry]
    fields: dict[str, str | int | bytes]
    title_id: str
    account_id_canonical: str
    savedata_directory: str


@dataclass
class ReregionResult:
    from_title_id: str
    to_title_id: str
    sfo_files_patched: int
    total_id_hits: int
    output_zip: Path


def parse_sfo(buf: bytes) -> SfoData:
    if len(buf) < 20 or buf[:4] != SFO_MAGIC:
        raise ValueError("Invalid param.sfo (bad magic)")
    key_off, data_off, count = struct.unpack_from("<III", buf, 8)
    if count > (len(buf) - 20) // 16 or key_off < 20 + count * 16 or key_off >= data_off or data_off > len(buf):
        raise ValueError("Invalid param.sfo header offsets")

    entries: list[SfoEntry] = []
    fields: dict[str, str | int | bytes] = {}
    for i in range(count):
        base = 20 + i * 16
        k_off, fmt, used_len, max_len, d_off = struct.unpack_from("<HHIII", buf, base)
        key_start = key_off + k_off
        if key_start >= data_off:
            raise ValueError("Invalid param.sfo key offset")
        key_end = buf.find(b"\x00", key_start, data_off)
        if key_end < 0:
            raise ValueError("Unterminated param.sfo key")
        key = buf[key_start:key_end].decode("ascii", errors="strict")
        val_start = data_off + d_off
        if used_len > max_len or val_start + max_len > len(buf):
            raise ValueError(f"Invalid param.sfo data bounds for {key}")
        raw = bytearray(buf[val_start : val_start + max_len])
        if fmt == FMT_UTF8:
            nul = raw.find(0)
            end = used_len if nul < 0 else min(nul, used_len)
            value: str | int | bytes = bytes(raw[:end]).decode("utf-8", errors="replace")
        elif fmt == FMT_INT:
            if max_len < 4:
                raise ValueError(f"Invalid int param size for {key}")
            value = struct.unpack_from("<I", raw, 0)[0]
        else:
            value = bytes(raw[:used_len])

        entries.append(
            SfoEntry(
                key=key,
                fmt=fmt,
                used_len=used_len,
                max_len=max_len,
                value_bytes=raw,
                value=value,
                index_pos=base,
                data_pos=val_start,
                dirty=False,
            )
        )
        fields[key] = value

    title_id = str(fields.get("TITLE_ID", "") or "")
    savedata_directory = str(fields.get("SAVEDATA_DIRECTORY", "") or "")
    account_raw = fields.get("ACCOUNT_ID")
    account_id_canonical = ""
    if isinstance(account_raw, bytes) and len(account_raw) >= 8:
        account_id_canonical = sfo_bytes_to_canonical(account_raw[:8])

    return SfoData(
        entries=entries,
        fields=fields,
        title_id=title_id,
        account_id_canonical=account_id_canonical,
        savedata_directory=savedata_directory,
    )


def _patch_string_entry(entry: SfoEntry, value: str) -> None:
    enc = value.encode("utf-8")
    if len(enc) + 1 > entry.max_len:
        raise ValueError(
            f"{entry.key}: {value!r} needs {len(enc) + 1} bytes, max is {entry.max_len}"
        )
    buf = bytearray(entry.max_len)
    buf[: len(enc)] = enc
    entry.value_bytes = buf
    entry.used_len = len(enc) + 1
    entry.value = value
    entry.dirty = True


def _build_sfo(entries: list[SfoEntry], original_buf: bytes) -> bytes:
    out = bytearray(original_buf)
    for entry in entries:
        if not entry.dirty:
            continue
        struct.pack_into("<I", out, entry.index_pos + 4, entry.used_len)
        v = entry.value_bytes[: entry.max_len]
        out[entry.data_pos : entry.data_pos + len(v)] = v
        if len(v) < entry.max_len:
            out[entry.data_pos + len(v) : entry.data_pos + entry.max_len] = b"\x00" * (
                entry.max_len - len(v)
            )
    return bytes(out)


def _replace_id_everywhere(buf: bytes, from_id: str, to_id: str) -> tuple[bytes, int]:
    from_b = from_id.encode("ascii")
    to_b = to_id.encode("ascii")
    if not from_b or len(from_b) != len(to_b):
        raise ValueError(f"Title ID lengths must match and be non-empty ({from_id!r} vs {to_id!r})")
    hits = buf.count(from_b)
    return buf.replace(from_b, to_b), hits


def patch_sfo_title_id(buf: bytes, from_title_id: str, to_title_id: str) -> tuple[bytes, int]:
    from_id = from_title_id.strip().upper()
    to_id = to_title_id.strip().upper()
    if not PPSA_RE.fullmatch(from_id) or not PPSA_RE.fullmatch(to_id):
        raise ValueError("Both source and target Title IDs must match PPSA#####")

    parsed = parse_sfo(buf)
    if not parsed.title_id:
        raise ValueError("param.sfo has no TITLE_ID field")
    if parsed.title_id.upper() != from_id:
        raise ValueError(
            f"param.sfo TITLE_ID is {parsed.title_id!r}, expected {from_id!r}"
        )

    title_entry = next((e for e in parsed.entries if e.key == "TITLE_ID"), None)
    if title_entry is None:
        raise ValueError("param.sfo has no TITLE_ID entry")
    _patch_string_entry(title_entry, to_id)

    swept, hits = _replace_id_everywhere(buf, parsed.title_id, to_id)
    out = _build_sfo(parsed.entries, swept)
    return out, hits


def _validate_archive_name(name: str, is_dir: bool = False) -> str:
    normalized = name.replace("\\", "/")
    parts = PurePosixPath(normalized).parts
    if (
        not normalized
        or normalized.startswith("/")
        or "\x00" in normalized
        or ".." in parts
        or (parts and parts[0].endswith(":"))
        or PureWindowsPath(name).drive
        or any(":" in p for p in parts)
    ):
        raise ValueError(f"Unsafe archive path: {name!r}")
    out = "/".join(parts) + ("/" if is_dir else "")
    if len(out.encode("utf-8")) >= 512:
        raise ValueError(f"Archive path too long for local worker: {name!r}")
    return out


def _strip_enclosing_save_dirs(
    entries: list[tuple[ZipInfo, str, bool, int]],
) -> list[tuple[ZipInfo, str, bool, int]]:
    """Unwrap enclosing <savename>/ wrapper dirs so sce_sys/param.sfo sits at ZIP root.

    worker.c's flatten_single_save_directory() checks files/sce_sys/param.sfo only before
    its loop; when a decrypted container holds only sce_sys/ + chives.json sidecar under
    <savename>/, a second loop iteration flattens sce_sys/ into files/ and breaks encrypt.
    """
    current = list(entries)
    while current:
        if any(not is_dir and name.lower() == "sce_sys/param.sfo" for _, name, is_dir, _ in current):
            break
        top_levels = {name.rstrip("/").split("/", 1)[0] for _, name, _, _ in current if name.rstrip("/")}
        if len(top_levels) != 1:
            break
        top = next(iter(top_levels))
        if top.lower() == "sce_sys":
            break
        prefix = f"{top}/"
        if not any(
            not is_dir
            and name.startswith(prefix)
            and (
                name[len(prefix) :].lower() == "sce_sys/param.sfo"
                or name[len(prefix) :].lower().endswith("/sce_sys/param.sfo")
            )
            for _, name, is_dir, _ in current
        ):
            break
        stripped: list[tuple[ZipInfo, str, bool, int]] = []
        for item, name, is_dir, mode in current:
            new_name = name[len(prefix) :] if name.startswith(prefix) else name
            if is_dir and not new_name:
                continue
            stripped.append((item, new_name, is_dir, mode))
        current = stripped
    return current


def reregion_decrypted_zip(
    input_zip: Path,
    output_zip: Path,
    from_title_id: str,
    to_title_id: str,
) -> ReregionResult:
    """Patch every sce_sys/param.sfo in a decrypted PS5 save ZIP and repack as classic ZIP_STORED."""
    input_zip = Path(input_zip)
    output_zip = Path(output_zip)
    output_zip.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=output_zip.name + ".", suffix=".tmp", dir=output_zip.parent)
    os.close(fd)
    tmp_path = Path(tmp_name)

    sfo_count = 0
    total_hits = 0
    total_bytes = 22
    entry_count = 0

    try:
        with ZipFile(input_zip, "r") as src, ZipFile(tmp_path, "w", compression=ZIP_STORED, allowZip64=False) as dst:
            validated: list[tuple[ZipInfo, str, bool, int]] = []
            for item in src.infolist():
                mode = item.external_attr >> 16
                if stat.S_ISLNK(mode):
                    raise ValueError(f"Symlink entries are not supported: {item.filename}")
                is_dir = item.is_dir() or stat.S_IFMT(mode) == stat.S_IFDIR
                clean_name = _validate_archive_name(item.filename, is_dir=is_dir)
                validated.append((item, clean_name, is_dir, mode))

            for item, clean_name, is_dir, mode in _strip_enclosing_save_dirs(validated):
                if is_dir:
                    zi = ZipInfo(clean_name)
                    zi.compress_type = ZIP_STORED
                    zi.external_attr = (mode or (stat.S_IFDIR | 0o755)) << 16 | 0x10
                    dst.writestr(zi, b"")
                    entry_count += 1
                    total_bytes += 76 + 2 * len(clean_name.encode("utf-8"))
                    continue

                data = src.read(item)
                if clean_name.lower() == "param.sfo" or clean_name.lower().endswith("/param.sfo"):
                    data, hits = patch_sfo_title_id(data, from_title_id, to_title_id)
                    sfo_count += 1
                    total_hits += hits

                entry_count += 1
                total_bytes += len(data) + 76 + 2 * len(clean_name.encode("utf-8"))
                if entry_count >= CLASSIC_ZIP_ENTRIES or total_bytes > CLASSIC_ZIP_SIZE:
                    raise ValueError("Save exceeds classic 4 GiB / 65535-entry local worker limit")

                zi = ZipInfo(clean_name)
                zi.compress_type = ZIP_STORED
                zi.file_size = len(data)
                zi.external_attr = (mode or (stat.S_IFREG | 0o644)) << 16
                with dst.open(zi, "w", force_zip64=False) as out_stream:
                    out_stream.write(data)

        if sfo_count == 0:
            raise ValueError("No param.sfo found in decrypted save ZIP")
        os.replace(tmp_path, output_zip)
    finally:
        tmp_path.unlink(missing_ok=True)

    return ReregionResult(
        from_title_id=from_title_id.upper(),
        to_title_id=to_title_id.upper(),
        sfo_files_patched=sfo_count,
        total_id_hits=total_hits,
        output_zip=output_zip,
    )


def pack_classic_stored_zip(files: list[tuple[str, Path]], output_zip: Path) -> Path:
    """Pack local files into a classic ZIP_STORED archive (< 4 GiB) for garlic-local-worker."""
    if not files:
        raise ValueError("At least one file is required to build a classic archive")
    output_zip = Path(output_zip)
    output_zip.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=output_zip.name + ".", suffix=".tmp", dir=output_zip.parent)
    os.close(fd)
    tmp_path = Path(tmp_name)

    total_bytes = 22
    try:
        with ZipFile(tmp_path, "w", compression=ZIP_STORED, allowZip64=False) as dst:
            for arcname, src_path in files:
                src_path = Path(src_path)
                clean_name = _validate_archive_name(arcname, is_dir=False)
                size = src_path.stat().st_size
                total_bytes += size + 76 + 2 * len(clean_name.encode("utf-8"))
                if total_bytes > CLASSIC_ZIP_SIZE:
                    raise ValueError("Archive exceeds classic 4 GiB local worker limit")
                zi = ZipInfo(clean_name)
                zi.compress_type = ZIP_STORED
                zi.file_size = size
                zi.external_attr = (stat.S_IFREG | 0o644) << 16
                with src_path.open("rb") as f_in, dst.open(zi, "w", force_zip64=False) as f_out:
                    shutil.copyfileobj(f_in, f_out, length=0x200000)
        os.replace(tmp_path, output_zip)
    finally:
        tmp_path.unlink(missing_ok=True)
    return output_zip


def inspect_decrypted_zip_sfo(zip_path: Path) -> dict:
    """Inspect param.sfo metadata inside a decrypted ZIP without modifying anything."""
    zip_path = Path(zip_path)
    with ZipFile(zip_path, "r") as zf:
        sfo_names = [
            item.filename
            for item in zf.infolist()
            if not item.is_dir() and (
                item.filename.lower() == "param.sfo"
                or item.filename.lower().endswith("/param.sfo")
            )
        ]
        if not sfo_names:
            raise ValueError("No param.sfo found in decrypted archive")
        preferred = next(
            (n for n in sfo_names if n.lower().endswith("sce_sys/param.sfo")),
            sfo_names[0],
        )
        parsed = parse_sfo(zf.read(preferred))
        return {
            "title_id": parsed.title_id,
            "account_id_canonical": parsed.account_id_canonical,
            "savedata_directory": parsed.savedata_directory,
            "sfo_paths": sfo_names,
        }
