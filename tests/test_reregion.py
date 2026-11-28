from pathlib import Path
from zipfile import ZIP_STORED, ZipFile

import pytest

from app.reregion import (
    canonical_to_sfo_hex,
    inspect_decrypted_zip_sfo,
    parse_sfo,
    patch_sfo_title_id,
    reregion_decrypted_zip,
    sfo_bytes_to_canonical,
)
from tests.conftest import build_synthetic_sfo, make_decrypted_zip_bytes


def test_account_id_endianness_roundtrip() -> None:
    stock_hex = "5198e6c7ffcf1132"
    modded_hex = "2ce94b4d2e264c29"
    assert canonical_to_sfo_hex(stock_hex) == "3211cfffc7e69851"
    assert canonical_to_sfo_hex(modded_hex) == "294c262e4d4be92c"
    assert sfo_bytes_to_canonical(bytes.fromhex("3211cfffc7e69851")) == stock_hex
    assert sfo_bytes_to_canonical(bytes.fromhex("294c262e4d4be92c")) == modded_hex


def test_patch_sfo_bidirectional_and_byte_exact() -> None:
    orig = build_synthetic_sfo(
        "PPSA01547",
        "5198e6c7ffcf1132",
        extra_utf8={"CONTENT_ID": "EP0000-PPSA01547_00-0000000000000000"},
    )
    patched, hits = patch_sfo_title_id(orig, "PPSA01547", "PPSA38500")
    assert len(patched) == len(orig)
    assert hits == 2

    parsed = parse_sfo(patched)
    assert parsed.title_id == "PPSA38500"
    assert parsed.account_id_canonical == "5198e6c7ffcf1132"
    assert parsed.fields["CONTENT_ID"] == "EP0000-PPSA38500_00-0000000000000000"

    reverted, back_hits = patch_sfo_title_id(patched, "PPSA38500", "PPSA01547")
    assert back_hits == 2
    assert reverted == orig


def test_reregion_zip_preserves_cow_sidecars_and_uses_zip_stored(tmp_path: Path) -> None:
    sfo = build_synthetic_sfo("PPSA01547", "5198e6c7ffcf1132")
    sidecars = {
        "chives.json": b'{"pfs":{"fs_ext":12},"encrypted_name":"sdimg_save"}',
        "PS5PARAM": b"\x01\x02\x03\x04",
        "PS5KEY": b"\xaa\xbb",
        "savegame.dat": b"MY_SAVE_PAYLOAD",
    }
    in_zip = tmp_path / "in.zip"
    out_zip = tmp_path / "out.zip"
    in_zip.write_bytes(make_decrypted_zip_bytes(sfo, sidecars))

    res = reregion_decrypted_zip(in_zip, out_zip, "PPSA01547", "PPSA38500")
    assert res.sfo_files_patched == 1
    assert res.total_id_hits == 1

    with ZipFile(out_zip, "r") as zf:
        for info in zf.infolist():
            assert info.compress_type == ZIP_STORED
        for k, v in sidecars.items():
            assert zf.read(k) == v

    meta = inspect_decrypted_zip_sfo(out_zip)
    assert meta["title_id"] == "PPSA38500"
    assert meta["account_id_canonical"] == "5198e6c7ffcf1132"


def test_reregion_rejects_bad_inputs(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="bad magic"):
        patch_sfo_title_id(b"NOT_SFO", "PPSA01547", "PPSA38500")

    sfo = build_synthetic_sfo("PPSA01547", "5198e6c7ffcf1132")
    with pytest.raises(ValueError, match="expected 'PPSA99999'"):
        patch_sfo_title_id(sfo, "PPSA99999", "PPSA38500")

    with pytest.raises(ValueError, match="PPSA#####"):
        patch_sfo_title_id(sfo, "PPSA01547", "CUSA12345")

    no_sfo = tmp_path / "nosfo.zip"
    with ZipFile(no_sfo, "w") as zf:
        zf.writestr("save.dat", b"abc")
    with pytest.raises(ValueError, match="No param.sfo"):
        reregion_decrypted_zip(no_sfo, tmp_path / "out.zip", "PPSA01547", "PPSA38500")

    bad_path_zip = tmp_path / "traversal.zip"
    with ZipFile(bad_path_zip, "w") as zf:
        zf.writestr("../evil.txt", b"x")
    with pytest.raises(ValueError, match="Unsafe archive path"):
        reregion_decrypted_zip(bad_path_zip, tmp_path / "out2.zip", "PPSA01547", "PPSA38500")


def test_reregion_zip_flattens_single_save_wrapper_including_sce_sys_only(tmp_path: Path) -> None:
    sfo = build_synthetic_sfo("PPSA38500", "2ce94b4d2e264c29")
    chives = b'{"pfs":{"fs_ext":12},"encrypted_name":"sdimg_SAVEDATA00"}'

    # Case A: sce_sys-only save wrapped in <savename>/ (exact sdimg_SAVEDATA00 failure layout)
    case_a_in = tmp_path / "case_a_in.zip"
    case_a_out = tmp_path / "case_a_out.zip"
    with ZipFile(case_a_in, "w", compression=ZIP_STORED) as zf:
        zf.writestr("sdimg_SAVEDATA00/chives.json", chives)
        zf.writestr("sdimg_SAVEDATA00/sce_sys/param.sfo", sfo)
    reregion_decrypted_zip(case_a_in, case_a_out, "PPSA38500", "PPSA01547")
    with ZipFile(case_a_out, "r") as zf:
        assert {i.filename for i in zf.infolist()} == {"chives.json", "sce_sys/param.sfo"}
        assert all(i.compress_type == ZIP_STORED for i in zf.infolist())
        assert zf.read("chives.json") == chives
        assert parse_sfo(zf.read("sce_sys/param.sfo")).title_id == "PPSA01547"

    # Case B: wrapped save with explicit dir entries + payload file
    case_b_in = tmp_path / "case_b_in.zip"
    case_b_out = tmp_path / "case_b_out.zip"
    with ZipFile(case_b_in, "w", compression=ZIP_STORED) as zf:
        zf.writestr("sdimg_SAVEDATAPlayer/", b"")
        zf.writestr("sdimg_SAVEDATAPlayer/chives.json", chives)
        zf.writestr("sdimg_SAVEDATAPlayer/sce_sys/", b"")
        zf.writestr("sdimg_SAVEDATAPlayer/sce_sys/param.sfo", sfo)
        zf.writestr("sdimg_SAVEDATAPlayer/SAVEDATAPlayer", b"PLAYER_BLOB")
    reregion_decrypted_zip(case_b_in, case_b_out, "PPSA38500", "PPSA01547")
    with ZipFile(case_b_out, "r") as zf:
        file_names = {i.filename for i in zf.infolist() if not i.is_dir()}
        assert file_names == {"chives.json", "sce_sys/param.sfo", "SAVEDATAPlayer"}
        assert zf.read("SAVEDATAPlayer") == b"PLAYER_BLOB"
        assert parse_sfo(zf.read("sce_sys/param.sfo")).title_id == "PPSA01547"

    # Case C: already flat sce_sys-only save must NOT strip sce_sys/
    case_c_in = tmp_path / "case_c_in.zip"
    case_c_out = tmp_path / "case_c_out.zip"
    with ZipFile(case_c_in, "w", compression=ZIP_STORED) as zf:
        zf.writestr("chives.json", chives)
        zf.writestr("sce_sys/param.sfo", sfo)
    reregion_decrypted_zip(case_c_in, case_c_out, "PPSA38500", "PPSA01547")
    with ZipFile(case_c_out, "r") as zf:
        assert {i.filename for i in zf.infolist()} == {"chives.json", "sce_sys/param.sfo"}
        assert parse_sfo(zf.read("sce_sys/param.sfo")).title_id == "PPSA01547"
