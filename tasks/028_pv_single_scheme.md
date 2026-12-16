# Task 028 — PV 面对齐现场用法（我们是替代者，2026-12-16 立项，当日修订）

## 用户决策（2026-12-16，勿再问）
- 现场部署的是 GMD/PD 参考代码 + 配套 OPI pyDM，py_client 用的就是这些 PV 名；
  **我方是替代者，必须向现场命名对齐**，PV 名只保留一种
- 命名 = pre.cfg 前缀（与参考代码同一机制，部署按装置改）+ 全大写名（无冒号、无 $(I)）
- **INTEGRATION/ABSOLUTEINTEGRATION 保留**——GMD pyclient 在用的特征值名
- **PV 名层建 GMD∪PD 全集**（2026-12-16 补充）：所有装置统一建全套名字
  （8 特征值含积分、37 配置键含 DOWNSAMPLE 比例、全部静态/控制 PV、EXTINFO），
  值按帧模式定（PD 积分轮空 0、GMD 有值；模式键互不干扰）；
  **前缀组合后区分装置**——db 一份模板，换装置只改 pre.cfg
- 要点：匹配现场现有 pyDM / py_client 用法

## 现场用法取证（三来源）
### 1. py_client（/home/zkcx/cxDevice/py_client/，用户实际使用，PD 面）
- 前缀：Prefix.cfg（纯前缀串，语义=我方 pre.cfg 的 P）+ 名，`_get_prefixed_pv()` 拼接
- ZkcxClient.py：`CARDCOUNT`（启动重试 10 次）、`HANDSHAKE`（2s 写 0 报活）、
  `STARTACQ`（1 启动/0 停止）、`CARDRUN1..4`、`CARD1..4`（卡型号）、
  `CARD{1..4}{LIGHT,OFFSETX,OFFSETY}`
- ZkcxClient.py:486-505：特征值 `CARD{c}CHANNEL{ch}{BUNCHID,MAXVALUE,MINVALUE,
  HIGHVALUE,LOWVALUE,VPP}`
- 波形：仅 `CARD{c}CHANNEL{ch}`（全帧）；`CARD{c}CHANNEL{ch}DOWNSAMPLE` **不是波形**，
  是降采样比例（ns/pt）单值 PV——客户端读它显示时间轴（ZkcxClient.py:547-548），
  该 PV 即 37 配置键里的 DOWNSAMPLE（2026-12-16 勘误，此前误判为波形变体）
- zkcxConfig.py：**逐通道配置 PV 面**
  - readback：`CARD{c}CHANNEL{ch}{KEY}`（数字读整型；SAVEPATH/FILENAME 读纯净串）
  - 下发协议：拼 `CARDINDEX:{n};CHANNEL:{ch};KEY:v;...;`（≤10240B）→ 写
    `CARDCONFIG`（stringin）→ 脉冲 `CARDCONFIGCHANGE=1` → **轮询等它回 0**
    （IOC 应用后复位，5s 超时）
  - 存储配置同走此通道：SAVEPATH/FILENAME（string）、FILESIZE（long）

### 2. GMD 现场 pydm 客户端（/home/zkcx/program_GMD/py_client/，用户 2026-12-16 抓取）
- 前缀 Prefix.cfg = `BE-FEL2-GMD1:ADC-1:`（PD 版 = `BE-FEL1-HSS:ADC-1:`，机制相同）
- README 明示：`${P}EXTINFO` 为 0=fel2、1=实验站选择（**027.2 设计与现场一致**）
- 特征值 = PD 6 项 + `INTEGRATION` / `ABSOLUTEINTEGRATION`（每通道 8 项）
- **无 DOWNSAMPLE 波形**（PD 版有）；静态名/配置面与 PD 版一致
- 用户确认（2026-12-16）：两版客户端"大部分一致，就是积分值、绝对积分值变了下"

### 3. GMD 参考代码（qtProgram/WindowManager/epics_pv_monitor）
- `CARDRUN{N}`（:316/:484/:106）、`CARD{N}LIGHT`（:120）——与 py_client 一致
  （早期 grep 出的 CARD1RUN/CARD1LIGHTINTENSITY 是拼接串误匹配，已证伪）
- 特征值：`CARD{c}CHANNEL{ch}INTEGRATION` / `ABSOLUTEINTEGRATION`
  （:730/:733/:891/:895）——GMD 特征值
- 配置键表 epics_pv_monitor.h:116 起：WAVEDATAENABLE、HIGH、LOW（阈值配置，
  区别于特征值 HIGHVALUE/LOWVALUE）、INTEGRATIONSTART、INTEGRATIONEND…
- 同样使用 CARDCONFIG/CARDCONFIGCHANGE/HANDSHAKE/STARTACQ（各 7/7/6/11 处）
  ——下发协议与 py_client 完全一致

### 4. PD 参考代码（/home/zkcx/Program_PD/…/qtProgram/）
- 已核对（2026-12-16）：KParamNames 30 键（见下方全集）；K*ValueMap
  （card_parameter_define.h）= 客户端 combo data = 我方 module_daq 映射表，三方一致

### 5. 两版厂商 db（record 类型取证，2026-12-16）
- PD：/home/zkcx/cxDevice/ZkcxIOC/db/ZkcxIOC.db（4707 行，现场部署版）
  GMD：/home/zkcx/program_GMD/epics_gmd-hamps_ioc/ZkcxIOC/db/ZkcxIOC.db（5063 行）
- **整面全是 waveform 记录**（FTVL 分型，SCAN=Passive），无 ai/longin/longout：
  - CARDCONFIG：CHAR×100000（长串载体）；CARDCONFIGCHANGE：LONG×1（脉冲）
  - 主波形 `CARD{c}CHANNEL{ch}`：UCHAR×1048576
  - 静态：CARDCOUNT/CARDRUN=LONG×1，HANDSHAKE=UCHAR×1，
    CARD{1..4}LIGHT/STARTACQ=DOUBLE×1
  - 特征值：BUNCHID=UINT64×1，余（含 INTEGRATION/ABS）=DOUBLE×1
  - 配置键（37）：TRIGSOURCE/TRIGMODE/TRIGPOLARITY/TRIGLENGTH=DOUBLE×1，
    SAVEPATH/FILENAME=CHAR×1024，FILESIZE=LONG×1024（厂商怪定义，照抄），
    其余=LONG×1
  - GMD 独有 EXTINFO=**bo** 记录（ZNAM/ONAM False/True）——027.2 已按此对齐；
    现 sim 用 msm_ext_run.db 代管，全集后 EXTINFO 进主 db、代管库删该记录
- 两 db 记录名差集 = GMD 独有（EXTINFO/INTEGRATION/ABSOLUTEINTEGRATION/
  INTEGRATIONSTART/END/TRIGBASELINEMODE）+ PD 独有（DOWNSAMPLE/TRIGDELAYCORRECTION）
  ——与全集决策交叉互证
- 我方 025 legacy 段类型与 PD db 已逐键一致（抽样核过）
- db 生成原则：pv_map.json 逐键带 FTVL/NELM，gen_db 输出与两厂商 db 并集
  逐记录可比对（验收项）

## 配置键全集（定稿 2026-12-16，四方交叉验证）
PV readback 名 = `CARD{c}CHANNEL{ch}{KEY}`。来源四方全部对上：
① 两版 py_client config_items（PV 键 = 元组第二元素）
② GMD 厂商 epics_pv_monitor.h KParamNames（30 键）
③ PD 厂商 epics_pv_monitor.h KParamNames（30 键）
④ 厂商 K*ValueMap（card_parameter_define.h）= 客户端 combo data = 我方 module_daq 映射表

- **厂商并集 33**：共同 27（TRIGSOURCE/TRIGMODE/TRIGPOLARITY/TRIGLENGTH/
  TRIGWINDOWSTART/TRIGLEVEL/TRIGPULSEWIDTH/EXTERNALTRIGPOLARITY/TRIGPOSITION/
  TRIGDELAYTIME/VOLTAGEOFFSET/VOLTAGERANGE/DEADTIME/IPGLOBALRST/IPLOGICRST/
  WORKMODE/WAVEDATAENABLE/HIGH/LOW/KX/KY/OFFSETX/OFFSETY/K/K1ST/B1ST/RUNENABLE）
  + 仅 GMD 3（TRIGBASELINEMODE、INTEGRATIONSTART、INTEGRATIONEND）
  + 仅 PD 3（DOWNSAMPLE、TRIGDELAYCORRECTION、FINITETRIGNUM）
- **客户端另加存储 4**：SAVE、SAVEPATH(string)、FILENAME(string)、FILESIZE
  （走同一 CARDCONFIG 通道）
- **全集 37 键**，按用户"全集"决策所有装置统一建；PV 一律 longin/longout
  （SAVEPATH/FILENAME=stringin/stringout）

### 枚举 int↔配置串（PV 值=SDK 硬件值，非 combo index；客户端 currentData() 已证）
| KEY | int → 配置串 |
|---|---|
| TRIGSOURCE | 1=localChannel 2=localBoard 4=global 8=external 16=force 32=cycle（同 mapTrigSource） |
| TRIGMODE | 2=normal 4=autoMode |
| TRIGPOLARITY | 0=Falling 1=Rising |
| EXTERNALTRIGPOLARITY | 0=FallingE 1=RisingE（客户端 line_num 直输） |
| WORKMODE | 0=vpp 1=vmin 2=vmax 3=sum_th_h 4=sum_th_l（KWorkModeMap） |
| DOWNSAMPLE | 1=1GSa/s 2=500MSa/s 4=250MSa/s 8=125MSa/s 16=62.5MSa/s 32=31.25MSa/s（KDownSampleMap） |
| TRIGBASELINEMODE | 0=固定基线 1=基线跟踪 |
| 余 | 直值（RUNENABLE/SAVE 0-1；VOLTAGERANGE 1000/2000；HIGH/LOW/KX..B1ST 数值直传，float 字段按整型截断——客户端自身行为即整型） |

## 对照现状（msm_pvs.db 373 条）
| 段 | 条数 | 处置 |
|---|---|---|
| `$(P)CARD*`（025 对齐旧 ZkcxIOC.db） | 229 | **保留**（已与现场一致） |
| `$(P)STARTACQ` / `$(P)HANDSHAKE` | 2 | **保留**（现场起停/报活 PV，027.2 链路依赖） |
| `$(P)$(I)CTRL/DAQ/Process/Storage:*`（自创统一式） | 142 | **删**（无现场消费者；仓内 dev pydm 由 gen_pydm.py 生成、随 pv_map 自适应） |
| **缺**：CARDCONFIG / CARDCONFIGCHANGE | — | **加**（waveform CHAR×100000 / LONG×1，同厂商 db） |
| **缺**：逐通道配置 readback `CARD{c}CHANNEL{ch}{KEY}` | — | **加**（37 键全集；waveform NELM/FTVL 逐键照厂商 db） |
| **缺**：EXTINFO（GMD 面，027.2 已在用） | — | **加**（bo，同 GMD 厂商 db；sim 代管库删该记录） |

## 设计（定稿 2026-12-16，实施方案 = 方案 B）
1. **pv_map.json**：删自创 control/groups 段；legacy 段转正为 site；增 EXTINFO（bo）、
   config 段（CARDCONFIG 协议 PV + 37 键，逐键带 ftvl/field/enum/app/str/bool/no_db）；
   枚举 int↔串对照表同入 pv_map（gen_db 与桥共读）
2. **gen_db.py**：site 展开 static / card(x) / channel(x,y) / extinfo + config 展开
   CARDCONFIG/CHANGE 与 37 键×通道；输出与两厂商 db 并集逐键可比对
3. **main_epics.cpp**（桥 = 现场 IOC 侧）：
   - 删自创组轮询与 CTRL 命令面；保留 STARTACQ/HANDSHAKE/027.2/特征值/波形/静态
   - **配置 readback**：读 pending（无则 runtime）配置 JSON → enum→int → 写
     `CARD{x}CHANNEL{y}{KEY}`；时机 = 启动 / 每次 apply / pending mtime 变化
   - **CARDCONFIG 应用**：轮询 CHANGE，为 1 → 读 CARDCONFIG 串 →
     `CARDINDEX:n;CHANNEL:ch;KEY:v;...;` 解析 → 写 pending（msm_cli_config）→
     重 readback → 复位 CHANGE=0（客户端等回 0）；**启动先写 CHANGE=0（NORD=1）**
   - **逐通道直写检测**：500ms 批量读配置 PV 与已知值比较 → 变了单键 apply
   - 配置写 = `msm_cli_config save / save-app --config pending`（与 WebUI 同一
     存储与校验，原子写；**不改后端 IPC/ConfigModule**）；下次 Start 生效
4. **gen_pydm.py / msm_app.py / run_scripts**：dev 界面与控制面改现场 PV 名
5. **文档**：PV 说明为"PV 面 = 现场用法"（非兼容层）——README 无具体 PV 列表，
   tasks 内表述已同步
6. 配置双入口不变：WebUI 编辑器走 JSON，py_client 走 PV，同一 pending 配置

## 键→配置字段映射（定稿 2026-12-16）
逐通道键 → `DaqParameter.Cards.Card#N.Channels.Channel#M.*`：
| KEY | 配置字段 | 备注 |
|---|---|---|
| RUNENABLE | runEnable | bool↔0/1 |
| TRIGSOURCE/TRIGMODE/TRIGPOLARITY | trig_source/trig_mode/trig_polarity | 上表枚举 |
| TRIGLENGTH/TRIGWINDOWSTART/TRIGLEVEL/TRIGPULSEWIDTH/TRIGPOSITION/TRIGDELAYTIME | trig_length 等同名 | 直值 |
| EXTERNALTRIGPOLARITY | external_trig_polarity | 0/1↔FallingE/RisingE |
| VOLTAGEOFFSET/VOLTAGERANGE | voltage_offset/voltage_range | 直值 |
| DEADTIME | dead_time | |
| FINITETRIGNUM | finite_trig_num | |
| IPGLOBALRST/IPLOGICRST | ip_global_rst/ip_logic_rst | 0/1 |
| WORKMODE | work_mode | 上表枚举 |
| WAVEDATAENABLE | wave_data_enable | 0/1 |
| HIGH/LOW | value_threshold_high/low | float 字段，整型截断（同客户端行为） |
| KX/KY/OFFSETX/OFFSETY/K/K1ST/B1ST | kx/ky/offsetx/offsety/k/k1st/b1st | 同上 |
| DOWNSAMPLE | down_sample | 上表枚举 |
| TRIGDELAYCORRECTION | **app_config.trigDelayTimeFix（全局）** | 同厂商 softwarePara；逐通道 PV 读全局值 |
| TRIGBASELINEMODE | **新字段 trig_baseline_mode**（默认 0） | GMD 基线模式 |
| INTEGRATIONSTART/INTEGRATIONEND | **新字段 integration_start/end**（默认 0） | GMD 积分窗口（硬件参数，我方帧解析已含积分特征值） |

全局键 → `app_config.*`：
| KEY | 配置字段 |
|---|---|
| SAVE | startStorage（bool） |
| SAVEPATH | dataSavePath |
| FILENAME | fileName |
| FILESIZE | maxSaveSizeMB |

## 实施方案（定稿 2026-12-16，用户确认方案 B）
**方案 B（桥解析 + msm_cli_config 写 pending，不改后端 IPC/ConfigModule）：**
- 桥解析 CARDCONFIG → 按 pv_map.config.keys 的 field/enum 反查 → 调
  `msm_cli_config save --config pending --scope channel --card N --channel M --set Field=Value`
  （app 字段走 `save-app --json '{...}'`）→ 原子写 pending（与 WebUI 同一存储、
  同一校验）；下次 Start 生效（后端 start 链 pending→runtime 重载）
- readback：桥读 pending 优先（否则 runtime）→ 按 enum→int 转 → 写配置 PV；
  时机 = 启动 / 每次 apply / pending mtime 变化
- CARDCONFIGCHANGE 脉冲：轮询读到 1 → 取 CARDCONFIG 串 → 应用 → 立即复位 0；
  **启动时先写 0（NORD=1）**，否则客户端 `status == 0` 对空数组抛异常
- 直写检测：500ms 批量读配置 PV，与上次已知值不同 → 单键 apply
- RUNENABLE 布尔字段：PV 0/1 ↔ 配置 true/false；SAVE/SAVEPATH/FILENAME/
  FILESIZE/TRIGDELAYCORRECTION 为 app 全局字段；DOWNSAMPLE 在 site 段已建 PV
  （config 键表里 no_db=true 不重复建）
- db 记录类型：整面 waveform（照厂商）；TRIGSOURCE/MODE/POLARITY/LENGTH 统一
  LONG（厂商 db 仅 CARD1CHANNEL1 为 DOUBLE、其余 15 通道 LONG，属厂商自身
  不一致，客户端读 int 均兼容）；厂商没有的 DEADTIME/LIGHT 通道级 32 条多建无害

## TODO（已完成于 2026-12-16，提交链见下）
- [x] config_impl 新字段：integration_start/end 026 已有；补 trig_baseline_mode
      （Fixed Baseline/Baseline Tracking，同厂商）+ 可编辑键清单/枚举
- [x] pv_map.json 重构（373 → 778：site 231+EXTINFO + CARDCONFIG/CHANGE +
      37 键×16 通道，DOWNSAMPLE 不重复）+ gen_db.py + db 重生
- [x] main_epics.cpp：删自创组轮询/CTRL；增 readback + CARDCONFIG 解析 +
      CHANGE 复位 + 直写检测；STARTACQ/HANDSHAKE/027.2 链路原样保留
- [x] EXTINFO 进主 db（bo，同 GMD 厂商 db）；msm_ext_run.db 删该记录
- [x] gen_pydm.py / msm_app.py / run_scripts 适配
- [x] sim 栈验收（见下；现场 py_client 原码无头实测 + pyepics 实测）

## 验收记录（2026-12-16，sim 栈 2 卡 8ch，PD 客户端 Prefix.cfg=BE-FEL1-HSS:ADC-1:）
- **db 面比对**：生成 778 条 vs 两厂商 db 并集 747 条
  - 多建 32 条（CARD{x}CHANNEL{y}DEADTIME / LIGHT 通道级，全集无害）
  - 缺 1 条（厂商 TEST 记录，客户端不用，不建）
  - FTVL/NELM：除厂商自身不一致的 CARD1CHANNEL1 4 键（TRIGSOURCE/MODE/
    POLARITY/LENGTH 厂商 DOUBLE，我方统一 LONG）外全一致
- **PD 版 py_client 原码无头实测**（ZkcxConfigDialog + ConfigSender）：
  - 32 项 readback 全对（SAVEPATH=/mnt/localssd、FILENAME=PD、FILESIZE=512、
    RunEnable=1、TrigSource=4、TrigMode=2、TrigPolarity=1、TrigLength=512、
    DownSample=1、WorkMode=3、TrigDelayCorrection=450、High/Low=10/-10 …）
  - 改 TrigLength 512→2000 → ConfigSender 只发该项 → CARDCONFIG+CHANGE 脉冲
    → 复位 0、readback 2000、pending JSON TrigLength=2000 ✓
- **GMD 面**（frame_format=gmd）：INTEGRATION=-2092.37 / ABSOLUTEINTEGRATION=
  2092.37 有值（PD 模式恒 0 ✓）；GMD 键下发 TRIGBASELINEMODE:1 +
  INTEGRATIONSTART:100 + INTEGRATIONEND:200 → pending 存 "Baseline Tracking" /
  "100" / "200"，readback 1/100/200 ✓
- **CARDCONFIG → 下次 start 生效**：下发后 STARTACQ=1 → runtime JSON
  TrigLength=2000 / dataSavePath=/tmp/xx ✓（再 STOP ✓）
- **直写检测**：直接写 CARD1CHANNEL1TRIGLEVEL=77 → pending TrigLevel=77 ✓
- **特征值/波形/静态**：CARDCOUNT=1、CARD1=1073、CARDRUN1 随起停 1/0、
  MAXVALUE≈115.44、VPP≈1.18、BUNCHID 有值、波形 UCHAR 4128 字节、HANDSHAKE=1 ✓
- **027.2 复验**：EXTINFO=0（FEL/bo 在 DB_LONG 转换 OK）→ 无 SETSTORAGERUN；
  EXTINFO=1 → 桥发 `SETSTORAGERUN extInfo=1 runMode=2 runId=42 proposalId=p000042`
  → 后端 external run mode runId=42（不自增）✓
- **自创名 no such PV**：CTRL:start / Process:ch1_frames / DAQ:ch1_frames /
  Process:wave_ch1 均 Channel connect timed out ✓
- 测试中改过的 pending/runtime 已恢复原样（备份 /tmp/pending_backup.json）；
  startStorage=false 无新存盘数据
- **留给用户**：用现场 GMD 版 py_client 直连（Prefix.cfg 改 BE-FEL1-HSS:ADC-1: 或
  在 GMD 栈上试）做最终确认；GMD 客户端 `DOWNSAMPLE`/主波形等在 GMD 栈返回值的
  含义由现场终端确认。

## 提交链（028）
- e6d7c39 立项 → e90f060 修订（转正现场名面）→ 87dad64 键表定稿（37 键）→
  7fcc523 勘察压缩（厂商 db 取证）→ 49f8218 028.2 配置层新字段 →
  7c6ab17 028.3 PV 面转正 + 配置 PV 落地（方案 B）→
  6eff447 028.4 dev 界面/控制面适配 + RUNENABLE/CHANGE 修复
