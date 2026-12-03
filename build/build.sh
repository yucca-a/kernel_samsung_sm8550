#!/usr/bin/env bash
#
# build.sh -- build the Samsung SM8550 (S23 / Z5 / Tab S9, android13-5.15) LKM GKI kernel.
#
# Usage:
#   ./build.sh [lkm] [--pack] [--boot-img] [--check] [--jobs N]
#
set -euo pipefail
source "$(dirname -- "${BASH_SOURCE[0]}")/../scripts/build_entry.sh"
kernel_entry_init "$@"

KROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$KROOT"
HERE="$KROOT/build"
OUT="$OUT_DIR"
JOBS="${JOBS:-$(nproc)}"
TOOLCHAIN_DIR="${TOOLCHAIN_DIR:-$KROOT/../$BUILD_TOOLCHAIN_REPO/kernel_platform/prebuilts}"
CLANG_BIN="$TOOLCHAIN_DIR/clang/host/linux-x86/$BUILD_CLANG/bin"
ANYKERNEL_DIR="${ANYKERNEL_DIR:-$KROOT/../$BUILD_ANYKERNEL}"

# ---- Single Source of Truth from build.config.{common,constants} ----
KMI_GEN=$(sed -n 's/^KMI_GENERATION=\([0-9]\+\)$/\1/p' "$KROOT/build.config.common")
[[ $KMI_GEN =~ ^[0-9]+$ ]] || { echo "ERROR: Invalid KMI_GENERATION in build.config.common" >&2; exit 1; }
ANDROID_BRANCH=$(sed -n 's/^BRANCH=\([^[:space:]]\+\)$/\1/p' "$KROOT/build.config.constants" "$KROOT/build.config.common" 2>/dev/null | head -n1)
ANDROID_BASE="${ANDROID_BRANCH%%-*}"
[[ $ANDROID_BASE =~ ^android[0-9]+$ ]] || { echo "ERROR: Invalid BRANCH ($ANDROID_BRANCH) in build.config.*" >&2; exit 1; }
EXPECTED_CLANG="clang-$(sed -n 's/^CLANG_VERSION=\([^[:space:]]\+\)$/\1/p' "$KROOT/build.config.constants" | head -n1)"
[[ "$BUILD_CLANG" == "$EXPECTED_CLANG" ]] || {
  echo "ERROR: Toolchain mismatch: build_profile.sh has $BUILD_CLANG, build.config.constants expects $EXPECTED_CLANG" >&2
  exit 1
}

[ -d "$CLANG_BIN" ] || { echo "ERROR: toolchain not found at $CLANG_BIN
Set TOOLCHAIN_DIR to your Samsung $BUILD_CLANG prebuilts dir." >&2; exit 1; }

echo "=== $BUILD_SOC build: MODE=$MODE  JOBS=$JOBS  CLANG=$BUILD_CLANG  KMI=${ANDROID_BASE}-${KMI_GEN} ==="
echo "    $(grep -m1 '^VERSION' Makefile | tr -d ' ') $(grep -m1 '^PATCHLEVEL' Makefile | tr -d ' ') $(grep -m1 '^SUBLEVEL' Makefile | tr -d ' ')"

# ---- toolchain env ----
export PATH="$CLANG_BIN:$TOOLCHAIN_DIR/build-tools/linux-x86/bin:$TOOLCHAIN_DIR/build-tools/path/linux-x86:$TOOLCHAIN_DIR/kernel-build-tools/linux-x86/bin:$PATH"
CC_VAL='clang'
if [[ ${USE_CCACHE:-1} == 1 ]] && command -v ccache >/dev/null 2>&1; then
  export CCACHE_DIR="${CCACHE_DIR:-$KROOT/.ccache}"
  export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-20G}"
  mkdir -p "$CCACHE_DIR"
  ccache --max-size="$CCACHE_MAXSIZE" >/dev/null 2>&1 || true
  CC_VAL='ccache clang'
  echo "    ccache: on (dir=$CCACHE_DIR max=$CCACHE_MAXSIZE)"
fi
MAKE_ARGS=(
  ARCH=arm64
  LLVM=1
  LLVM_IAS=1
  "CC=${CC_VAL}"
  HOSTCC=clang
  HOSTCXX=clang++
  LD=ld.lld
  AR=llvm-ar
  NM=llvm-nm
  OBJCOPY=llvm-objcopy
  OBJDUMP=llvm-objdump
  STRIP=llvm-strip
  CROSS_COMPILE=aarch64-linux-gnu-
)

# ---- stage vendored LKM-compatible features ----
MODE="$MODE" bash "$HERE/apply_features.sh"

# ---- configure (never mutates tracked defconfig) ----
echo "=== configure ==="
make -j"$JOBS" O="$OUT" "${MAKE_ARGS[@]}" "$BUILD_DEFCONFIG" >/dev/null
BUILD_ID="${BUILD_ID:-${BUILD_NUM:-$(git rev-parse --short=7 HEAD 2>/dev/null || echo unknown)}}"
rm -f localversion

# SM8550 keeps ThinLTO + CFI (5.15 requires CFI enabled to boot; FULL LTO OOMs CI)
# and keeps HUGEPAGE_POOL=y (Samsung 5.15 mm/kzerod.c references symbols under -Werror).
COMMON_DISABLE="-d REKERNEL_LEGACY_NETLINK -d REKERNEL_NETWORK -d BBG_BLOCK_BOOT -d BBG_BLOCK_RECOVERY \
  -d UH -d RKP -d KDP -d SECURITY_DEFEX -d INTEGRITY -d FIVE \
  -d LTO_NONE -d LTO_CLANG_FULL"
PLATFORM_ALIGN="-e LTO_CLANG -e LTO_CLANG_THIN -e HUGEPAGE_POOL \
  -d ZRAM_DEF_COMP_LZORLE -e ZRAM_DEF_COMP_LZ4 --set-str ZRAM_DEF_COMP lz4"

COMMON_ENABLE="-e REKERNEL -e BBG -e YUCCA_FAST_CHARGE -e NTSYNC \
  -e NTFS3_FS -e NTFS3_LZX_XPRESS \
  -e NET_SCH_FQ -e TCP_CONG_ADVANCED -e TCP_CONG_BBR -e DEFAULT_BBR -e IP6_NF_NAT \
  -e SYSVIPC -e POSIX_MQUEUE -e IPC_NS -e PID_NS -e DEVTMPFS \
  -e NETFILTER_XT_MATCH_ADDRTYPE -e NETFILTER_XT_MATCH_RECENT -e NETFILTER_XT_TARGET_HL -e NETFILTER_XT_SET \
  -e TMPFS -e TMPFS_POSIX_ACL -e TMPFS_XATTR -e TMPFS_INODE64 \
  -e IP_SET -e IP_SET_BITMAP_IP -e IP_SET_BITMAP_IPMAC -e IP_SET_BITMAP_PORT \
  -e IP_SET_HASH_IP -e IP_SET_HASH_IPMARK -e IP_SET_HASH_IPPORT -e IP_SET_HASH_IPPORTIP \
  -e IP_SET_HASH_IPPORTNET -e IP_SET_HASH_IPMAC -e IP_SET_HASH_MAC -e IP_SET_HASH_NET \
  -e IP_SET_HASH_NETNET -e IP_SET_HASH_NETPORT -e IP_SET_HASH_NETPORTNET \
  -e IP_SET_HASH_NETIFACE -e IP_SET_LIST_SET"

# Official KernelSU LKM prerequisites (no built-in root implementation)
./scripts/config --file "$OUT/.config" \
  -e MODULES -e KPROBES -e KRETPROBES -e KALLSYMS -e KALLSYMS_ALL -e EXT4_FS \
  -d KSU -d KSU_SUSFS -d ZEROMOUNT -d KPM \
  -d MODULE_SIG_FORCE -d MODULE_SIG_PROTECT -d TRIM_UNUSED_KSYMS

# shellcheck disable=SC2086
./scripts/config --file "$OUT/.config" $COMMON_DISABLE $PLATFORM_ALIGN $COMMON_ENABLE \
  -d LOCALVERSION_AUTO --set-str LOCALVERSION "-${ANDROID_BASE}-${KMI_GEN}-YuccaA-${BUILD_ID}-4k"

# Append baseband_guard to CONFIG_LSM
if grep -q '^CONFIG_LSM="' "$OUT/.config" && ! grep -q baseband_guard "$OUT/.config"; then
  sed -i 's/^\(CONFIG_LSM="[^"]*\)"$/\1,baseband_guard"/' "$OUT/.config"
fi
make -j"$JOBS" O="$OUT" "${MAKE_ARGS[@]}" olddefconfig >/dev/null
python3 "$KROOT/scripts/check_lkm.py" config "$OUT/.config"

# Post-config invariant checks
for req in NETFILTER_XT_SET REKERNEL BBG YUCCA_FAST_CHARGE NTSYNC SYSVIPC; do
  grep -q "^CONFIG_${req}=y$" "$OUT/.config" || { echo "ERROR: Required CONFIG_${req}=y missing" >&2; exit 1; }
done
if grep -q '^CONFIG_REKERNEL_LEGACY_NETLINK=y$' "$OUT/.config"; then
  echo "ERROR: ReKernel must use Generic Netlink (REKERNEL_LEGACY_NETLINK must be off)" >&2
  exit 1
fi
grep -q '^CONFIG_LSM=.*baseband_guard' "$OUT/.config" || { echo "ERROR: baseband_guard missing from CONFIG_LSM" >&2; exit 1; }

echo "=== config summary ==="
for c in MODULES KPROBES KALLSYMS REKERNEL BBG YUCCA_FAST_CHARGE NTSYNC NTFS3_FS ZRAM_DEF_COMP_LZ4 TCP_CONG_BBR IP6_NF_NAT IP_SET NETFILTER_XT_SET SYSVIPC POSIX_MQUEUE LTO_CLANG_THIN HUGEPAGE_POOL; do
  printf '    %-22s %s\n' "$c" "$(grep -q "^CONFIG_$c=y" "$OUT/.config" && echo y || echo n)"
done
printf '    %-22s %s\n' "baseband_guard (LSM)" "$(grep -q '^CONFIG_LSM=.*baseband_guard' "$OUT/.config" && echo y || echo n)"

# ---- build (retry once: kbuild fixdep occasionally races on a parallel build) ----
echo "=== build Image ==="
if ! make -j"$JOBS" O="$OUT" "${MAKE_ARGS[@]}" Image; then
  echo "=== first pass failed; retrying incrementally (fixdep race guard) ==="
  make -j"$JOBS" O="$OUT" "${MAKE_ARGS[@]}" Image
fi
IMG="$OUT/arch/arm64/boot/Image"
[[ -s "$IMG" ]] || { echo "ERROR: Built Image missing: $IMG" >&2; exit 1; }
python3 -c 'import sys; d=open(sys.argv[1],"rb").read(64); sys.exit(0 if len(d)>=60 and d[56:60]==b"ARM\x64" else 1)' "$IMG" \
  || { echo "ERROR: Invalid arm64 Image magic in $IMG" >&2; exit 1; }
REL="$(cat "$OUT/include/config/kernel.release")"
echo "    Image: $(stat -c%s "$IMG") bytes   release: $REL"

if [[ ${BUILD_DM3Q_MODULES:-0} == 1 ]]; then
  original=$(sha256sum "$IMG" "$OUT/.config")
  make -j"$JOBS" O="$OUT" "${MAKE_ARGS[@]}" modules
  sha256sum --check <<< "$original"
fi

# ---- pack AnyKernel3 ZIP (optional) ----
if [ "${PACK:-0}" = "1" ]; then
  [ -d "$ANYKERNEL_DIR" ] || { echo "ERROR: ANYKERNEL_DIR not found: $ANYKERNEL_DIR" >&2; exit 1; }
  ZIP="$OUT/SM8550_LKM_${REL%%-*}_$(date +%m%d).zip"
  WORK="$(mktemp -d "$OUT/anykernel.XXXXXX")"
  trap 'rm -rf -- "$WORK"' EXIT
  cp -a "$ANYKERNEL_DIR/." "$WORK/"
  rm -f "$WORK"/*.zip "$WORK/zImage" "$WORK/Image"
  cp -f "$IMG" "$WORK/zImage"
  ak="$WORK/anykernel.sh"
  [[ $(grep -c '^do\.devicecheck=' "$ak") == 1 ]] || { echo "ERROR: Invalid AnyKernel devicecheck property" >&2; exit 1; }
  sed -i -e '/^device\.name[0-9]\+=/d' \
    -e 's/^do\.devicecheck=.*/do.devicecheck=1\ndevice.name1=dm1q\ndevice.name2=dm2q\ndevice.name3=dm3q\ndevice.name4=q5q\ndevice.name5=b5q\ndevice.name6=gts9\ndevice.name7=gts9wifi\ndevice.name8=gts9p\ndevice.name9=gts9pwifi\ndevice.name10=gts9u\ndevice.name11=gts9uwifi/' \
    -e "s/^kernel\.string=.*/kernel.string=SM8550 LKM ${REL} by Yucca_A/" "$ak"
  rm -f "$ZIP"
  ( cd "$WORK" && zip -r9 "$ZIP" . -x '*.git*' '*.zip' >/dev/null )
  kernel_publish_artifact "$ZIP"
  echo "=== packed: $ZIP ($(du -h "$ZIP" | cut -f1)) ==="
fi

# ---- Samsung v4 kernel-only boot.img (optional; enabled automatically with --pack or --boot-img) ----
if [ "${BOOT_IMG:-0}" = "1" ]; then
  BOOT_OS_VERSION="${BOOT_OS_VERSION:-${ANDROID_BASE#android}.0.0}"
  BOOT_OS_PATCH_LEVEL="${BOOT_OS_PATCH_LEVEL:-$(date +%Y-%m)}"
  BOOT_OUT="$OUT/SM8550_LKM_${REL%%-*}_$(date +%m%d)_boot.img"
  python3 "$KROOT/scripts/mk_boot_img.py" \
    --kernel "$IMG" \
    --output "$BOOT_OUT" \
    --os-version "$BOOT_OS_VERSION" \
    --os-patch-level "$BOOT_OS_PATCH_LEVEL"
  kernel_publish_artifact "$BOOT_OUT"
  echo "=== boot.img: $BOOT_OUT ($(du -h "$BOOT_OUT" | cut -f1)) ==="
fi
echo "=== DONE ($MODE): $REL ==="
