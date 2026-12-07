#!/bin/sh
# Arranca los dos backends de demostración y después el proxy en $PORT.
# El proxy queda como PID 1: recibe el SIGTERM de Render y apaga ordenado,
# y también recoge a los backends si terminan (son sus procesos hijos).
set -eu
STATS=/tmp/anden.sock
sed "s/__PORT__/${PORT:-10000}/" /etc/anden/proxy.toml.in > /tmp/proxy.toml
demo_backend -p 9001 -n verde -c '#2f7d4f' -s "$STATS" &
demo_backend -p 9002 -n azul -c '#1f5fa8' -s "$STATS" &
exec proxy -c /tmp/proxy.toml
