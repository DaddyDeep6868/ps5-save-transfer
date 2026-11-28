#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
REPO_ROOT="$(cd .. && pwd)"
IMAGE_NAME="ps5-save-transfer-builder:latest"

docker build -t "$IMAGE_NAME" .
docker run --rm -v "$REPO_ROOT:/repo" -w /repo/ps5_payload "$IMAGE_NAME" \
  make PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk clean all
ls -lh dist/ps5-save-transfer.elf
