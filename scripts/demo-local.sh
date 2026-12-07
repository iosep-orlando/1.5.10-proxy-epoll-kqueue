#!/usr/bin/env bash
# Levanta tres backends de demostración y el proxy con config/proxy.toml.
# Uso: scripts/demo-local.sh [directorio_de_build]   (por defecto: build)
set -euo pipefail
B="${1:-build}"
cd "$(dirname "$0")/.."
pids=()
trap 'kill "${pids[@]}" 2>/dev/null || true' EXIT
"$B/demo_backend" -p 9001 -n verde   -c '#2f7d4f' -s /tmp/proxy.sock & pids+=($!)
"$B/demo_backend" -p 9002 -n azul    -c '#1f5fa8' -s /tmp/proxy.sock & pids+=($!)
"$B/demo_backend" -p 9003 -n naranja -c '#b8621b' -s /tmp/proxy.sock & pids+=($!)
echo "Abrí http://web.localhost:8080/ (Ctrl+C para cortar)"
"$B/proxy" -c config/proxy.toml
