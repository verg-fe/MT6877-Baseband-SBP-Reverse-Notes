# MT6877 Baseband SBP Reverse Notes & Signal Fix

MediaTek Dimensity (MT6877 / Android 14 / `MOLY.NR15` nanoMIPS) 基带全白盒逆向分析、开机无信号根因排查，以及通过原生 `AT+ESBP` 持久化收敛 17 项主动定位/精测开关的工程手记与辅助脚本。

## 核心结论摘要

- **无 0day RCE / 未绕过验签**：LK 强制校 `sbc_en` + SHA-256 + RSA-2048 PSS；`AT+ENGFACTM` 工程后门由 `AtSLA_Rnd_Verify` 锁死 RSA-2048 挑战-应答；`SP80`/`SP81` NVRAM 文件经芯片硬件 SEJ + 软件 AES 双重加密。
- **真正打通的路径**：从 `md1img` 提取 `md1rom` + `md1_dbginfo`（120,234 个官方未剥离调试符号）+ `mddb_meta_odb.xml`，确认指令集为 **32-bit 小端 nanoMIPS（MIPS I7200）** 后通过 Ghidra 12.2 批量反编译，定位到原生写回处理器 `rmmi_esbp_hdlr`；经专用 ATCI 通道 `/dev/radio/atci2` 发送 `AT+ESBP=5/6,"NAME",val,0`（`sim=0` 通用支），由基带自身完成校验计算、硬件加密与 `SP80`/`SP81` 持久化落盘。
- **开机无信号双元凶排障**：排查发现基带硬件与 4G 附着均正常，真正导致无信号的是开机脚本/守护进程禁用 `com.android.phone/.FiveGCloudSyncJobService` 触发 `JobScheduler` 秒崩熔断，叠加 `chmod 0000` 毒化活跃 SQLite DB 引起安全组件崩溃循环。

## 目录结构

- [`docs/SIGNAL_FIX_AND_BASEBAND_HARDENING_NOTE.md`](docs/SIGNAL_FIX_AND_BASEBAND_HARDENING_NOTE.md) — 完整排障实录、基带逆向与攻防路径复盘、SBP 位号偏移纠偏及 17 项冷重启验收记录
- [`scripts/unpack_md1rom_and_syms.py`](scripts/unpack_md1rom_and_syms.py) — 从 `md1img` 容器解包 `md1rom.bin`、解压 `md1_dbginfo.bin` 并解析 `[start, end, name]` 符号表
- [`scripts/DecompileNanoMipsTargetsEnd2.java`](scripts/DecompileNanoMipsTargetsEnd2.java) — Ghidra 12.2 `analyzeHeadless` 无头批处理反编译脚本（`nanoMIPS:LE:32:default` + 符号挂载）
- [`scripts/verify_rom_sbp_tables.py`](scripts/verify_rom_sbp_tables.py) — 核对 `md1rom.bin` 内置 SBP feature/data 字符串表与 `mddb_meta_odb.xml` 描述
- [`scripts/verify_sbp_diff.py`](scripts/verify_sbp_diff.py) — 对 `AT+ESBP?` 回显的 156B feature + 128B data 做逐位 diff 校验
- [`scripts/test_atci_ro.sh`](scripts/test_atci_ro.sh) — `SP80`/`SP81`/`SP82` 备份与 `/dev/radio/atci2` 只读查询测试
- [`scripts/step2_single_esbp.sh`](scripts/step2_single_esbp.sh) — 单比特 `SBP_LBS_CP_BLACK_NILR` 金丝雀写入与双卡验证
- [`scripts/step3_apply_sbp_hardening.sh`](scripts/step3_apply_sbp_hardening.sh) — 批量写入 12 项 feature + 4 项 data 收敛开关

> **安全与合规说明**：本仓库仅包含脱敏后的技术分析文档与自研辅助脚本，不包含任何基带镜像、厂商配置文件、个人设备标识（IMEI/IMSI）或 NVRAM 备份数据。请仅在已授权的自有测试设备上操作，操作前务必自行完整备份 NVRAM 相关分区。
