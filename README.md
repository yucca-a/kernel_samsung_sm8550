# kernel_samsung_sm8550

面向骁龙 8 Gen 2（SM8550）三星设备的自定义 GKI 内核，基于 Google ACK `android13-5.15`（`5.15.224` / KMI `8`），仅支持 **KernelSU 官方 LKM**。

## 支持机型

| 系列 | 型号 | 代号 |
| :--- | :--- | :--- |
| Galaxy S23 / S23+ / S23 Ultra | SM-S911 / S916 / S918 | `dm1q` / `dm2q` / `dm3q` |
| Galaxy Z Fold5 / Z Flip5 | SM-F946 / F731 | `q5q` / `b5q` |
| Galaxy Tab S9 / S9+ / S9 Ultra | SM-X71x / X81x / X91x | `gts9*` / `gts9p*` / `gts9u*` |

## 主要特性

- **KernelSU LKM**：保留 `KPROBES` / `KRETPROBES` / `KALLSYMS`，不内置 Root，刷入后配合官方 KernelSU 管理器使用。
- **Re:Kernel 11.6**：Generic Netlink 通信，配合墓碑/冻结器使用。
- **Baseband-guard**：基带分区写保护。
- **快充温度 Hook**：`/proc/yucca_fast_charge`（默认 `1` 开启，写入 `0` 动态卸载，超过 `45.0°C` 自动直通真实温度）。
- **NTSync**：`/dev/ntsync`。
- **Droidspaces 容器**：`SYSVIPC`、`POSIX_MQUEUE`、`IPC_NS`、`PID_NS`、`DEVTMPFS`。
- **网络与文件系统**：默认 `FQ + BBR`、`IPv6 NAT`、`ipset`（含 `xt_set`）、`xt_HL`、`NTFS3`、`TMPFS` ACL / xattr / inode64。

## 编译与刷入

工具链：`clang-r450784e`

```bash
./build.sh lkm --pack
```

产物位于 `out/lkm/`：
- `SM8550_LKM_*.zip`：AnyKernel3 卡刷包
- `SM8550_LKM_*_boot.img`：三星 v4 `boot.img`（可直接刷入 `boot` 分区）

也支持直接在 GitHub Actions 手动触发编译。

## 许可

GPL-2.0。
