# module_process — 处理模块（轻量版，集成 frame_parser）

## 功能简介
从 ring buffer 批量 peek 帧，使用 `frame_parser` 库解析首帧全部特征字段（TrigID/BunchID/Min/Max/Sum_L/Sum_H/Vpp/X/Y/I），用于实时监控。支持自动 100ms 对齐和手动帧索引选择。

## 输入
- `ConsumeOnce` — 消费一个 batch
- `Configure` — BatchSize、StorageTarget、BunchIdStep
- `SetFrameIndex >> index=N` — 设置帧索引（-1 = 自动 100ms 对齐，0~9999 = 固定偏移）
- `Start` / `Stop`
- `Status`

## 输出
- `SaveBatchAll` → Storage 模块
- 首帧全部特征字段 → 内部 BatchFrameData
- onStatus 返回特征表数据（4 通道 × 10 特征）

## 自动对齐

`SetFrameIndex >> index=-1` 时**逐帧扫描** ch0 批内所有帧的 bunch_id，
选最靠近 100000 整数边界（%100000==0）的帧，使显示的特征值落在整 100ms
时刻（100000 bunch = 10000 触发 @100kHz）。

不用「首帧 + 恒定步长公式」：束流 bunch 结构变化时步进不是恒定 10
（真机实测 6~10 波动），公式会偏几十 ms；扫描对任意步进稳健，
稳态批 dist=0（恰好边界），步进变化批残留 ≤~2ms（批内覆盖不到边界时）。
对齐偏差写入批次日志 `dist=` 字段（bunch 单位）。

## onStatus 扩展字段

| 字段 | 来源 |
|------|------|
| `chN_trig_id` / `chN_bunch_id` | 首帧 |
| `chN_sum_h` | 最后 Sum_H |
| `chN_feat_*` | 当前 batch 首帧全部特征 |
| `x_pos` / `y_pos` / `intensity` | Ch1 解码值 |
| `frame_index` | 当前使用索引 |

## BatchFrameData 结构

```cpp
struct BatchFrameData {
    std::vector<uint32_t> trig_id;
    std::vector<uint64_t> bunch_id;
    std::vector<double> min_val, max_val;
    std::vector<double> sum_l, sum_h;
    std::vector<double> vpp;
    std::vector<double> integration, abs_integration;  // GMD 特征，PD 布局恒 0
    std::vector<double> x, y, i;
    int64_t batchNo = 0;
    size_t count = 0;
};
```

## GMD 帧格式支持（task 026）

PD/GMD 同硬件同通路，差异只在 FPGA 算什么特征（帧尾 8–15 字节布局不同）。
解析**逐帧自描述**（见 `docs/data_formats/frame_format_GMD.md`「格式判定」）：
尾 [22:24] = `0xDDDD` → GMD 布局，其余一律 PD；模块不持格式状态。

- **特征并集声明**：`chN_integration` / `chN_abs_integration` 与 min/max/sum/vpp
  一并声明；本布局未提供的特征恒 0（轮空）——GMD 模式 MAX/MIN/HIGH/LOW/VPP 停 0，
  PD 模式 INTEGRATION/ABS 恒 0，与厂商程序行为一致。
- **标定**：integration = raw × PreGain/2²⁰ × Range/65535（厂商公式，与厂商 PV 同值）；
  GMD 的 X/Y = S16/2¹⁶；GMD 的 I 精确公式待板卡方确认前出 U32 原始值。
- **期望格式核对**：`Configure` 消息的 `FrameFormat`（app_config.frame_format，
  默认 pd）= 期望布局。每批供 PV 的选中帧实际布局 ≠ 期望 → ERROR 限频日志 + 丢帧
  （接错卡报警）。不在逐帧热路径，不影响吞吐。
- 积分范围（IntegrationStart/End）是**通道级 SDK 配置项**，由 module_daq 在
  start 时下发（非空才写），Process 不消费。
