#include "MessageBus.h"
#include "NIStringParser.h"
#include "IPCServer.h"
#include "mod_config.h"
#include "module_daq.h"
#include "module_process.h"
#include "module_storage.h"
#include <iostream>
#include <thread>
#include <chrono>
#include <functional>
#include <csignal>
#include <atomic>
#include <memory>
#include <fstream>
#include <sstream>
#include <cmath>
#include <iomanip>
#include <poll.h>
#include <unistd.h>
#include <sys/file.h>
#include <fcntl.h>
#include <mutex>
#include <string>

static std::atomic<bool> g_stop{false};
static std::function<void()> g_startFn;

// task 027.2：外部 run 参数（实验站模式）。仅在 app_config.extModeEnable=true 时生效：
// 桥在 STARTACQ 时读外部 PV（EXTINFO/RUNMODE/RUNID/PROPOSALID）经 IPC 下发，下次 Start 一次性消费。
struct RunParams {
    int extInfo = 0;   // 0 = FEL2，非 0 = 实验站
    int runMode = 0;   // 0=amo_col 1=amo_mbs 2=ses_tap 3=ses_pem 4=sss
    int runId = 0;
    std::string proposalId;
    bool valid = false;
};
static std::mutex g_runParamsMtx;
static RunParams g_runParams;

static void handle_signal(int) {
    g_stop.store(true);
}

// 最近一次 Start 失败原因（供状态查询/UI 展示）
static std::mutex g_startErrMtx;
static std::string g_lastStartError;
static std::string getStartError() {
    std::lock_guard<std::mutex> lk(g_startErrMtx);
    return g_lastStartError;
}
static void failStart(const std::string& err) {
    { std::lock_guard<std::mutex> lk(g_startErrMtx); g_lastStartError = err; }
    std::cerr << "[main] start FAILED: " << err << "\n";
}
static void clearStartError() {
    std::lock_guard<std::mutex> lk(g_startErrMtx);
    g_lastStartError.clear();
}

static void send(const std::string& niString) {
    msm::Message msg = msm::NIStringParser::parse(niString, "Main");
    msm::MessageBus::instance().send(msg);
}

static int countEnabledChannels(const ConfigImpl& cfg) {
    int n = 0;
    for (const auto& card : cfg.cards)
        for (const auto& ch : card.channels)
            if (ch.runEnable) n++;
    return n;
}

// 点数上限（总带宽 ~800MB/s 约束：下游还有网络传输需求）：
//   每卡"开波形"通道 ≥3 → 点数 ≤512（8ch 全开：8×1152B×100k ≈ 922MB/s）
//   每卡"开波形"通道 =2 → 点数 ≤1024（4ch：4×2176B×100k ≈ 870MB/s）
//   每卡"开波形"通道 =1 → 不限制（长时范围观察需求，用户自控）
// 依据：每卡单读线程串行通道，通道访问周期 vs SDK 缓冲灌满时间：
//       每卡 4ch×1024pt：32MB 缓冲时代 50s 实测丢 20-26%；128MB 缓冲后
//       45s 实测仍丢 14-18%（hw_1024_4chpercard.log）→ ≥3ch 维持 512
//       每卡 2ch×1024pt：通道周期减半，实测零丢（hw_1024_4ch.log）
//       每卡 1ch：读线程仅服务 1 通道，点数受卡侧采集（触发周期）限制
// 关原始波形（WaveDataEnable=0）豁免：帧长恒为 128B（仅包头/包尾），带宽
//   128B×触发率，与点数无关（8ch 仅 ~102MB/s）→ 不再受点数上限约束，
//   点数仅受卡侧采集能力（触发周期）限制，用测试探边界
static std::string checkTrigLengthCap(const ConfigImpl& cfg) {
    for (const auto& card : cfg.cards) {
        if (card.card_type != "1073") continue;
        int nWaveOn = 0, maxPts = 0;
        for (const auto& ch : card.channels) {
            if (!ch.runEnable) continue;
            // 关波形：帧 = 128B 固定（包头/包尾），带宽与点数无关，不计入上限
            if (ch.wave_data_enable == "0" || ch.wave_data_enable == "false") continue;
            nWaveOn++;
            int pts = 0;
            try { pts = std::stoi(ch.trig_length); } catch (...) {}
            if (pts > maxPts) maxPts = pts;
        }
        if (nWaveOn <= 1) continue;   // ≤1 开波形通道：不设上限（单通道长时范围
                                      // 观察需求，用户自控；0 个=全关波形带宽可忽略）
        if (maxPts > 1024) {
            return "卡 slot=" + std::to_string(card.slot) + " 点数 " + std::to_string(maxPts) +
                   " 超过上限 1024（≥2 开波形通道时；单通道不限）";
        }
        if (nWaveOn >= 3 && maxPts > 512) {
            return "卡 slot=" + std::to_string(card.slot) + " 开波形 " + std::to_string(nWaveOn) +
                   " 通道（≥3）时点数上限 512，当前 " + std::to_string(maxPts) +
                   "。请降为 512、减少开波形通道至 ≤2，或关闭原始波形 WaveDataEnable=0"
                   "（总带宽约束 ~800MB/s，含网络传输）";
        }
    }
    return "";
}

class ControllerModule : public msm::Module {
public:
    ControllerModule() : Module("Controller") {
        vars_.declare("last_start_error", "string",
                      []() { return getStartError(); }, nullptr, "o");
    }
    void handleState(const msm::Message& msg) override {
        if (msg.cmd == "Quit") {
            std::cout << "[Controller] Quit triggered via IPC\n";
            g_stop.store(true);
        } else if (msg.cmd == "Start" && g_startFn) {
            g_startFn();
        } else if (msg.cmd == "SetStorageRun") {
            RunParams rp;
            std::istringstream iss(msg.data.get("args"));
            std::string tok;
            while (std::getline(iss, tok, ' ')) {
                if (tok.empty()) continue;
                size_t eq = tok.find('=');
                if (eq == std::string::npos) continue;
                std::string k = tok.substr(0, eq), v = tok.substr(eq + 1);
                try {
                    if (k == "extInfo") rp.extInfo = std::stoi(v);
                    else if (k == "runMode") rp.runMode = std::stoi(v);
                    else if (k == "runId") rp.runId = std::stoi(v);
                    else if (k == "proposalId") rp.proposalId = v;
                } catch (...) {}
            }
            rp.valid = true;
            {
                std::lock_guard<std::mutex> lk(g_runParamsMtx);
                g_runParams = rp;
            }
            std::cout << "[main] SetStorageRun: extInfo=" << rp.extInfo
                      << " runMode=" << rp.runMode << " runId=" << rp.runId
                      << " proposalId=" << rp.proposalId << "\n";
        } else if (msg.cmd == "Status") {
            msm::Message response("Response");
            response.setTarget(msg.getSender());
            response.setCorrelationId(msg.getCorrelationId());
            response.data.set("last_start_error", getStartError());
            msm::MessageBus::instance().send(response);
        }
    }
    msm::ModuleVars* getVars() override { return &tableVars_; }
};

#include "config_handoff.h"

static std::string g_initConfigPath = std::string(MSM_PROJECT_ROOT) + "/config/app_initial_config.json";
static std::string g_pendingConfigPath = std::string(MSM_PROJECT_ROOT) + "/config/app_pending_config.json";
static std::string g_runtimeConfigPath = std::string(MSM_PROJECT_ROOT) + "/config/app_runtime_config.json";

static void printStatus(const ModuleDAQ& daq,
                        const ModuleProcess& process,
                        const ModuleStorage& storage) {
    ModuleDAQ::Stats s = daq.getStats();
    std::cout << "\n======= Frame Summary =======\n";
    std::cout << "  "
              << std::setw(4) << "ch"
              << std::setw(11) << "DAQ"
              << std::setw(11) << "Process"
              << std::setw(11) << "Storage" << "\n";
    for (int i = 0; i < (int)s.total_frames.size(); i++) {
        std::cout << "  "
                  << std::setw(4) << ("ch" + std::to_string(i + 1))
                  << std::setw(11) << s.total_frames[i]
                  << std::setw(11) << process.getProcessedFrames(i)
                  << std::setw(11) << storage.getConsumedFrames(i)
                  << "\n";
    }
    std::cout << "============================\n" << std::endl;
}


// 单实例保护：同一时刻只允许一个后端。两个后端并发读同一批卡会撕裂数据流
//（pass 边界出现秒级跳变、通道间 bunch_id 错位），且第二个会把 IPC socket 抢走。
static int acquireBackendLock() {
    int fd = ::open("/tmp/msm_daq.lock", O_CREAT | O_RDWR, 0666);
    if (fd < 0) return -1;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) { ::close(fd); return -1; }
    std::string pid = std::to_string((long)::getpid()) + "\n";
    ::ftruncate(fd, 0);
    ssize_t w = ::pwrite(fd, pid.data(), pid.size(), 0);
    (void)w;
    return fd;
}

int main() {
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    // 单实例保护（双后端并发会撕裂卡数据流）
    int backendLockFd = acquireBackendLock();
    if (backendLockFd < 0) {
        std::cerr << "[main] 已有后端实例在运行（/tmp/msm_daq.lock 被占用），本进程退出\n";
        return 2;
    }

    auto& bus = msm::MessageBus::instance();

    // ConfigModule — single source of all configuration
    ConfigModule configModule;
    bus.registerModule(&configModule);
    configModule.start();

    // Load config: pending（待使用）→ runtime（运行使用），后端自主交接
    if (ensureRuntimeConfig(g_initConfigPath, g_pendingConfigPath, g_runtimeConfigPath) != 0) {
        std::cerr << "[main] Failed to ensure runtime config\n";
        return 1;
    }
    if (!configModule.config().loadFromJson(g_runtimeConfigPath)) {
        std::cerr << "[main] Failed to load " << g_runtimeConfigPath << "\n";
        return 1;
    }
    std::cout << "[main] Config loaded\n";

    const auto& cfg = configModule.config();

    int nCh = 0;
    for (const auto& card : cfg.cards)
        for (const auto& ch : card.channels)
            if (ch.runEnable) nCh++;
    if (nCh == 0) nCh = 4;

    size_t frameSize = cfg.frame_size;
    if (frameSize == 0) frameSize = 1152;
    const size_t ringBytes = cfg.ring_size_mb * 1024U * 1024U;
    std::cout << "[main] rings: " << nCh << " x " << cfg.ring_size_mb << "MB"
              << " (RingSizeMB)\n";
    std::vector<UserCircularBuffer*> daqRings;
    for (int i = 0; i < nCh; i++)
        daqRings.push_back(new UserCircularBuffer(ringBytes, frameSize));

    ModuleDAQ daq;
    daq.setRings(daqRings);
    bus.registerModule(&daq);
    daq.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    auto controller = std::make_shared<ControllerModule>();
    bus.registerModule(controller.get());
    controller->start();

    // start 完整链：每次 start 重载配置（pending→runtime）→ Init 重配硬件 → 开始采集
    g_startFn = [&]() {
        if (g_stop.load()) return;
        std::cout << "[main] start: reload config -> init hw -> start\n";
        if (ensureRuntimeConfig(g_initConfigPath, g_pendingConfigPath, g_runtimeConfigPath) != 0) {
            failStart("配置交接失败（pending → runtime）");
            return;
        }
        if (!configModule.config().loadFromJson(g_runtimeConfigPath)) {
            failStart("配置加载失败: " + g_runtimeConfigPath);
            return;
        }
        const auto& cfg2 = configModule.config();
        // 存盘模式：
        //   默认（extModeEnable=false）：固定 FEL + 本地路径，runId 自增，不依赖 EPICS；
        //   打开（true）：若桥下发了 SETSTORAGERUN 则走实验站命名（runId 不自增）。
        RunParams rp;
        {
            std::lock_guard<std::mutex> lk(g_runParamsMtx);
            rp = g_runParams;
            g_runParams = RunParams{};   // 一次性消费
        }
        bool extMode = cfg2.ext_mode_enable && rp.valid && rp.extInfo > 0;
        if (extMode && rp.runId < 1) rp.runId = 1;   // RUNID 缺失时厂商默认 1
        if (extMode)
            std::cout << "[main] external run mode: runId=" << rp.runId
                      << " (不自增) mode=" << rp.runMode << " proposal=" << rp.proposalId
                      << "\n";
        else
            configModule.bumpRunId(g_pendingConfigPath, g_runtimeConfigPath);
        {
            msm::Message stCfg("Configure");
            stCfg.setTarget("Storage");
            stCfg.setSender("Main");
            stCfg.data.set("SavePath", cfg2.data_save_path);
            stCfg.data.set("FileName", cfg2.file_name);
            stCfg.data.set("RunId", extMode ? rp.runId : cfg2.run_id);
            stCfg.data.set("ExtInfo", extMode ? rp.extInfo : 0);
            stCfg.data.set("RunMode", extMode ? rp.runMode : 0);
            stCfg.data.set("ProposalId", extMode ? rp.proposalId : std::string(""));
            msm::MessageBus::instance().send(stCfg);
        }
        {
            const std::string capErr = checkTrigLengthCap(cfg2);
            if (!capErr.empty()) {
                failStart("点数限制: " + capErr);
                return;
            }
        }
        int nChNew = countEnabledChannels(cfg2);
        if (nChNew != daq.getRingCount()) {
            failStart("启用通道数变化（" + std::to_string(daq.getRingCount()) + "→" +
                      std::to_string(nChNew) +
                      "）：管线通道数固定，卡集合变更后请重启进程");
            return;
        }
        msm::Message daqInit("Init");
        daqInit.data.data = cfg2.toKeyValues();
        daqInit.setTarget("DAQModule");
        daqInit.setSender("Main");
        msm::Message resp = msm::MessageBus::instance().sendAndWait(daqInit, 60000);
        if (resp.cmd == "Timeout") {
            failStart("硬件初始化超时（60s）：检查机箱连接与配置 slot");
            return;
        }
        if (resp.data.get("status") != "ok") {
            std::string e = resp.data.get("error");
            failStart(e.empty() ? "硬件初始化失败（未返回原因）" : e);
            return;
        }
        clearStartError();
        // 保存开关（app_config.startStorage）：Storage/Process 同时收，本次 start 生效
        send(cfg2.start_storage ? "EnableSave >> -@ Storage" : "DisableSave >> -@ Storage");
        send(cfg2.start_storage ? "EnableSave >> -@ Process" : "DisableSave >> -@ Process");
        send("Start >> -@ Storage");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        send("Start >> -@ Process");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        send("Start >> -@ DAQModule");
    };

    msm::IPCServer ipc("/tmp/msm_daq.sock");
    bus.registerModule(&ipc);
    ipc.start();

    // First-time Init: send to DAQModule (triggers onReadConfig + initHW + updateConfig)
    {
        msm::Message daqInit("Init");
        daqInit.data.data = cfg.toKeyValues();
        daqInit.setTarget("DAQModule");
        daqInit.setSender("Main");
        msm::MessageBus::instance().send(daqInit);
    }
    while (!daq.isConfigured())
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    std::vector<UserCircularBuffer*> allRings = daqRings;

    UserCircularBuffer saveRing(256 * 1024 * 1024, 4096);

    std::vector<int> physCh;
    for (int i = 0; i < daq.getRingCount(); i++)
        physCh.push_back(i + 1);

    ModuleProcess process("Process", allRings, &saveRing, physCh);
    ModuleStorage storage(&saveRing, physCh);
    bus.registerModule(&process);
    bus.registerModule(&storage);
    process.start();
    storage.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Configure Process/Storage via ConfigModule distribute
    {
        msm::Message dist("Distribute");
        dist.setTarget("ConfigModule");
        dist.setSender("Main");
        dist.data.set("isInit", false);
        msm::MessageBus::instance().send(dist);
    }

    // 等首次 Init 完成（成功或失败）；失败不死等 —— 进程保持存活，
    // 用户修正配置后 start 会重新 initHW
    for (int i = 0; i < 600 && !daq.isHwReady(); i++) {
        if (daq.isInitFailed()) {
            std::cerr << "[main] DAQ Init 失败: " << daq.initError()
                      << "（进程保持存活，修正配置后可 start 重试）\n";
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "[main] DAQ ready: " << daq.getRingCount() << " rings\n";

    std::cout << "[main] Running. IPC: /tmp/msm_daq.sock\n"
              << "Commands: start / stop / enablesave / disablesave / status / quit\n";

    std::thread cli([&]() {
        std::string rbuf;
        while (!g_stop.load()) {
            struct pollfd pfd;
            pfd.fd = STDIN_FILENO;
            pfd.events = POLLIN;
            int rc = poll(&pfd, 1, 200);
            if (rc < 0) { if (errno == EINTR) continue; break; }
            if (rc == 0) continue;
            if (!(pfd.revents & POLLIN)) continue;
            char buf[4096];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; i++) {
                char c = buf[i];
                if (c == '\n') {
                    std::string line = rbuf;
                    rbuf.clear();
                    if (line.empty()) continue;
                    if (line == "quit" || line == "exit") {
                        g_stop.store(true);
                        break;
                    }
                    if (line == "start") {
                        if (g_startFn) g_startFn();
                        continue;
                    }
                    if (line == "stop") {
                        send("Stop >> -@ DAQModule");
                        std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        send("Stop >> -@ Process");
                        std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        send("Stop >> -@ Storage");
                        for (int i = 0; i < 50 && storage.isFlushing(); i++)
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        continue;
                    }
                    if (line == "enablesave") {
                        send("EnableSave >> -@ Storage");
                        send("EnableSave >> -@ Process");
                        continue;
                    }
                    if (line == "disablesave") {
                        send("DisableSave >> -@ Storage");
                        send("DisableSave >> -@ Process");
                        continue;
                    }
                    if (line == "status") {
                        printStatus(daq, process, storage);
                        continue;
                    }
                    std::cout << "[main] Sending: " << line << std::endl;
                    send(line);
                } else if (c != '\r') {
                    rbuf += c;
                }
            }
        }
    });

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "\n[main] Shutting down...\n";
    send("Stop >> -@ DAQModule");
    send("Stop >> -@ Process");
    send("Stop >> -@ Storage");
    for (int i = 0; i < 50 && storage.isFlushing(); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    process.stop();
    storage.stop();
    daq.stop();
    ipc.stop();
    configModule.stop();

    std::cin.setstate(std::ios::eofbit);
    close(STDIN_FILENO);

    std::thread watchdog([] {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        std::cerr << "[main] FORCE EXIT after 5s timeout\n";
        _exit(1);
    });
    watchdog.detach();

    bus.shutdown();

    if (cli.joinable())
        cli.join();
    std::cout << "[main] exited cleanly.\n";
    return 0;
}
