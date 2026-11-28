#!/usr/bin/env python3
"""Generate C byte arrays (ps5st_assets.h / ps5st_assets.c) for the standalone PS5 ELF."""

from __future__ import annotations

import argparse
import os
import sqlite3
import tempfile
import zlib
from pathlib import Path


def build_ps5_titles_db(src_db: Path) -> bytes:
    """Extract only PS5 (PPSA*) rows into a vacuumed SQLite database."""
    fd, tmp_name = tempfile.mkstemp(prefix="ps5_titles_", suffix=".db")
    os.close(fd)
    tmp_path = Path(tmp_name)
    try:
        src = sqlite3.connect(f"file:{src_db.resolve()}?mode=ro", uri=True)
        dst = sqlite3.connect(str(tmp_path))
        try:
            dst.execute(
                """
                CREATE TABLE titles (
                    title_id TEXT PRIMARY KEY,
                    name TEXT NOT NULL,
                    platform TEXT NOT NULL,
                    content_id TEXT,
                    concept_id INTEGER,
                    region TEXT
                )
                """
            )
            rows = src.execute(
                "SELECT title_id, name, platform, content_id, concept_id, region "
                "FROM titles WHERE platform = 'ps5' OR title_id LIKE 'PPSA%'"
            ).fetchall()
            dst.executemany(
                "INSERT OR REPLACE INTO titles (title_id, name, platform, content_id, concept_id, region) "
                "VALUES (?, ?, ?, ?, ?, ?)",
                rows,
            )
            dst.execute("CREATE INDEX IF NOT EXISTS idx_titles_concept ON titles(concept_id)")
            dst.execute("CREATE INDEX IF NOT EXISTS idx_titles_name ON titles(name)")
            dst.commit()
            dst.execute("VACUUM")
        finally:
            dst.close()
            src.close()
        return tmp_path.read_bytes()
    finally:
        tmp_path.unlink(missing_ok=True)


def deflate_raw(data: bytes) -> bytes:
    comp = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=-15)
    return comp.compress(data) + comp.flush()


def format_c_array(name: str, data: bytes) -> str:
    lines = [f"const unsigned char {name}[] = {{"]
    for off in range(0, len(data), 16):
        chunk = data[off : off + 16]
        hex_bytes = ", ".join(f"0x{b:02x}" for b in chunk)
        lines.append(f"    {hex_bytes},")
    lines.append("};")
    lines.append(f"const unsigned int {name}_len = {len(data)}u;")
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate embedded C assets for ps5-save-transfer.elf")
    parser.add_argument("--repo-root", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()

    repo = args.repo_root.resolve()
    out_dir = args.out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    index_html = (repo / "app" / "static" / "index.html").read_bytes()
    app_js = (repo / "app" / "static" / "app.js").read_bytes()
    style_css = (repo / "app" / "static" / "style.css").read_bytes()
    single_save_db = (repo / "vendor" / "garlic_transfer" / "poc" / "templates" / "single-save.db").read_bytes()
    titles_raw = build_ps5_titles_db(repo / "vendor" / "re_region" / "titles.db")
    titles_deflate = deflate_raw(titles_raw)

    header = """#ifndef PS5ST_ASSETS_H
#define PS5ST_ASSETS_H

extern const unsigned char ps5st_asset_index_html[];
extern const unsigned int ps5st_asset_index_html_len;

extern const unsigned char ps5st_asset_app_js[];
extern const unsigned int ps5st_asset_app_js_len;

extern const unsigned char ps5st_asset_style_css[];
extern const unsigned int ps5st_asset_style_css_len;

extern const unsigned char ps5st_asset_single_save_db[];
extern const unsigned int ps5st_asset_single_save_db_len;

extern const unsigned char ps5st_asset_titles_db_deflate[];
extern const unsigned int ps5st_asset_titles_db_deflate_len;
extern const unsigned int ps5st_asset_titles_db_uncompressed_len;

#endif
"""

    c_parts = [
        '#include "ps5st_assets.h"',
        "",
        format_c_array("ps5st_asset_index_html", index_html),
        "",
        format_c_array("ps5st_asset_app_js", app_js),
        "",
        format_c_array("ps5st_asset_style_css", style_css),
        "",
        format_c_array("ps5st_asset_single_save_db", single_save_db),
        "",
        format_c_array("ps5st_asset_titles_db_deflate", titles_deflate),
        f"const unsigned int ps5st_asset_titles_db_uncompressed_len = {len(titles_raw)}u;",
        "",
    ]

    (out_dir / "ps5st_assets.h").write_text(header, encoding="utf-8")
    (out_dir / "ps5st_assets.c").write_text("\n".join(c_parts), encoding="utf-8")
    print(
        f"[assets] index={len(index_html)}B app.js={len(app_js)}B css={len(style_css)}B "
        f"single-save={len(single_save_db)}B titles.db={len(titles_raw)}B -> deflate={len(titles_deflate)}B"
    )


if __name__ == "__main__":
    main()
