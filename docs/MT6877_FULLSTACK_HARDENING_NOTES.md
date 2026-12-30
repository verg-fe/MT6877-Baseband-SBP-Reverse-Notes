# MT6877 全栈基带加固与物理前端动态微轮换工程手记

> **目标平台基线**：MediaTek Dimensity (MT6877 / Android 14 / `MOLY.NR15` 32-bit LE nanoMIPS)，`sbc_en=1`（eFuse 硬件强制 RSA-2048 PSS 验签，不可刷写未签名 `md1img`）。  
> **安全与脱敏说明**：本文档已彻底剥离真实设备序列号、IMEI/MEID/pESN、真实基站小区信息、IP 地址及宿主机本地路径，仅保留固件虚拟地址、寄存器映射与可复现工程逻辑。

---

## 一、五层纵深加固总览（全部完成真实冷重启闭环）

```mermaid
flowchart TD
    APP["Android App / SDK 感知层"] --> L4["4. AP 内核 LKM 伪装层 (shield 系列 permanent 模块)"]
    L4 --> L1["1. 开机身份重随层 (99-imei-rand-sync.sh: META + DHL IMEI / MEID / pESN)"]
    L1 --> L2["2. 制式与信令收敛层 (99-lte-only-lock.sh: LTE-only + 28/28 SBP + 7/7 IMS)"]
    L2 --> L3["3. 最小发射功率层 (99-lte-min-txpwr.sh: AT+ERFTX 31.875 dB 最大回退)"]
    L3 --> L5["5. 物理前端微时序轮换层 (98-lte-tx-timing.sh + lte_tx_timingd)"]
    L5 --> RF["硬件 TXHW -> TXDFE (0xb8b4010c/14/18) -> Pre-Serdes (0xb8aa02a8) -> 空口"]
```

---

## 二、第 1–3 层冷重启持久化防线

### 1. 仅 LTE 锁死 + 28/28 SBP + 7 项 IMS 匿名化（[`scripts/service.d/99-lte-only-lock.sh`](../scripts/service.d/99-lte-only-lock.sh)）
- **AP 与 Modem 双锁**：
  - AP 侧通过 `cmd phone set-allowed-network-types-for-users` 位掩码（`00000001000000000000` = `LTE|LTE_CA`）、`preferred_network_mode=11,11` 与 `persist.vendor.radio.5g.mode=0` 锁死；
  - Modem 侧经 `/dev/pts/12` 发送 `AT+E5GOPT=0` 与 `AT+ERAT=3,0`（回读 `+ERAT: 7,0,3,0,0`），封死 2G 降维与 NR 接入。
- **SBP `+32` 位 XML 头偏移 Bug 纠偏**：
  - 以 `md1rom.bin` 真实符号表 `FEAT_TBL_VA = 0x91B83C70`（`0x4DF` 项）与 `DATA_TBL_VA = 0x91B83A70`（`0x80` 项）为唯一真值，修正旧 TSV 中的 `+32` 位偏移；
  - 纠偏并持久化 28/28 隐私开关（除原有 17 项外，增补精确 ID `70 DISABLE_EUTRAN_MEAS_AND_REP_CAP=1`、`81 LTE_SON=0`、`664 DISABLE_SON_RACH_REPORT=1`、`675 STMSI_PAGING_ATTACK_HANDLING=1`、`676 IMSI_PAGING_ATTACK_HANDLING=1`、`680 SET_RAT_MODE_LTE_ONLY=1`），冷重启校验 `SP80`/`SP81` SHA-256 逐字节一致。
- **7 项 IMS / SIP 匿名化**：
  - 通过 `AT+ECFGSET` 固化：`user_agent="IMS"`、`omit_sip_instance_in_contact="1"`、`sub_contact_with_sip_instance="0"`、`initial_reg_without_pani="1"`、`add_country_to_pani="0"`、`add_timezone_to_pani="0"`、`access_network_info_type="0"`。

### 2. 基带最小发射功率封顶（[`scripts/service.d/99-lte-min-txpwr.sh`](../scripts/service.d/99-lte-min-txpwr.sh)）
- 向 `/dev/radio/atci1` 与 `/dev/radio/atci2` 双端口按两阶段下发 `AT+ERFTX=1,255,255,255` 与 `AT+ERFTX=9,255,255,255,255,255,255`（`255 * 0.125 = 31.875 dB` 最大回退，LTE PC3 理论上限 `-8.875 dBm`）；
- `pass1_early` 早期下发 + `pass2_post_erat` 等待 `99-lte-only-lock.sh` 完成后再次重申，冷重启后 `AT+ERFTX=11` 与 `logcat -b radio` 校验通过。

### 3. 双卡 IMEI + 14 位 MEID + SHA-1 pESN 开机自动重随（[`scripts/service.d/99-imei-rand-sync.sh`](../scripts/service.d/99-imei-rand-sync.sh)）
- **写保护边界**：`AT+EGMR=1,7,...` 在 `custom_allow_at_write_imei@0x902179a4` 被硬返回 `0` 拦死；磁盘 `CSSD_000` 与 `CK17_000` 受 RSA + HWID（`custom_nvram_check_signed_critical_data`）保护，无法永久落盘覆盖。
- **META + DHL 全链路运行时同步**：
  1. [`ccb_ft_probe.c`](../scripts/probes/ccb_ft_probe.c)（`meta_setimei --imei1 rand --imei2 rand`）绕过 AT 门控写入双卡合法 Luhn IMEI 至 `LD0B_001`；运行需携带 `LD_LIBRARY_PATH=/vendor/lib64:/system/lib64` 以避开 `/linkerconfig/ld.config.txt` 对 `libccci_util.so` 的加载限制；
  2. [`_cc6_dhl_probe.c`](../scripts/probes/_cc6_dhl_probe.c) 通过 DHL `0x18` (`sync-nvram`) 刷入 MD1 RAM 预读缓存；针对冷启后 `0x49101f00` 头部清零的场景，自动回退至直写 `320B` payload 到 `0x49101f40` / `0x49101fe0`；
  3. **14 位 MEID + SHA-1 pESN 同步随机化**：随机生成 `9900` 开头 14 位 MEID 并计算 `pESN = 0x80000000 | SHA1(7B_MEID)[-3:]`，在不改动磁盘签名文件 `CK17_000` 的前提下同步写入 5 处 4 字节对齐 MD1 RAM 地址（`0x284b8b3c` `PswGetMeidInDbPtr`、`0x284b8b14` `PswGetMeidInUsePtr`、`0x284b8b30`、`0x284b8558` `pESN`、`0x490624c8` `CK17_000` RAM 缓存）及 `ro.vendor.oem.imei*` / `ro.vendor.oem.meid`；
  4. 清理 `com.android.phone_preferences.xml` 残留缓存键并重启 `com.android.phone`，等 SIM/LTE/IMS 就绪后执行 `9 <-> 11` 切网收敛使 `gsm.current.phone-type=1,1`，确保 `AT+CGSN`、`AT+GSN`、`AT^MEID`、`iphonesubinfo fn 4/5` 与 `ITelephony.getMeidForSlot`（`service call phone 152`）全栈对齐。

---

## 三、物理射频时序层突破：`.text` 死胡同到 `TXDFE CCList` 动态微轮换

### 1. `.text` 注入硬边界（离线签名与运行时 MPU 双封死）
- 静态上 `el1d_tx_calc_tx_fbd_begin_time@0x9047aa10` 是全固件唯一汇聚 `PRACH` 与 `PUSCH/PUCCH/SRS` 起始 FBD 时间戳的函数（在 `0x9047ab44` 可放 4B `BC` 跳转跳板），但在量产设备上存在三道硬限制：
  1. **`sbc_en=1` + RSA-2048 PSS**：未经 OEM 私钥重签的 `md1img` 刷入 B 槽会立刻触发启动失败并由 A/B 回退到 A 槽（实测后已从完整的 `200 MiB` 官方签名 `md1img_a` 全量写回恢复 `md1img_b`，避免 `33 MiB` 截断镜像误清尾部 `md1drdi`/`md1dsp`/`md1_mddb`）；
  2. **硬件 MPU**：活机读回 `MPU_C0`（`0x040a36dc`）证实 `.text`（`0x90000000`）受硬件 RO/RX 保护，所有数据 RAM（`R02..R30`）均带 `NX=1`；
  3. **AP↔MD1 CCB RTT**：[`cc6_dhl_v2.c`](../scripts/probes/cc6_dhl_v2.c) 修复了 `0xcc` 共享内存描述符魔数 `0x10efcaac` 位于偏移 `0x4c`（分布在 `buf=2/3/4`）以及首包吐 ~524 KB trace 积压的问题后，实测 AP→MD1 读往返 RTT 为 `min=40ms / avg=59.1ms / max=122ms`，无法由 AP 按 1 ms TTI 同步发包调度。

### 2. 突破路径：`EL1_TXDFE_CCList` + `0x256c3954` 协同动态轮换
- **寄存器与反编译机制**：
  - `EL1_TXDFE_Get_DFE_Timing@0x90468254`（`(val + 0xf6) >> 3` 无符号逻辑右移）与 `EL1_TXDFE_Dfe_Rt_On_Ctrl@0x9046852e` 从 `EL1_TXDFE_CCList[0]`（`0x256c0d98`）读取 `+0x34`（`491.52 MHz` 刻度，20MHz 基线 `783`）与 `+0x38`（`594`）写入 TXDFE 硬件寄存器 **`0xb8b40118` / `0xb8b4010c` / `0xb8b40114`**，读取 `+0x48`（`156.0 MHz` 刻度，基线 `3710`）写入 Pre-Serdes 寄存器 **`0xb8aa02a8` / `0xb94a02a8`**；
  - `0x256c3954[0..1]`（`61.44 MHz` half-Ts，20MHz Slot 0 基线 `146`、Slot 1 PRACH 基线 `668`）则控制 `EL1D_TXHW_Common_Fdctl` 准备提前量；
  - 按 `Δ(+0x34)=Δ(+0x38)=8*Δ`、`Δ(+0x48)=round(Δ*156.0/61.44)`、`Δ(3954)=Δ` 比例协同调节，可在不引入 `TXHW ↔ TXDFE ↔ Pre-Serdes` 内部偏斜的前提下双向平移上行物理发包时机：
    - **安全可用跨度**：`-74 .. +123` half-Ts（即延后 **`+1.204 µs`** 至提前 **`-2.002 µs`**，总跨度 **`3.206 µs`**；延后下界受无符号 `SRL 3` 的 `+0x38 >= 0` 约束）；
    - **物理空口因果消融验证**：单独对 `CCList` 施加 `-61` half-Ts（`+0.993 µs` 延后）而不改 `0x256c3954`，基站闭环立即将 `TA_acc` 从 `0x60` 上调至 `0xa0`，直接佐证 `CCList` 驱动真实射频空口时机。
- **常驻守护架构（[`lte_tx_timingd.c`](../scripts/tx_timing/lte_tx_timingd.c) + [`tx_timing_ctl.sh`](../scripts/tx_timing/tx_timing_ctl.sh) + [`98-lte-tx-timing.sh`](../scripts/service.d/98-lte-tx-timing.sh)）**：
  - **防漂移基准源**：`ENL1_LTE_TXDFE_Timing_Setting@0x90da6578` 切换带宽/重配小区时仅重算未修改的 **Writebuffer（`0x256c11e8`）** 再拷入 **Activebuffer（`0x256c0d98`）**，因此守护进程始终基于 `0x256c11e8` + `0x256c3abe`（带宽表 `0x91a53ba8`）+ `0x256c0db4`（PRACH 格式）动态计算真实基线，绝不二次叠加；
  - **微双向高速轮换配置**（[`tx_timing_config`](../scripts/tx_timing/tx_timing_config)）：`-68..+25` half-Ts（**`+1.107 ~ -0.407 µs`**），间隔 **`300–500 ms`** 从 `/dev/urandom` 随机抽取，同步更新 Slot 0（PUSCH/PUCCH/SRS）与 Slot 1（PRACH）；异步写耗时 `< 2 ms`，每 `1200 ms` 复核防刷回（`REAPPLY`）。
- **端到端实测**：
  - `300–500 ms` 随机轮换下高频 `ping -c 20 -i 0.5` **`20/20` 0% 丢包**；
  - 固定极值 `-68`（`+1.107 µs`，含 Slot 1 PRACH 偏移）下开关飞行模式：**`t=3s` 重连附着，后测 `ping 5/5` 0% 丢包**，`reapplies=8` 自动补写生效；
  - 冷重启开机门控联动（`98-lte-tx-timing.sh` 等待 `99-imei-rand-sync.sh` 释放 CCB `uid=0x39` 后拉起）：实测 `uptime=234s` 自动启动 `lte_tx_timingd`，连续轮换 0 报错、`ping 10/10` 0% 丢包、`dmesg` 零 MD1 看门狗复位。

---

## 四、关键避坑清单与物理诚实边界

1. **避免 CCB `uid=0x39` 并发抢占**：两个用户态进程同时读写 `/dev/ccci_raw_dhl` (`uid=0x39`) 会导致 `EBUSY (16)` 并可能触发 MD1 看门狗异常复位（表现为蜂窝数据短暂断流重拨）。`98-lte-tx-timing.sh` 必须等待 `99-imei-rand-sync.sh` 完结且无探针残留后再启动。
2. **重启 `com.android.phone` 后的伴随联动**：若系统启用了 `nl80211` 扫描伪装内核模块，重启电话服务导致 `wpa_supplicant` PID 变更时需同步更新 `wpa_pid`，否则可能出现无法匹配本地真实 Wi-Fi 的情况。
3. **两项客观诚实边界**：
   - **未接外部 USRP/频谱仪做 OTA 空口测量**：时间偏移由固件寄存器逻辑与基站闭环 `TA_acc` 响应推算佐证；
   - **多站 TDOA 物理极限**：发射端自身微秒级时序轮换可有效干扰单站定时特征、硬件群延迟指纹与跨帧 TA 追踪，但在多站同时接收同一上行突发的到达时间差（TDOA）测量中，同一发包的共模发射偏移会在做差时相互抵消；抗多站同时接收仍主要依赖最小发射功率封顶（`AT+ERFTX`）与仅 LTE 锁死。
