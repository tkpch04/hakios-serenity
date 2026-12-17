#!/bin/bash
set -e
export THEOS=$HOME/theos
COMMON=/home/timothykenneth/hakios-work/hakios-xnu-kernel
SERENITY=/home/timothykenneth/hakios-work/serenity
XNU_SRC=$COMMON/xnu-src/xnu-8796.121.2
LOG=/tmp/xnu-mali-build.log

cd "$COMMON"
python3 tools/hakios-config.py kernel --tree "$XNU_SRC" --config "$SERENITY/configs/serenity.config"
bash xnu/sync-drivers.sh "$XNU_SRC"

echo "=== Building custom XNU kernel with Unisoc Mali-G57 driver ==="
bash xnu-build.sh -k -j"$(nproc)" > "$LOG" 2>&1 || true

KERNEL="$XNU_SRC/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837"
if [ ! -f "$KERNEL" ]; then
	echo "BUILD FAILED! Last 60 lines of $LOG:"
	tail -n 60 "$LOG"
	exit 1
fi
KERNEL="$KERNEL" bash tools/make-kernel.sh --judge "$LOG"
cp -p "$KERNEL" "$SERENITY/build/hakios-kernel-mali"
ls -lh "$SERENITY/build/hakios-kernel-mali"
echo "=== XNU MALI KERNEL BUILT SUCCESSFULLY ==="
