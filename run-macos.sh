#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

if ! command -v node >/dev/null 2>&1; then
  echo "Node.js is required. Install Node.js 18 or newer, then run this script again." >&2
  exit 1
fi

NODE_MAJOR="$(node -p 'Number(process.versions.node.split(".")[0])')"
if (( NODE_MAJOR < 18 )); then
  echo "Node.js 18 or newer is required (found $(node --version))." >&2
  exit 1
fi

for required in web/index.html web/dist/emu.js web/dist/emu.wasm web/manifest.json tools/web-server.mjs; do
  if [[ ! -f "$required" ]]; then
    echo "Required emulator file is missing: $required" >&2
    echo "Make sure you are running this script from a complete repository checkout." >&2
    exit 1
  fi
done

export PORT="${PORT:-8080}"
echo "Starting the genuine iPhone OS 1.0 emulator server on macOS..."
echo "Open http://localhost:${PORT}/ in your browser. Press Ctrl+C to stop."
exec node tools/web-server.mjs
