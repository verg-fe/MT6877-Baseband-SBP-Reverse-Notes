# MT6877 Baseband Reverse Notes, SBP/IMS Hardening & Runtime TX Timing

MediaTek Dimensity (MT6877 / Android 14 / `MOLY.NR15` nanoMIPS) 基带全白盒逆向分析、无信号排障、全栈隐私收敛与物理前端 `EL1_TXDFE_CCList` 动态微轮换工程手记及可复现脱敏脚本。

## 核心成果总览（均已完成冷重启实证闭环）

1. **仅 LTE 锁死 + 28 项 SBP 纠偏 + 7 项 IMS 匿名化**（[`scripts/service.d/99-lte-only-lock.sh`](scripts/service.d/99-lte-only-lock.sh)）：
   - 修正旧 XML 映射 `+32` 位（data `+4B`）偏移 Bug，以 `md1rom.bin` `FEAT_TBL_VA = 0x91B83C70` / `DATA_TBL_VA = 0x91B83A70` 为准持久化 28/28 SBP 开关与 7 项 IMS/SIP 匿名参数，AP/Modem 双锁 `LTE|LTE_CA`（`AT+ERAT=3,0` + `AT+E5GOPT=0`）。
2. **基带最小发射功率封顶**（[`scripts/service.d/99-lte-min-txpwr.sh`](scripts/service.d/99-lte-min-txpwr.sh)）：
   - 两阶段双端口下发 `AT+ERFTX=1,255,255,255` 与 `AT+ERFTX=9,...`（`31.875 dB` 最大回退），防止切网或重注覆盖。
3. **双卡 IMEI + 14 位 MEID + SHA-1 pESN 开机全自动重随**（[`scripts/service.d/99-imei-rand-sync.sh`](scripts/service.d/99-imei-rand-sync.sh)）：
   - 绕过 AT 写锁（`custom_allow_at_write_imei@0x902179a4`）与签名磁盘 `CSSD_000`/`CK17_000` 校验：META `FT_Nvram_Write` + DHL `0x18` 运行时内存缓存直写，同步 `AT+CGSN` / `AT^MEID` / Android `iphonesubinfo` / `getMeidForSlot` 全栈一致。
4. **物理前端微时序动态随机轮换**（[`scripts/tx_timing/lte_tx_timingd.c`](scripts/tx_timing/lte_tx_timingd.c) + [`scripts/service.d/98-lte-tx-timing.sh`](scripts/service.d/98-lte-tx-timing.sh)）：
   - 实证 `.text` 受硬件 MPU 只读与 `sbc_en=1` RSA-2048 PSS 锁死、数据 RAM 带 `NX=1`；转向协调改写 `EL1_TXDFE_CCList[0]`（`0x256c0d98 +0x34/+0x38/+0x48` 及 Slot 1 PRACH）与 `0x256c3954[0..1]`（以未改 `Writebuffer 0x256c11e8` 作防漂移基准），实现 `300–500 ms`、`-68..+25` half-Ts（`+1.107 ~ -0.407 µs`）高速微双向轮换，通过极值 `-68` 飞行模式 PRACH 重连与冷重启 CCB 门控联动验收。

## 目录结构

- **文档**：
  - [`docs/SIGNAL_FIX_AND_BASEBAND_HARDENING_NOTE.md`](docs/SIGNAL_FIX_AND_BASEBAND_HARDENING_NOTE.md) — 开机无信号排障实录与初始 17 项 SBP 收敛记录
  - [`docs/MT6877_FULLSTACK_HARDENING_NOTES.md`](docs/MT6877_FULLSTACK_HARDENING_NOTES.md) — 全 5 层基带加固、IMEI/MEID 运行时重随与 `EL1_TXDFE_CCList` 动态时序轮换手记
- **固件解包与反编译工具（`scripts/`）**：
  - [`unpack_md1rom_and_syms.py`](scripts/unpack_md1rom_and_syms.py)、[`DecompileNanoMipsTargetsEnd2.java`](scripts/DecompileNanoMipsTargetsEnd2.java)、[`verify_rom_sbp_tables.py`](scripts/verify_rom_sbp_tables.py)、[`verify_sbp_diff.py`](scripts/verify_sbp_diff.py)、[`test_atci_ro.sh`](scripts/test_atci_ro.sh)、[`step2_single_esbp.sh`](scripts/step2_single_esbp.sh)、[`step3_apply_sbp_hardening.sh`](scripts/step3_apply_sbp_hardening.sh)
- **底层自研探针源码（`scripts/probes/`）**：
  - [`ccb_ft_probe.c`](scripts/probes/ccb_ft_probe.c) — CCCI META/FT NVRAM 读写探针
  - [`_cc6_dhl_probe.c`](scripts/probes/_cc6_dhl_probe.c) / [`cc6_dhl_v2.c`](scripts/probes/cc6_dhl_v2.c) — `/dev/ccci_raw_dhl` (`uid=0x39`) `0x15` 读 / `0x18` 写与 `CCList` 消融测试探针（v2 修复 `0x4c` 魔数偏移与环排空）
  - [`_cc6_at_probe.c`](scripts/probes/_cc6_at_probe.c) — 无残留读端子的轻量 AT 串口探针
- **物理前端微时序轮换守护（`scripts/tx_timing/`）**：
  - [`lte_tx_timingd.c`](scripts/tx_timing/lte_tx_timingd.c)、[`tx_timing_config`](scripts/tx_timing/tx_timing_config)、[`tx_timing_ctl.sh`](scripts/tx_timing/tx_timing_ctl.sh)
- **开机自启服务脚本（`scripts/service.d/`）**：
  - [`99-lte-only-lock.sh`](scripts/service.d/99-lte-only-lock.sh)、[`99-lte-min-txpwr.sh`](scripts/service.d/99-lte-min-txpwr.sh)、[`99-imei-rand-sync.sh`](scripts/service.d/99-imei-rand-sync.sh)、[`98-lte-tx-timing.sh`](scripts/service.d/98-lte-tx-timing.sh)

> **安全与合规说明**：本仓库仅包含脱敏后的技术分析文档与自研辅助脚本，不包含任何基带镜像、厂商配置文件、个人设备标识（IMEI/MEID/IMSI）或 NVRAM 备份数据。请仅在已授权的自有测试设备上操作，操作前务必完整备份 NVRAM 相关分区并保留救砖安全开关（`/data/adb/.shield_safe_mode` / `/sdcard/RESCUE`）。
