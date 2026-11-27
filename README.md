# PS5 Save Transfer

A local, couch-friendly web app for moving PS5 game saves back and forth between a **Stock PS5** and a **Modded (jailbroken) PS5** on your home network — no PSN cloud saves and no external servers required.

## What It Automates
- **Backup before mutating:** Automatically backs up target saves (when present) and source saves before any change.
- **Local decrypt, re-region, & re-encrypt:** Uses `garlic-local-worker.elf` (`:9023`) on your modded PS5 and a local Python port of `re-region-web`'s byte-exact `param.sfo` patcher + offline `titles.db` so modern CoW (`fs_ext`) PS5 saves keep their geometry and patched Title ID.
- **Account ID conversion:** Fast-path resign when Title IDs match; full decrypt → patch SFO → re-encrypt when Title IDs differ.
- **Unplayed games on Stock PS5:** Uses `GarlicTransfer`'s external-save path to stage saves for games never launched on your Stock PS5 yet.
- **Confirmation-gated backups:** Completed transfers stay in **Pending Confirmation** until you launch the game and click **Confirm Working** (which removes the redundant source copy and prunes older confirmed backups to your retention limit) or **Revert to Backup**.

## Prerequisites
1. **Modded PS5** on your LAN with:
   - `garlic-savemgr` running (port `8082`).
   - ELF payload loader running on port `9021` (the app auto-deploys `garlic-local-worker.elf` for ports `9022`/`9023` when needed).
2. **Stock PS5** on the same LAN.
3. **macOS** with Python 3.10+ (`.venv` already configured if set up with `/opt/homebrew/bin/python3`).

## Quick Start
```bash
./start.sh
```
Open `http://localhost:8787` on your Mac — or open the printed `http://<mac-ip>:8787` URL on your phone while sitting at your PS5.

### First-Time Setup
1. Open **Settings**, click **Discover PS5s on LAN** (or enter your Stock & Modded PS5 IPs), verify your Account IDs (`5198e6c7ffcf1132` for Stock, `2ce94b4d2e264c29` for Modded), and **Save Settings**.
2. Click **Sync Stock Profile** in the top bar (briefly press the **Stock PS5 power button** if prompted). This caches your Stock user profile and existing saves.
3. On the **Transfer** tab, pick a saved pair (e.g. `PPSA01547 ↔ PPSA38500`) or search any game, pick your direction, and click **Start Transfer**.

### Important Stock PS5 Prompt Difference
- **Downloading from Stock PS5 (`Stock → Modded` or Stock backup):** Press the physical **Stock PS5 power button** briefly until it beeps when prompted.
- **Uploading to Stock PS5 (`Modded → Stock` or Stock revert):** Delete the old save on Stock if instructed, open *Settings → System → System Software → Data Transfer → Continue → select `PS5SaveTransfer` → Start transfer*, and **do NOT press the Stock PS5 power button** (your Mac sends the source signal automatically).

## Running Tests
```bash
.venv/bin/pytest -v
```
