#!/usr/bin/env bash
# Benchmark del proxy con wrk: los tres escenarios de la tabla del enunciado.
#
#   ./bench/bench_proxy.sh [build-dir] [segundos] [workers]
#
# Compila en modo release si hace falta, levanta un demo_backend y el proxy en
# puertos locales, mide primero el backend solo (el techo) y después a través del
# proxy, e imprime una tabla en Markdown. En Linux fija núcleos con taskset para
# que wrk no le robe CPU al proxy: wrk en el núcleo 0, proxy y backend en el resto.
set -euo pipefail
cd "$(dirname "$0")/.."

BUILD=${1:-build-release}
SECS=${2:-30}
WORKERS=${3:-1}
PROXY_PORT=18400
BACKEND_PORT=19401
TMP=$(mktemp -d)

command -v wrk >/dev/null || { echo "Falta wrk (apt install wrk / brew install wrk)" >&2; exit 1; }
[ -d "$BUILD" ] || meson setup "$BUILD" --buildtype=release >/dev/null
meson compile -C "$BUILD" >/dev/null

PIN_WRK="" PIN_SRV=""
if command -v taskset >/dev/null && [ "$(nproc)" -ge 2 ]; then
  PIN_WRK="taskset -c 0"
  PIN_SRV="taskset -c 1-$(($(nproc) - 1))"
fi

cat > "$TMP/bench.toml" <<TOML
[global]
workers = $WORKERS
log_level = "warn"
[[frontend]]
listen = "127.0.0.1:$PROXY_PORT"
[[pool]]
name = "bench"
  [[pool.backend]]
  address = "127.0.0.1:$BACKEND_PORT"
[[route]]
host = "default"
pool = "bench"
TOML

$PIN_SRV "$BUILD/demo_backend" -p $BACKEND_PORT -n bench 2>/dev/null &
BACKEND_PID=$!
$PIN_SRV "$BUILD/proxy" -c "$TMP/bench.toml" 2>"$TMP/proxy.log" &
PROXY_PID=$!
trap 'kill $PROXY_PID $BACKEND_PID 2>/dev/null; wait 2>/dev/null; rm -rf "$TMP"' EXIT
sleep 0.5

run() { # $1 = url, $2.. = args de wrk
  local url=$1; shift
  $PIN_WRK wrk "$@" -d"${SECS}s" --latency "$url" 2>&1
}
row() {
  local out=$1 cfg=$2
  local rps lat err
  rps=$(awk '/Requests\/sec/ {printf "%\047d", $2}' <<<"$out" | tr ',' '.')
  lat=$(awk '/^    Latency/ {print $2}' <<<"$out")
  err=$(awk '/Socket errors|Non-2xx/ {print}' <<<"$out" | tr '\n' ' ')
  echo "| \`$cfg\` | **$rps** | $lat | ${err:-0} |"
}

echo "Máquina: $(nproc) CPU, $(uname -sm). Proxy: $WORKERS worker(s), $(${BUILD}/proxy -v)"
echo
echo "Techo (backend solo, -t2 -c100): $(run "http://127.0.0.1:$BACKEND_PORT/bench" -t2 -c100 | awk '/Requests\/sec/ {print $2}') req/s"
echo
echo "| Configuración | Req/s | Latencia media | Errores |"
echo "|---|---|---|---|"
for cfg in "-t4 -c400" "-t4 -c200" "-t2 -c100"; do
  # shellcheck disable=SC2086
  out=$(run "http://127.0.0.1:$PROXY_PORT/bench" $cfg)
  row "$out" "$cfg -d${SECS}s"
done
