# MSM_DAQ 架构设计

## 核心机制

### 消息驱动状态机
- 所有模块继承 `msm::Module`，通过 `handleState(Message)` 处理消息
- 模块间不直接 import/header 依赖，只通过模块名字符串寻址
- 消息通过 `MessageBus` 路由

### 帧定义
参见各模块设计文档中的"状态帧说明"章节。

每帧是一个独立的消息处理入口，模块在 `handleState()` 中按 `msg.cmd` 分发。

## 数据流

```
SimDAQ / ModuleDAQ（产生帧）
    → DAQ ring（SPSC lock-free，每通道）
    → ModuleProcess / ModuleProcessFull（peek + 解析）
    → saveRing / ring2（SPSC，RingSizeMB/通道，默认 512MB）
    → ModuleStorage（fwrite 存盘）
```

硬件模式下：
```
3010 触发卡（时序控制）
  └→ 1073 采集卡（4 通道）→ DAQ ring → Process → saveRing → Storage
```

### 为什么数据面有 saveRing（ring2）

Storage 不直接消费 DAQ ring，中间多一级 ring（saveRing，即 ring2）：

1. **SPSC 约束**：DAQ ring 是单生产者单消费者，Process 是它的唯一消费者；
   Storage 再要一份数据就是第二消费者，多消费者 ring 需要重设计
2. **背压隔离**：磁盘是全链最慢、最不稳定的环节。各级 ring 均为
   "满即丢、永不阻塞"：DAQ ring 写端满即丢；saveRing 满时 Process 跳过
   该批（记日志）；Storage 满时丢弃。磁盘卡顿被限制在存盘路径的丢弃
   行为里，采集环（DAQ 线程）不被消费者速度拖住；若 Storage 直接消费
   DAQ ring，磁盘背压会直接耦进采集环（盘慢 → ring 被慢消费者拖住 → ovf 丢帧）
3. **代价可控**：多一次整批拷贝（Process→saveRing→Storage）+
   RingSizeMB/通道 RAM；实测（双卡 8ch）存盘路径开/关差约 0.7 核
   （2.2→1.5 核，详见 module_storage.md 保存开关一节）

## 模块一览

| 模块 | 目录 | 功能 |
|------|------|------|
| 框架核心 | `module_core/` | MessageBus、Module 基类、IPCServer 等 |
| 采集 | `module_daq/` | 1073 + 3010 硬件控制、配置加载 |
| 处理（轻量） | `module_process/` | peek 首帧 TrigID/BunchID |
| 处理（全帧） | `module_process_full/` | 全帧提取 + 跨通道对齐检查 |
| 存盘 | `module_storage/` | fwrite 自动 rotate |
| 仿真 | `module_sim/` | 虚拟帧发生器 |
| main_cli | `main_cli/` | 仿真 + 硬件采集入口（CLI + IPC） |
| main_webui | `main_webui/` | WebUI（IPC-to-HTTP 桥接） |
