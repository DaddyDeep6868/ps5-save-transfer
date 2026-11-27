from __future__ import annotations

import json
import os
import uuid
from pathlib import Path

from app.models import AppConfig, GamePair, GamePairCreate


DEFAULT_PAIRS = [
    GamePair(
        id="default-1",
        label="PPSA01547 ↔ PPSA38500",
        stock_title_id="PPSA01547",
        modded_title_id="PPSA38500",
    )
]


class ConfigStore:
    """Thread-safe atomic JSON store for application configuration."""

    def __init__(self, path: Path) -> None:
        self.path = Path(path)

    def load(self) -> AppConfig:
        if not self.path.is_file():
            cfg = AppConfig(game_pairs=[p.model_copy() for p in DEFAULT_PAIRS])
            self.save(cfg)
            return cfg
        raw = json.loads(self.path.read_text(encoding="utf-8"))
        cfg = AppConfig.model_validate(raw)
        if not cfg.game_pairs and "game_pairs" not in raw:
            cfg.game_pairs = [p.model_copy() for p in DEFAULT_PAIRS]
            self.save(cfg)
        return cfg

    def save(self, cfg: AppConfig) -> AppConfig:
        validated = AppConfig.model_validate(cfg.model_dump())
        self.path.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.path.with_name(f"{self.path.name}.{os.getpid()}.tmp")
        tmp.write_text(json.dumps(validated.model_dump(), indent=2) + "\n", encoding="utf-8")
        os.replace(tmp, self.path)
        return validated

    def update(self, new_cfg: AppConfig) -> AppConfig:
        return self.save(new_cfg)

    def add_game_pair(self, req: GamePairCreate) -> GamePair:
        cfg = self.load()
        pair = GamePair(
            id=f"pair-{uuid.uuid4().hex[:8]}",
            label=req.label.strip(),
            stock_title_id=req.stock_title_id,
            modded_title_id=req.modded_title_id,
        )
        cfg.game_pairs.append(pair)
        self.save(cfg)
        return pair

    def delete_game_pair(self, pair_id: str) -> bool:
        cfg = self.load()
        before = len(cfg.game_pairs)
        cfg.game_pairs = [p for p in cfg.game_pairs if p.id != pair_id]
        if len(cfg.game_pairs) == before:
            return False
        self.save(cfg)
        return True
