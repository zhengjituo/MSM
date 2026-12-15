# module_storage — 存盘模块

## 功能简介
从 ring buffer 读取数据，fwrite 写入文件。支持自动 rotate（按文件大小），每通道独立文件。

## 输入
- `SaveBatchAll` — 批量存盘请求（含 nCh、batchSize）
- `Start` / `Stop`
- `Record` — 开始/停止录盘
- `Status`

## 输出
- 磁盘文件（厂商格式，task 027）。目录随 **EXTINFO** 分两种模式，文件名规则相同：
  - **FEL2**（EXTINFO=0，缺省）：
    `{dataSavePath}/fel2/diagData/raw/{fileName}/{YYYYMMDD}/r{runId:05d}`
  - **实验站**（EXTINFO≠0）：
    `{dataSavePath}/{beamline}/{proposalId}/raw/diagData/r{runId:05d}`
    （`beamline` 由 RUNMODE 映射 amo_col/amo_mbs/ses_tap/ses_pem/sss，无日期目录）
  - 文件名：`RAW-R{runId:05d}-{fileName}-fADC-Card{槽号}-Channel{通道}-B{首帧bunchId}-S{seq:05d}.dat`
- 模式参数（extInfo/runMode/proposalId/runId）由 **EPICS 桥**在 STARTACQ=1 时一次性读
  外部 PV 后经 `SETSTORAGERUN` 下发，随下次 Start 生效（同厂商；后端不碰 CA）。
  实验站 runId 取 PV 值、不自增不持久化；FEL runId 每次 start 自增 +1 并回写 config
- 落盘过程名 B 段为 `B0000` 占位（残留 = 未安全关闭）；文件完成（轮转/停采）时
  重命名为 `B{首帧bunchId}`（不补零），firstB 内存已有、无需回读文件
- S 号跨重启续号（启动扫目录 max(S)+1）；目录 777 / 文件 666（同厂商，异用户可读）
- 完整规则与厂商取证见 `tasks/027_storage_naming_kafka.md`

## 文件完成通知（Kafka，task 027.3）

- 开关 `app_config.kafkaEnabled`（缺省 **false**），另有 `kafkaBroker` / `kafkaRenameTopic`，
  键名与厂商一致；进程启动时读取一次（publisher 进程生命周期创建，同厂商）
- 时机不变量：**文件写完 + 关闭 + 改名成功之后**（轮转/停采两个完成点）；
  空文件不发（与厂商一致：空文件不完成、不通知）
- 载荷 = 最终完整路径（纯字符串），topic = `kafkaRenameTopic`
- 实现为厂商 `KafkaPublisher` 移植（`kafka_publisher.{h,cpp}`，去掉未用的 nlohmann 依赖）：
  异步队列 + 独立 producer 线程，`publish` 入队即返回，**不阻塞写盘路径**；
  发送失败记日志（可开本地备份）；进程退出时 drain 队列（flush 上限 3s）
- librdkafka 1.8.0 静态库入库 `module_core/extern/`（厂商 3rd_library 自带构建，
  运行依赖 zlib/OpenSSL/LZ4/SASL/zstd/bz2 由系统提供）
- 现场部署时置 `kafkaEnabled=true` 并填 broker/topic（GMD 现场值见任务文件）；
  本机 sim 无 broker，验收只到 enqueue + 退出排水，消费核对在现场做

## 保存开关与 Process 联动

- `EnableSave` / `DisableSave`（CLI `enablesave`/`disablesave`、IPC 同名命令）同时发给
  **Storage 和 Process**，语义一致：设置待生效标志，**下次 Start 生效**
- Start 编排（main `g_startFn`）按 `app_config.startStorage` 向两模块同步开关，
  再依次 Start Storage → Process → DAQ
- Process 仅在其 `saveEnabled_` 为真时才把批次写入 saveRing；关闭时 saveRing 保持空，
  Storage 无数据可读（不产生「写 ring → 丢弃」的无效拷贝）
- 关闭保存时的实测收益（双卡 8ch）：Process 57%→27% CPU，Storage 28%→~0%，
  后端合计 2.2 核 → 1.5 核
- 不采用「Storage 直接消费 DAQ ring」方案：DAQ ring 为 SPSC（单生产者单消费者），
  加第二个消费者需多消费者 ring 重设计，且会把磁盘背压直接耦合进采集环
  （磁盘慢 → DAQ ring 被慢消费者拖住 → ovf 丢帧），隔离层（saveRing）是刻意的

## 状态帧说明

| 帧 | 功能 |
|----|------|
| Start | 创建文件，开始录盘 |
| Stop | 关闭文件，打印通道帧数 |
| EnableSave / DisableSave | 设置录盘开关（与 Process 同步，下次 Start 生效） |
