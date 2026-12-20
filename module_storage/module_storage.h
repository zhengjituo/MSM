#ifndef MSM_DAQ_MODULE_STORAGE_H
#define MSM_DAQ_MODULE_STORAGE_H

#include "Module.h"
#include "user_circular_buffer.h"
#include <atomic>
#include <string>
#include <array>
#include <vector>
#include <cstdio>
#include <memory>
#include <mutex>

class KafkaPublisher;   // task 027.3，kafka_publisher.h（vendor 移植）

class ModuleStorage : public msm::Module {
public:
    static constexpr int MAX_CH = 16;

    ModuleStorage(UserCircularBuffer* saveRing,
                  const std::vector<int>& physChannels);
    ~ModuleStorage();

    void handleState(const msm::Message& msg) override;
    void onIdle() override;

    int64_t getConsumedFrames(int ch) const;
    int64_t getSavedBytes(int ch) const;
    bool isSaveEnabled() const { return saveEnabled_.load(); }
    bool isFlushing() const { return flushing_.load(); }

private:
    void onConfigure(const msm::Json& data);
    void onStart();
    void onStop();
    void onEnableSave();
    void onDisableSave();
    void onStatus(msm::Message& response);
    void registerVars();

    void closeFiles();
    void rotateFile(int ch);
    // 首帧到达时建文件：文件名带首帧 bunchId（建立即定名，完成不改名）
    // availFrames = 从 firstFrame 起可访问的帧数（首帧 bunch=0 时用后两帧倒推）
    bool openFileOnFirstFrame(int ch, const uint8_t* firstFrame, size_t availFrames);

    bool checkDiskFree() const;
    uint64_t freeDiskMB() const;
    void triggerDiskEmergency();

    std::string buildDirPath() const;
    std::string filePrefix(int ch) const;
    std::string buildFinalPath(int ch, int seq, uint64_t firstB) const;
    int resumeSequence(int ch) const;
    void ensureDir(const std::string& path) const;
    uint64_t parseBunchID(const uint8_t* frame, size_t flen) const;
    void publishCompleted(const std::string& finalPath);   // task 027.3：完成点 Kafka 通知

    UserCircularBuffer* saveRing_ = nullptr;
    std::vector<int> physChannels_;
    int nCh_ = 0;
    int slot_ = 0;

    // Config（task 027：厂商命名参数，app_config 同键名）
    std::string savePath_ = "/mnt/localssd";
    std::string fileName_ = "PD";
    std::string fileType_ = "dat";
    size_t maxSaveSizeMB_ = 1024;
    int runId_ = 1;
    size_t batchSize_ = 10000;
    size_t frameSize_ = 0;
    std::vector<int> cardSlots_;   // 每通道卡槽号（文件名 CardN 段，与 ring 同序）
    // 实验站模式（task 027.2）：EXTINFO≠0 时按 PV 参数走另一套目录，
    // 由桥在 STARTACQ 时一次性读取下发（同厂商）；FEL 模式全为缺省值
    // Kafka 文件完成通知（task 027.3，同厂商）：enabled 且 broker/topic 非空才创建；
    // 进程启动时创建一次，完成点（轮转/停采 rename 成功后）发最终完整路径
    std::unique_ptr<KafkaPublisher> kafka_;
    std::string kafkaTopic_;

    // Per-channel state
    struct ChFile {
        FILE* fp = nullptr;
        size_t bytesWritten = 0;
        int sequence = 0;
        std::atomic<int64_t> framesConsumed{0};
        std::atomic<int64_t> bytesSaved{0};
        uint64_t firstBunchID = 0;
        uint64_t lastBunchID = 0;
        bool hasFirstBunch = false;
        std::string path;              // 建文件时的最终路径（含首帧 bunchId）
        bool openFailLogged = false;   // 打开失败只打一条日志
    };
    ChFile files_[MAX_CH];

    int extInfo_ = 0;              // 0=FEL 布局；非0=实验站布局（实验站模式开关打开且桥下发时）
    int runMode_ = 0;              // 实验站 beamline 映射（0=amo_col…4=sss）
    std::string proposalId_;       // 实验站提案号（p%06d）
    std::string statePath_ = ".";
    int sessionId_ = 0;
    std::atomic<bool> recording_{false};
    std::atomic<bool> flushing_{false};
    bool flushHadData_ = false;
    std::atomic<bool> saveEnabled_{false};
    std::atomic<bool> diskEmergency_{false};
    static constexpr uint64_t kMinFreeMB = 1024;
    std::mutex fileMtx_;
    std::vector<uint8_t> readBuf_;
};

#endif
