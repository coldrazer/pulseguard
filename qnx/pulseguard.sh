#!/bin/sh
# PulseGuard launcher for a QNX 8.0 target (Raspberry Pi 5 or QEMU).
# Copy with `make deploy TARGET=root@<ip>` then run on the target:
#   /data/pulseguard/pulseguard.sh            # dashboard on port 8080
#   PORT=80 /data/pulseguard/pulseguard.sh
# Run as root (or grant the PROCMGR_AID_PRIORITY ability) so the RT
# priorities in pg_common.h can be applied.
DIR=$(dirname "$0")
PORT=${PORT:-8080}
echo "PulseGuard: open http://$(ifconfig | awk '/inet /&&$2!="127.0.0.1"{print $2;exit}'):$PORT"
exec "$DIR/pg_supervisor" --port "$PORT"
