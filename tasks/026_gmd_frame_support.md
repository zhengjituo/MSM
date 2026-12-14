# Task 026 — GMD 帧格式支持（在树内，不 fork；帧自描述 + config 期望值）

## 起始 commit
c4509cf

## 背景
GMD 与 PD 是**同一套硬件（1073/3010 + CxDevice SDK）、同一数据通路**下的两种实验形态，差异只在 FPGA 算什么特征：
- 帧头 64B、波形区完全相同；
- 帧尾 X/Y/I 偏移相同（28/36/40），BunchID 相同（U48@2，同一计数器基准，与 PD 实测精确对齐）；
- **唯一差异 = 帧尾 8–23 字节**：PD 固件预算 Min/Max/Sum_L/Sum_H/Vpp；GMD 固件在波形窗口内按积分范围算 integrationValue/absoluteIntegralValue（恒为相反数），该区域其余为固定填充 `0xAAAABBBB 0xCCCC 0xDDDD`（天然格式签名）。

动因：
1. GMD 现场程序（厂商 qtProgram GMD 版）内存泄漏必死（~1GB/burst，详见 `/home/zkcx/ws/program_GMD/gmd_health_check_report.md`），我方栈 + GMD 格式支持 = 天然替代。
2. PD/GMD BunchID 同基准 → 上 GMD 后跨实验关联分析直接可用。

## 用户决策（2026-12-14，勿再问）
1. **在树内维护，不独立根目录，不独立 main**：站点差异收敛为 config（前缀/frame_format/积分窗口参数），代码一套。main 层零改动。
2. **格式判定 = 帧自描述 + config 期望值**（2026-12-14 二改，用户为代码可读性）：帧头无显式格式字段（两格式帧头相同，fw_version 同为 1）；帧尾 22–23 是固件 v1 固定值指纹——**GMD = `0xDDDD`、PD = `0x6000`**，互斥（GMD 16–23 = `AABBBBCCCCDDDD` 全签名；PD 16–19 = Sum_H 数据、20–21 = Vpp 数据）。**解析器逐帧分发，模块不持格式状态**；`app_config.frame_format` = 期望值（实际 ≠ 期望 → ERROR + 停喂帧，接错报警）+ simsource 生成器选择。
3. **GMD 没有 min/max/vpp（FPGA 未计算、未填充）——不做波形补算**（EnableWaveForm=0 时无波形可算；且非 GMD 实验原生特征）。
4. **PV 层维护全集，轮空没关系**：legacy db 记录集合 = PD/GMD 特征并集，**格式无关**（两种模式同一套记录）；**刷新格式感知**——GMD 模式 MAXVALUE/MINVALUE/HIGHVALUE/LOWVALUE/VPP 轮空（记录存在、不刷新、停 0），PD 模式 INTEGRATION/ABSOLUTEINTEGRATION 恒 0（特征变量并集声明，见设计 3/4——与厂商程序行为一致）。
5. **新特征 PV 沿用 GMD 厂商官方命名**：`CARDxCHANNELyINTEGRATION` / `CARDxCHANNELyABSOLUTEINTEGRATION`（现有 GMD 客户端直接对齐）。
6. 积分参数（IntegrationStart/End）= **通道级 SDK 配置项**，同 TrigLength 机制。

## 实测事实（依据）
- 帧格式：`/home/zkcx/ws/GMD_repaly/doc/frame_format_GMD.md`（r00274–r00279、r00358 实测，含固件 v1 帧尾逐字段布局与待确认项）
- GMD 厂商 PV 面与特征提取：`/home/zkcx/program_GMD/.../qtProgram/WindowManager/epics_pv_monitor.cpp`（:729–749 建 PV、:888–915 写值——INTEGRATION/ABSOLUTEINTEGRATION/BUNCHID/MAX/MIN/HIGH/LOW/VPP/OFFSETX/Y/LIGHT；min/max/阈值累加**提取代码被注释**，记录停在初值 0——厂商行为即"全集+轮空"）
- 积分值标定（厂商公式）：`integrationValue × PreGain/2²⁰ × Range/65535`（`config_management/data_save_parameter_define.cpp:108–112`）
- 积分范围参数：GMD `GlobalManager.cpp:420/425` = `CxDeviceSetChannelValue(handle, chNo, "IntegrationStart"/"IntegrationEnd", v)`，SDK 内部写 3010 寄存器 0x44018/0x4401c（SDK 日志 `SetIntegrationStart:130`/`SetIntegrationEnd:142` 证实）；GMD 侧暴露为每通道 EPICS PV INTEGRATIONSTART/END
- X/Y/I 语义（板卡方确认，已写入 frame_format_GMD.md）：FPGA 在波形窗口内按 IntegrationStart/End 限定积分范围；X/Y/I 由 4 通道合用，用两个积分值中的**正数**计算
- GMD 的 I：实测 U32 正值（433823–434650），≈0.939×前 64 点 (raw−OFFSET) 和，**精确公式待确认**——先出原始值，不套 PD 公式（i64/2³²×2×标定）
- 真实 GMD 帧（本地可作 golden fixture）：`/home/zkcx/ws/GMD_repaly/demo_data/`（R00369：Card10 1152B、Card8 640B，各 4ch×791 帧）、`demo_data_1206/`（R00500）
- GMD 现场内存泄漏与 SDK 行为全证据链：`/home/zkcx/ws/program_GMD/gmd_health_check_report.md`

## 设计（在树内格式开关；落点：frame_parser + module_process + module_daq + simsource + config + legacy 层，main 零改动）
1. `config/app_initial_config.json` → **`app_config` 段**（与 `fileName`/`RingSizeMB` 同级，实验级非通道级）：+`"frame_format": "pd"`（默认；缺键 = pd，PD 站现状零影响）。下发**复用现有管道**：ConfigModule 向模块分发 "Configure" IPC（`main_cli/main_hwdaq.cpp:283`），frame_format 随同一条消息到 `ModuleProcess::onConfigure` / simsource——不新增配置通路。**语义 = 期望值（解析层核对）+ simsource 生成器选择；frame_parser 不消费此键。**
2. `module_daq`：每通道配置 +`integration_start`/`integration_end`（落在 `DaqParameter.Cards.Card#N.Channels` 内，与 TrigLength 同级）；字段非空 → start 前 `CxDeviceSetChannelValue(card, ch, "IntegrationStart"/"IntegrationEnd", v)`（与现有 TrigSource/TrigLength 同一段代码，~30 行）。**不消费 frame_format 键**（下不下发由字段本身决定，PD 站不填即无行为）。
3. `module_process/frame_parser.h/cpp`：**逐帧自分发，无格式状态**
   - `struct FeatureRecord` = 两格式特征并集（公共：bunch_id/x/y/i；PD：min/max/sum_l/sum_h/vpp；GMD：integration/abs_integration），当前布局未提供的字段保持 0 → 天然轮空
   - `parseTrailer()`：公共段（magic、bunch_id U48@2、X/Y/I @24/32/40）→ **尾 [22:24] 指纹分发**：`0xDDDD` → `fillTrailerGmd()`（integration S32@8、abs S32@12）；`0x6000` → `fillTrailerPd()`（min/max S16@8/10、sum_l/h S32@12/16、vpp U16@20）；其他 → 未知布局 → ERROR + 丢帧
   - 指纹 = 固件 v1 固定值（**非协议字段**，是固件未写入的填充值）：按帧头 fw_version@52 版本化、在 docs/data_formats 注明
   - 标定：`integration = raw × PreGain/2²⁰ × Range/65535`（厂商公式，PV 值可直接与厂商程序对比）；x/y = i64/2³²（同 PD）；GMD 的 i = 原始 U32@40（公式待确认）
4. `module_process`：特征变量**并集声明一次**（chN_{min,max,sum_l,sum_h,vpp,integration,abs_integration,bunch_id,trig_id,frames,batches} + ch1 x_pos/y_pos/intensity，复用现有全局单值机制）；每帧按布局填值，本布局未提供的字段恒 0 → 另一格式的特征 PV 恒 0 = 轮空。**声明路径无格式分支。**
5. `module_simsource`：+GMD 帧尾生成器（含 AABBBBCCCCDDDD 填充、积分值成对 ±、ch1 X/Y/I），sim 栈跑 GMD 模式。
6. **legacy PV 层（与 025 并案设计，025 未实现，直接并进去）**：
   - db 记录集合 = **并集、格式无关**：025 全集 + `CARDxCHANNELyINTEGRATION`/`CARDxCHANNELyABSOLUTEINTEGRATION`（DOUBLE NELM=1，×4卡×4通道）；
   - 桥**不消费 frame_format 键，纯"status 有啥 caPut 啥"**：INTEGRATION/ABSOLUTEINTEGRATION←`Process:chN_{integration,abs_integration}`；GMD 模式 MAX/MIN/HIGH/LOW/VPP 源变量存在但恒 0 → PV 恒 0（轮空，与厂商程序行为一致）；PD 模式反之。**格式感知由"哪些特征有非零值"涌现**，桥代码零分支。
   - 其余（前缀/STARTACQ/HANDSHAKE/波形重构/静态 PV）完全沿用 025 设计，GMD 站前缀 = GMD 装置前缀（pre.cfg 按站配置）。
7. `test_parse`：+GMD golden 用例（R00369/R00500 真实帧），bunch_id/integration/abs_integration/x/y/i 与 `GMD_repaly/CorrelationAnalysis_20261203.py` 输出 1:1；PD 旧用例回归不变。
8. 文档：`docs/modules/module_process.md` + `docs/data_formats/`（GMD 帧格式文档从 GMD_repaly 收编或互链，待定）。

## TODO
- [ ] config：app_initial_config.json 的 app_config 加 frame_format（默认 pd）
- [ ] 从本机 `/home/zkcx/ws/GMD_repaly/demo_data/`、`demo_data_1206/` 摘 GMD 真实帧（R00369/R00500，每文件头 N 帧即可）入 `module_process/tests/golden/` 入库（整文件 ~20MB 不入）
- [ ] frame_parser：FrameFormat 枚举 + GMD 帧尾解析/校验/标定
- [ ] module_process：GMD 特征变量声明 + 按格式分发
- [ ] module_daq：integration_start/end 通道配置 + SetChannelValue 下发
- [ ] simsource：GMD 帧尾生成器
- [ ] legacy 层并案 025：db 全集 +2 积分 PV/通道 + 格式感知刷新
- [ ] test_parse：GMD golden 用例（真实帧）+ PD 回归
- [ ] 编译 + sim 栈验收（gmd 模式：INTEGRATION 有值、MAXVALUE 轮空=0、波形/BUNCHID/X/Y/LIGHT 正常、start/stop 正常；pd 模式回归）
- [ ] 文档更新

## 边界 / 不做
- GMD 的 I 精确公式待板卡方确认前，出原始值，不做标定（确认后补）
- integrationValue 物理单位待确认前，按厂商公式标定后出值（与厂商程序 PV 同值即可）
- 每通道 SAVE/FILESIZE/FILENAME 大 PV 面（GMD 厂商暴露、我方 025 边界已明确不做）：存储 = 全局开关
- EnableWaveForm=0 的 GMD 帧（128B 无波形）：GMD 现场数据均为含波形帧，本轮不做特例（波形 PV 轮空）
- 硬件验证（GMD 站实卡）：等 025 硬件验收同批进行
- ch9–16（4 卡 16ch）：同 025 边界，后端 Process 变量只到 ch8
