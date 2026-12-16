# Task 028 — PV 面对齐现场用法（我们是替代者，2026-12-16 立项，当日修订）

## 用户决策（2026-12-16，勿再问）
- 现场部署的是 GMD/PD 参考代码 + 配套 OPI pyDM，py_client 用的就是这些 PV 名；
  **我方是替代者，必须向现场命名对齐**，PV 名只保留一种
- 命名 = pre.cfg 前缀（与参考代码同一机制，部署按装置改）+ 全大写名（无冒号、无 $(I)）
- **INTEGRATION/ABSOLUTEINTEGRATION 保留**——GMD pyclient 在用的特征值名
- 要点：匹配现场现有 pyDM / py_client 用法

## 现场用法取证（三来源）
### 1. py_client（/home/zkcx/cxDevice/py_client/，用户实际使用，PD 面）
- 前缀：Prefix.cfg（纯前缀串，语义=我方 pre.cfg 的 P）+ 名，`_get_prefixed_pv()` 拼接
- ZkcxClient.py：`CARDCOUNT`（启动重试 10 次）、`HANDSHAKE`（2s 写 0 报活）、
  `STARTACQ`（1 启动/0 停止）、`CARDRUN1..4`、`CARD1..4`（卡型号）、
  `CARD{1..4}{LIGHT,OFFSETX,OFFSETY}`
- ZkcxClient.py:486-505：特征值 `CARD{c}CHANNEL{ch}{BUNCHID,MAXVALUE,MINVALUE,
  HIGHVALUE,LOWVALUE,VPP}`
- 波形：`CARD{c}CHANNEL{ch}` + `CARD{c}CHANNEL{ch}DOWNSAMPLE`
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
- 待核对（预期同命名族；开工时逐键比对）

## 配置键全集（已验证：两版 py_client config_items 元组逐行比对，2026-12-16）
PV readback 名 = `CARD{c}CHANNEL{ch}{KEY}`；zkcx.cfg 两版**逐字节相同**（26 文件级键，
与 PV 键集合不同，PV 键以 config_items 第二元素为准）。
- **共同 25**：SAVE、SAVEPATH(string)、FILENAME(string)、FILESIZE、RunEnable、
  TrigSource、TrigMode、TrigPolarity、TrigLength、TrigWindowStart、TrigLevel、
  TrigPulseWidth、ExternalTrigPolarity、TrigPosition、TrigDelayTime、VoltageOffset、
  VoltageRange、WaveDataEnable、KX、KY、OffsetX、OffsetY、K、K1st、B1st
- **仅 PD 7**：DownSample、TrigDelayCorrection、IpGlobalRST、IpLogicRST、WorkMode、
  High、Low
- **仅 GMD 3**：TRIGBASELINEMODE、INTEGRATIONSTART、INTEGRATIONEND
- **并集 35**（我方 readback PV 按并集建，GMD 现场缺 PD 键不碍事，PV 恒默认值）

## 对照现状（msm_pvs.db 373 条）
| 段 | 条数 | 处置 |
|---|---|---|
| `$(P)CARD*`（025 对齐旧 ZkcxIOC.db） | 229 | **保留**（已与现场一致） |
| `$(P)STARTACQ` / `$(P)HANDSHAKE` | 2 | **保留**（现场起停/报活 PV，027.2 链路依赖） |
| `$(P)$(I)CTRL/DAQ/Process/Storage:*`（自创统一式） | 142 | **删**（无现场消费者；仓内 dev pydm 由 gen_pydm.py 生成、随 pv_map 自适应） |
| **缺**：CARDCONFIG / CARDCONFIGCHANGE | — | **加**（stringin / longin 脉冲复位） |
| **缺**：逐通道配置 readback `CARD{c}CHANNEL{ch}{KEY}` | — | **加**（KEY = PD zkcx.cfg ∪ GMD 键表；SAVEPATH/FILENAME=string、FILESIZE=long、余 long） |

## 设计
1. **pv_map.json**：删自创 ioc/control/groups 段；legacy 段转正为主段；
   增 CARDCONFIG / CARDCONFIGCHANGE / 逐通道配置 PV
2. **gen_db.py**：删自创展开；保留 legacy 展开（cards×ch）；增配置 PV 展开
3. **main_epics.cpp**：
   - 删自创 PV 的映射与写入组（Process:/DAQ:/Storage: 写 PV、CTRL: 命令 PV）
   - 增**配置 readback**：启动后 + 每次 apply 后把当前配置值写入
     `CARD{c}CHANNEL{ch}{KEY}`
   - 增 **CARDCONFIG 应用**：解析 `CARDINDEX:n;CHANNEL:ch;KEY:v;...;` →
     更新配置（写 pending JSON，键映射到 DaqParameter/app_config）→
     **收到即复位 CARDCONFIGCHANGE→0**（客户端只等复位；配置下次 Start 生效，
     与 g_startFn 每次 start 重载语义一致，同厂商"下次触发生效"行为）
   - STARTACQ/HANDSHAKE 逻辑原样保留（027.2 外部参数抓取时机不动）
4. **gen_pydm.py / msm_app.py**：随新 pv_map 适配（dev pydm 换现场名面）
5. **文档**：README/PV 说明改为"PV 面 = 现场用法"；"兼容层"表述清除
   （它不是兼容层，是主面）
6. 配置双入口不变：WebUI 编辑器走 JSON，py_client 走 PV，同一配置存储

## 键→配置映射（开工时逐键填，语义对照 DaqParameter/app_config 现有字段）
| KEY | 类型 | 映射到（预判） |
|---|---|---|
| SAVE / RunEnable | long | app_config.startStorage / 通道 runEnable |
| SAVEPATH / FILENAME | string | app_config.dataSavePath / fileName |
| FILESIZE | long | app_config.maxSaveSizeMB |
| TrigSource/TrigMode/TrigPolarity/TrigLength/TrigWindowStart/TrigLevel/TrigPulseWidth/ExternalTrigPolarity/TrigPosition/TrigDelayTime/TrigDelayCorrection | long | DaqParameter 触发段 |
| TRIGBASELINEMODE（仅 GMD） | long | GMD 基线模式（待对照 DaqParameter 字段） |
| VoltageOffset/VoltageRange/WorkMode/IpGlobalRST/IpLogicRST/WaveDataEnable | long | DaqParameter |
| High/Low（PD 激活；GMD 注释掉但键表支持） | long | 通道阈值 |
| KX/KY/OffsetX/OffsetY/K/K1st/B1st | long | Process 有效数据提取段 |
| INTEGRATIONSTART/INTEGRATIONEND（仅 GMD） | long | GMD 积分窗口（Process GMD 段） |
| DownSample（仅 PD） | long | 降采样档（对应 DOWNSAMPLE 波形 PV） |

## TODO
- [ ] 键→配置映射表逐键落实（35 键对照 DaqParameter/app_config 现有字段，缺字段则补）
- [ ] PD 参考代码 PV 命名族逐键比对（证伪/证实差异）
- [ ] pv_map.json 重构 + gen_db.py + db 重生（373 → 231 + 新增配置面）
- [ ] main_epics.cpp：删自创映射；增 readback 写 + CARDCONFIG 解析应用 + CHANGE 复位
- [ ] gen_pydm.py / msm_app.py 适配
- [ ] 文档同步（"兼容层"→"PV 面"）
- [ ] sim 栈验收：
      - PD 版 py_client 直连（Prefix.cfg 指 sim 前缀）：CARDCOUNT/CARDRUN1/
        STARTACQ 起停/waveform+DOWNSAMPLE 读/特征值读
      - GMD 现场版 py_client 直连（frame_format=gmd 配置）：INTEGRATION/
        ABSOLUTEINTEGRATION 特征值读、配置键 28 项 readback
      - CARDCONFIG 下发（TrigLength + SAVEPATH 各一）→ pending JSON 变更 +
        CHANGE 复位 + 下次 start 生效
      - 027.2 外部参数链路复验（FEL/实验站各一轮）
      - 自创名 no such PV
