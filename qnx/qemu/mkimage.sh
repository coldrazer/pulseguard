#!/bin/bash
# Build a QNX 8.0 x86_64 QEMU image with PulseGuard baked in.
#   source ~/qnx800/qnxsdp-env.sh
#   make qnx ARCH=x86_64
#   qnx/qemu/mkimage.sh [vm-dir] [ssh-public-key]
# Defaults: vm-dir=./qnxvm, key=~/.ssh/id_ed25519.pub
set -e
PG_ROOT=$(cd "$(dirname "$0")/../.." && pwd)
VM=${1:-qnxvm}
KEY=${2:-$HOME/.ssh/id_ed25519.pub}
[ -n "$QNX_TARGET" ] || { echo "source qnxsdp-env.sh first"; exit 1; }
[ -f "$KEY" ] || { echo "no ssh public key at $KEY (ssh-keygen -t ed25519)"; exit 1; }
[ -x "$PG_ROOT/build/qnx-x86_64/pg_core" ] || { echo "run: make qnx ARCH=x86_64"; exit 1; }
mkdir -p "$VM/local/snippets"
sed -e "s#@PG_BUILD@#$PG_ROOT/build/qnx-x86_64#g" -e "s#@PG_ROOT@#$PG_ROOT#g" \
    "$PG_ROOT/qnx/qemu/snippets/system_files.custom.in" > "$VM/local/snippets/system_files.custom"
cp "$PG_ROOT/qnx/qemu/snippets/ifs_files.custom" "$VM/local/snippets/ifs_files.custom"
cd "$VM"
mkqnximage --noprompt --force --type=qemu --arch=x86_64 --cpu=4 --ram=1G \
    --hostname=pulseguard-qnx --ssh-ident="$KEY" --build
echo "Image built in $(pwd)/output. Start it with: $PG_ROOT/qnx/qemu/run_vm.sh $(pwd)"
