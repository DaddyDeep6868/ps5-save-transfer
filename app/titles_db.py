from __future__ import annotations

import sqlite3
from contextlib import closing
from pathlib import Path


class TitlesDB:
    """Read-only lookup helper for vendored re-region-web titles.db."""

    def __init__(self, db_path: Path) -> None:
        self.db_path = Path(db_path)

    def _connect(self) -> sqlite3.Connection:
        return sqlite3.connect(f"file:{self.db_path.resolve()}?mode=ro", uri=True)

    def lookup(self, title_id: str) -> dict | None:
        tid = title_id.strip().upper()
        if not tid or not self.db_path.is_file():
            return None
        with closing(self._connect()) as conn:
            conn.row_factory = sqlite3.Row
            row = conn.execute(
                "SELECT title_id, name, platform, region, concept_id "
                "FROM titles WHERE title_id = ? LIMIT 1",
                (tid,),
            ).fetchone()
            return dict(row) if row else None

    def siblings(self, title_id: str) -> list[dict]:
        row = self.lookup(title_id)
        if not row:
            return []
        tid = row["title_id"]
        prefix = tid[:4].upper()
        with closing(self._connect()) as conn:
            conn.row_factory = sqlite3.Row
            if row["concept_id"] is not None:
                rows = conn.execute(
                    "SELECT title_id, name, platform, region, concept_id "
                    "FROM titles WHERE concept_id = ? AND title_id != ? "
                    "ORDER BY region, title_id",
                    (row["concept_id"], tid),
                ).fetchall()
            else:
                rows = conn.execute(
                    "SELECT title_id, name, platform, region, concept_id "
                    "FROM titles WHERE name = ? AND title_id != ? "
                    "ORDER BY region, title_id LIMIT 50",
                    (row["name"], tid),
                ).fetchall()
        return [
            dict(r)
            for r in rows
            if (r["title_id"] or "")[:4].upper() == prefix
        ]

    def search(self, query: str, limit: int = 25, platform_prefix: str = "PPSA") -> list[dict]:
        q = query.strip()
        if not q or not self.db_path.is_file():
            return []
        limit = max(1, min(int(limit), 100))
        pattern = f"%{q}%"
        prefix_pattern = f"{platform_prefix.upper()}%" if platform_prefix else "%"
        with closing(self._connect()) as conn:
            conn.row_factory = sqlite3.Row
            rows = conn.execute(
                "SELECT title_id, name, platform, region, concept_id "
                "FROM titles "
                "WHERE title_id LIKE ? AND (title_id LIKE ? OR name LIKE ?) "
                "ORDER BY CASE WHEN title_id = ? THEN 0 ELSE 1 END, name, region, title_id "
                "LIMIT ?",
                (prefix_pattern, pattern, pattern, q.upper(), limit),
            ).fetchall()
        return [dict(r) for r in rows]
