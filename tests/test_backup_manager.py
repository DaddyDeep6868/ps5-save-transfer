from pathlib import Path

from app.backup_manager import BackupManager


def test_backup_lifecycle_confirmation_and_pruning(tmp_path: Path) -> None:
    mgr = BackupManager(tmp_path / "backups")

    # Create first bundle (pending_confirmation)
    b1 = mgr.create_bundle("stock_to_modded", "PPSA01547", "PPSA38500", "5198e6c7ffcf1132", "2ce94b4d2e264c29", "modded")
    b1_dir = mgr.bundle_dir(b1.id)
    (b1_dir / "source" / "sdimg_0").write_bytes(b"SRC1")
    (b1_dir / "target" / "sdimg_0").write_bytes(b"TGT1")
    (b1_dir / "converted" / "sdimg_0").write_bytes(b"CONV1")
    mgr.record_files(b1.id, "source", [b1_dir / "source" / "sdimg_0"])
    mgr.record_files(b1.id, "target", [b1_dir / "target" / "sdimg_0"])
    m1 = mgr.mark_pending_confirmation(b1.id)
    assert m1.status == "pending_confirmation"
    assert not (b1_dir / "converted").exists()
    assert (b1_dir / "source" / "sdimg_0").is_file()
    assert (b1_dir / "target" / "sdimg_0").is_file()

    # Create a failed bundle and another pending bundle — neither may ever be pruned
    b_fail = mgr.create_bundle("stock_to_modded", "PPSA01547", "PPSA38500", "5198e6c7ffcf1132", "2ce94b4d2e264c29", "modded")
    mgr.mark_failed(b_fail.id, "boom")

    b_other = mgr.create_bundle("stock_to_modded", "PPSA99999", "PPSA99998", "5198e6c7ffcf1132", "2ce94b4d2e264c29", "modded")
    mgr.mark_pending_confirmation(b_other.id)

    # Confirm b1 with keep_last_confirmed=1 -> removes source/, keeps target/
    res1 = mgr.confirm_bundle(b1.id, keep_last_confirmed=1)
    assert res1["pruned"] == []
    assert not (b1_dir / "source").exists()
    assert (b1_dir / "target" / "sdimg_0").is_file()

    # Second bundle for same game -> confirm -> prunes b1, preserves b_fail & b_other
    b2 = mgr.create_bundle("stock_to_modded", "PPSA01547", "PPSA38500", "5198e6c7ffcf1132", "2ce94b4d2e264c29", "modded")
    b2_dir = mgr.bundle_dir(b2.id)
    (b2_dir / "source" / "sdimg_0").write_bytes(b"SRC2")
    (b2_dir / "target" / "sdimg_0").write_bytes(b"TGT2")
    mgr.record_files(b2.id, "source", [b2_dir / "source" / "sdimg_0"])
    mgr.record_files(b2.id, "target", [b2_dir / "target" / "sdimg_0"])
    mgr.mark_pending_confirmation(b2.id)
    res2 = mgr.confirm_bundle(b2.id, keep_last_confirmed=1)
    assert res2["pruned"] == [b1.id]
    assert not b1_dir.exists()
    assert b2_dir.exists()
    assert mgr.bundle_dir(b_fail.id).exists()
    assert mgr.bundle_dir(b_other.id).exists()

    # Third bundle confirmed with keep_last_confirmed=0 -> removes itself and b2 immediately
    b3 = mgr.create_bundle("stock_to_modded", "PPSA01547", "PPSA38500", "5198e6c7ffcf1132", "2ce94b4d2e264c29", "modded")
    mgr.mark_pending_confirmation(b3.id)
    res3 = mgr.confirm_bundle(b3.id, keep_last_confirmed=0)
    assert set(res3["pruned"]) == {b2.id, b3.id}
    assert not b2_dir.exists()
    assert not mgr.bundle_dir(b3.id).exists()
    assert mgr.bundle_dir(b_fail.id).exists()
    assert mgr.bundle_dir(b_other.id).exists()

    listing = mgr.list_bundles()
    assert len(listing["bundles"]) == 2
    assert listing["total_size_bytes"] >= 0
