#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
APPLY="$ROOT/build/apply_features.sh"
BUILD="$ROOT/build/build.sh"
PROFILE="$ROOT/scripts/build_profile.sh"

fail() { echo "FAIL: $*" >&2; exit 1; }
require_grep() { local pat="$1" file="$2" msg="$3"; grep -Eq "$pat" "$file" || fail "$msg"; }
reject_grep() {
  local pat="$1" msg="$2"; shift 2
  if grep -Eq "$pat" "$@"; then
    fail "$msg"
  fi
}

# 1. Toolchain matches build.config.constants (1-to-1 SoC alignment)
source "$PROFILE"
CONST_CLANG="clang-$(sed -n 's/^CLANG_VERSION=\([^[:space:]]\+\)$/\1/p' "$ROOT/build.config.constants" | head -n1)"
[[ "$BUILD_CLANG" == "$CONST_CLANG" ]] || fail "Toolchain drift: profile=$BUILD_CLANG constants=$CONST_CLANG"
[[ "$BUILD_TOOLCHAIN_REPO" == "toolchain_samsung_${BUILD_SOC}" ]] || fail "Toolchain repo must match SoC: $BUILD_TOOLCHAIN_REPO"

# 2. Short-commit version naming & dynamic KMI reading
require_grep 'git rev-parse --short=7 HEAD' "$BUILD" "build.sh must derive default build id from commit"
require_grep 'KMI_GENERATION=' "$BUILD" "build.sh must read KMI_GENERATION from build.config.common"
require_grep 'YuccaA-\$\{BUILD_ID\}-4k' "$BUILD" "localversion must use short commit build id"
reject_grep 'shuf -i|abogki' "build.sh must not use random build numbers" "$BUILD"

# 3. Offline vendored features; retired root & anti-detection hacks fully removed
reject_grep 'curl|git clone|WildKernels|IP6_NF_NAT_FIX_MARKER|unicode_bypass_fix|early_assert|yucca_token|gki_ptrace' \
  "Retired network fetches, config spoofing, Unicode/ptrace/ROM-gate hacks must stay removed" "$APPLY" "$BUILD"
reject_grep 'ReSukiSU/|susfs4ksu|Super-Builders|fetch_kernelsu\.sh' \
  "Retired built-in root dependencies must stay removed" "$APPLY" "$BUILD"

for f in \
  "$ROOT/build/features/baseband-guard/Kconfig" \
  "$ROOT/build/features/rekernel/Kconfig" \
  "$ROOT/build/features/fast_charge/yucca_fast_charge.c" \
  "$ROOT/build/features/ntsync/ntsync.c" \
  "$ROOT/build/features/droidspaces/fix_sysvipc_kabi_6_7_8.patch"; do
  [[ -f "$f" ]] || fail "Missing vendored feature asset: $f"
done

# 4. Feature invariants
require_grep '\-e NETFILTER_XT_SET' "$BUILD" "build.sh must enable NETFILTER_XT_SET"
require_grep '\-e YUCCA_FAST_CHARGE' "$BUILD" "build.sh must enable YUCCA_FAST_CHARGE"
require_grep '\-d REKERNEL_LEGACY_NETLINK' "$BUILD" "build.sh must disable legacy ReKernel transport"
reject_grep '\-e REKERNEL_LEGACY_NETLINK' "build.sh must not enable legacy ReKernel transport" "$BUILD"
legacy_default=$(sed -n '/^config REKERNEL_LEGACY_NETLINK/,/^endmenu/p' \
  "$ROOT/build/features/rekernel/Kconfig" | grep -E '^[[:space:]]*default ')
[[ "$legacy_default" =~ default[[:space:]]+n$ ]] || fail "ReKernel must default to Generic Netlink"
require_grep 'REKERNEL_MAJOR_VERSION[[:space:]]+"11\.6"' "$ROOT/build/features/rekernel/rekernel.h" \
  "ReKernel must remain on official 11.6"

python3 "$ROOT/scripts/check_lkm.py" source "$ROOT"
echo "feature integration checks passed (${BUILD_SOC}, unified LKM-only offline)"
