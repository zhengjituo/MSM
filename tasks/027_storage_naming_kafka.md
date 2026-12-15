# Task 027 — 存盘路径/文件名/Kafka 对齐厂商逻辑（客户要求，2026-12-14）

## 起始 commit
c4f0f1f

## 背景
客户要求：我方存盘的路径、文件名、文件完成通知（Kafka）必须与厂商程序（GMD/PD qtProgram）行为一致，
现场下游（bin2hdf5 转换、Kafka 消费者、数据目录）按厂商格式写死了。
两家厂商代码同一套逻辑（PD 版更干净，GMD 版是其演化），以下全部有代码依据。

## 厂商逻辑全貌（取证）

### 1. 目录：两种模式，`EXTINFO` PV 控制
`data_storage_manager.cpp` 构造时按 `extInfo` 分支：
- **FEL2 模式**（extInfo==0，读不到 EXTINFO 也回退到此）：
  `{dataSavePath}/fel2/diagData/raw/{fileName}/{yyyyMMdd}/r{runId:05d}`
- **实验站模式**（extInfo≠0）：
  `{dataSavePath}/{beamline}/{proposalId}/raw/diagData/r{runId:05d}`
  beamline 按 runMode 映射：`0=amo_col 1=amo_mbs 2=ses_tap 3=ses_pem 4=sss`
- **无 card 子目录**（两版代码里 `/card{index}` 都被注释掉）——卡号靠文件名区分
- 目录不存在则递归创建（`mkpath`）

### 2. 文件名（dat）
`RAW-R{runId:05d}-{fileName}-fADC-Card{cardIndex}-Channel{chNo}-B{bunchId}-S{fileNo:05d}.dat`
- 前缀模板（两家一致）：`RAW-R%1-%2-fADC-Card%3-Channel%4`，%1=runId 5 位补零、%2=fileName（如 GMD1）、%3=卡槽号、%4=通道号
- **B = 第一帧的 bunchId，不补零**（`QString::number(bunchId)`，14 位是因为值就是 14 位）
- **S = fileNo，5 位补零**，从 0 起（S00000）；文件达到 maxSaveSizeMB（默认 500MB）轮转 +1
- **h5 变体无 B 段**：`RAW-R{runId:05d}-{fileName}-fADC-Card{c}-Channel{ch}-S{fileNo:05d}.h5`

### 3. B 字段：占位 + 停采后重命名
- 创建时 B 写死占位 **`B0000`**（文件落盘即叫 `...-B0000-S00000.dat`，运行期间对目录可见）
- 停采 → `BunchIdRenameWorker`（独立线程队列）：**从文件头回读第一帧**（扫 `EB 91`、
  解析帧长、读整帧、尾 EB 92 后 6 字节 U48 = bunchId），正则 `-B\d+-` → `-B{bunchId}-` 重命名
- 重命名成功后发 Kafka（见 §5）
- 我方优势：firstB 在内存里就有（首批帧到达即知），不必回读文件

### 4. S 号续号（跨重启）
PD 版 `StartStorage`：启动时扫目录，正则 `^<前缀>-B[0-9]+-S([0-9]+)\.dat$` 匹配已有文件，
`fileNo = max(已有 S) + 1`。重启不覆盖、不跳号。我方现状 `sequence` 恒从 0 起 —— 缺口。

### 5. Kafka（文件完成通知）
- 时机不变量 = **文件写完 + 关闭**；重命名只是完成标志（厂商在重命名成功后发）
- 空文件（无帧）不发：厂商重命名线程找不到 `EB 91` 即告警退出、不发 Kafka
- 载荷：**最终完整路径，纯字符串**（`publish_msg(topic, newFilePath)`）
- 配置（app_config 软件参数段）：`kafkaEnabled` / `kafkaBroker` / `kafkaRenameTopic`
  - GMD 默认：`true` / `10.25.74.11:9094`（现场）/ `test-bin2hdf5`
  - PD 默认：`false`（且编译开关 `FILE_COMPLETION_KAFKA` 包裹）
- 实现：`KafkaPublisher`（librdkafka rdkafkacpp，异步队列 1 万条、linger 5ms、可选本地备份目录
  `kafka_backup`、`stop(drain)` 排空退出）。vendor 树自带 `3rd_library/rdkafka/`（.so/.a/头文件）

### 6. 参数来源（存盘启动时一次性抓取）
- `dataSavePath`：config（GMD 默认 `/shine_online4`，PD 默认 `./SHINE_Data/Exp/FEL2/ProposalID/raw/diagData/0`）
- `fileName`：config（GMD 站现场配 `GMD1`；代码默认 `"GMD"`）
- `extInfo`：EPICS PV **`{装置前缀}EXTINFO`**（long，0=FEL2，非 0=实验站）
- `runMode`：EPICS PV **`BE-FEL2-DAA:RUNMODE`**（字符串 `AMO_COL/AMO_MBS/SES_TAP/SES_PEM/SSS`）
- `runId` / `proposalId`：EPICS PV **`BE-FEL2-{MODE}:RUNID` / `:PROPOSALID`**
  （MODE 下划线转连字符：`BE-FEL2-SES-TAP:RUNID`；runId 校验 1..99999，proposalId>0 → `p%06d`）
- **FEL 模式 runId = config 值 + 1 并回写 config 持久化**（每次 start 自增）；实验站 runId = PV 一次性
- **任一 PV 读失败（3s 超时）→ 回退 FEL2 本地模式**（log warning，不阻塞存盘）

### 取证文件
- GMD：`/home/zkcx/program_GMD/epics_gmd-hamps_ioc/epics_local/linux_package_v1.1.0.6/Demo/qtProgram/`
  - `WindowManager/data_storage_manager.cpp`（:26-86 目录、:498-505 文件名、:389/697/817/1030 fileNo++）
  - `WindowManager/bunchid_rename_worker.cpp`（:82-172 回读首帧重命名 + Kafka）
  - `WindowManager/epics_pv_monitor.cpp`（:1265-1328 FetchExternalRunParams）
  - `WindowManager/MainWindow.cpp`（:327-351 启动时参数拼装、FEL runId+1 持久化）
  - `config_management/test_params_config.h`（:24-43 参数默认值，含 Kafka）
  - `ExternalModule/KafkaPublisher/KafkaPublisher.h` + `3rd_library/rdkafka/`（可移植实现与库）
- PD：`/home/zkcx/Program_PD/epics_local_software/epics_local_software/qtProgram/`
  - `WindowManager/data_storage_manager.cpp`（:24-38 目录、:324-338 前缀/模式、:345-382 续号+启动、:436-450 B0000/O_EXCL/O_DIRECT/777）
  - `WindowManager/epics_pv_monitor.cpp`（:1097-1162 FetchExternalRunParams，caget 子进程实现）

## 现状差距（我方 module_storage vs 厂商）
| 项 | 我方现状 | 厂商 |
|:--|:--|:--|
| 目录（FEL） | `{savePath}/{felName}/{systemName}/{deviceName}/{date}/{runSerial}/card{slot}` | `{dataSavePath}/fel2/diagData/raw/{fileName}/{date}/r{runId:05d}` |
| 目录（实验站） | ✗ 无 | `{dataSavePath}/{beamline}/{proposalId}/raw/diagData/r{runId:05d}` |
| card 子目录 | `/card{slot}` | ✗（卡号进文件名） |
| 文件名 2 段 | `{systemName}-{deviceName}`（如 HSS-PD） | `{fileName}`（如 GMD1） |
| Card/Channel | `-Channel{physCh}` | `-Card{cardIndex}-Channel{chNo}` |
| B 字段 | `-B{firstB:014d}-B{lastB:014d}`（双 B、补零） | `-B{firstBunchId}`（单 B、不补零） |
| S 字段 | `-S{seq:05d}` ✓ | `-S{fileNo:05d}` ✓（一致） |
| 落盘过程名 | `.tmp`（对目录不可见） | `B0000` 占位（可见），停采重命名 |
| S 续号 | ✗（seq 恒 0 起） | 扫目录 max(S)+1 |
| Kafka | ✗ | 文件完成发最终路径 |
| 参数来源 | config only | config + PV（EXTINFO/RUNMODE/RUNID/PROPOSALID，start 时一次性） |
| runId | expNo + runSerial 两个参数 | 单一 runId（FEL 自增持久化 / 实验站 PV） |
| 权限 / O_DIRECT | 0755 / fopen | 777 / O_DIRECT（PD 版） |

## 设计（增量切分，逐条小改）
1. **027.1 命名对齐（FEL 模式）**——module_storage 路径/文件名改厂商格式：
   - 目录 `{dataSavePath}/fel2/diagData/raw/{fileName}/{date}/r{runId:05d}`，去掉 card 子目录
   - 文件名 `RAW-R{runId:05d}-{fileName}-fADC-Card{slot}-Channel{ch}-B{b}-S{seq:05d}.dat`，单 B 不补零
   - 落盘过程名用 `B0000` 占位（复刻厂商，弃用 .tmp）；**文件完成时**（轮转/停采两点，现有 rename
     钩子已在）重命名为 `B{firstB}`——firstB 已在内存跟踪（`module_storage.cpp:242-244` 首批帧
     `parseBunchID`），无需厂商那样独立重命名线程 + 回读磁盘首帧。厂商在完成点 enqueue 重命名
     （`data_storage_manager.cpp:383/477/690`，轮转与停采都发）
   - 弃 .tmp 不丢"安全关闭标志"：B0000 残留 = 上次未安全关闭，且残留**仍匹配** S 续号正则
     （不重号）；.tmp 残留不匹配正则，重启后新文件可能与中断文件同号
   - 启动扫目录续 S 号（max+1）——只启动时一次（每通道），S 在文件名固定尾部按位置截串即可；
     完成时 rename 1 次 syscall；写帧热路径零涉及
   - config：`dataSavePath`/`fileName`/`runId` 三参数（吸收 felName/systemName/deviceName/expNo/runSerial 语义，旧键兼容读一期）
   - 验收：sim 栈 start/stop/轮转/重启，肉眼对文件名
2. **027.2 实验站模式（PV 参数）**——桥在 STARTACQ=1 时一次性读：
   `EXTINFO` → 非 0 才继续 `BE-FEL2-DAA:RUNMODE` → `BE-FEL2-{MODE}:RUNID`/`:PROPOSALID`；
   解析结果随 START IPC 下发 module_storage；读失败/超时回退 FEL 模式（log warning）
   - FEL 模式 runId 自增+1 持久化（回写 runtime config）
3. **027.3 Kafka**——移植厂商 `KafkaPublisher` + 自带 librdkafka（vendor 树 3rd_library）：
   - config 加 `kafkaEnabled`/`kafkaBroker`/`kafkaRenameTopic`（我方默认 false，现场部署开启）
   - 触发点 = 轮转/停采两完成点在 close/rename 成功后；空文件删除不发
   - 载荷 = 最终完整路径（纯字符串）
   - 验收：本地/现场 topic 消费核对
4. 验收记录 + 文档（module_storage.md 更新命名规则）

## 用户决策（2026-12-14，勿再问）
1. **PV 由桥读**：STARTACQ=1 时桥一次性 ca_get（EXTINFO→RUNMODE→RUNID/PROPOSALID），
   解析结果随 START 下发后端；后端不碰 CA
2. **kafkaEnabled 默认 false**（我方默认关；GMD 现场部署配置里改 true）
3. **777 跟厂商**（027.1 一行 chmod 做掉）；~~O_DIRECT 单列一步（027.4）~~
   **2026-12-15 改判放弃**（见 TODO）：厂商没用、客户无要求；数据面已有 ring2 大缓存
   （512MB/通道）+ stdio 缓冲 + 关闭时 fsync 保完整，本地 SSD + page cache 够用；
   NFS 客户端 O_DIRECT 被内核忽略/不支持，零收益，对齐 I/O 纯增复杂
4. **h5 本期不做**（现场全是 .dat；HDF5 依赖后面再说）
5. **FEL runId 跟厂商**：每次 START 自增 +1 并回写 runtime config 持久化
6. **旧命名参数直接换**（不留兼容读）：删 felName/systemName/deviceName/expNo/runSerial，
   新键 dataSavePath（已有）/fileName/runId；WebUI 配置编辑器与文档同步清

## TODO
- [x] 027.1 命名对齐（FEL 模式）：config 新键 + module_storage 路径/文件名/B0000/S 续号/777 + runId 自增持久化 + 文档
- [x] 027.2 实验站模式：桥 STARTACQ=1 一次性读 EXTINFO→RUNMODE→RUNID/PROPOSALID（libca 临时 channel，3s 预算同厂商 caget），EXTINFO≠0 才发 `SETSTORAGERUN` IPC；后端 Controller 收下、下次 Start 一次性消费（extMode 只由 extInfo 决定，同厂商）；Storage 双模式目录分支（实验站无日期目录）；sim 代管外部 PV（msm_ext_run.db，默认 EXTINFO=0）
- [x] 027.3 Kafka：移植 KafkaPublisher（kafka_publisher.{h,cpp}）+ librdkafka 1.8.0 静态库入库
  extern + 配置三键（kafkaEnabled 默认 false / kafkaBroker / kafkaRenameTopic）+ 完成点触发
  （轮转/停采 rename 成功后发最终完整路径，纯字符串；空文件不发）
- [x] 027.4 O_DIRECT：**放弃**（2026-12-15，用户拍板）。当初为本地 SSD 提的优化项，
  但：①厂商没用、客户无此要求；②数据面已有 ring2 大缓存（512MB/通道）+ stdio 缓冲，
  文件完整性靠关闭时 fsync，不依赖 O_DIRECT；③存网络 NFS 时客户端忽略/不支持 O_DIRECT，
  零收益；④对齐 buffer/长度/偏移 + 弃用 FILE* 纯增复杂度和测试面。代码零改动（从未实现）
- [x] 027.1 sim 栈验收（见下）
- [x] 027.2 sim 栈验收（见下）
- [x] 027.3 sim 栈验收（见下；真实 broker 消费核对留现场）

## 验收记录（027.1，2026-12-14，sim 栈双卡 8ch）
- 目录：`/mnt/localssd/fel2/diagData/raw/PD/20261214/r00148`（厂商 FEL2 格式 ✓）
- 文件名：`RAW-R00148-PD-fADC-Card3-Channel1-B1-S00000.dat`——卡号分卡正确
  （Card#1 slot=3 → Card3，Card#2 slot=5 → Card5，每通道 4ch）✓
- B 段：B1/B4700001/B9400001…= 各文件首帧 bunchId，不补零 ✓
- B0000 占位：运行中可见，停采后残留 0 ✓
- S 续号：跨 restart 从已有文件 max(S)+1 续（实测 S00003→…→S00017 连续）✓
- 轮转：maxSaveSizeMB=512 触发，轮转后新文件继续写、旧文件完成名 ✓
- 权限：目录 777 / 文件 666 ✓
- runId 自增：start 前 147 → start 后 148，回写 pending config（下次 start 从 148 继续）✓
- 修复（验收中发现）：
  1. flush 写路径漏设 firstB → flush 期间轮转出的文件被命名为 B0（补两处 parseBunchID）
  2. 完成判据 `framesConsumed`（会话累计值）误判 0 字节新文件 → 改 `bytesWritten`（每文件量）
- 测试数据（r00147 73G + r00148 53G）已清

## 验收记录（027.2，2026-12-14，sim 栈双卡 8ch）
- 链路：桥在 STARTACQ=1 时 libca 临时 channel 读 `${P}EXTINFO`（DBR_LONG）→ 非 0 才读
  `BE-FEL2-DAA:RUNMODE`（DBR_STRING）+ `BE-FEL2-{MODE}:RUNID`/`:PROPOSALID`（DBR_LONG），
  拼 `SETSTORAGERUN extInfo=1 runMode=2 runId=42 proposalId=p000042` 发 IPC，随后发 START；
  后端 Controller 收下存 `g_runParams`，下次 Start 一次性消费。
- 实验站目录：`/mnt/localssd/ses_tap/p000042/raw/diagData/r00042`（`{beamline}/{proposalId}/raw/diagData/r{runId:05d}`，无日期、无 card 子目录）✓
- 实验站 runId：取 PV 值 42，**不自增、不持久化**（pending runId 保持 155→156，不被 42 覆盖）✓
- RUNMODE 映射：SES_TAP→2→ses_tap；BOGUS_MODE→未识别→默认 AMO_COL（runMode=0，目录 `/mnt/localssd/amo_col/...`）✓
- PROPOSALID：42→`p000042`（6 位补零）✓
- 回退：EXTINFO=0（含 PV 缺省/读不到）→ FEL 模式，runId 自增 151→152→…→156 ✓
- B/S 行为与 027.1 一致：运行中 B0000，停采/轮转后 B{首帧bunchId}（B1/B4700001/B9400001/B14100001），S 跨 restart 续号（S00000→S00004）✓
- 卡号/通道：Card3/Card5 分卡、Channel1..8 ✓
- 修复（验收中发现）：IPCServer `SETSTORAGERUN` 分支 `line.substr(upperLine.size())`
  应为 `line.substr(关键字长度)`，原写法把 args 切成空串（桥发对了但后端收到全 0）。
- sim 代管：`msm_ext_run.db`（EXTINFO 默认 0，RUNMODE=SES_TAP，各 beamline RUNID/PROPOSALID=42），
  run_epics.sh 存在才 `-d` 加载；现场这些 PV 来自外部 IOC，sim 无外部 IOC 故本地代管。
- 注意：softIoc `-d` 一次只吃一个文件，多 db 要重复 `-d`；msm_ext_run.db 的 DESC 不能带 `)` 且 <40 字符（db 解析器限制）。
- 测试数据（fel2 r00152-156 + ses_tap/amo_col p000042）已清

## 验收记录（027.3，2026-12-15，sim 栈双卡 8ch，假 broker 127.0.0.1:19092）
- 默认关：kafkaEnabled 缺省/false → 全程无 Kafka 痕迹（0 条日志、无 publisher 线程）✓
- 启用链路：进程启动时 init 分发携带 Kafka 三键 → `[Storage] Kafka publisher started,
  broker=… topic=test-bin2hdf5`；publisher 进程生命周期创建一次（start 链的
  Storage-only Configure 不带 Kafka 键，不影响）✓
- 轮转点：每文件 512MB 轮转 rename 成功后 enqueue，载荷 = 重命名后最终完整路径
  （纯字符串，同厂商），12s 内 24 条（8ch×3）✓
- 停采点：caput STARTACQ 0 → closeFiles rename 成功后 enqueue，+8 条（整栈 32 = 24+8）✓
- 空文件不发：判据 bytesWritten>0（与 rename 同判据，空文件 remove 不完成不通知）✓
- 不阻塞写盘：publish 入队即返回（异步队列 + 独立 producer 线程），轮转节奏不受影响 ✓
- 优雅退出：~ModuleStorage 里 stop(true) drain 队列 + flush 上限 3s（同厂商）；
  退出日志 `publisher thread stopped` ✓；run_sim_stack stop 宽限 2s→12s（kafka 排水需要）
- 真实 broker 消费核对：本机无 docker/broker，**留现场**（GMD 10.25.74.11:9094 / test-bin2hdf5）
- 修复（验收中发现，**既有 bug**，与 kafka 无关）：main_simsrc CLI 线程用阻塞
  `std::getline(std::cin)` 读 FIFO（`0<>` 打开自身持有写端、永不 EOF）→ `cli.join()`
  永久卡死，后端收到 TERM 永不退出（历史 stop 日志里的 `killed stray` 即此）。
  改 poll 200ms 超时逐字符读 + 循环检查 g_stop（与 main_hwdaq CLI 同模式），
  TERM 后 ~4-8s 干净退出（含 kafka 排水）。
- 库依赖记录：厂商 librdkafka.a 为全特性构建（zlib/SSL/LZ4/SASL/zstd/bz2 编译选项），
  静态链 .a + 系统 .so（CMake find_library 缺任一 FATAL_ERROR 提示）；
  C++ 绑定 librdkafka++.a 需与 librdkafka.a 配套（先绑定后核心）。
- 测试数据（fel2 r00157-164）已清；pending 恢复 kafkaEnabled=false / startStorage=false
