#include "module_storage.h"
#include "kafka_publisher.h"
#include "MessageBus.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <cstring>
#include <cerrno>
#include <ctime>
#include <inttypes.h>
#include <unistd.h>

static inline uint32_t readU32BE(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void syncAndClose(FILE* fp) {
    if (!fp) return;
    fflush(fp);
    if (fsync(fileno(fp)) != 0)
        std::cerr << "[Storage] fsync failed: " << strerror(errno) << "\n";
    fclose(fp);
}

ModuleStorage::ModuleStorage(UserCircularBuffer* saveRing,
                             const std::vector<int>& physChannels)
    : Module("Storage"), saveRing_(saveRing), physChannels_(physChannels)
{
    nCh_ = (int)physChannels.size();
    if (nCh_ > MAX_CH) {
        std::cerr << "[Storage] WARN: " << nCh_ << " > MAX_CH="
                  << MAX_CH << ", truncating\n";
        nCh_ = MAX_CH;
    }
    idleDelayMs_ = 10;
    readBuf_.resize(64U * 1024U * 1024U);
    registerVars();
}

ModuleStorage::~ModuleStorage() {
    closeFiles();
    if (kafka_) kafka_->stop(true);   // 排空队列再退（同厂商：关闭时不丢已排队事件）
}

int64_t ModuleStorage::getConsumedFrames(int ch) const {
    if (ch < 0 || ch >= MAX_CH) return 0;
    return files_[ch].framesConsumed.load();
}

int64_t ModuleStorage::getSavedBytes(int ch) const {
    if (ch < 0 || ch >= MAX_CH) return 0;
    return files_[ch].bytesSaved.load();
}

void ModuleStorage::handleState(const msm::Message& msg) {
    if (msg.cmd == "Configure") {
        onConfigure(msg.data);
    } else if (msg.cmd == "Start") {
        onStart();
    } else if (msg.cmd == "Stop") {
        onStop();
    } else if (msg.cmd == "EnableSave") {
        onEnableSave();
    } else if (msg.cmd == "DisableSave") {
        onDisableSave();
    }
}

void ModuleStorage::onConfigure(const msm::Json& data) {
    if (data.contains("SavePath"))       savePath_ = data.get("SavePath");
    if (data.contains("FileName"))       fileName_ = data.get("FileName");
    if (data.contains("FileType"))       fileType_ = data.get("FileType");
    if (data.contains("MaxSaveSizeMB"))  maxSaveSizeMB_ = data.getInt("MaxSaveSizeMB");
    if (data.contains("RunId"))          runId_ = data.getInt("RunId");
    if (data.contains("BatchSize")) {
        int nbs = data.getInt("BatchSize");
        if ((size_t)nbs != batchSize_)
            std::cout << "[Storage] BatchSize -> " << nbs << "\n";
        batchSize_ = (size_t)nbs;
    }
    if (data.contains("FrameSize"))      frameSize_ = data.getInt("FrameSize");
    if (data.contains("ExtInfo"))    extInfo_ = data.getInt("ExtInfo");
    if (data.contains("RunMode"))    runMode_ = data.getInt("RunMode");
    if (data.contains("ProposalId")) proposalId_ = data.get("ProposalId");
    if (data.contains("Slot"))           slot_ = data.getInt("Slot");
    if (data.contains("CardSlots")) {
        // 逗号分隔的每通道卡槽号（ConfigModule 下发，与 ring 同序）
        cardSlots_.clear();
        std::stringstream ss(data.get("CardSlots"));
        std::string tok;
        while (std::getline(ss, tok, ','))
            if (!tok.empty()) cardSlots_.push_back(std::stoi(tok));
    }
    // task 027.3：Kafka 文件完成通知（同厂商闸门 kafkaEnabled && broker 非空）；
    // 只在携带 Kafka 键的 Configure（进程启动分发）里处理，start 链的
    // Storage-only Configure 不带这些键，publisher 进程内保持
    if (data.contains("KafkaEnabled") || data.contains("KafkaBroker") ||
        data.contains("KafkaRenameTopic")) {
        bool en = data.getBool("KafkaEnabled");
        std::string broker = data.get("KafkaBroker");
        kafkaTopic_ = data.get("KafkaRenameTopic");
        if (en && !broker.empty() && !kafkaTopic_.empty()) {
            if (!kafka_) {
                try {
                    kafka_ = std::make_unique<KafkaPublisher>(broker);
                    std::cout << "[Storage] Kafka publisher started, broker=" << broker
                              << " topic=" << kafkaTopic_ << "\n";
                } catch (const std::exception& e) {
                    std::cerr << "[Storage] Kafka publisher create failed: " << e.what() << "\n";
                }
            }
        } else if (kafka_) {
            kafka_.reset();
        } else if (en) {
            std::cerr << "[Storage] kafkaEnabled 但 broker/topic 为空，Kafka 关闭\n";
        }
    }
    size_t need = (size_t)nCh_ * batchSize_ * frameSize_;
    if (readBuf_.size() < need)
        readBuf_.resize(need);
    std::cout << "[Storage] Configured: " << buildDirPath()
              << " batch=" << batchSize_ << " frame=" << frameSize_
              << " maxMB=" << maxSaveSizeMB_ << " nCh=" << nCh_ << "\n";
}

void ModuleStorage::onIdle() {
    if (!saveRing_) return;
    if (frameSize_ == 0) return;

    size_t batchBytes = batchSize_ * frameSize_;
    size_t totalNeeded = (size_t)nCh_ * batchBytes;
    size_t avail = saveRing_->availableDataSize();

    if (!recording_.load() && !flushing_.load()) {
        if (avail > 0) {
            if (readBuf_.size() < avail)
                readBuf_.resize(avail);
            saveRing_->readData(readBuf_.data(), avail);
            int64_t discardFrames = (int64_t)avail / (int64_t)nCh_ / (int64_t)frameSize_;
            for (int i = 0; i < nCh_; i++)
                files_[i].framesConsumed.fetch_add(discardFrames);
            std::cout << "[Storage] discard " << discardFrames
                      << " frames/ch (save not enabled)\n";
        }
        return;
    }

    if (flushing_.load()) {
        if (avail > 0) {
            flushHadData_ = true;
            while (avail >= totalNeeded) {
                if (readBuf_.size() < totalNeeded)
                    readBuf_.resize(totalNeeded);
                size_t got = saveRing_->readData(readBuf_.data(), totalNeeded);
                if (got < totalNeeded) { avail = 0; break; }
                avail -= totalNeeded;
                if (!recording_.load()) continue;
                int64_t curBatch = files_[0].framesConsumed.load() / (int64_t)batchSize_ + 1;
                for (int i = 0; i < nCh_; i++) {
                    const uint8_t* chData = readBuf_.data() + i * batchBytes;
                    auto& f = files_[i];
                    if (!openFileOnFirstFrame(i, chData, batchSize_)) continue;
                    size_t written = fwrite(chData, 1, batchBytes, f.fp);
                    if (written == batchBytes) {
                        f.bytesWritten += written;
                        f.framesConsumed.fetch_add((int64_t)batchSize_);
                        f.bytesSaved.fetch_add((int64_t)written);
                    }
                }
                if (maxSaveSizeMB_ > 0) {
                    size_t limit = maxSaveSizeMB_ * 1024ULL * 1024ULL;
                    for (int i = 0; i < nCh_; i++)
                        if (files_[i].bytesWritten >= limit) {
                            std::lock_guard<std::mutex> lock(fileMtx_);
                            for (int j = 0; j < nCh_; j++) rotateFile(j);
                            break;
                        }
                }
            }
            if (avail > 0) {
                if (readBuf_.size() < avail)
                    readBuf_.resize(avail);
                saveRing_->readData(readBuf_.data(), avail);
                if (recording_.load()) {
                    size_t perCh = avail / (size_t)nCh_;
                    for (int i = 0; i < nCh_; i++) {
                        auto& f = files_[i];
                        if (!openFileOnFirstFrame(i, readBuf_.data() + i * perCh, perCh / frameSize_)) continue;
                        size_t written = fwrite(readBuf_.data() + i * perCh, 1, perCh, f.fp);
                        if (written != perCh)
                            std::cerr << "[Storage] ch" << (i + 1)
                                      << " partial write error: " << strerror(errno) << "\n";
                        else {
                            f.framesConsumed.fetch_add((int64_t)(perCh / frameSize_));
                            f.bytesWritten += written;
                        }
                    }
                    std::cout << "[Storage] flush saved " << (avail / nCh_ / frameSize_)
                              << " frames/ch\n";
                } else {
                    int64_t discardFrames = avail / (int64_t)nCh_ / (int64_t)frameSize_;
                    for (int i = 0; i < nCh_; i++)
                        files_[i].framesConsumed.fetch_add(discardFrames);
                    std::cout << "[Storage] flush discarded " << discardFrames
                              << " frames/ch (save disabled)\n";
                }
            }
        }
        if (avail == 0) {
            flushing_ = false;
            recording_ = false;
            {
                std::lock_guard<std::mutex> lock(fileMtx_);
                closeFiles();
            }
            std::cout << "[Storage] flush:";
            for (int ci = 0; ci < nCh_ && ci < MAX_CH; ci++)
                std::cout << " ch" << (ci + 1) << "=" << files_[ci].framesConsumed.load();
            std::cout << "\n";
            flushHadData_ = false;
        }
        return;
    }

    // 磁盘安全检查：每批写入前检查剩余空间，不足则触发紧急停止
    if (!diskEmergency_.load() && !checkDiskFree())
        triggerDiskEmergency();

    if (diskEmergency_.load()) {
        // 磁盘满：停止写入，排空 ring（丢弃），fsync 收尾关闭文件
        size_t toDiscard = saveRing_->availableDataSize();
        if (toDiscard > 0) {
            if (readBuf_.size() < toDiscard)
                readBuf_.resize(toDiscard);
            saveRing_->readData(readBuf_.data(), toDiscard);
            int64_t disc = (int64_t)(toDiscard / (size_t)nCh_) / (int64_t)frameSize_;
            for (int i = 0; i < nCh_; i++)
                files_[i].framesConsumed.fetch_add(disc);
            std::cout << "[Storage] DISK EMERGENCY: discarded " << disc
                      << " frames/ch\n";
        }
        {
            std::lock_guard<std::mutex> lock(fileMtx_);
            closeFiles();
        }
        recording_ = false;
        return;
    }

    while (saveRing_->availableDataSize() >= totalNeeded) {
        if (readBuf_.size() < totalNeeded)
            readBuf_.resize(totalNeeded);

        size_t got = saveRing_->readData(readBuf_.data(), totalNeeded);
        if (got < totalNeeded) break;

        int64_t curBatch = files_[0].framesConsumed.load() / (int64_t)batchSize_ + 1;

        for (int i = 0; i < nCh_; i++) {
            const uint8_t* chData = readBuf_.data() + i * batchBytes;
            auto& f = files_[i];
            int chPhys = (i < (int)physChannels_.size()) ? physChannels_[i] : (i + 1);

            uint32_t firstTrig = 0;
            uint64_t firstBunch = 0;
            size_t cnt = 0;
            if (chData[0] == 0xEB && chData[1] == 0x91 && frameSize_ >= 72) {
                firstTrig = readU32BE(chData + 17);
                firstBunch = parseBunchID(chData, frameSize_);
                cnt = batchSize_;
            }
            std::cout << "[Storage] ch" << chPhys
                      << " batch=" << curBatch
                      << " trig_id=" << firstTrig
                      << " bunch_id=" << firstBunch
                      << " cnt=" << cnt
                      << "\n";

            if (!openFileOnFirstFrame(i, chData, batchSize_)) continue;

            const uint8_t* lastFrame = chData + (batchSize_ - 1) * frameSize_;
            f.lastBunchID = parseBunchID(lastFrame, frameSize_);

            size_t written = fwrite(chData, 1, batchBytes, f.fp);
            if (written != batchBytes) {
                std::cerr << "[Storage] ch" << (i + 1) << " write error: "
                          << strerror(errno) << "\n";
                continue;
            }
            f.bytesWritten += written;
            f.framesConsumed.fetch_add((int64_t)batchSize_);
            f.bytesSaved.fetch_add((int64_t)written);
        }

        bool anyRotate = false;
        size_t limitBytes = maxSaveSizeMB_ * 1024ULL * 1024ULL;
        if (maxSaveSizeMB_ > 0) {
            for (int i = 0; i < nCh_; i++) {
                if (files_[i].bytesWritten >= limitBytes) {
                    anyRotate = true;
                    break;
                }
            }
        }
        if (anyRotate) {
            std::lock_guard<std::mutex> lock(fileMtx_);
            for (int i = 0; i < nCh_; i++)
                rotateFile(i);
        }
    }
}

void ModuleStorage::onStart() {
    for (int i = 0; i < nCh_; i++) {
        files_[i].framesConsumed.store(0);
        files_[i].bytesSaved.store(0);
        files_[i].firstBunchID = 0;
        files_[i].lastBunchID = 0;
        files_[i].hasFirstBunch = false;
        files_[i].sequence = 0;
        files_[i].bytesWritten = 0;
        files_[i].path.clear();
        files_[i].openFailLogged = false;
    }
    if (saveEnabled_.load() && nCh_ > 0) {
        if (!checkDiskFree()) {
            triggerDiskEmergency();
            std::cout << "[Storage] Started, save DISABLED (disk below "
                      << kMinFreeMB << " MB free threshold)\n";
            return;
        }
        diskEmergency_.store(false);
        std::lock_guard<std::mutex> lock(fileMtx_);
        std::string dir = buildDirPath();
        ensureDir(dir);
        chmod(dir.c_str(), 0777);   // 同厂商：任意用户可读（下游转换常异用户运行）
        for (int i = 0; i < nCh_ && i < MAX_CH; i++) {
            auto& f = files_[i];
            f.sequence = resumeSequence(i);   // S 号续号（扫目录已有文件）
            // 文件在首帧到达时创建（文件名带首帧 bunchId，建立即定名）
            f.fp = nullptr;
            f.path.clear();
            f.openFailLogged = false;
        }
        recording_ = true;
        std::cout << "[Storage] Started, recording\n";
    } else {
        std::cout << "[Storage] Started, save disabled, discarding\n";
    }
}

void ModuleStorage::onEnableSave() {
    saveEnabled_ = true;
    std::cout << "[Storage] Save flag ON (applied at next start)\n";
}

void ModuleStorage::onDisableSave() {
    saveEnabled_ = false;
    std::cout << "[Storage] Save flag OFF (applied at next start)\n";
}

void ModuleStorage::onStop() {
    flushing_ = true;
    std::cout << "[Storage] Flushing remaining data...\n";
}

void ModuleStorage::onStatus(msm::Message& response) {
    response.data.set("recording", recording_.load() ? "true" : "false");
    response.data.set("session", std::to_string(sessionId_));
    response.data.set("disk_free_mb", std::to_string(freeDiskMB()));
    response.data.set("disk_emergency", diskEmergency_.load() ? "true" : "false");
    for (int i = 0; i < nCh_; i++) {
        // 语义: framesConsumed 包含 discard 路径的计数，故命名 consumed
        response.data.set("ch" + std::to_string(i + 1) + "_consumed_frames",
                          std::to_string(files_[i].framesConsumed.load()));
        response.data.set("ch" + std::to_string(i + 1) + "_saved_bytes",
                          std::to_string(files_[i].bytesSaved.load()));
    }
}

void ModuleStorage::publishCompleted(const std::string& finalPath) {
    // task 027.3：完成点（文件写完+关闭后）发最终完整路径，载荷纯字符串（同厂商）；
    // Kafka 未启用时 kafka_ 为空，直接 no-op
    if (!kafka_) return;
    if (kafka_->publish_msg(kafkaTopic_, finalPath))
        std::cout << "[Storage] kafka event enqueued (topic=" << kafkaTopic_ << ") "
                  << finalPath << "\n";
    else
        std::cerr << "[Storage] kafka event enqueue FAILED (topic=" << kafkaTopic_
                  << ") " << finalPath << "\n";
}

void ModuleStorage::closeFiles() {
    for (int i = 0; i < MAX_CH; i++) {
        auto& f = files_[i];
        if (!f.fp) continue;
        syncAndClose(f.fp);
        f.fp = nullptr;
        // 文件名建立时就带首帧 bunchId，完成后不改名（用户要求）
        if (f.bytesWritten > 0 && !f.path.empty()) {
            std::cout << "[Storage] -> " << f.path << "\n";
            publishCompleted(f.path);   // 时机不变量：文件写完+关闭后
        } else if (!f.path.empty()) {
            remove(f.path.c_str());
        }
        f.path.clear();
        f.openFailLogged = false;
        f.bytesWritten = 0;
        f.firstBunchID = 0;
        f.lastBunchID = 0;
        f.hasFirstBunch = false;
    }
}

void ModuleStorage::rotateFile(int ch) {
    if (ch < 0 || ch >= MAX_CH) return;
    auto& f = files_[ch];
    if (!f.fp) return;
    syncAndClose(f.fp);
    f.fp = nullptr;
    if (f.bytesWritten > 0 && !f.path.empty()) {
        std::cout << "[Storage] Rotate -> " << f.path << "\n";
        publishCompleted(f.path);   // 时机不变量：文件写完+关闭后
    } else if (!f.path.empty()) {
        remove(f.path.c_str());
    }
    f.path.clear();
    f.openFailLogged = false;
    f.sequence++;
    f.bytesWritten = 0;
    f.firstBunchID = 0;
    f.lastBunchID = 0;
    f.hasFirstBunch = false;
    // 新文件等首帧到达再建（文件名带首帧 bunchId）
}

std::string ModuleStorage::buildDirPath() const {
    time_t t = time(nullptr);
    struct tm lt; localtime_r(&t, &lt);
    char dateBuf[16];
    strftime(dateBuf, sizeof(dateBuf), "%Y%m%d", &lt);
    char runBuf[16];
    snprintf(runBuf, sizeof(runBuf), "%05d", runId_);
    // 模式由上层决定（main：app_config.extModeEnable + 桥下发 SETSTORAGERUN）
    if (extInfo_ != 0) {
        // 实验站: {dataSavePath}/{beamline}/{proposalId}/raw/diagData/r{runId:05d}
        static const char* beams[] = {"amo_col", "amo_mbs", "ses_tap", "ses_pem", "sss"};
        const char* beam = (runMode_ >= 0 && runMode_ <= 4) ? beams[runMode_] : beams[0];
        return savePath_ + "/" + beam + "/" + proposalId_ + "/raw/diagData/r" + runBuf;
    }
    // FEL2（默认）: {dataSavePath}/fel2/diagData/raw/{fileName}/{YYYYMMDD}/r{runId:05d}
    // 数据先落本地盘，NFS 同步由独立进程负责，采集不耦合外部存储
    // 无 card 子目录（厂商已注释掉），卡号进文件名
    return savePath_ + "/fel2/diagData/raw/" + fileName_
        + "/" + dateBuf + "/r" + runBuf;
}

// 厂商文件名前缀：RAW-R{runId:05d}-{fileName}-fADC-Card{槽号}-Channel{通道}
std::string ModuleStorage::filePrefix(int ch) const {
    char runBuf[16];
    snprintf(runBuf, sizeof(runBuf), "%05d", runId_);
    int physCh = (ch < (int)physChannels_.size()) ? physChannels_[ch] : (ch + 1);
    int cardSlot = (ch < (int)cardSlots_.size()) ? cardSlots_[ch] : slot_;
    return std::string("RAW-R") + runBuf + "-" + fileName_
        + "-fADC-Card" + std::to_string(cardSlot)
        + "-Channel" + std::to_string(physCh);
}

// 首帧到达时建文件：文件名 = RAW-R{runId}-{fileName}-fADC-Card{slot}-Channel{ch}-B{首帧bunchId}-S{seq}.{ext}
// 建立即定名，完成（轮转/停采）不改名
bool ModuleStorage::openFileOnFirstFrame(int ch, const uint8_t* firstFrame, size_t availFrames) {
    auto& f = files_[ch];
    if (f.fp) return true;
    if (frameSize_ < 72 || !firstFrame) return false;
    if (!f.hasFirstBunch) {
        uint64_t bid = parseBunchID(firstFrame, frameSize_);
        if (bid == 0 && availFrames >= 3) {
            // FPGA 会偶发真实帧 bunch 字段=0（trig_id 正常、波形数据真实）。
            // 文件名用后两帧倒推：B0 = B1 - (B2 - B1)
            const uint8_t* f1 = firstFrame + frameSize_;
            const uint8_t* f2 = firstFrame + 2 * frameSize_;
            if (f1[0] == 0xEB && f1[1] == 0x91 && f2[0] == 0xEB && f2[1] == 0x91) {
                uint64_t b1 = parseBunchID(f1, frameSize_);
                uint64_t b2 = parseBunchID(f2, frameSize_);
                if (b1 != 0 && b2 > b1 && (b2 - b1) <= 100000) {   // 步长=1e6/触发频率，100kHz→10、10kHz→100
                    bid = b1 - (b2 - b1);
                    std::cerr << "[Storage] ch" << (ch + 1)
                              << " 首帧 bunch=0，用后两帧倒推 B" << bid
                              << "（后两帧 " << b1 << "/" << b2 << "）\n";
                }
            }
        }
        f.firstBunchID = bid;
        f.hasFirstBunch = true;
    }
    std::string dir = buildDirPath();
    ensureDir(dir);
    chmod(dir.c_str(), 0777);   // 同厂商：任意用户可读
    std::string path = buildFinalPath(ch, f.sequence, f.firstBunchID);
    f.fp = fopen(path.c_str(), "wb");
    if (!f.fp) {
        if (!f.openFailLogged) {
            std::cerr << "[Storage] Failed to open " << path << ": " << strerror(errno) << "\n";
            f.openFailLogged = true;
        }
        return false;
    }
    fchmod(fileno(f.fp), 0666);   // 同厂商：文件权限放开
    f.path = path;
    f.openFailLogged = false;
    std::cout << "[Storage] " << path << "\n";
    return true;
}

// 完成名：单 B = 第一帧 bunchId（不补零，与厂商 QString::number 一致）
std::string ModuleStorage::buildFinalPath(int ch, int seq, uint64_t firstB) const {
    char seqBuf[16];
    snprintf(seqBuf, sizeof(seqBuf), "%05d", seq);
    return buildDirPath() + "/" + filePrefix(ch)
        + "-B" + std::to_string(firstB)
        + "-S" + seqBuf + "." + fileType_;
}

// S 号续号（厂商行为）：启动时扫目录，取本通道前缀下已有 S 的最大值 +1
int ModuleStorage::resumeSequence(int ch) const {
    std::string dir = buildDirPath();
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    std::string prefix = filePrefix(ch);
    std::string ext = "." + fileType_;
    int maxSeq = -1;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string n = e->d_name;
        if (n.rfind(prefix + "-", 0) != 0) continue;
        if (n.compare(n.size() - ext.size(), ext.size(), ext) != 0) continue;
        // 前缀后形态：-B<digits>-S<digits>.<ext>
        size_t sPos = n.rfind("-S");
        if (sPos == std::string::npos || sPos < prefix.size() + 2) continue;
        size_t bPos = n.rfind("-B", sPos);
        if (bPos != prefix.size()) continue;
        std::string bStr = n.substr(bPos + 2, sPos - bPos - 2);
        if (bStr.empty() || bStr.find_first_not_of("0123456789") != std::string::npos) continue;
        std::string sStr = n.substr(sPos + 2, n.size() - sPos - 2 - ext.size());
        if (sStr.empty() || sStr.find_first_not_of("0123456789") != std::string::npos) continue;
        int seq = std::stoi(sStr);
        if (seq > maxSeq) maxSeq = seq;
    }
    closedir(d);
    return maxSeq < 0 ? 0 : maxSeq + 1;
}

void ModuleStorage::ensureDir(const std::string& path) const {
    size_t pos = 0;
    while ((pos = path.find_first_of('/', pos + 1)) != std::string::npos) {
        std::string sub = path.substr(0, pos);
        mkdir(sub.c_str(), 0755);
    }
    // Also create the final directory component if path doesn't end with /
    if (!path.empty() && path.back() != '/')
        mkdir(path.c_str(), 0755);
}

uint64_t ModuleStorage::parseBunchID(const uint8_t* frame, size_t flen) const {
    const uint8_t* trailer = frame + flen - 64;
    return ((uint64_t)trailer[2] << 40) | ((uint64_t)trailer[3] << 32)
         | ((uint64_t)trailer[4] << 24) | ((uint64_t)trailer[5] << 16)
         | ((uint64_t)trailer[6] << 8)  | trailer[7];
}

uint64_t ModuleStorage::freeDiskMB() const {
    struct statvfs st;
    if (statvfs(savePath_.c_str(), &st) != 0)
        return 0;
    uint64_t frsize = (st.f_frsize > 0) ? st.f_frsize : st.f_bsize;
    return ((uint64_t)st.f_bavail * frsize) / (1024ULL * 1024ULL);
}

bool ModuleStorage::checkDiskFree() const {
    uint64_t freeMB = freeDiskMB();
    if (freeMB == 0) return true; // statvfs 失败视为可写，避免误停
    return freeMB >= kMinFreeMB;
}

void ModuleStorage::triggerDiskEmergency() {
    if (diskEmergency_.exchange(true)) return;
    uint64_t freeMB = freeDiskMB();
    std::cerr << "[Storage] DISK EMERGENCY: free " << freeMB
              << " MB < min " << kMinFreeMB << " MB, stopping acquisition\n";
    // 停采：发 Stop 给 DAQModule，产数方停止后本模块排空 ring 并收尾
    msm::Message stopMsg("Stop");
    stopMsg.setSender("Storage");
    stopMsg.setTarget("DAQModule");
    msm::MessageBus::instance().send(stopMsg);
}

void ModuleStorage::registerVars() {
    declareVar("recording", recording_);
    declareVar("save_path", savePath_);
    declareVar("disk_free_mb", "U64",
               [this]() { return std::to_string(freeDiskMB()); });
    declareVar("disk_emergency", "U32",
               [this]() { return diskEmergency_.load() ? "1" : "0"; });
    int maxCh = nCh_ > 0 ? nCh_ : MAX_CH;
    for (int i = 0; i < maxCh; i++) {
        std::string idx = std::to_string(i + 1);
        declareVar("ch" + idx + "_consumed_frames", files_[i].framesConsumed);
        declareVar("ch" + idx + "_saved_bytes", files_[i].bytesSaved);
    }
}
