#ifndef MSM_DAQ_MODULE_PROCESS_H
#define MSM_DAQ_MODULE_PROCESS_H

#include "Module.h"
#include "user_circular_buffer.h"
#include "frame_parser.h"
#include <atomic>
#include <mutex>
#include <cstdint>
#include <vector>
#include <array>
#include <string>

class ModuleProcess : public msm::Module {
public:
    static constexpr int MAX_CH = 16;

    struct BatchFrameData {
        std::vector<uint32_t> trig_id;
        std::vector<uint64_t> bunch_id;
        std::vector<double> min_val;
        std::vector<double> max_val;
        std::vector<double> sum_l;
        std::vector<double> sum_h;
        std::vector<double> vpp;
        std::vector<double> integration;      // GMD 特征，PD 布局恒 0（轮空）
        std::vector<double> abs_integration;  // GMD 特征，PD 布局恒 0（轮空）
        std::vector<double> x;
        std::vector<double> y;
        std::vector<double> i;
        std::vector<uint16_t> wave_raw;
        uint16_t wave_offset = 0;
        uint32_t wave_scale = 0;
        uint16_t wave_range = 0;
        int64_t batchNo = 0;
        size_t count = 0;
    };

    ModuleProcess(const std::string& name,
                      const std::vector<UserCircularBuffer*>& rings,
                      UserCircularBuffer* saveRing = nullptr,
                      const std::vector<int>& physChannels = {});
    ~ModuleProcess();

    void handleState(const msm::Message& msg) override;
    void onIdle() override;
    msm::ModuleVars* getVars() override;

    int64_t getProcessedFrames(int ch) const;
    int64_t getProcessedBatches(int ch) const;
    bool isConsuming() const { return consuming_.load(); }
    int64_t getLastTrigId(int ch) const;
    int64_t getLastBunchId(int ch) const;
    double  getLastSumH(int ch) const;
    double  getLastX() const;
    double  getLastY() const;
    double  getLastI() const;

    BatchFrameData getLastBatchData(int ch) const;
    mutable std::mutex batchMutex_;

    void setStorageTarget(const std::string& target);
    void setFrameIndex(int idx);
    int  getFrameIndex() const { return frameIndex_.load(); }

private:
    void onConfigure(const msm::Json& data);
    void onStart();
    void onStop();
    void onStopImmediate();
    void onStatus(msm::Message& response);
    void registerVars();

    void doConsumeOnce();
    // 动态兜底：配置 DefaultTrigRate 只作初始默认；运行时按实际 bunch 步长校正，
    // 每 60s 复查，变化接近一个数量级（≥5 倍）才调整，防抖动
    void probeTriggerRate();
    void recheckTriggerRate();
    bool measureBunchStep(int& outStep);
    void extractFrame(const uint8_t* frame, size_t flen, int ch);
    void reportFormatMismatch(int ch, FrameFormat got);

    int detectBunchIdStep(const uint8_t* batchBuf, size_t flen, size_t nFrames) const;

    std::vector<UserCircularBuffer*> rings_;
    UserCircularBuffer* saveRing_ = nullptr;
    std::vector<int> physChannels_;
    int nCh_ = 0;
    std::array<std::atomic<int64_t>, MAX_CH> processedFrames_{};
    std::array<std::atomic<int64_t>, MAX_CH> processedBatches_{};
    std::array<std::atomic<uint64_t>, MAX_CH> lastWritePos_{};
    std::array<int64_t, MAX_CH> lastPeekedReadPos_{};

    std::atomic<bool> consuming_{false};
    std::atomic<bool> emergencyStop_{false};
    std::atomic<bool> flushing_{false};
    // 消费瓶颈诊断：两次成功 batch 之间 doConsumeOnce 的早退次数
    // （大 = 在等数据到齐，非 CPU 瓶颈；~0 且单批耗时长 = CPU 瓶颈）
    uint64_t profEarly_ = 0;
    // 保存开关：saveFlag_ 为待生效（Start 时应用，与 Storage「下次 start 生效」语义一致）；
    // 关闭时 Process 不写 saveRing，避免「写 ring → Storage 丢弃」的纯浪费拷贝
    std::atomic<bool> saveFlag_{false};
    std::atomic<bool> saveEnabled_{false};

    size_t batchSize_ = 10000;
    size_t frameSize_ = 0;
    std::string storageTarget_ = "Storage";

    // 期望帧格式（app_config.frame_format 下发）：选中帧布局 ≠ 期望 → ERROR + 丢帧（接错卡报警）。
    // 不在逐帧热路径检查（只查每批供 PV 的选中帧），不影响吞吐。
    FrameFormat expectFormat_ = FrameFormat::pd;
    std::array<uint64_t, MAX_CH> formatErr_{};

    std::array<std::atomic<int64_t>, MAX_CH> lastTrigId_{};
    std::array<std::atomic<int64_t>, MAX_CH> lastBunchId_{};
    std::array<std::atomic<double>, MAX_CH> lastMin_{};
    std::array<std::atomic<double>, MAX_CH> lastMax_{};
    std::array<std::atomic<double>, MAX_CH> lastSumL_{};
    std::array<std::atomic<double>, MAX_CH> lastSumH_{};
    std::array<std::atomic<double>, MAX_CH> lastVpp_{};
    std::array<std::atomic<double>, MAX_CH> lastIntegration_{};
    std::array<std::atomic<double>, MAX_CH> lastAbsIntegration_{};
    std::array<std::atomic<double>, MAX_CH> lastX_{};
    std::array<std::atomic<double>, MAX_CH> lastY_{};
    std::array<std::atomic<double>, MAX_CH> lastI_{};

    std::array<BatchFrameData, MAX_CH> batchData_;
    std::vector<uint8_t> batchBuf_;
    std::atomic<int> frameIndex_{-1};  // -1 = auto-align to 100ms boundary
    int bunchIdStep_ = 10;
    bool rateProbed_ = false;
    int64_t lastRateProbeMs_ = 0;

    // Waveform snapshot for PV publication, guarded by batchMutex_.
    // Fixed capacity keeps the PV waveform record length constant.
    static constexpr size_t WAVE_MAX = 4096;
    std::array<std::vector<uint16_t>, MAX_CH> lastWave_;
    std::array<int, MAX_CH> lastWaveOffset_{};
    std::array<uint32_t, MAX_CH> lastWaveScale_{};
    std::array<uint16_t, MAX_CH> lastWaveRange_{};
    std::array<bool, MAX_CH> hasWave_{};
    std::atomic<int64_t> batchNo_{0};

public:
    // Thread-safe copy of the most recent waveform for one channel.
    bool getWaveSnapshot(int ch, std::vector<uint16_t>& out,
                         int& offset, uint32_t& scale, uint16_t& range) const;

};

#endif
