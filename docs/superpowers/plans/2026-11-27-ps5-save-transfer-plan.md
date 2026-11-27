# PS5 Save Transfer Local Web App — Implementation Plan

See [2026-11-27-ps5-save-transfer-design.md](../specs/2026-11-27-ps5-save-transfer-design.md) for full architecture and constraints.

## Steps
1. Repository setup, docs, vendoring (`GarlicTransfer` `poc/` + `garlic-local-worker.elf`, `re-region-web` `titles.db`), `.venv`.
2. `app/models.py`, `app/config_store.py`, `app/titles_db.py` + `tests/test_config_and_titles.py`.
3. `app/reregion.py` + `tests/conftest.py` + `tests/test_reregion.py` (byte-exact SFO patcher, endianness helpers, classic `ZIP_STORED`).
4. `app/local_worker.py` + `tests/test_local_worker.py` (`garlic-local-v1` TCP client & ELF deployer).
5. `app/savemgr_client.py` + `tests/test_savemgr_client.py` (user-scoped `garlic-savemgr` HTTP client).
6. `app/backup_manager.py` + `tests/test_backup_manager.py` (confirmation-gated backup lifecycle).
7. `app/stock_client.py` + `tests/test_stock_client.py` (DDP discovery, `dt_backend`, `create_external_save`, `dt_source`).
8. `app/orchestrator.py` + `tests/test_orchestrator.py` (bidirectional transfers, verify-before-touch, auto-rollback, revert).
9. `app/server.py`, `app/static/*`, `start.sh`, `README.md` + `tests/test_server_api.py`.
