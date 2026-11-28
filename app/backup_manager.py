from __future__ import annotations

import hashlib
import json
import os
import shutil
from datetime import datetime, timezone
from pathlib import Path
from typing import Literal

from app.models import BackupFileEntry, BackupManifest


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 256):
            h.update(chunk)
    return h.hexdigest()


def _dir_size(path: Path) -> int:
    if not path.exists():
        return 0
    total = 0
    for root, _, files in os.walk(path):
        for name in files:
            p = Path(root) / name
            if p.is_file():
                total += p.stat().st_size
    return total


class BackupManager:
    """Manages immutable save backup bundles with confirmation-gated pruning."""

    def __init__(self, backups_root: Path) -> None:
        self.backups_root = Path(backups_root)
        self.backups_root.mkdir(parents=True, exist_ok=True)

    def bundle_dir(self, bundle_id: str) -> Path:
        if not bundle_id or "/" in bundle_id or "\\" in bundle_id or ".." in bundle_id:
            raise ValueError(f"Invalid backup bundle id: {bundle_id!r}")
        return self.backups_root / bundle_id

    def _manifest_path(self, bundle_id: str) -> Path:
        return self.bundle_dir(bundle_id) / "manifest.json"

    def _write_manifest(self, manifest: BackupManifest) -> None:
        path = self._manifest_path(manifest.id)
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(f"manifest.{os.getpid()}.tmp")
        tmp.write_text(json.dumps(manifest.model_dump(), indent=2) + "\n", encoding="utf-8")
        os.replace(tmp, path)

    def load_manifest(self, bundle_id: str) -> BackupManifest:
        path = self._manifest_path(bundle_id)
        if not path.is_file():
            raise FileNotFoundError(f"Backup bundle not found: {bundle_id}")
        return BackupManifest.model_validate(json.loads(path.read_text(encoding="utf-8")))

    def create_bundle(
        self,
        direction: Literal["stock_to_modded", "modded_to_stock"],
        src_title_id: str,
        dst_title_id: str,
        src_account_hex: str,
        dst_account_hex: str,
        target_console: Literal["stock", "modded"],
    ) -> BackupManifest:
        now = datetime.now(timezone.utc)
        stamp = now.strftime("%Y%m%d-%H%M%S-%f")[:19]
        bundle_id = f"{stamp}_{direction}_{src_title_id}_to_{dst_title_id}"
        bdir = self.bundle_dir(bundle_id)
        (bdir / "source").mkdir(parents=True, exist_ok=True)
        (bdir / "target").mkdir(parents=True, exist_ok=True)
        (bdir / "converted").mkdir(parents=True, exist_ok=True)

        manifest = BackupManifest(
            id=bundle_id,
            direction=direction,
            created_at=now.isoformat(),
            src_title_id=src_title_id,
            dst_title_id=dst_title_id,
            src_account_hex=src_account_hex,
            dst_account_hex=dst_account_hex,
            target_console=target_console,
            target_existed=False,
            status="in_progress",
        )
        self._write_manifest(manifest)
        return manifest

    def record_files(
        self,
        bundle_id: str,
        bucket: Literal["source", "target"],
        files: list[Path],
    ) -> BackupManifest:
        manifest = self.load_manifest(bundle_id)
        entries = [
            BackupFileEntry(
                name=p.name,
                size=p.stat().st_size,
                sha256=_sha256_file(p),
            )
            for p in sorted(files, key=lambda x: x.name)
        ]
        if bucket == "source":
            manifest.source_files = entries
        else:
            manifest.target_files = entries
            manifest.target_existed = len(entries) > 0
        self._write_manifest(manifest)
        return manifest

    def _remove_subdir(self, bundle_id: str, subdir: str) -> None:
        target = self.bundle_dir(bundle_id) / subdir
        if target.exists():
            shutil.rmtree(target, ignore_errors=True)

    def mark_pending_confirmation(self, bundle_id: str) -> BackupManifest:
        manifest = self.load_manifest(bundle_id)
        self._remove_subdir(bundle_id, "converted")
        manifest.status = "pending_confirmation"
        manifest.error = None
        self._write_manifest(manifest)
        return manifest

    def mark_failed(self, bundle_id: str, error: str) -> BackupManifest:
        manifest = self.load_manifest(bundle_id)
        self._remove_subdir(bundle_id, "converted")
        manifest.status = "failed"
        manifest.error = error
        self._write_manifest(manifest)
        return manifest

    def mark_reverted(self, bundle_id: str) -> BackupManifest:
        manifest = self.load_manifest(bundle_id)
        self._remove_subdir(bundle_id, "converted")
        manifest.status = "reverted"
        self._write_manifest(manifest)
        return manifest

    def cleanup_interrupted_bundles(self) -> list[str]:
        """Mark any leftover in_progress bundles from an interrupted run as failed."""
        recovered: list[str] = []
        for m in self.list_manifests():
            if m.status == "in_progress":
                self.mark_failed(m.id, "Interrupted before completion — safe to delete")
                recovered.append(m.id)
        return recovered

    def confirm_bundle(self, bundle_id: str, keep_last_confirmed: int) -> dict:
        if keep_last_confirmed < 0 or keep_last_confirmed > 10:
            raise ValueError("keep_last_confirmed must be between 0 and 10")
        manifest = self.load_manifest(bundle_id)
        if manifest.status != "pending_confirmation":
            raise ValueError(
                f"Only pending_confirmation backups can be confirmed (current: {manifest.status})"
            )
        # Drop redundant source copy once transfer is confirmed working.
        self._remove_subdir(bundle_id, "source")
        self._remove_subdir(bundle_id, "converted")
        manifest.status = "confirmed"
        manifest.confirmed_at = datetime.now(timezone.utc).isoformat()
        self._write_manifest(manifest)

        pruned = self.prune_confirmed(
            direction=manifest.direction,
            dst_title_id=manifest.dst_title_id,
            keep_last_confirmed=keep_last_confirmed,
        )
        return {"confirmed": bundle_id, "pruned": pruned}

    def prune_confirmed(
        self,
        direction: str,
        dst_title_id: str,
        keep_last_confirmed: int,
    ) -> list[str]:
        confirmed_matching: list[BackupManifest] = []
        for item in self.list_manifests():
            if (
                item.status == "confirmed"
                and item.direction == direction
                and item.dst_title_id == dst_title_id
            ):
                confirmed_matching.append(item)
        confirmed_matching.sort(key=lambda m: m.created_at, reverse=True)
        to_remove = confirmed_matching[keep_last_confirmed:]
        removed_ids: list[str] = []
        for m in to_remove:
            self.delete_bundle(m.id)
            removed_ids.append(m.id)
        return removed_ids

    def delete_bundle(self, bundle_id: str) -> bool:
        bdir = self.bundle_dir(bundle_id)
        if not bdir.exists():
            return False
        shutil.rmtree(bdir)
        return True

    def list_manifests(self) -> list[BackupManifest]:
        out: list[BackupManifest] = []
        if not self.backups_root.is_dir():
            return out
        for child in self.backups_root.iterdir():
            if not child.is_dir():
                continue
            mpath = child / "manifest.json"
            if not mpath.is_file():
                continue
            try:
                out.append(BackupManifest.model_validate(json.loads(mpath.read_text(encoding="utf-8"))))
            except Exception:
                continue
        out.sort(key=lambda m: m.created_at, reverse=True)
        return out

    def list_bundles(self) -> dict:
        items = []
        total_bytes = 0
        for m in self.list_manifests():
            size_bytes = _dir_size(self.bundle_dir(m.id))
            total_bytes += size_bytes
            data = m.model_dump()
            data["size_bytes"] = size_bytes
            items.append(data)
        return {"bundles": items, "total_size_bytes": total_bytes}
