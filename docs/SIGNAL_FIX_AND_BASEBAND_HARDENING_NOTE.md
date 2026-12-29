# 开机无信号排查修复与基带定位收敛工程手记

> **设备基线**：Redmi `rubypro`（`22101316UCP`）/ Android 14 / MT6877 / 基带 `MOLY.NR15.R3.TC8.PR5.SP.V5.P140`（双卡 4G LTE `460/11`）

---

## 1. 现象与关键破案线索：基带其实活着，死的是上层电话进程

在一次基带 NVRAM 实验（`SP83`）清理并冷重启后，手机出现**双卡无信号、无法蜂窝上网**。直觉很容易怀疑“是不是改 NVRAM 把基带改坏了”，但分层排查的第一组实测证据直接否定了基带损坏：

1. **无线与硬件层完全正常**：
   - `mtkfusionrild` 与双卡 SIM 状态正常（`CARDSTATE_PRESENT` / `APPSTATE_READY`）；
   - `logcat -b radio` 实测双槽均已正常附着 4G LTE（`rat=14`，`DATA_REGISTRATION_STATE` 返回 `REG_HOME`）；
   - `/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/` 内无残留试验文件，核心分区完整。
2. **Android 框架层彻底失联**：
   - `dumpsys telephony.registry` 双卡均卡在 `mVoiceRegState=1(OUT_OF_SERVICE)`、`mDataRegState=1(OUT_OF_SERVICE)`、`mActiveDataSubId=-1`；
   - `ccmni0`～`ccmni20` 网卡全部 `DOWN`；
   - `dumpsys phone` 与 `dumpsys isub` 均直接报错 `Can't find service: phone` / `Can't find service: isub`，`service list` 中核心电话服务全部消失。

> [!IMPORTANT]
> **为什么没重启前一直有信号，一重启就彻底没网？**  
> 因为在未重启的旧进程生命周期里，`com.android.phone` 早已跨过开机初始化阶段；一旦整机冷重启，新建的 `com.android.phone` 在初始化阶段立刻踩雷秒崩，引发系统级熔断。

---

## 2. 完整根因链条（双元凶叠毒）

翻查 `logcat -b crash` 与 `logcat -b system` 后，抓住两条并行的崩溃循环：

```mermaid
flowchart TD
    A["开机硬化脚本 (service.d)"] -->|"pm disable FiveGCloudSyncJobService"| B["com.android.phone 初始化调用 JobScheduler.schedule()"]
    B -->|"抛出 IllegalArgumentException"| C["com.android.phone 连续秒崩"]
    C -->|"ActivityManager 熔断杀停"| D["phone / isub / carrier_config 服务丢失 -> 双卡无信号"]
    A -->|"chmod 0000 覆盖 3 个活跃 SQLite DB"| E["com.miui.securitycenter.remote 无限报 SQLiteCantOpenDatabaseException"]
    F["常驻守护进程"] -->|"周期性重建 0000 占位 DB"| E
    F -->|"检测到权限非 0000 -> 触发修复逻辑"| G["循环执行 pm disable FiveGCloudSyncJobService"]
    G -->|"即使手动 pm enable 下次仍被复写禁用"| B
```

### 2.1 直接引爆无信号的元凶：`FiveGCloudSyncJobService` 被禁用
`logcat -b crash` 捕获到 `com.android.phone` 在 `FiveGThread` 线程上的致命堆栈：
```text
FATAL EXCEPTION: FiveGThread
Process: com.android.phone
java.lang.IllegalArgumentException: Tried to schedule job for non-existent component: ComponentInfo{com.android.phone/com.android.phone.FiveGCloudSyncJobService}
    at android.app.JobSchedulerImpl.schedule(JobSchedulerImpl.java:87)
    at com.android.phone.FiveGCloudSyncJobService.initCloudSyncJobScheduler(FiveGCloudSyncJobService.java:65)
    at com.android.phone.FiveGCloudController.fetchAll5GCloudStatus(FiveGCloudController.java:619)
    at com.android.phone.FiveGManagerBase.onInitFiveGData(FiveGManagerBase.java:600)
```
紧接着 `logcat -b system` 触发熔断：
```text
W ActivityManager: Process com.android.phone has crashed too many times, killing! Reason: crashed quickly
I ActivityManager: Process com.android.phone has died: pers PER
```
随后存活的 `com.android.phone` 仅是被短信 `com.android.mms` 拉起挂载 `MmsSmsProvider` 的空壳进程，电话主服务完全未注册，导致状态栏与全系统显示无信号。

### 2.2 隐藏的回马枪：守护进程硬编码 + `chmod 0000` SQLite 毒丸
只修开机脚本远远不够。清理 `battery_history.db` 期间抓到另一个隐藏的持久化循环：
- `com.miui.securitycenter.remote` 隔几秒就因 `/data/user/0/com.miui.securitycenter/databases/battery_history.db`（`root:root 0000`）抛出 `SQLiteCantOpenDatabaseException` 无限重启，持续刷爆 `logcat -b crash`；
- 排查自定义守护进程源码发现，其自愈函数内置了两段硬编码逻辑：
  1. 强行将 `battery_history.db`、`app_predict_data.db`、`customerpowerchecker.db` 覆写为 `root:root 0000` 占位文件；
  2. 一旦触发加固修复分支，会再次执行 `pm disable com.android.phone/com.android.phone.FiveGCloudSyncJobService`。若不同步修补重编守护进程，下次重启必然复发无信号。

---

## 3. 系统层根治实施记录

| 修复目标 | 具体改动 |
|---|---|
| **开机脚本修复** | 从禁用组件列表移除 `FiveGCloudSyncJobService`；将末尾 `pm disable` 改为 `pm enable`（仅保留 `cmd jobscheduler cancel -u 0 com.android.phone 78888` 取消周期任务而不禁用组件本身）；移除对 3 个活跃 SQLite DB 的 `chmod 0000` 占位语句 |
| **守护进程修补重编** | 修改状态判定与修复函数：排除 3 个活跃 SQLite DB，并将 `pm disable ...FiveGCloudSyncJobService` 改为 `pm enable`；使用 NDK `aarch64-linux-android34-clang` (`-O2 -static`) 重新编译替换 |
| **轮询脚本清理** | 移除对 `app_predict_data.db` 的 15 秒周期 `chmod 0000` 锁死监控 |

> [!NOTE]
> 修复后实测 `com.android.phone` 立即恢复注册，`logcat -b crash` 归零，系统恢复正常双卡在线。

---

## 4. 基带是如何被“干进去”的：从扒固件到 `AT+ESBP` 零漏洞落盘全链路

> [!IMPORTANT]
> **核心定性**：整个过程**没有**靠 0day 漏洞拿到基带 CPU（MOLY RTOS）的任意代码执行（RCE），也**没有**绕过签名重刷固件；真正的路径是：**AP root 扒出整包固件 → 拆出官方 12 万调试符号与 XML 配置库 → Ghidra nanoMIPS 全白盒反编译 → 证伪三条被锁死的硬路 → 直插底层 AT 串口调用基带原生 `AT+ESBP` 接口，让基带自己动手算校验、过芯片硬件加密并写回 NVRAM。**

```mermaid
flowchart TD
    S0["AP Root 提取基带分区<br/>/dev/block/by-name/md1img_a (200 MiB)"] --> S1["解包三大白盒资产<br/>md1rom.bin + md1_dbginfo.bin (120,234 符号) + mddb_meta_odb.xml"]
    S1 --> S2["识别 nanoMIPS:LE:32:default<br/>Ghidra 12.2 批量反编译 atp_* / rmmi_* / sbp_* / SST_* / AtSLA_*"]
    S2 --> R1["路线 1：改固件重刷 md1img<br/>❌ 被 LK 验签堵死 (sbc_en + SHA-256 + RSA-2048 PSS)"]
    S2 --> R2["路线 2：挖 AP→CP 漏洞 / 工程后门 AT+ENGFACTM<br/>❌ 无可用溢出；AtSLA_Rnd_Verify 锁死 RSA-2048 挑战-应答"]
    S2 --> R3["路线 3：AP Root 离线直改 SP80/SP81/明文 SP83<br/>❌ 被硬件 SEJ + 软件 AES 加密堵死 (明文被解成乱码)"]
    S2 --> OK["路线 4：直插 AT 串口 + 借用原生 AT+ESBP (sim=0 通用支)<br/>✅ rmmi_esbp_hdlr 调 sbp_update_specific_*_to_nvram"]
    OK --> CH1["初探：/dev/pts/12 单读者 cat<br/>(易与 URC 抢读截断)"]
    CH1 --> CH2["终版改走专用口：/dev/radio/atci2 (/dev/pts/16) & atci1<br/>由 RIL_ATCI_READER 无损输出至 logcat -b radio"]
    CH2 --> FIN["基带自身完成校验 + SEJ/AES 加密写入 SP80/SP81<br/>重启 100% 持久化生效"]
```

### 4.1 分区提取与官方“白盒资料”解包
1. **整包拉取分区**：利用手机 `root` 从活跃槽 `/dev/block/by-name/md1img_a`（`sdc19`，200 MiB = `209,715,200 B`，有效数据至 `0x47eca36` ≈ 75.5 MiB）`dd` 提取基带镜像，并预先完整备份 `nvram`、`nvdata`、`nvcfg`、`persist`、`protect1`、`protect2` 等分区。
2. **拆出未剥离的符号与结构体定义**：通过 [`unpack_md1rom_and_syms.py`](../scripts/unpack_md1rom_and_syms.py) 解析 MTK 容器段头（魔数 `0x58881688`），拆出三份关键白盒文件：
   - `md1rom.bin`（`33,893,568 B`）：基带主运行镜像，加载映射至基带虚址 `0x90000000`（线性映射 `file_off = VA - 0x90000000`）。
   - `md1_dbginfo.bin`（LZMA 解压后 `4,729,353 B`）：固件内置调试符号表，按 `[start_va][end_va][name]` 顺序解析出 **120,234 条精确函数符号与地址区间**，彻底暴露 `atp_*`（1,090 个 AT 处理器）、`rmmi_*`、`sbp_*`、`nvram_*`、`SST_*`、`AtSLA_*` 等内部函数。
   - `mddb_meta_odb.xml`（`4,693,344 B`）：基带数据库元数据，包含 **662 个 `NVRAM_LID`** 映射以及全部 `SBP_*` 开关的精确 `byte_offset`、`bit_offset` 与语义说明。

### 4.2 识别 nanoMIPS 指令集与 Ghidra 12.2 批量反编译
- 初期排查符号入口时发现约 50% 函数地址呈 2 字节对齐（`% 4 == 2`），且常见 ARM/MIPS32/microMIPS 解码器均在十余条指令内断裂，最终确认 MT6877 基带核采用 **32-bit 小端 nanoMIPS（MIPS I7200，16/32/48 位混合变长指令）**。
- 将 `md1rom.bin` 以 `nanoMIPS:LE:32:default`、基址 `0x90000000` 导入 Ghidra 12.2，通过无头脚本 [`DecompileNanoMipsTargetsEnd2.java`](../scripts/DecompileNanoMipsTargetsEnd2.java) 挂载 12 万符号表，批处理还原核心函数 C 伪代码。

### 4.3 三条“硬闯”路线为何全部撞墙（实测证伪清单）
| 尝试路线 | 实测结论与阻断机制 | 关键反编译 / 实测依据 |
|---|---|---|
| **1. 修改固件并重刷 `md1img`** | ❌ **被 LK 强制验签堵死** | 反编译 LK（`sub_48276a00` → `FUN_4827975c`）证实：解 Bootloader 锁仅影响写保护（`FUN_4827665c`），加载 `md1img` 仍由 `sbc_en`（MMIO `0x11f10060` bit1）+ SHA-256 + `48278968` **RSA-2048 PSS** 验签把关，无厂方私钥无法过检。 |
| **2. 挖 AP→CP 越界漏洞 / 走工程模式提权** | ❌ **无可用溢出且工程后门带非对称锁** | 审计 `nvram_drv_fat_read_section_cmpt@0x911eaa1a`、`atp_ecfgset_handler@0x9009aad6`、`atp_erat_handler@0x9009b5c0`、`ccci_shm_srv_read_get@0x90efbb92` 等均未见可利用越界写；工程模式 `AT+ENGFACTM`（`AtSLA_Rnd_Verify@0x9147d034`）为 16B 随机数的 **RSA-2048 PKCS#1 挑战-应答**，ROM 公钥表（`0x919d5474`）仅有 `n/e`、私钥 `d` 全零。 |
| **3. AP root 离线直接改 NVRAM 文件** | ❌ **硬件 SEJ + 软件 AES 双重加密** | 反编译 NVRAM 读写链证实：`SP80A999`（LID 960）/ `SP81A130`（LID 961）经由外层 **SEJ 硬件 AES**（SoC 硬熔丝密钥 `SEJ_AES_HW_*`）+ 内层软件 AES（`SST_Get_NVRAM_SW_Key`）串行加密；尝试构造明文 `SP83`（LID 963，`flags=0x105477` bit5=1）重挂载后，被基带按密文解密成乱码，回读 `feat[17]` 仍为 `0x09`。 |

> [!NOTE]
> 顺带排查：分析阶段曾通过自研内核模块直走页表 + `ioremap` 绕过 `/proc/<rild>/mem` 的 `EIO`，转储了 `mtkfusionrild` 唯一常驻共享映射 `/dev/ccci_wifi_proxy`（64 KiB `rw-s`），实证其全页仅 9 字节非零、仅服务于 Wi-Fi 代理，不承载 RIL/NVRAM 信令。

### 4.4 最终突破口：底层 AT 通道接管 + 原生 `AT+ESBP` 自加密写回
1. **反编译锁定零漏洞官方写回通道**：
   - 经 Ghidra 还原 `rmmi_esbp_hdlr@0x90bd923c` 与 `sbp_update_specific_feature_to_nvram@0x913b0d68` 证实：
     - `AT+ESBP` 命令在量产固件中**未受 `AtSLA_Is_Verified()` 拦截**；
     - 当第 4 个参数 `sim=0`（通用分支 `cVar3 == '\0'`）时，基带先调 `sbp_general_set_md_feature@0x913b0774` / `sbp_general_set_md_feature_data@0x913b0910` 同步写 SIM0+SIM1 内存，再紧接着调用 `sbp_update_specific_feature_to_nvram`（读/改/写 `0x3c0`=LID 960，160B）或 `sbp_update_specific_data_to_nvram@0x913b0d98`（读/改/写 `0x3c1`=LID 961，132B）——**由基带自己完成校验计算、SEJ 硬件加密与 `SP80`/`SP81` 双份落盘**，直接绕开 AP 侧无加密密钥的死结。
2. **AT 注入通道演进（消除截断）**：
   - **初探阶段**：通过 `strace` 定位 `mtkfusionrild` 持有的虚拟串口，以 root 单读者 `cat /dev/pts/12` + `printf` 打通直连对话（实证 `AT+E5GOPT=0/7` 与 `AT+ESBP=1,136,0,0` 写通 `feat[17] 0x09→0x08`）；但 `/dev/pts/12` 实为 `ptty2noti`，存在与异步 URC（`+ECSQ`）混杂及多线程抢读截断问题。
   - **收官阶段**：枚举 `/dev/radio/` 符号链接，改走专用 ATCI 端口 **`/dev/radio/atci2`**（`-> /dev/pts/16`，主通道）与 **`/dev/radio/atci1`**（`-> /dev/pts/5`），写入指令后由 `mtkfusionrild` 内置 `RIL_ATCI_READER` / `RIL_ATCI2_READER` 线程无损输出至 `logcat -b radio`，配合 `AT+ESBP=5/6,"NAME",val,0`（见 [`step3_apply_sbp_hardening.sh`](../scripts/step3_apply_sbp_hardening.sh)）实现 17 项开关零截断精准写入与验证。

---

## 5. 蜂窝防定位物理边界与基带 17 项主动定位收敛

### 5.1 物理通信边界（为什么 3G 或“只报一次”不行）
- **物理下限不可绕过**：只要使用 SIM 卡联网，射频建链与收发包本身就会让基站直接获得 **服务小区 Cell ID** 与 **时间提前量 TA**（用于时隙同步的距离环），并在跨区切换时更新。3G 不仅同样存在多扇区软切换与 RTT 测距，且 CDMA/EV-DO 已基本退网、抗伪基站能力更弱。
- **真正有效且可落地的方案**：保持 **纯 4G LTE-Only（`nr.disable=1`、`5g.mode=0`）** 避开高密度 5G 微站，同时在基带 NVRAM 层关闭所有**主动上报型 / 协助精测型**开关（MDT、NI-LR、LPP/OTDOA/E-CID、A-GPS/A-GNSS 能力声明、基带-GNSS 时钟同步）。

### 5.2 SBP 位号偏移纠偏
通过 [`verify_rom_sbp_tables.py`](../scripts/verify_rom_sbp_tables.py) 离线解析 `md1rom.bin` 中的真实 ROM 字符串表（feature 表 `0x91b83c70` 共 `0x4df` 项、data 表 `0x91b83a70` 共 `0x80` 项）与 `mddb_meta_odb.xml`，核实了一项关键偏移细节：
- `nvram_ef_sbp_modem_config_struct` 前 4 字节为 `sbp_mode` 头部，因此 `byte_offset` 需减 4 才对应 `AT+ESBP` 数组的实际下标：`arr_idx = byte_offset - 4`，真实 `fid = (byte_offset - 4) * 8 + bit`。
- 实证举例：
  - `SBP_LTE_MDT` 真实 ID 为 **`119`**（`14:7`），而非未减 4 时算出的 `151`；且基带当前基线中 `F[119]` 已是 `0`；
  - `SBP_LBS_CP_BLACK_NILR` 真实 ID 为 **`316`**（`39:4`），而非 `348`。
- 实操规范：直接采用基带原生按名指令 `AT+ESBP=5,"NAME",val,0` / `AT+ESBP=6,"NAME",val,0` 写入全局 `SIM0+SIM1` 并同步加密落盘至 `SP80` / `SP81`；通道走 `/dev/radio/atci2` 与 `/dev/radio/atci1`，由 `mtkfusionrild` 自带的 `RIL_ATCI_READER` / `RIL_ATCI2_READER` 输出至 `logcat -b radio`，彻底消除 `cat /dev/pts/12` 抢读截断。

### 5.3 实测写入并持久化的 17 项基带开关清单
写入前已先通过 [`test_atci_ro.sh`](../scripts/test_atci_ro.sh) 备份 `SP80A/B999`、`SP81A/B130`、`SP82A/B000`。经 [`verify_sbp_diff.py`](../scripts/verify_sbp_diff.py) 逐位核对，**精确改变 13 个特征位 + 4 个数据字节，其余位零误改**：

| 分类 | SBP 开关名 | 位/索引 | 变更 | 作用 |
|---|---|---|---|---|
| **拒绝网络主动定位** | `SBP_LBS_CP_BLACK_NILR` | `F[316]` (`39:4`) | `0 → 1` | 禁止控制面网络主动发起定位请求（`CP NILR not allowed`） |
| **关闭 A-GPS/A-GNSS 声明** | `SBP_POS_MODE_CAPABILITY_SWITCH` | `D[61]` | `3 → 0` | 向 4G 网络声明不支持 AGPS/AGNSS |
| **关闭 NR A-GPS 声明** | `SBP_POS_MODE_NR_CAPABILITY_SWITCH` | `D[88]` | `3 → 0` | 向 5G NR 网络声明不支持 AGPS/AGNSS |
| **封死 MDT 兜底上报** | `SBP_MDT_UI_LOCATION_OFF_STORE_REPORT_MODE` | `D[36]` | `1 → 0` | 定位关闭时不上报缓存位置（`0:Not report`） |
| **封死 MDT 兜底开 GPS** | `SBP_MDT_UI_LOCATION_OFF_GPS_REPORT_MODE` | `D[37]` | `1 → 0` | 定位关闭时不触发开 GPS 上报（`0:Not report`） |
| **关闭 LPP/OTDOA/E-CID** | `SBP_LBS_OTDOA_INTER_FREQ_MEAS` | `F[921]` (`115:1`) | `1 → 0` | 关闭 OTDOA 异频多小区测量能力 |
| **关闭 TDD 时差测距** | `SBP_LBS_LPP_R13_ECID_TDD_RXTX_TIME_DIFF_FEATURE` | `F[593]` (`74:1`) | `1 → 0` | 关闭 LPP R13 E-CID TDD Rx-Tx 时间差上报 |
| **关闭 LPP 提前定位与确认** | `SBP_LBS_RESPONSE_EARLY_FIX` / `SBP_LBS_LPP_ACK_REQUESTED_FOR_UL_MSG` | `F[534]` / `F[665]` | `1 → 0` | 关闭 LPP Early Fix 与上行确认特性 |
| **关闭多星系 GNSS 上报** | `SBP_GNSS_CAPABILITY_REPORT_{GLONASS,BDS,GALILEO,GPS_DUAL_FREQ}` | `F[802..805]` | `1 → 0` | 不向网络上报 GLONASS / 北斗 / 伽利略 / 双频 GPS 能力 |
| **切断基带-GNSS 授时联动** | `SBP_GNSS_MD_TIME_SYNC_{WCDMA,LTE,NR,LTE_SIB}` | `F[835..838]` | `1 → 0` | 切断 WCDMA/LTE/NR 及 LTE SIB 与 GNSS 芯片的时钟同步 |

> [!TIP]
> 其余相关位（如 `SBP_LTE_MDT=0`、`SBP_LBS_CP_PLMN_BLACK_LIST=1`、`SBP_LBS_OTDOA_ADDITIONAL_NBR_CELL_INFO=0`、`SBP_LBS_OTDOA_CS_FOR_RSTD=0`、`SBP_MDT_OBTAINLOCATION_OPEN_GPS=0`、`SBP_ENABLE_IRAT_RSTD=0`）均已天然处于理想收敛态，未做多余修改。

---

## 6. 整机冷重启终验结果

整机 `adb reboot`（34 秒完成开机引导，45 秒等待自启脚本与 Telephony 稳态）后复核：

1. **进程与服务**：`com.android.phone` 一次性启动稳定，核心服务 `phone`、`isub`、`carrier_config`、`telephony.registry` 全部注册就绪；`FiveGCloudSyncJobService` 保持在 `enabledComponents`。
2. **双卡 4G 信号与数据**：Phone 0 与 Phone 1 均为 **`mVoiceRegState=0(IN_SERVICE)`、`mDataRegState=0(IN_SERVICE)`**，纯 4G LTE（`rat=14`，`nr.disable=1`、`5g.mode=0`），`ccmni0` 与 `ccmni1` 均处于 `<UP,LOWER_UP>`。
3. **零崩溃与数据库健康**：`logcat -b crash` 无任何 `FATAL` 或 `AndroidRuntime` 异常；`battery_history.db` 保持 `system:system -rw-rw----`，`com.miui.securitycenter.remote` 稳定运行。
4. **NVRAM 重启保活**：重启后 `SP80A/B999` 与 `SP81A/B130` SHA-256 逐字节未变，`AT+ESBP?` 经 `verify_sbp_diff.py` 比对，17 项改动与卡 1/卡 2 双槽状态 **100% 持久化保留**。

---

## 7. 回滚方法

- 恢复基带 `SP80` / `SP81`：可通过 `AT+ESBP=5/6,"NAME",<原值>,0` 逐项恢复，或 root 下将备份的原文件拷回 `/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/`（保持 `system:radio 0660`）后重启。
