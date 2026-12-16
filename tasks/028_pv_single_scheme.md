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

## 设计
1. **pv_map.json**：删自创 control/groups 段；legacy 段转正为主段（site）；
   增 CARDCONFIG / CARDCONFIGCHANGE / 37 键配置 PV（逐键带 FTVL/NELM，
   照厂商 db）+ EXTINFO（bo）；枚举 int↔串对照表同入 pv_map（gen_db 与桥共读）
2. **gen_db.py**：删自创展开；site 段展开 cards×ch；输出与两厂商 db 并集
   逐记录可比对（验收项）
3. **main_epics.cpp**：
   - 删自创 PV 的映射与写入组（Process:/DAQ:/Storage: 写 PV、CTRL: 命令 PV；
     quit 走 IPC 直发，无现场消费者）
   - 增**配置 readback**：启动后 + 每次 apply 后，GETCONFIG 取当前配置 →
     caPut `CARD{c}CHANNEL{ch}{KEY}`（枚举按表转 int；float 字段整型截断）
   - 增 **CARDCONFIG 应用**：轮询 CHANGE，0→1 时取 CARDCONFIG 串 →
     解析 `CARDINDEX:n;CHANNEL:ch;KEY:v;...;` → SETCONFIG（后端写 pending JSON，
     下次 Start 生效，同厂商"下次触发生效"）→ 重 readback → 复位 CHANGE=0
   - **逐通道直写检测**：PV 可写（waveform 天然可写）；桥轮询比对上次 apply 值，
     发现差异 → SETCONFIG（厂商"PV=配置源"行为，OPI 直写亦生效）
   - STARTACQ/HANDSHAKE/027.2 外部参数链路原样保留
4. **后端（ConfigModule + IPC）**：新增 GETCONFIG / SETCONFIG 命令（见下节）
5. **gen_pydm.py / msm_app.py**：随新 pv_map 适配（dev pydm 换现场名面）
6. **文档**：README/PV 说明改为"PV 面 = 现场用法"；"兼容层"表述清除
   （它不是兼容层，是主面）
7. 配置双入口不变：WebUI 编辑器走 JSON，py_client 走 PV，同一配置存储

## IPC 与桥实施（2026-12-16 勘察压缩）
### 新增 IPC 命令（IPCServer 分发，同 SETSTORAGERUN 模式）
- `GETCONFIG card=N ch=M` → 发 GetConfig 消息至 ConfigModule，**等回复**
  （sendAndWait），返回该通道 JSON：全通道字段 + 全局存储字段
  （SAVE→startStorage、SAVEPATH→dataSavePath、FILENAME→fileName、
  FILESIZE→maxSaveSizeMB、TRIGDELAYCORRECTION→trig_delay_time_fix）；
  枚举按配置串返回，int 转换在桥侧
- `SETCONFIG card=N ch=M KEY=V [KEY=V ...]` → SetConfig 消息，ConfigModule
  映射 KEY→字段（含枚举反查）→ 更新 config_ + 持久化 pending JSON → 回 OK/err
  （**不 live 生效**，下次 Start 重载，与 g_startFn 语义一致）
### 新配置字段（config_impl：解析/序列化 + 通道键清单；DAQ 侧暂不消费，readback 保真）
- `trig_baseline_mode`（0=固定基线 1=基线跟踪，默认 0）
- `integration_start` / `integration_end`（GMD 积分窗口，默认 0）
### 桥行为要点
- readback 时机：启动（IOC 起来后首次）+ 每次 SETCONFIG 之后
- CARDCONFIG 串：waveform CHAR 数组，caGet 按 CHAR 取 ≤10240B 截 NUL
- CHANGE：waveform LONG×1，caGet 轮询；应用完立即 caPut 0（客户端 5s 超时等 0）
- 直写检测与 readback 写不冲突：桥只 caGet 比较，不改写；apply 后才 caPut 归一值
### 执行序（提交拆分）
1. ✅ 键表定稿 + 四方交叉验证（87dad64）
2. config_impl 新字段（独立小提交）
3. pv_map.json 重构 + gen_db.py + db 重生 + main_epics.cpp + ConfigModule/IPC
   （互相咬合，同一提交）
4. gen_pydm.py / msm_app.py 适配
5. 文档同步
6. sim 栈验收（按下方 TODO 清单）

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

## TODO
- [ ] config_impl 新字段（trig_baseline_mode / integration_start / integration_end）
- [ ] ConfigModule/IPC：GETCONFIG / SETCONFIG 命令 + Controller 路由
- [ ] pv_map.json 重构（373 → 现场全集：231 保留 + CARDCONFIG/CHANGE +
      37 键×16 通道 + EXTINFO）+ gen_db.py + db 重生
- [ ] main_epics.cpp：删自创映射；增 readback 写 + CARDCONFIG 解析应用 +
      CHANGE 复位 + 直写检测
- [ ] EXTINFO 进主 db；msm_ext_run.db 代管库删该记录
- [ ] gen_pydm.py / msm_app.py 适配
- [ ] 文档同步（"兼容层"→"PV 面"）
- [ ] sim 栈验收：
      - **db 面比对**：生成 db 的记录名+类型（FTVL/NELM）与两厂商 db 并集一致
      - PD 版 py_client 直连（Prefix.cfg 指 sim 前缀）：CARDCOUNT/CARDRUN1/
        STARTACQ 起停/主波形+DOWNSAMPLE 比例读/特征值读
      - GMD 现场版 py_client 直连（frame_format=gmd 配置）：INTEGRATION/
        ABSOLUTEINTEGRATION 特征值读、配置键 readback
      - CARDCONFIG 下发（TrigLength + SAVEPATH 各一）→ pending JSON 变更 +
        CHANGE 复位 + 下次 start 生效 + readback 更新
      - 逐通道 PV 直写（不经 CARDCONFIG）→ SETCONFIG 生效
      - 027.2 外部参数链路复验（FEL/实验站各一轮）
      - 自创名 no such PV
