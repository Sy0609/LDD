#!/bin/bash
# make_rootfs.sh - tao initramfs toi gian (busybox arm64 tinh + /init).
# Module va chuong trinh test KHONG nam trong initramfs: guest doc chung
# truc tiep tu thu muc repo qua 9p (/mnt/host).
set -euo pipefail

ENV_DIR=${ENV_DIR:-$HOME/sbpipe-env}
SRC=${SRC:-$ENV_DIR/linux-7.0.14}
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$ENV_DIR/rootfs
OUT=$ENV_DIR/rootfs.cpio.gz
POOL=http://ports.ubuntu.com/ubuntu-ports/pool/main/b/busybox

mkdir -p "$WORK"
cd "$WORK"
if [ ! -x busybox/usr/bin/busybox ]; then
	deb=$(curl -fs "$POOL/" | grep -o 'busybox-static_[^"]*_arm64\.deb' | sort -uV | tail -n 1)
	echo "tai $deb"
	curl -fLO "$POOL/$deb"
	rm -rf busybox && dpkg-deb -x "$deb" busybox
fi
file busybox/usr/bin/busybox

cat > initramfs.list <<EOF
dir /bin 755 0 0
dir /sbin 755 0 0
dir /dev 755 0 0
dir /proc 755 0 0
dir /sys 755 0 0
dir /tmp 1777 0 0
dir /mnt 755 0 0
dir /root 700 0 0
nod /dev/console 600 0 0 c 5 1
file /bin/busybox $WORK/busybox/usr/bin/busybox 755 0 0
file /init $HERE/init 755 0 0
EOF

"$SRC/usr/gen_init_cpio" initramfs.list | gzip -9 > "$OUT"
echo "initramfs: $OUT"
