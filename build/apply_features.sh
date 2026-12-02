#!/usr/bin/env bash
#
# apply_features.sh -- stage vendored LKM-compatible features onto the clean ACK tree.
#
# 100% offline and deterministic: all features are vendored under build/features/
# with no network fetches, no config spoofing, and no in-place defconfig edits.
set -euo pipefail
KROOT="$(pwd)"
MODE="${MODE:-lkm}"
HERE="$(cd "$(dirname "$0")" && pwd)"
FEATURES="$HERE/features"

[[ "$MODE" == lkm ]] || { echo "ERROR: Only lkm is maintained." >&2; exit 2; }
[[ ${APPLY_SUSFS:-0} == 0 && ${APPLY_ZEROMOUNT:-0} == 0 ]] || { echo "ERROR: Built-in root features have been retired." >&2; exit 2; }
python3 "$KROOT/scripts/check_lkm.py" source "$KROOT"

log(){ echo "[features:$MODE] $*"; }
die(){ log "ERROR: $*" >&2; exit 1; }

require_patch(){ # patchfile label
  [ -f "$1" ] || die "Missing required patch: $2 ($1)"
  if /usr/bin/patch -p1 -R --forward --dry-run --batch --fuzz=3 <"$1" >/dev/null 2>&1; then
    log "=already $2"
  elif /usr/bin/patch -p1 --forward --batch --fuzz=3 --no-backup-if-mismatch <"$1"; then
    log "+ok $2"
  else
    # Keep rejects and backups. Never erase evidence of a partial application.
    die "Required patch failed: $2; retain .rej files and use a clean build worktree"
  fi
}

############################################################
log "1/5 Baseband-guard (vendored)"
[ -f "$FEATURES/baseband-guard/Kconfig" ] || die "Vendored Baseband-guard missing"
rm -rf security/baseband-guard
cp -a "$FEATURES/baseband-guard" security/baseband-guard
grep -q 'security/baseband-guard/Kconfig' security/Kconfig || \
  sed -i '/^endmenu/i source "security/baseband-guard/Kconfig"' security/Kconfig
grep -Fq 'obj-$(CONFIG_BBG) += baseband-guard/' security/Makefile || \
  printf '\nobj-$(CONFIG_BBG) += baseband-guard/\n' >> security/Makefile
log "  baseband-guard ok"

log "2/5 Re:Kernel 11.6 (vendored)"
[ -f "$FEATURES/rekernel/Kconfig" ] || die "Vendored Re:Kernel missing"
rm -rf drivers/rekernel
cp -a "$FEATURES/rekernel" drivers/rekernel
grep -q 'drivers/rekernel/Kconfig' drivers/Kconfig || \
  sed -i '/^endmenu/i source "drivers/rekernel/Kconfig"' drivers/Kconfig
grep -q 'rekernel/' drivers/Makefile || \
  printf '\nobj-$(CONFIG_REKERNEL) += rekernel/\n' >> drivers/Makefile
log "  rekernel ok"

log "3/5 Fast-charge temperature hook (vendored)"
[ -f "$FEATURES/fast_charge/yucca_fast_charge.c" ] || die "Vendored fast_charge driver missing"
cp -f "$FEATURES/fast_charge/yucca_fast_charge.c" drivers/misc/yucca_fast_charge.c
python3 - <<'PY_FC'
import pathlib
kc = pathlib.Path('drivers/misc/Kconfig'); s = kc.read_text()
if 'config YUCCA_FAST_CHARGE' not in s:
    stanza = ('config YUCCA_FAST_CHARGE\n'
              '\tbool "Yucca fast-charge temperature relief hook (/proc/yucca_fast_charge)"\n'
              '\tdepends on KRETPROBES && PROC_FS\n'
              '\tdefault n\n'
              '\thelp\n'
              '\t  Expose /proc/yucca_fast_charge (disabled by default at boot) to\n'
              '\t  attach a kretprobe to sec_bat_get_temperature with a 45.0C ceiling.\n\n')
    i = s.rfind('\nendmenu')
    kc.write_text((s + '\n' + stanza) if i < 0 else (s[:i+1] + stanza + s[i+1:]))
mk = pathlib.Path('drivers/misc/Makefile'); m = mk.read_text()
if 'CONFIG_YUCCA_FAST_CHARGE)' not in m:
    mk.write_text(m + '\nobj-$(CONFIG_YUCCA_FAST_CHARGE)\t+= yucca_fast_charge.o\n')
PY_FC
log "  yucca_fast_charge ok"

log "4/5 NTSync (vendored)"
[ -f "$FEATURES/ntsync/ntsync.c" ] && [ -f "$FEATURES/ntsync/ntsync.h" ] || die "Vendored NTSync missing"
cp -f "$FEATURES/ntsync/ntsync.c" drivers/misc/ntsync.c
cp -f "$FEATURES/ntsync/ntsync.h" include/uapi/linux/ntsync.h
python3 - <<'PY_NTSYNC'
import pathlib
kc = pathlib.Path('drivers/misc/Kconfig'); s = kc.read_text()
if 'config NTSYNC' not in s:
    stanza = ('config NTSYNC\n'
              '\ttristate "NT synchronization primitive emulation"\n'
              '\tdefault m\n'
              '\thelp\n'
              '\t  Kernel support for Windows NT synchronization primitive\n'
              '\t  emulation (Wine/Proton). If unsure, say N.\n\n')
    i = s.rfind('\nendmenu')
    kc.write_text((s + '\n' + stanza) if i < 0 else (s[:i+1] + stanza + s[i+1:]))
mk = pathlib.Path('drivers/misc/Makefile'); m = mk.read_text()
if 'CONFIG_NTSYNC)' not in m:
    mk.write_text(m + '\nobj-$(CONFIG_NTSYNC)\t+= ntsync.o\n')
PY_NTSYNC
log "  ntsync ok"

log "5/5 Droidspaces SYSVIPC KABI padding (vendored)"
require_patch "$FEATURES/droidspaces/fix_sysvipc_kabi_6_7_8.patch" droidspaces_kabi
log "feature application complete"
