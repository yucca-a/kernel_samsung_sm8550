# Samsung SM8550 (Galaxy S23 / Z Fold5 / Z Flip5 / Tab S9 系列) — LKM GKI Kernel

基于 Google ACK `android13-5.15`（当前 `5.15.224`，KMI `8`）与三星厂商基线维护的 **官方 KernelSU LKM 模式** 内核仓库。所有附加特性均以离线 vendored 方式收敛在 `build/features/` 下，核心内核树保持最小化改动以便持续合并上游 LTS 更新。

## 平台一一对应基线

| 项 | 值 |
| :--- | :--- |
| 平台 / 机型 | `sm8550`（Galaxy S23 / Z Fold5 / Z Flip5 / Tab S9 系列） |
| ACK 基线 | `android13-5.15`（`KMI_GENERATION=8`，由 `build.config.common` 动态读取） |
| 专属编译器 | Android `clang-r450784e`（Clang 14.0.7 / build 8508608，与 `build.config.constants` 强制校验一致） |
| 工具链目录 | `../toolchain_samsung_sm8550/kernel_platform/prebuilts` |
| Defconfig | `arch/arm64/configs/gki_defconfig` |
| AnyKernel3 模板 | `../AnyKernel3_sm8550`（设备校验：`dm1q, dm2q, dm3q, q5q, b5q, gts9, gts9wifi, gts9p, gts9pwifi, gts9u, gts9uwifi`） |
| `boot.img` 规格 | Samsung Android Boot Header v4（`ramdisk_size=0`，`os_version=13.0.0`，`SEANDROIDENFORCE` 尾标） |

## 内置特性（全离线 vendored，无构建期网络拉取）

- **KernelSU 官方 LKM 模式**：内核不内置任何 Root 实现（已彻底移除 ReSukiSU / SUSFS / ZeroMount / KPM），仅保留 `MODULES`、`KPROBES`/`KRETPROBES`、`KALLSYMS`/`KALLSYMS_ALL`、`EXT4_FS`，关闭 `MODULE_SIG_FORCE` / `MODULE_SIG_PROTECT` / `TRIM_UNUSED_KSYMS`。
- **Re:Kernel 11.6**（`build/features/rekernel/`，来源 `Sakion-Team/Re-Kernel@5adec489`）：使用 Generic Netlink 传输（禁用 legacy raw netlink），监控与事件订阅要求 `CAP_NET_ADMIN`。
- **Baseband-guard LSM**（`build/features/baseband-guard/`，来源 `vc-teahouse/Baseband-guard@028ff7fd`）：加入 `CONFIG_LSM`，默认不阻断 `boot`/`recovery` 刷写。
- **快充温度缓解 Hook**（`build/features/fast_charge/`，`CONFIG_YUCCA_FAST_CHARGE=y`）：通过 kretprobe 动态挂载 `sec_battery` 的 `sec_bat_get_temperature`，接口 `/proc/yucca_fast_charge` 默认关闭（`0`），硬性安全上限 `45.0°C`。
- **NTSync**（`build/features/ntsync/`）：Wine / Proton NT 同步原语 `/dev/ntsync`。
- **Droidspaces 容器支持**（`build/features/droidspaces/`）：`SYSVIPC`（含离线 vendored `fix_sysvipc_kabi_6_7_8.patch` 保持 `task_struct` KABI 兼容）、`POSIX_MQUEUE`、`IPC_NS`、`PID_NS`、`DEVTMPFS`。
- **通用网络与文件系统增强**（纯 Kconfig，不篡改 `/proc/config.gz` 或核心源码）：`FQ + BBR`、`NTFS3`、`IP6_NF_NAT`、`IP_SET` + `NETFILTER_XT_SET`、`NETFILTER_XT_TARGET_HL`（TTL）、`NETFILTER_XT_MATCH_ADDRTYPE/RECENT`、`TMPFS_POSIX_ACL/XATTR/INODE64`。
- **SM8550 平台保留项**：保留 `ThinLTO + CFI`（5.15 启动需要 CFI，Full LTO 会超出 CI 内存）、`HUGEPAGE_POOL=y`（`mm/kzerod.c` `-Werror` 依赖）与 `ZRAM_DEF_COMP_LZ4=y`；已修复 `cpufreq.c` `0440` 权限告警，移除历史 ROM gate（`early_assert.c`）和 `gki_ptrace.patch`。

## 构建与输出

```bash
# 仅检查环境与工具链一致性（不修改源码、不下载）
./build.sh lkm --pack --check

# 编译 Image + AnyKernel3 ZIP + Samsung v4 boot.img
./build.sh lkm --pack --jobs 16

# 仅输出 Image + Samsung v4 boot.img（无需 AnyKernel3 目录）
./build.sh lkm --boot-img --jobs 16

# 仅输出 AnyKernel3 ZIP（跳过 boot.img）
./build.sh lkm --pack --no-boot-img --jobs 16
```

产物位于 `out/lkm/`：
- `out/lkm/arch/arm64/boot/Image`
- `out/lkm/SM8550_LKM_<version>_<MMDD>.zip`（AnyKernel3 刷机包，保留手机现有 boot header / ramdisk / 模块）
- `out/lkm/SM8550_LKM_<version>_<MMDD>_boot.img`（未签名 Samsung v4 kernel-only `boot.img`，适合已解锁且关闭/修补 `vbmeta` 的设备直刷 `boot` 分区；不改动 `init_boot` / `vendor_boot` / `vendor_dlkm`。可用环境变量 `BOOT_OS_VERSION` / `BOOT_OS_PATCH_LEVEL` 覆盖头字段）

## 自检测试

```bash
python3 scripts/test_build_entry.py
bash build/test_feature_integration.sh
python3 build/test_feature_failures.py
python3 build/test_rekernel_permissions.py
```
