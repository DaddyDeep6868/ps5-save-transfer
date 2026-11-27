from pathlib import Path

import pytest
from pydantic import ValidationError

from app.config_store import ConfigStore
from app.models import AppConfig, GamePairCreate
from app.titles_db import TitlesDB

VENDOR_TITLES_DB = Path(__file__).resolve().parent.parent / "vendor" / "re_region" / "titles.db"


def test_default_config_seeds_expected_values(tmp_path: Path) -> None:
    store = ConfigStore(tmp_path / "config.json")
    cfg = store.load()
    assert cfg.stock.account_id_hex == "5198e6c7ffcf1132"
    assert cfg.modded.account_id_hex == "2ce94b4d2e264c29"
    assert cfg.keep_last_confirmed == 1
    assert len(cfg.game_pairs) == 1
    assert cfg.game_pairs[0].stock_title_id == "PPSA01547"
    assert cfg.game_pairs[0].modded_title_id == "PPSA38500"
    assert (tmp_path / "config.json").is_file()


def test_config_roundtrip_and_validation(tmp_path: Path) -> None:
    store = ConfigStore(tmp_path / "config.json")
    cfg = store.load()
    cfg.stock.ip = "192.168.1.50"
    cfg.modded.ip = "192.168.1.60"
    cfg.keep_last_confirmed = 3
    store.save(cfg)

    reloaded = store.load()
    assert reloaded.stock.ip == "192.168.1.50"
    assert reloaded.modded.ip == "192.168.1.60"
    assert reloaded.keep_last_confirmed == 3

    pair = store.add_game_pair(
        GamePairCreate(label="Test Game", stock_title_id="ppsa01234", modded_title_id="ppsa05678")
    )
    assert pair.stock_title_id == "PPSA01234"
    assert pair.modded_title_id == "PPSA05678"
    assert store.delete_game_pair(pair.id) is True
    assert store.delete_game_pair(pair.id) is False

    with pytest.raises(ValidationError):
        AppConfig(stock={"account_id_hex": "not-hex"})

    # Decimal PSN Account IDs are normalized to 16-char canonical hex
    dec_cfg = AppConfig(stock={"account_id_hex": "3607893473977866321"})
    assert dec_cfg.stock.account_id_hex == "3211cfffc7e69851"

    with pytest.raises(ValidationError):
        AppConfig(keep_last_confirmed=99)

    with pytest.raises(ValidationError):
        GamePairCreate(label="Bad", stock_title_id="CUSA12345", modded_title_id="PPSA38500")


def test_titles_db_lookup_siblings_and_search() -> None:
    db = TitlesDB(VENDOR_TITLES_DB)
    row = db.lookup("ppsa01547")
    assert row is not None
    assert row["title_id"] == "PPSA01547"

    siblings = db.siblings("PPSA01547")
    sibling_ids = {s["title_id"] for s in siblings}
    assert "PPSA38500" in sibling_ids
    assert "PPSA01547" not in sibling_ids
    assert all(s["title_id"].startswith("PPSA") for s in siblings)

    results = db.search("PPSA38500")
    assert any(r["title_id"] == "PPSA38500" for r in results)
    assert db.search("") == []
    assert db.lookup("PPSA999999") is None
