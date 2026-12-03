#!/usr/bin/env bash
# S23 compatibility edits are derived from dtechterminal/s23-ultra-tweaks (GPL-2.0),
# commit 88ae3ade948351dca058c98b5652bc100295b988.
# Compile experimental dm3q modules in a fresh staging directory after building Image and modules.
# Inputs are explicit so this probe never changes the common kernel configuration or release files.
set -euo pipefail
if [[ $# != 6 ]]; then
    echo "usage: $0 KERNEL_OUT S23_TREE S24_TREE VENDOR_KO_DIR STAGE TOOLCHAIN_PREBUILTS" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
kernel=$(cd "$here/../.." && pwd)
out=$(realpath "$1")
s23=$(realpath "$2")
s24=$(realpath "$3")
providers=$(realpath "$4")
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
(cd "$providers" && python3 "$here/provider_exports.py") > "$stage/vendor.symvers"
test -s "$stage/vendor.symvers"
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
for module in "$qca/kiwi_v2.ko" "$wonder/wonder.ko"; do
    read -r release _ <<< "$(modinfo -F vermagic "$module")"
    [[ "$release" == "$(cat "$out/include/config/kernel.release")" ]] || exit 1
done

# Check each recorded import against the built kernel and the staged device ELFs.
providers_to_keep=()
for provider in "$providers"/*.ko; do
    [[ "$(modinfo -F name "$provider")" == kiwi_v2 ]] || providers_to_keep+=("$provider")
done
python3 "$kernel/scripts/check_module_imports.py" "$qca/kiwi_v2.ko" --kernel-symvers "$out/Module.symvers" \
    --provider "${providers_to_keep[@]}" > "$stage/kiwi-imports.tsv"
python3 "$kernel/scripts/check_module_imports.py" "$wonder/wonder.ko" --kernel-symvers "$out/Module.symvers" \
    --provider "${providers_to_keep[@]}" "$qca/kiwi_v2.ko" > "$stage/wonder-imports.tsv"
