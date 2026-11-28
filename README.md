# PS5 Save Transfer

A local, couch-friendly web app for moving PS5 game saves back and forth between a **Stock PS5** and a **Modded (jailbroken) PS5** on your home network — no PSN cloud saves and no external servers required.

## Two Ways to Run

### Option 1: Standalone on Modded PS5 (No Mac/PC Needed)
Load **[ps5-save-transfer.elf](ps5_payload/dist/ps5-save-transfer.elf)** on your Modded PS5 (via PS5 Payload Manager or `elfldr`) and open **`http://<modded-ps5-ip>:8082/`** directly from your phone or any browser.

- Replaces Garlic SaveMgr's `:8082` web UI with the full **PS5 Save Transfer** web app (`Transfer`, `Backups & Revert`, `Settings`), persistent `/data/ps5-save-transfer/` storage (`config.json`, `backups/`, `stock_profile/`), unpacked PS5 `titles.db`, native `param.sfo` re-regioner, in-process PPR Key Oracle, and native PS5 save crypto — all inside one `.elf`.
- Also keeps worker ports `9022` / `9023` active if you ever want to use the Mac/PC companion app.
- *(Note: On-console `Modded → Stock` Data Transfer source hosting binds UDP `1006`; if `SceShellCore` on your PS5 firmware holds UDP `1006` exclusively, the UI will report it clearly and you can run `./start.sh` on a Mac/PC for `Modded → Stock`.)*

### Option 2: Mac/PC Companion (`./start.sh`)
```bash
./start.sh
```
Open `http://localhost:8787` on your Mac — or the printed `http://<mac-ip>:8787` URL on your phone.

## Install via PS5 Payload Manager
In **PS5 Payload Manager → Settings**, enable **Multiple Payload Sources**, then go to **Manage Sources → + Add Source** and add either:
- GitHub: `https://raw.githubusercontent.com/Latif17/ps5-save-transfer/main/payloads.json`
- Or local LAN (while `./start.sh` is running): `http://<mac-ip>:8787/payloads.json`

## What It Automates
- **Backup before mutating:** Automatically backs up target saves (when present) and source saves before any change.
- **Local decrypt, re-region, & re-encrypt:** Preserves modern CoW (`fs_ext`) PS5 save geometry and patches `param.sfo` byte-accurately using offline PS5 `titles.db` (`22,742` `PPSA*` titles).
- **Account ID discovery:** Clickable user pickers on both Stock and Modded PS5s, automatic `param.sfo` / PS4 USB (`PS4/SAVEDATA/<16-hex>`) scanner, and one-click Stock Data Transfer pairing (`GarlicTransfer Pairing`).
- **Single-session Stock browse & transfer:** On **Stock → Modded**, connect once to see all Stock games and download your selection in that same session (no extra reboot).
- **Auto-matched games:** Automatically detects games on both consoles (same-region and cross-region siblings via `titles.db`) and shows a visual `FROM ══▶ TO` preview before transferring.
- **Unplayed games on Stock PS5:** Uses `GarlicTransfer`'s external-save staging to upload saves for games never launched on your Stock PS5 yet.
- **Confirmation-gated backups:** Completed transfers stay in **Pending Confirmation** until you launch the game and click **Confirm Working** (which removes the redundant source copy and prunes older confirmed backups to your retention limit) or **Revert to Backup**.

## Important Stock PS5 Prompt Difference
- **Downloading from Stock PS5 (`Stock → Modded` or Stock backup):** Press the physical **Stock PS5 power button** briefly until it beeps when prompted.
- **Uploading to Stock PS5 (`Modded → Stock` or Stock revert):**
  1. Delete the existing save for that game on Stock PS5 first (*Settings → Saved Data and Game/App Settings → Saved Data (PS5) → Upload or Delete from Console Storage → Delete*).
  2. Open *Settings → System → System Software → Data Transfer → Continue → select `PS5SaveTransfer`*.
  3. On the **Select Data** screen, check **ONLY User Data**, **UNCHECK Console Settings**, then press **Next → Start Transfer**.
  4. **Do NOT press the Stock PS5 power button** when asked (it is approved automatically after 1 second).

## Rebuilding the Standalone Modded PS5 Payload
Requires Docker Desktop running locally:
```bash
./ps5_payload/build.sh
```
Outputs `ps5_payload/dist/ps5-save-transfer.elf`.

## Running Tests
- **Python backend & API tests:**
  ```bash
  .venv/bin/pytest -v
  ```
- **Native C host tests (crypto, SFO re-region, TitlesDB, backup lifecycle, loopback DT protocol, HTTP routes):**
  See `ps5_payload/tests/test_ps5st.c`.
