#!/bin/bash
# Build Redmi A5 (serenity) HakiOS images:
#   1. build/root_serenity.apfs   (~1.5 MB, goes into boot_b XNUP payload as /dev/md0)
#   2. build/system_serenity.apfs (<= 2,310 MiB, goes into cust_tail + super_cow as /dev/ufs_darwin)
#
# Compatible with prebuilt/hakios-kernel + prebuilt/userland/init (flash_root mode):
#   - md0 = root_serenity.apfs (/sbin/launchd -> init, /flash, /redwood -> .)
#   - ufs_darwin = system_serenity.apfs (real Apple /sbin/launchd, /System/Cryptexes/OS+App,
#     empty bind_dir targets, staged system apps moved into /Applications, no /redwood)
set -e

SERENITY=/home/timothykenneth/hakios-work/serenity
COMMON=/home/timothykenneth/hakios-work/hakios-xnu-kernel
DARWIN=$COMMON/sysimage
CACHE=$DARWIN/20F66__iPhone10,3_6
OUT=$SERENITY/build
mkdir -p "$OUT"

# 1. Build upstream userland/root (with MALI_GL=1 compiles fresh libhakios*.dylib + Panfrost libOSMesa.8.dylib!)
export THEOS=${THEOS:-$HOME/theos}
if [ "${MALI_GL:-0}" = "1" ]; then
	echo "=== [1/3] Building userland/root (GL=1 QUIET=1 REST=1 with Panfrost) ==="
else
	echo "=== [1/3] Building userland/root (PREBUILT=1 QUIET=1 REST=1) ==="
fi
if [ "${SKIP_USERLAND:-0}" != "1" ]; then
	mv "$DARWIN/system.manifest" "$DARWIN/.system.manifest.tmp"
	trap 'if [ -f "$DARWIN/.system.manifest.tmp" ]; then mv "$DARWIN/.system.manifest.tmp" "$DARWIN/system.manifest"; fi' EXIT
	if [ "${MALI_GL:-0}" = "1" ]; then
		(cd "$COMMON/userland" && GL=1 QUIET=1 REST=1 bash ./build.sh)
	else
		(cd "$COMMON/userland" && PREBUILT=1 QUIET=1 REST=1 bash ./build.sh)
	fi
	mv "$DARWIN/.system.manifest.tmp" "$DARWIN/system.manifest"
fi

# 2. Customize root_serenity.apfs for md0 + flash_root("ufs_darwin")
echo "=== [2/3] Building $OUT/root_serenity.apfs ==="
RWORK=/home/timothykenneth/hakios-work/tmp/serenity-root
rm -rf "$RWORK"
cp -a "$COMMON/userland/root" "$RWORK"
if [ "${MALI_GL:-0}" = "1" ] && [ -f "$COMMON/userland/obj/libOSMesa.8.dylib" ]; then
	rm -f "$RWORK/lib/libOSMesa.8.dylib"
	cp "$COMMON/userland/obj/libOSMesa.8.dylib" "$RWORK/lib/libOSMesa.8.dylib"
fi
ln -sf init "$RWORK/sbin/launchd"
ln -sf private/var/tmp "$RWORK/tmp"
mkdir -p "$RWORK/flash" "$RWORK/Cryptexes/OS" "$RWORK/Cryptexes/App"
ln -sf . "$RWORK/redwood"

# Handover to Apple's real /sbin/launchd:
#   - fresh userland/src/init (MALI_GL=1) rewrites "/sbin/launchd.darwin" -> "/sbin/launchd"
#   - older prebuilt/userland/init rewrites "/sbin/launchd.ios" -> "/sbin/launchd"
if [ "${MALI_GL:-0}" = "1" ]; then
	echo 'exec /sbin/launchd.darwin' > "$RWORK/etc/rc"
else
	echo 'exec /sbin/launchd.ios' > "$RWORK/etc/rc"
fi

# Ensure com.hakios.demo runs in System session and reports running iOS processes
python3 - "$RWORK" << 'PYEOF'
import plistlib, os, sys
rwork = sys.argv[1]
p = os.path.join(rwork, "LaunchDaemons", "com.hakios.demo.plist")
if os.path.isfile(p):
    pl = plistlib.load(open(p, "rb"))
    pl["LimitLoadToSessionType"] = "System"
    plistlib.dump(pl, open(p, "wb"))
PYEOF
cat > "$RWORK/etc/rc.jobs" << 'EOF'
/redwood/bin/hello_dyn started by iOS 16.5 launchd on Redmi A5
/redwood/bin/mg_test main-screen-scale main-screen-width main-screen-height
/redwood/bin/net_test dhcp en0
/bin/ps -A
EOF
touch "$RWORK/etc/quiet"

# Wallpaper & mobile user skeleton directories (prevents SpringBoard/Weather crashes)
WP_SRC="$DARWIN/rootfs/System/Library/PrivateFrameworks/Settings/DisplayAndBrightnessSettings.framework/ContinuousExposeLayout-Dark-LTR.ca/assets/SydneyDarkWallpaper.jpg"
if [ -f "$WP_SRC" ]; then
	mkdir -p "$RWORK/share" "$RWORK/var/mobile/Library"
	cp "$WP_SRC" "$RWORK/share/wallpaper.jpg"
	cp "$WP_SRC" "$RWORK/var/mobile/Library/wallpaper.jpg"
fi
mkdir -p "$RWORK/var/mobile/Documents" \
	"$RWORK/var/mobile/Library/Weather" \
	"$RWORK/var/mobile/Library/Preferences" \
	"$RWORK/var/mobile/Containers/Shared/AppGroup"
printf 'd\t755\t501\t501\t/private/var/mobile/Documents\n' >> "$RWORK/etc/var.skel"
printf 'd\t755\t501\t501\t/private/var/mobile/Library/Weather\n' >> "$RWORK/etc/var.skel"
printf 'd\t755\t501\t501\t/private/var/mobile/Library/Preferences\n' >> "$RWORK/etc/var.skel"
printf 'd\t755\t501\t501\t/private/var/mobile/Containers/Shared/AppGroup\n' >> "$RWORK/etc/var.skel"
# Keep large logs/telemetry off the 120 MiB eMMC /private/var volume (~115+ MiB saved)
sed -i '\|/private/var/db/biome$|d; \|/private/var/db/analyticsd$|d' "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/db/uuidtext/dsc\t/etc/motd\n' >> "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/db/diagnostics/Persist\t/etc/motd\n' >> "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/db/diagnostics/Special\t/etc/motd\n' >> "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/db/biome\t/etc/motd\n' >> "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/db/analyticsd\t/etc/motd\n' >> "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/mobile/Library/Biome\t/etc/motd\n' >> "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/mobile/Library/DuetActivityScheduler\t/etc/motd\n' >> "$RWORK/etc/var.skel"
printf 'f\t444\t0\t0\t/private/var/wireless/awdd\t/etc/motd\n' >> "$RWORK/etc/var.skel"
sed -i 's|zoneinfo/UTC|zoneinfo/Asia/Jakarta|g' "$RWORK/etc/var.skel"

# Build and bundle native iOS 16.5 IPA sideloader (installerd + SpringBoard wiggle-mode "+" picker)
if [ -d "$SERENITY/userland/installer" ]; then
	echo "=== [2a/3] Building native IPA installer (installerd + libhakios.installer.dylib) ==="
	XCLANG="$COMMON/xnu-deps/host/bin/xnu-clang"
	ISDK="${THEOS}/sdks/iPhoneOS16.5.sdk"
	INST_SRC="$SERENITY/userland/installer"
	mkdir -p "$RWORK/bin" "$RWORK/lib" "$RWORK/LaunchDaemons"
	"$XCLANG" -arch arm64 -isysroot "$ISDK" -O2 -fobjc-arc -Wall -Wextra \
		-framework Foundation -framework CoreServices -lz \
		-o "$RWORK/bin/installerd" "$INST_SRC/installerd.m"
	python3 "$SERENITY/tools/adhoc_sign.py" "$RWORK/bin/installerd" \
		"$INST_SRC/installerd.entitlements" "com.hakios.installerd"
	chmod 755 "$RWORK/bin/installerd"
	"$XCLANG" -arch arm64 -isysroot "$ISDK" -O2 -fobjc-arc -Wall -Wextra \
		-dynamiclib -install_name /redwood/lib/libhakios.installer.dylib \
		-framework Foundation -framework UIKit -framework QuartzCore -lz \
		-o "$RWORK/lib/libhakios.installer.dylib" "$INST_SRC/sb_installer.m"
	python3 "$SERENITY/tools/adhoc_sign.py" "$RWORK/lib/libhakios.installer.dylib" \
		"" "com.hakios.installer"
	chmod 755 "$RWORK/lib/libhakios.installer.dylib"
	"$XCLANG" -arch arm64 -isysroot "$ISDK" -O2 -fobjc-arc -Wall -Wextra \
		-dynamiclib -install_name /redwood/lib/libhakios.ci.dylib \
		-framework Foundation -framework CoreImage \
		-o "$RWORK/lib/libhakios.ci.dylib" "$INST_SRC/ci_swrender.m"
	python3 "$SERENITY/tools/adhoc_sign.py" "$RWORK/lib/libhakios.ci.dylib" \
		"" "com.hakios.ci"
	chmod 755 "$RWORK/lib/libhakios.ci.dylib"
	echo '/redwood/lib/libhakios.ci.dylib WhatsApp' >> "$RWORK/etc/inject.conf"
	cp "$INST_SRC/com.hakios.installerd.plist" "$RWORK/LaunchDaemons/com.hakios.installerd.plist"
fi

# NOTE: Do NOT force EnhancedBackgroundContrastEnabled/ReduceMotionEnabled now that
# ARM Mali-G57 MC1 GPU acceleration is active - keep native iOS translucent blur smooth!

python3 "$COMMON/tools/apfs/mkapfs.py" -z --plain fw -o "$OUT/root_serenity.apfs" "redwood=$RWORK"
rm -rf "$RWORK"
echo "root_serenity.apfs: $(stat -c %s "$OUT/root_serenity.apfs") bytes"

# 2b. Build flashboot_serenity.apfs (md0: stage0 as /sbin/launchd -> mounts md1 on /redwood -> exec /redwood/sbin/init!)
echo "=== [2b/3] Building $OUT/flashboot_serenity.apfs ==="
FWORK=/home/timothykenneth/hakios-work/tmp/serenity-flashboot
rm -rf "$FWORK"
mkdir -p "$FWORK/sbin" "$FWORK/dev" "$FWORK/redwood" "$FWORK/flash" "$FWORK/private/var" "$FWORK/Cryptexes/OS" "$FWORK/Cryptexes/App"
cp "$COMMON/prebuilt/userland/stage0" "$FWORK/sbin/launchd"
chmod 755 "$FWORK/sbin/launchd"
python3 "$COMMON/tools/apfs/mkapfs.py" -z -o "$OUT/flashboot_serenity.apfs" "Boot=$FWORK"
rm -rf "$FWORK"
echo "flashboot_serenity.apfs: $(stat -c %s "$OUT/flashboot_serenity.apfs") bytes"

if [ "${1:-}" = "--root-only" ]; then
	exit 0
fi

# 3. Build system_serenity.apfs (flash_root-compatible, trimmed to fit <= 2,310 MiB safe eMMC extents)
echo "=== [3/3] Building $OUT/system_serenity.apfs ==="
SWORK=/home/timothykenneth/hakios-work/tmp/serenity-sysroot
rm -rf "$SWORK"
cp -al "$DARWIN/rootfs" "$SWORK"

# Move the applications Darwin stages for first boot into /Applications as real system apps
if [ -d "$SWORK/private/var/staged_system_apps" ]; then
	mv "$SWORK/private/var/staged_system_apps"/*.app "$SWORK/Applications/"
	rm -rf "$SWORK/private/var/staged_system_apps"
fi

# Keep empty real directories for init's bind_dir() calls
rm -rf "$SWORK/System/Library/LaunchDaemons" \
	"$SWORK/System/Library/NanoLaunchDaemons" \
	"$SWORK/System/Library/LaunchAngels" \
	"$SWORK/System/Library/xpc" \
	"$SWORK/System/Library/Audio/Plug-Ins/HAL"
mkdir -p "$SWORK/System/Library/LaunchDaemons" \
	"$SWORK/System/Library/NanoLaunchDaemons" \
	"$SWORK/System/Library/LaunchAngels" \
	"$SWORK/System/Library/xpc" \
	"$SWORK/System/Library/Audio/Plug-Ins/HAL"

# Ensure /redwood does NOT exist so init's synthetic_dir("/flash/redwood") succeeds
rm -rf "$SWORK/redwood"

# Trim non-essential onboarding/health/diagnostics assets (~150 MB uncompressed) so image fits
# cleanly in cust_tail (1400 MiB) + super_cow (931 MiB) = 2331 MiB without touching userdata!
rm -rf "$SWORK/System/Library/OnBoardingBundles" \
	"$SWORK/System/Library/Health" \
	"$SWORK/Applications/DiagnosticsService.app" \
	"$SWORK/Applications/Setup.app"

# Keep real Apple /sbin/launchd intact (init.c rewrites /sbin/launchd.darwin -> /sbin/launchd in flash_root mode!)
# Populate /System/Cryptexes/OS (with 43 dyld_shared_cache files) and /System/Cryptexes/App
mkdir -p "$SWORK/System/Cryptexes"
cp -al "$DARWIN/cryptex" "$SWORK/System/Cryptexes/OS"
cp -al "$DARWIN/cryptex-app" "$SWORK/System/Cryptexes/App"
D="$SWORK/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld"
mkdir -p "$D"
for f in "$CACHE"/dyld_shared_cache_arm64*; do
	case "$f" in *.symbols) continue ;; esac
	ln -f "$f" "$D/"
done

# Build compressed APFS container in Linux tmpfs/ext4 (much faster than /mnt/c!) then move to $OUT
python3 "$COMMON/tools/apfs/mkapfs.py" -z -o /home/timothykenneth/hakios-work/tmp/system_serenity.apfs "System=$SWORK,manifest=$DARWIN/system.manifest"
rm -rf "$SWORK"
ls -lh /home/timothykenneth/hakios-work/tmp/system_serenity.apfs
SZ=$(stat -c %s /home/timothykenneth/hakios-work/tmp/system_serenity.apfs)
MB=$((SZ / 1048576))
BLKS=$((SZ / 4096))
echo "system_serenity.apfs: $SZ bytes ($MB MiB, $BLKS blocks of 4 KiB)"
mv /home/timothykenneth/hakios-work/tmp/system_serenity.apfs "$OUT/system_serenity.apfs"
