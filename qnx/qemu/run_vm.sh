#!/bin/bash
# Run the mkqnximage QEMU image headless with QEMU user-mode networking
# (no root, no bridge/tap needed):
#   ssh:       ssh -p 2222 root@127.0.0.1        (PG_SSH_PORT)
#   dashboard: http://127.0.0.1:8088/            (PG_HTTP_PORT)
# Usage: qnx/qemu/run_vm.sh [vm-dir]     (default ./qnxvm)
# Uses KVM when /dev/kvm is writable, otherwise TCG software emulation.
# Set PG_NO_KVM=1 to force TCG.
set -euo pipefail
VM=${1:-qnxvm}
cd "$VM"
[ -f output/ifs.bin ] || { echo "missing $VM/output/ifs.bin (run mkimage.sh first)"; exit 1; }
[ -f output/disk-qemu.vmdk ] || { echo "missing $VM/output/disk-qemu.vmdk"; exit 1; }
SSH_PORT=${PG_SSH_PORT:-2222}
HTTP_PORT=${PG_HTTP_PORT:-8088}
if [ -w /dev/kvm ] && [ -z "${PG_NO_KVM:-}" ]; then
    ACCEL=(-enable-kvm -cpu host)
else
    ACCEL=(-accel tcg,thread=multi -cpu max)
fi
MAC=""
if [ -f output/options ]; then
    MAC=$(sed -n "s/^OPT_MACADDR='\(.*\)'/\1/p" output/options)
fi
rm -f output/qemu.out
setsid nohup qemu-system-x86_64 -smp 4 "${ACCEL[@]}" -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22,hostfwd=tcp:127.0.0.1:$HTTP_PORT-:8080" \
  -device "virtio-net-pci,netdev=net0${MAC:+,mac=$MAC}" \
  -pidfile output/qemu.pid -display none -kernel output/ifs.bin \
  -serial file:output/qemu.out \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -monitor none > output/qemu.stdout 2>&1 < /dev/null &
echo "QNX VM starting (console log: $(pwd)/output/qemu.out)"
echo "  ssh -p $SSH_PORT root@127.0.0.1     dashboard: http://127.0.0.1:$HTTP_PORT/"
echo "  stop: kill \$(cat $(pwd)/output/qemu.pid)"
