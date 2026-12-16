# Task 028 — PV 单套命名：删 legacy 兼容层，只留统一规则（2026-12-16）

## 用户决策（2026-12-16，勿再问）
PV 名**只保留一种**：与 GMD/PD 厂商一致的前缀（pre.cfg 的 P，部署时按装置改）
+ 统一命名规则 `$(P)$(I){模块}:{名}`。025 加的 legacy 兼容层（ZkcxClient 旧 PV 面）
整体删除，不做兼容。

## 现状盘点（main_epics/msm_pvs.db，gen_db.py 从 pv_map.json 生成）
- 总 373 条 = **统一规则 142** + **legacy 式 231**
- 统一规则（保留）：`$(P)$(I)CTRL:*`(9) / `DAQ:chN_{frames,overflow,ring_drop_frames,
  sdk_buf_frames,sdk_drops}`(40) / `Process:{x_pos,y_pos,intensity,batch_no,
  frame_index, wave_ch1..8, ch1..8_{frames,batches,bunch_id,trig_id,min,max,
  sum_l,sum_h,vpp}}`(~84) / `Storage:chN_consumed_frames`(8)
- legacy（删）：`$(P)CARDxCHANNELy{BUNCHID,MAXVALUE,MINVALUE,HIGHVALUE,LOWVALUE,
  VPP,INTEGRATION,ABSOLUTEINTEGRATION}` + CARDxCHANNELy 波形本体（229 条，
  record 类型与旧 ZkcxIOC.db 逐字一致，NELM=1 标量）
- 两条例外（无 $(I)，属旧客户端协议，随 legacy 删）：`$(P)STARTACQ`（1 启动/
  0 停止，桥 CK_STARTACQ 起停后端 + 027.2 外部参数抓取时机）、`$(P)HANDSHAKE`
  （客户端 2s 写 0 报活，桥复位）
- 静态信息 PV 也属 legacy：CARDCOUNT / CARD1..4 / DOWNSAMPLE（桥启动后写一次）

## 消费方现状（删 legacy 无活消费者）
- pydm .ui / webui 均不引用 legacy 名（grep 无命中）
- 仅历史文档提及（025/026/027 任务文件、handoff）

## 范围
1. `config/pv_map.json`：删 `legacy` 段
2. `main_epics/gen_db.py`：删 `gen_legacy` 及调用
3. 重新生成 `msm_pvs.db`（373 → 142）
4. `main_epics/main_epics.cpp`：删 legacy 块（~660-763 结构/加载、~981 别名挂组、
   ~1339 legacy 波形重构、~357-369 静态 PV 写、~476 HANDSHAKE 复位、
   ~544 STARTACQ 读写分支）；起停触发改挂统一 PV（见决策点 a）
5. 文档：README/PV 说明如有"兼容层"表述同步清

## 决策点（开工前拍板）
a. **起停触发 PV**：建议 `$(P)$(I)CTRL:start` / `CTRL:stop`（bo，record 已存在），
   桥 CK_STARTACQ 逻辑整体搬到 CTRL:start（027.2 外部参数抓取时机同步改），
   STARTACQ/HANDSHAKE 删。验收脚本里的 `caput ...:STARTACQ 1/0` 同步改
   （推荐；无命名例外，旧客户端已弃）
b. **INTEGRATION/ABSOLUTEINTEGRATION**（GMD 厂商官方名，026 并案时加在 legacy
   段，PD 模式恒 0）：建议**一并删**——旧客户端弃用后无消费方；GMD 帧本身
   无该字段（026 已定不补算），将来确有需求再按统一规则加
   （推荐删）
c. **CARDCOUNT/CARDx/DOWNSAMPLE 静态 PV**：建议删，新面暂无设备信息模块；
   客户端要设备信息时按统一规则另加（推荐删）

## TODO
- [ ] 决策点 a/b/c 确认
- [ ] pv_map.json 删 legacy 段 + gen_db.py 删 gen_legacy + 重新生成 db
- [ ] main_epics.cpp 删 legacy 块 + 起停触发迁移（决策点 a）
- [ ] 文档同步
- [ ] sim 栈验收：新面 caget 全绿、旧名 no such PV、CTRL:start 起停 + 027.2
      外部参数链路复验（实验站/ FEL 各一轮）
