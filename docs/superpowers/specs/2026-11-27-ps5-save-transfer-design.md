# Design: PS5 Save Transfer Local Web App

## 1. Intent & Why
Move PS5 game saves back and forth between a **Stock PS5** (Account ID `5198e6c7ffcf1132`, e.g. `PPSA01547`) and a **Modded PS5** (Account ID `2ce94b4d2e264c29`, e.g. `PPSA38500`, Sony servers blocked) over the local network with one simple workflow — replacing the multi-tool, multi-click process across `GarlicTransfer`, `garlic-savemgr`, and `re-region-web` without touching Sony or volunteer servers.

## 2. Goals, Non-Goals, Anti-Goals
- **Goals:**
  - Manually triggered bidirectional transfers (`Stock → Modded` and `Modded → Stock`) for PS5 (`PPSA*`) saves.
  - Multi-game support: pre-configured with `PPSA01547 ↔ PPSA38500`, plus any other PS5 title — including cross-region pairs (offline sibling lookup via `titles.db`), same-region pairs (skips re-regioning, only resigns Account ID), and games never played yet on either console (using `GarlicTransfer`'s external-save path for unplayed Stock titles).
  - 100% local LAN execution — no PSN, no volunteer HTOS workers, no browser uploads to external websites.
  - Confirmation-gated backup lifecycle: target (when present) and source are backed up locally before anything mutates; temporary staging and `converted/` files are removed immediately after transfer; completed transfers stay `pending_confirmation` until the user verifies in-game and clicks **Confirm Working** (which removes `source/` and prunes older confirmed backups to `keep_last_confirmed`) or **Revert to Backup**.
  - Mobile-friendly local web UI usable from Mac or phone while holding the PS5 controller.
- **Non-Goals:** Trophies, automatic background syncing, PS4 (`CUSA*`) saves in v1, in-save hex editing, Windows/Linux packaging.
- **Anti-Goals:** Deleting/overwriting any target save before verified local backups exist; breaking CoW (`fs_ext`) PS5 saves by losing PFS geometry or silently dropping the patched `TITLE_ID`; leaking data off-LAN; ambiguous Stock PS5 prompts.

## 3. Approaches Considered
1. **Local Web App on Mac (Chosen):** Lightweight Python server + mobile-friendly vanilla HTML/JS UI accessible on LAN.
2. **Interactive Terminal CLI:** Simplest code, but forces walking back and forth to the Mac for menus and prompts.
3. **Fork `GarlicTransfer` Electron App:** Heavy Node/Electron stack, Mac-only, high maintenance burden.

## 4. Architecture & How It Works
- **Local Web Server (`Python 3` + FastAPI/Uvicorn + vanilla HTML/JS):** Binds `0.0.0.0:8787`, prints `localhost` and LAN URL, streams live step progress via SSE, enforces single-job serialization.
- **Stock PS5 Engine (vendored `GarlicTransfer` `poc/`):** DDP console discovery (`dt_discovery.py`), stock metadata & save downloads (`dt_backend.py`), external/multi-file upload staging (`dt_metadata.py` `create_external_save`), and upload serving (`dt_source.py` with `DT_AUTO_POWER=1`).
- **Crypto & Key Engine (`garlic-local-worker.elf`, auto-deployed via `:9021` to Modded PS5):** Port `9022` for PPR transfer keys; port `9023` for local `decrypt`, `encrypt` (preserving CoW `fs_ext` geometry AND applying the patched `param.sfo` + target `ACCOUNT_ID`), and `resign`.
- **Modded PS5 Save Manager Client (`garlic-savemgr` HTTP API `:8082`):** User-scoped save listing (`/api/users`, `/api/saves`), raw encrypted download (`/api/download_raw?idx=N`), direct import (`/api/import_encrypted` + `/api/import_finish`), per-save delete (`/api/delete_save?idx=N`), and `/api/unmount`.
- **Local Re-Regioner (ported from `re-region-web` + `titles.db`):** Byte-exact in-place `sce_sys/param.sfo` patcher preserving all other files and `chives.json` sidecars untouched, repacked as classic `ZIP_STORED`.
- **Verify-before-touch:** Decrypt-checks every converted container via `:9023` to confirm `TITLE_ID` and canonical `ACCOUNT_ID` before touching the target PS5.
