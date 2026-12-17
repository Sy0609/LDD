#!/bin/bash
# build_kernel.sh - tai va build Linux 7.0 (arm64) co bat cac tuy chon debug.
#
#   ./qemu/build_kernel.sh            # mac dinh ~/sbpipe-env/linux-7.0.14
#
# Can: gcc-aarch64-linux-gnu flex bison bc libssl-dev libelf-dev
set -euo pipefail

VER=${VER:-7.0.14}
ENV_DIR=${ENV_DIR:-$HOME/sbpipe-env}
SRC=$ENV_DIR/linux-$VER
HERE=$(cd "$(dirname "$0")" && pwd)
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

mkdir -p "$ENV_DIR"
if [ ! -d "$SRC" ]; then
	cd "$ENV_DIR"
	curl -fLO "https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$VER.tar.xz"
	tar xf "linux-$VER.tar.xz"
fi

cd "$SRC"
make defconfig
# bo cac driver dang module de build nhanh; moi thu can thiet la built-in
make mod2noconfig
scripts/kconfig/merge_config.sh -m .config "$HERE/debug.config"
make olddefconfig

# kiem tra cac tuy chon quan trong da duoc bat
for opt in PROVE_LOCKING DEBUG_ATOMIC_SLEEP KASAN 9P_FS MODULE_UNLOAD IKCONFIG_PROC; do
	grep -q "^CONFIG_$opt=y" .config || { echo "thieu CONFIG_$opt"; exit 1; }
done

make -j"$(nproc)" Image modules
echo "Kernel: $SRC/arch/arm64/boot/Image ($(make -s kernelrelease))"
