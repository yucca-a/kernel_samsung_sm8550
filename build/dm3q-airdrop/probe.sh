#!/usr/bin/env bash
# S23 compatibility edits are derived from dtechterminal/s23-ultra-tweaks (GPL-2.0),
# commit 88ae3ade948351dca058c98b5652bc100295b988.
# Compile experimental dm3q modules in a fresh staging directory after building Image and modules.
# Inputs are explicit so this probe never changes the common kernel configuration or release files.
set -euo pipefail
if [[ $# != 6 ]]; then
    echo "usage: $0 KERNEL_OUT S23_TREE S24_TREE VENDOR_EXPORTS_TSV STAGE TOOLCHAIN_PREBUILTS" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
kernel=$(cd "$here/../.." && pwd)
out=$(realpath "$1")
s23=$(realpath "$2")
s24=$(realpath "$3")
vendor_exports=$(realpath "$4")
stage=$(realpath -m "$5")
toolchain=$(realpath "$6")
[[ -s "$out/Module.symvers" && -s "$out/vmlinux" && -s "$out/arch/arm64/boot/Image" ]] || {
    echo "missing full kernel build or Module.symvers in $out" >&2; exit 1
}
grep -qx CONFIG_MODVERSIONS=y "$out/.config"
mkdir "$stage"
mkdir "$stage/include"
clang_version=$(sed -n 's/^CLANG_VERSION=//p' "$kernel/build.config.constants")
export PATH="$toolchain/clang/host/linux-x86/clang-$clang_version/bin:$toolchain/build-tools/linux-x86/bin:$PATH"
donor=vendor/qcom/opensource/wlan
source_paths=("$donor/qcacld-3.0" "$donor/qca-wifi-host-cmn" "$donor/fw-api" "$donor/wonder")
git -C "$s24" diff --quiet HEAD -- "${source_paths[@]}"
git -C "$s24" ls-files -z -- "${source_paths[@]}" |
    tar -C "$s24" --null --no-recursion -T - -cf - |
    tar -x -C "$stage" --strip-components=4
(cd "$stage" && patch --batch --fuzz=0 -p1 < "$here/port.patch")
headers="$s23/kernel_platform/msm-kernel/include"
for header in net/{cfg80211,mac80211,regulatory}.h uapi/linux/nl80211.h linux/ieee80211.h; do
    test -s "$headers/$header"
    mkdir -p "$stage/include/$(dirname "$header")"
    ln -s "$headers/$header" "$stage/include/$header"
done
sdk="$s23/kernel_platform/msm-kernel"
sdk_out="$stage/vendor-sdk"
mkdir -p "$sdk_out" "$stage/yucca/wlan"
(cd "$sdk" && KCONFIG_CONFIG="$sdk_out/.config" scripts/kconfig/merge_config.sh -m -O "$sdk_out" \
    arch/arm64/configs/gki_defconfig arch/arm64/configs/vendor/kalama_GKI.config \
    lego.config arch/arm64/configs/vendor/kalama_sec_defconfig)
vendor_make=(make -C "$sdk" O="$sdk_out" ARCH=arm64 LLVM=1 LLVM_IAS=1 HOSTCC=clang HOSTCXX=clang++ -j"${JOBS:-$(nproc)}")
"${vendor_make[@]}" olddefconfig
"${vendor_make[@]}" modules_prepare
platform="$stage/yucca/wlan/platform"
cp -a "$s23/$donor/platform" "$platform"
ln -s "$s23/vendor/qcom/opensource/securemsm-kernel" "$stage/yucca/securemsm-kernel"
(cd "$platform" && patch --batch --fuzz=0 -p1 < "$here/cnss2.patch")
cat >> "$platform/cnss2/Makefile" <<'KBUILD'

$(addprefix $(obj)/,$(cnss2-y) $(cnss2-m)): private LINUXINCLUDE := $(CNSS_SDK_INCLUDES)
KBUILD
inc="-I$sdk/arch/arm64/include -I$sdk_out/arch/arm64/include/generated -I$sdk/include -I$sdk_out/include"
inc+=" -I$sdk/arch/arm64/include/uapi -I$sdk_out/arch/arm64/include/generated/uapi -I$sdk/include/uapi -I$sdk_out/include/generated/uapi"
for header in compiler-version kconfig compiler_types; do inc+=" -include $sdk/include/linux/$header.h"; done
awk '$3 != "cnss2"' "$vendor_exports" > "$stage/retained.symvers"
make -j"${JOBS:-$(nproc)}" -C "$kernel" O="$out" ARCH=arm64 LLVM=1 LLVM_IAS=1 HOSTCC=clang HOSTCXX=clang++ \
    M="$platform" WLAN_PLATFORM_ROOT="$platform" CONFIG_CNSS_OUT_OF_TREE=y CONFIG_CNSS2=m CONFIG_PCI_MSM=m \
    CONFIG_CNSS2_QMI=y CONFIG_CNSS_PLAT_IPC_QMI_SVC=m CONFIG_CNSS_HW_SECURE_DISABLE=y CONFIG_CNSS2_SSR_DRIVER_DUMP=y \
    "CNSS_SDK_INCLUDES=$inc" KCFLAGS=-D__ANDROID_COMMON_KERNEL__ "KBUILD_EXTRA_SYMBOLS=$stage/retained.symvers" modules
awk '$3=="cnss2"{print $1,$2,$4,$5}' "$vendor_exports" | LC_ALL=C sort > "$stage/expected.exports"
awk '$3~/\/cnss2\/cnss2$/{print $1,$2,$4,$5}' "$platform/Module.symvers" | LC_ALL=C sort > "$stage/actual.exports"
test -s "$stage/expected.exports"
diff -u "$stage/expected.exports" "$stage/actual.exports"
cat "$stage/retained.symvers" > "$stage/vendor.symvers"
awk '$3~/\/cnss2\/cnss2$/' "$platform/Module.symvers" >> "$stage/vendor.symvers"
qca="$stage/qcacld-3.0"
wonder="$stage/wonder"
kbuild=(make -C "$kernel" O="$out" ARCH=arm64 LLVM=1 LLVM_IAS=1 HOSTCC=clang HOSTCXX=clang++
    "NOSTDINC_FLAGS=-nostdinc -isystem $(clang -print-file-name=include) -I$stage/include -I$stage/include/uapi"
    -j"${JOBS:-$(nproc)}")
radio_flags="-D__ANDROID_COMMON_KERNEL__ -DCONFIG_NL80211_TESTMODE=1"
"${kbuild[@]}" M="$qca" WLAN_ROOT="$qca" MODNAME=kiwi_v2 CHIP_NAME=kiwi_v2 WLAN_CTRL_NAME=wlan \
    CONFIG_QCA_CLD_WLAN_PROFILE=pineapple_gki_kiwi-v2 CONFIG_QCA_CLD_WLAN=m CONFIG_QCA_WIFI_ISOC=0 \
    CONFIG_QCA_WIFI_2_0=1 CONFIG_NL80211_TESTMODE=y QCA_WIFI_FTM_NL80211=y \
    WLAN_PLATFORM_INC="$s23/$donor/platform/inc" DATA_IPA_INC="$s23/vendor/qcom/opensource/dataipa/drivers/platform/msm/include" \
    KCFLAGS="$radio_flags -DCONFIG_ARM_SMMU_MODULE=1 -DCONFIG_IPA3_MODULE=1 -idirafter $headers -idirafter $headers/uapi -Wno-error=declaration-after-statement -include $qca/core/pld/src/s23_cnss_compat.h -I$wonder/include" \
    KBUILD_EXTRA_SYMBOLS="$stage/vendor.symvers" modules
"${kbuild[@]}" M="$wonder" KCFLAGS="$radio_flags -I$wonder/include" \
    KBUILD_EXTRA_SYMBOLS="$stage/vendor.symvers $qca/Module.symvers" modules
package="$stage/package"
mkdir "$package"
cp "$platform/cnss2/cnss2.ko" "$qca/kiwi_v2.ko" "$wonder/wonder.ko" "$package/"
baseline=$(find "$out" -type f -name '*.ko' -print -quit)
test -n "$baseline"
expected=$(modinfo -F vermagic "$baseline")
[[ "${expected%% *}" == "$(cat "$out/include/config/kernel.release")" ]]
for module in "$package"/*.ko; do
    [[ "$(modinfo -F vermagic "$module")" == "$expected" ]] || { echo "vermagic mismatch: $module" >&2; exit 1; }
    llvm-strip --strip-debug "$module"
done
python3 "$here/check_bundle.py" "$package" "$out/Module.symvers" "$stage/retained.symvers"
(cd "$out" && sha256sum arch/arm64/boot/Image) | cut -d' ' -f1 > "$package/Image.sha256"
tar -C "$package" -czf "$out/airdrop-modules.tar.gz" cnss2.ko kiwi_v2.ko wonder.ko imports.tsv Image.sha256
