# PS5 Save Transfer

A local, couch-friendly web app for moving PS5 game saves back and forth between a **Stock PS5** and a **Modded (jailbroken) PS5** on your home network — no PSN cloud saves and no external servers required.

## What It Automates
- **Backup before mutating:** Automatically backs up target saves (when present) and source saves before any change.
- **Local decrypt, re-region, & re-encrypt:** Uses ports `8082` / `9022` / `9023` on your Modded PS5 (provided by the all-in-one `ps5-save-transfer.elf` payload) and a local Python port of `re-region-web`'s byte-exact `param.sfo` patcher + offline `titles.db` so modern CoW (`fs_ext`) PS5 saves keep their geometry and patched Title ID.
- **Account ID discovery:** Clickable user pickers on both Stock and Modded PS5s, automatic `param.sfo` / PS4 USB (`PS4/SAVEDATA/<16-hex>`) scanner, and one-click Stock Data Transfer pairing (`GarlicTransfer Pairing`).
- **Single-session Stock browse & transfer:** On **Stock → Modded**, connect once to see all Stock games and download your selection in that same session (no extra reboot).
- **Auto-matched games:** Automatically detects games on both consoles (same-region and cross-region siblings via `titles.db`) and shows a visual `FROM ══▶ TO` preview before transferring.
- **Unplayed games on Stock PS5:** Uses `GarlicTransfer`'s external-save path to stage saves for games never launched on your Stock PS5 yet.
- **Confirmation-gated backups:** Completed transfers stay in **Pending Confirmation** until you launch the game and click **Confirm Working** (which removes the redundant source copy and prunes older confirmed backups to your retention limit) or **Revert to Backup**.

## Prerequisites
1. **Modded PS5** on your LAN:
   - Load the single all-in-one payload **[ps5-save-transfer.elf](ps5_payload/dist/ps5-save-transfer.elf)** once (also downloadable from **Settings** inside the web app). It serves SaveMgr HTTP (`:8082`), PPR Key Oracle (`:9022`), and Save Crypto Worker (`:9023`) from one ELF with shared mount locking — no `elfldr` or separate SaveMgr/Worker payloads needed.
   - **Install via PS5 Payload Manager:** In Payload Manager → **Settings**, enable **Multiple Payload Sources**, then go to **Manage Sources → + Add Source** and add either:
     - GitHub: `https://raw.githubusercontent.com/Latif17/ps5-save-transfer/main/payloads.json`
     - Or local LAN (while `./start.sh` is running): `http://<mac-ip>:8787/payloads.json`
   - *(Legacy mode still works if you run `garlic-savemgr` + `elfldr` separately — the app auto-deploys `garlic-local-worker.elf` if `:9022/:9023` are closed.)*
2. **Stock PS5** on the same LAN.
3. **macOS** with Python 3.10+ (`.venv` already configured if set up with `/opt/homebrew/bin/python3`).

## Quick Start
```bash
./start.sh
```
Open `http://localhost:8787` on your Mac — or open the printed `http://<mac-ip>:8787` URL on your phone while sitting at your PS5.

### First-Time Setup
1. Load `ps5-save-transfer.elf` on your Modded PS5.
2. Open **Settings**, click **Discover PS5s on LAN** to fill your Stock & Modded PS5 IPs.
3. Under **Modded PS5**, click **Load Users** and click your profile (fills both User ID and Account ID).
4. Under **Stock PS5**, either click **Pair Stock PS5 (No ID Needed)**, upload a `param.sfo` / scan a PS4 USB `SAVEDATA` folder, or enter your PSN Account ID, then click **Save Settings**.
5. On the **Transfer** tab, pick **Stock → Modded** or **Modded → Stock**, click your game (or **Connect to Stock PS5 & Pick Live (1 Session)**), review the `FROM ══▶ TO` flow, and start.

### Important Stock PS5 Prompt Difference
- **Downloading from Stock PS5 (`Stock → Modded` or Stock backup):** Press the physical **Stock PS5 power button** briefly until it beeps when prompted.
- **Uploading to Stock PS5 (`Modded → Stock` or Stock revert):**
  1. Delete the existing save for that game on Stock PS5 first (*Settings → Saved Data and Game/App Settings → Saved Data (PS5) → Upload or Delete from Console Storage → Delete*).
  2. Open *Settings → System → System Software → Data Transfer → Continue → select `PS5SaveTransfer`*.
  3. On the **Select Data** screen, check **ONLY User Data**, **UNCHECK Console Settings**, then press **Next → Start Transfer**.
  4. **Do NOT press the Stock PS5 power button** when asked (your Mac sends the source signal automatically).

## Rebuilding the Unified Modded PS5 Payload
Requires Docker Desktop running locally:
```bash
./ps5_payload/build.sh
```
This outputs `ps5_payload/dist/ps5-save-transfer.elf`.

## Running Tests
```bash
.venv/bin/pytest -v
```
