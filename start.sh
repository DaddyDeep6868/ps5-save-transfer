#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

if [[ ! -d ".venv" ]]; then
  echo "Missing .venv. Create it with: /opt/homebrew/bin/python3 -m venv .venv && .venv/bin/pip install -r requirements.txt"
  exit 1
fi

LAN_IP="$(ipconfig getifaddr en0 2>/dev/null || ipconfig getifaddr en1 2>/dev/null || echo '127.0.0.1')"

echo "=================================================="
echo " PS5 Save Transfer Web App"
echo " Mac:   http://localhost:8787"
echo " Phone: http://${LAN_IP}:8787"
echo "=================================================="

export PYTHONPATH="$(pwd)/vendor/garlic_transfer:${PYTHONPATH:-}"
exec .venv/bin/uvicorn app.server:app --host 0.0.0.0 --port 8787
