#!/bin/bash
# Launch the VitalWatch QNX VM headless (serial console on /tmp/vw-serial.sock).
# Works from any clone location: the VM dir is resolved from this script.
#
# QEMU: prefers the pinned extraction in ~/qnx/qemu-host when present
# (the dev VM this project was built on does not persist apt installs
# across sessions, so QEMU 8.2.2 lives there extracted from .debs);
# otherwise falls back to a system qemu-system-x86_64.
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$SCRIPT_DIR/../vm" || exit 1
rm -f /tmp/vw-serial.sock /tmp/vw-mon.sock
QH=~/qnx/qemu-host
if [ -x "$QH/usr/bin/qemu-system-x86_64" ]; then
  export LD_LIBRARY_PATH=$QH/usr/lib/x86_64-linux-gnu:$QH/lib/x86_64-linux-gnu
  export QEMU_MODULE_DIR=$QH/usr/lib/x86_64-linux-gnu/qemu
  QEMU=("$QH/usr/bin/qemu-system-x86_64" -L "$QH/usr/share/qemu" -L "$QH/usr/share/seabios")
else
  QEMU=(qemu-system-x86_64)
fi
exec "${QEMU[@]}" \
  -m 1G -smp 2 -cpu max \
  -kernel output/ifs.bin \
  -drive file=output/disk-qemu,if=ide,format=raw \
  -netdev user,id=net0,hostfwd=tcp::22222-:22 \
  -device virtio-net-pci,netdev=net0,mac=52:54:00:d5:45:e8,romfile= \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0 \
  -display none \
  -serial unix:/tmp/vw-serial.sock,server,nowait \
  -monitor unix:/tmp/vw-mon.sock,server,nowait
