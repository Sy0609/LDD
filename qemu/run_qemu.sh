#!/bin/bash
# run_qemu.sh - khoi dong QEMU ARM64 virt, 4 CPU, chia se repo qua 9p.
#
#   ./qemu/run_qemu.sh              # vao shell trong guest
#   ./qemu/run_qemu.sh main         # chay run_tests.sh voi sbpipe.ko roi tat
#   ./qemu/run_qemu.sh fault1 60    # chay voi ban loi 1, stress 60 s
set -euo pipefail

ENV_DIR=${ENV_DIR:-$HOME/sbpipe-env}
SRC=${SRC:-$ENV_DIR/linux-7.0.14}
REPO=$(cd "$(dirname "$0")/.." && pwd)
SMP=${SMP:-4}
MEM=${MEM:-2048}

append="console=ttyAMA0 rdinit=/init"
if [ $# -ge 1 ]; then
	append="$append sbtest=$1 stress=${2:-60}"
fi

exec qemu-system-aarch64 \
	-machine virt -cpu cortex-a57 -smp "$SMP" -m "$MEM" \
	-accel tcg,thread=multi \
	-nographic -no-reboot \
	-kernel "$SRC/arch/arm64/boot/Image" \
	-initrd "$ENV_DIR/rootfs.cpio.gz" \
	-append "$append" \
	-virtfs local,path="$REPO",mount_tag=host,security_model=none,id=host
