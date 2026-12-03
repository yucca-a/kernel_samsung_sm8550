# kernel_samsung_sm8550

面向高通骁龙 8 Gen 2（SM8550）三星 Galaxy 机型的自定义 GKI 内核，基于 Google ACK `android13-5.15`（`5.15.224` / KMI `8`），**仅维护 KernelSU 官方 LKM 模式**。

## 支持机型

| 系列 | 型号 | 代号 |
| :--- | :--- | :--- |
| Galaxy S23 / S23+ / S23 Ultra | SM-S911 / SM-S916 / SM-S918 | `dm1q` / `dm2q` / `dm3q` |
| Galaxy Z Fold5 / Z Flip5 | SM-F946 / SM-F731 | `q5q` / `b5q` |
| Galaxy Tab S9 / S9+ / S9 Ultra | SM-X710/716 / X810/816 / X910/916 | `gts9*` |

## 内置特性

- **KernelSU 官方 LKM**：内置 `KPROBES` / `KRETPROBES` / `KALLSYMS`，不内置任何 Root 实现，刷入后配合官方 KernelSU 管理器加载 LKM 即可。
- **Re:Kernel 11.6**：官方 Generic Netlink 通信，支持墓碑/冻结器联动。
- **Baseband-guard**：基带分区写保护（LSM 钩子）。
- **快充温度 Hook**：`/proc/yucca_fast_charge`（默认 `0` 关闭，写入 `1` 开启，安全上限 `45.0°C`）。
- **NTSync**：`/dev/ntsync`，供 Wine / Proton / 容器同步使用。
- **Droidspaces 容器支持**：`SYSVIPC`（KABI 槽位兼容）、`POSIX_MQUEUE`、`IPC_NS`、`PID_NS`、`DEVTMPFS`。
- **网络与文件系统**：默认 `FQ + BBR`、`IPv6 NAT`、`ipset`（含 `xt_set`）、`xt_HL`、`NTFS3`、`TMPFS` xattr / ACL / inode64。

## 编译与产物

使用配套工具链 `clang-r450784e`：

```bash
./build.sh lkm --pack
```

构建完成后在 `out/lkm/` 下同时生成：
- **AnyKernel3 刷机包**：`SM8550_LKM_*.zip`（启用 `do.devicecheck=1`）
- **三星 v4 内核镜像**：`SM8550_LKM_*_boot.img`（kernel-only + `SEANDROIDENFORCE`，可直接刷入 `boot` 分区）

仓库内已配置独立的 GitHub Actions 工作流（`.github/workflows/build.yml`），支持手动触发构建。

## 许可

GPL-2.0。基于 Google ACK `android13-5.15` 与三星 SM8550 开源内核树维护。
