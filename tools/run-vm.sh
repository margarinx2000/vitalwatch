#!/bin/bash
# Launch the VitalWatch QNX VM headless (serial console on /tmp/vw-serial.sock).
# QEMU lives in ~/qnx/qemu-host (extracted .debs) because this VM's root
# overlay does not persist apt installs across exec sessions.
QH=~/qnx/qemu-host
export LD_LIBRARY_PATH=$QH/usr/lib/x86_64-linux-gnu:$QH/lib/x86_64-linux-gnu
export QEMU_MODULE_DIR=$QH/usr/lib/x86_64-linux-gnu/qemu
cd ~/workspace/qnx-hackathon/vitalwatch/vm
rm -f /tmp/vw-serial.sock /tmp/vw-mon.sock
exec $QH/usr/bin/qemu-system-x86_64 \
  -L $QH/usr/share/qemu -L $QH/usr/share/seabios \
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
