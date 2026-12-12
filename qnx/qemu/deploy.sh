#!/bin/bash
# Copy the x86_64 build to the running QEMU VM and start PulseGuard.
# Usage: qnx/qemu/deploy.sh [ssh-port]   (default 2222)
# PG_SSH_KEY=<private key> selects the identity matching the image's --ssh-ident.
set -e
PG_ROOT=$(cd "$(dirname "$0")/../.." && pwd)
P=${1:-${PG_SSH_PORT:-2222}}
O="${PG_SSH_KEY:+-i $PG_SSH_KEY} -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
ssh $O -p "$P" root@127.0.0.1 'slay -f pg_supervisor 2>/dev/null; sleep 1; mkdir -p /data/pulseguard'
scp $O -P "$P" "$PG_ROOT"/build/qnx-x86_64/pg_* "$PG_ROOT/qnx/pulseguard.sh" root@127.0.0.1:/data/pulseguard/
ssh $O -p "$P" root@127.0.0.1 'cd /data/pulseguard && (nohup ./pulseguard.sh > /data/pulseguard/pg.log 2>&1 &); sleep 3; cat /data/pulseguard/pg.log'
