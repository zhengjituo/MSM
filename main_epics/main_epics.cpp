// main_epics —— IPC → EPICS CA 桥
//
// 职责边界（重要）:
//   * 本程序不启动 IOC、不生成 .db、不管 IOC 生命周期。
//   * IOC 由外部 sh 启动:  softIoc -m "P=MSM:,I=" -d msm_pvs.db
//   * 本程序是纯 CA client：轮询 IPC 取状态，按分组节拍 ca_put 到外部 IOC。
//   * PyDM 是独立进程，只连 IOC，与本程序无任何耦合。
//
// 用法:
//   msm_epics --map config/pv_map.json [--prefix-cfg config/pre.cfg]
//             [--ipc /tmp/msm_daq.sock]

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <cctype>
#include <unistd.h>

#include <nlohmann/json.hpp>
#include <cadef.h>

using json = nlohmann::json;

static std::atomic<bool> g_stop{false};

// ─── 前缀 / 配置 ────────────────────────────────────────────

static std::map<std::string, std::string> loadPrefixCfg(const std::string& path) {
    std::map<std::string, std::string> env;
    std::ifstream f(path);
    if (!f.is_open()) return env;
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("export ", 0) == 0) line = line.substr(7);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
        if (!v.empty() && (v.front() == '"' || v.front() == '\'')) v.erase(0, 1);
        if (!v.empty() && (v.back() == '"' || v.back() == '\'')) v.pop_back();
        env[k] = v;
    }
    return env;
}

static std::string expandPrefix(std::string pv,
                                const std::map<std::string, std::string>& env) {
    auto sub = [&](const std::string& key, const std::string& def) {
        auto it = env.find(key);
        std::string val = (it != env.end()) ? it->second : def;
        std::string tok = "${" + key + "}";
        size_t pos;
        while ((pos = pv.find(tok)) != std::string::npos)
            pv.replace(pos, tok.size(), val);
    };
    sub("P", "MSM:");
    sub("I", "");
    return pv;
}

// ─── IPC client（与 main_webui 同样的协议）───────────────────

class IPCClient {
public:
    bool connect(const std::string& path) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (::connect(fd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    bool isConnected() const { return fd_ >= 0; }

    std::string send(const std::string& cmd) {
        std::lock_guard<std::mutex> lock(mux_);
        if (fd_ < 0) return R"({"status":"disconnected"})";
        std::string msg = cmd + "\n";
        if (::send(fd_, msg.data(), msg.size(), MSG_NOSIGNAL) < 0) {
            ::close(fd_);
            fd_ = -1;
            return R"({"status":"send failed"})";
        }
        char buf[4096];
        struct pollfd pfd{fd_, POLLIN | POLLERR | POLLHUP, 0};
        while (true) {
            int n = ::poll(&pfd, 1, 2000);
            if (n <= 0) break;
            if (pfd.revents & (POLLERR | POLLHUP)) {
                ::close(fd_);
                fd_ = -1;
                break;
            }
            int r = ::recv(fd_, buf, sizeof(buf) - 1, 0);
            if (r <= 0) break;
            buf[r] = 0;
            rbuf_.append(buf, r);
            if (rbuf_.find('\n') != std::string::npos) break;
        }
        std::string resp;
        size_t nl = rbuf_.find('\n');
        if (nl != std::string::npos) {
            resp = rbuf_.substr(0, nl);
            rbuf_.erase(0, nl + 1);
        }
        if (resp.empty()) resp = R"({"status":"timeout"})";
        return resp;
    }

    void close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }

private:
    int fd_ = -1;
    std::mutex mux_;
    std::string rbuf_;
};

// ─── PV 表 ──────────────────────────────────────────────────

struct PvEntry {
    std::string from;      // "Process:x_pos"
    std::string pv;        // 展开后的 PV 名
    std::string type;      // ai / bi / bo
    std::string egu;
    int prec = 3;
    chid chan = nullptr;
    bool connected = false;
    std::string lastValue;   // 变化检测
    bool hasValue = false;
    size_t nelm = 1;      // waveform 元素数
};

struct Group {
    std::string name;
    double rateHz = 10;
    std::deque<PvEntry> vars;   // deque：指针稳定（静态 PV / 配置 PV 存指针）
    int periodMs = 1000;
    bool isWave = false;
    bool isCfg = false;          // 配置 PV 组：由 writeCfgReadback 写，不走 status 轮询
    size_t waveNelm = 4096;
    std::vector<int> waveChannels;
};

// ─── 控制通道（PyDM → 桥 → IPC）──────────────────────────────
// 输入 PV 由桥订阅。输入事件先进队列，主循环统一处理：一是不在 CA 回调
// 线程里做阻塞 IPC，二是保证与状态轮询共享同一个 IPCClient（该 client
// 不是线程安全的）。task 028 起控制面只剩现场用法：STARTACQ / HANDSHAKE
// （自创 CTRL:* 命令面已随 028 删除）。
enum CtrlKind { CK_STARTACQ = 4, CK_HANDSHAKE = 5 };

struct CtrlIn {
    size_t pvIdx = 0;       // 在 g_ctrlAll 里的下标
    CtrlKind kind = CK_STARTACQ;
    bool seenInitial = false;
    evid sub = nullptr;
};

static std::deque<PvEntry> g_ctrlAll;                      // 控制 PV（地址稳定）
static std::vector<CtrlIn> g_ctrlIns;                      // 输入
static std::map<std::string, size_t> g_ctrlInIdx;          // pv 名 → 下标
static std::mutex g_ctrlMux;
static std::deque<std::pair<std::string, std::string>> g_ctrlQueue;  // (pv, 值)
static std::string g_extInfoPv;   // task 027.2: ${P}EXTINFO（main 里展开）

// ─── 值解析 ─────────────────────────────────────────────────

// 从 Status 响应里取 "Process:ch1_frames" 这类键
static std::string lookup(const json& j, const std::string& key) {
    // 直接字段
    if (j.contains(key)) {
        const auto& v = j[key];
        return v.is_string() ? v.get<std::string>() : v.dump();
    }
    // chN_feat_xxx 形式（特征表）
    return "";
}

static bool lookupVar(const json& status, const std::string& from,
                      std::string& out) {
    // from = "Process:x_pos" → 去掉模块前缀
    std::string key = from;
    auto colon = from.find(':');
    if (colon != std::string::npos) key = from.substr(colon + 1);

    // 优先带模块命名空间的键（DAQ:ch1_frames / Process:ch1_frames / Storage:...）
    if (status.contains(from)) {
        const auto& v = status[from];
        out = v.is_string() ? v.get<std::string>() : v.dump();
        return true;
    }
    if (status.contains(key)) {
        const auto& v = status[key];
        out = v.is_string() ? v.get<std::string>() : v.dump();
        return true;
    }
    // 特征表: Process:ch1_min → Status 里的 ch1_feat_min
    if (colon != std::string::npos) {
        std::string mod = from.substr(0, colon);
        if (mod == "Process") {
            // chN_min → chN_feat_min
            static const char* feats[] = {"min", "max", "sum_l", "sum_h",
                                          "vpp", "trig_id", "bunch_id",
                                          "x", "y", "i"};
            for (const char* f : feats) {
                std::string suffix = std::string("_") + f;
                if (key.size() > suffix.size() &&
                    key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    std::string chpart = key.substr(0, key.size() - suffix.size());
                    std::string fk = chpart + "_feat_" + f;
                    // 合并表带模块命名空间：优先 Process:chN_feat_x
                    std::string nsk = mod + ":" + fk;
                    if (status.contains(nsk)) {
                        const auto& v = status[nsk];
                        out = v.is_string() ? v.get<std::string>() : v.dump();
                        return true;
                    }
                    if (status.contains(fk)) {
                        const auto& v = status[fk];
                        out = v.is_string() ? v.get<std::string>() : v.dump();
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// ─── CA ─────────────────────────────────────────────────────

static void connectCb(struct connection_handler_args args) {
    auto* e = static_cast<PvEntry*>(ca_puser(args.chid));
    if (!e) return;
    e->connected = (args.op == CA_OP_CONN_UP);
    if (e->connected)
        std::cout << "[epics] connected: " << e->pv << "\n";
}

static bool caInit(std::deque<Group>& groups) {
    if (ca_context_create(ca_enable_preemptive_callback) != ECA_NORMAL) {
        std::cerr << "[epics] ca_context_create failed\n";
        return false;
    }
    int total = 0, ok = 0;
    for (auto& g : groups)
        for (auto& e : g.vars) {
            total++;
            int ret = ca_create_channel(e.pv.c_str(), connectCb, &e, 20, &e.chan);
            if (ret != ECA_NORMAL) {
                std::cerr << "[epics] create_channel failed: " << e.pv
                          << " (" << ca_message(ret) << ")\n";
                continue;
            }
            ok++;
        }
    // 控制通道（PyDM → 桥 / 桥 → PyDM）也走同一套连接等待
    for (auto& e : g_ctrlAll) {
        total++;
        int ret = ca_create_channel(e.pv.c_str(), connectCb, &e, 20, &e.chan);
        if (ret != ECA_NORMAL) {
            std::cerr << "[epics] create_channel failed: " << e.pv
                      << " (" << ca_message(ret) << ")\n";
            continue;
        }
        ok++;
    }
    ca_flush_io();

    // 等待连接（最长 10s）
    for (int i = 0; i < 100; i++) {
        int conn = 0;
        for (auto& g : groups)
            for (auto& e : g.vars)
                if (e.chan && ca_state(e.chan) == cs_conn) conn++;
        for (auto& e : g_ctrlAll)
            if (e.chan && ca_state(e.chan) == cs_conn) conn++;
        if (conn >= ok) break;
        ca_pend_event(0.1);
    }

    int conn = 0;
    for (auto& g : groups)
        for (auto& e : g.vars)
            if (e.chan && ca_state(e.chan) == cs_conn) {
                conn++;
                e.connected = true;
            }
    for (auto& e : g_ctrlAll)
        if (e.chan && ca_state(e.chan) == cs_conn) {
            conn++;
            e.connected = true;
        }
    std::cout << "[epics] channels connected " << conn << "/" << total << "\n";
    return conn > 0;
}

static void caShutdown(std::deque<Group>& groups) {
    for (auto& g : groups)
        for (auto& e : g.vars)
            if (e.chan) ca_clear_channel(e.chan);
    for (auto& e : g_ctrlAll)
        if (e.chan) ca_clear_channel(e.chan);
    ca_context_destroy();
}

// 常驻 channel 直接 put，不阻塞等待
static bool caPut(PvEntry& e, const std::string& value) {
    if (!e.chan || ca_state(e.chan) != cs_conn) return false;
    int ret = ECA_NORMAL;
    if (e.type == "string") {
        // stringin/stringout：CA 的 DBR_STRING 是定长字符数组（EPICS 默认 40 字节）
        std::string v = value.substr(0, 39);
        ret = ca_array_put(DBR_STRING, 1, e.chan, (void*)v.c_str());
    } else if (e.type == "bi" || e.type == "bo") {
        dbr_short_t v = (value == "1" || value == "true") ? 1 : 0;
        ret = ca_array_put(DBR_SHORT, 1, e.chan, &v);
    } else if (e.type == "longout") {
        dbr_long_t v = 0;
        try { v = (dbr_long_t)std::stol(value); } catch (...) { return false; }
        ret = ca_array_put(DBR_LONG, 1, e.chan, &v);
    } else if (e.type == "long") {
        // legacy 静态 PV（CARDCOUNT / CARDx / DOWNSAMPLE，LONG record）
        dbr_long_t v = 0;
        try { v = (dbr_long_t)std::stol(value); } catch (...) { return false; }
        ret = ca_array_put(DBR_LONG, 1, e.chan, &v);
    } else if (e.type == "uint64") {
        // legacy CARDxCHANNELyBUNCHID（UINT64 record）：本 EPICS 树的 libca
        // 没有 DBR_UINT64 类型，改用 double 写（bunch_id ≤ 2^48 < 2^53，无损），
        // record 侧完成 double→UINT64 转换
        double v = 0;
        try { v = (double)std::stoull(value); } catch (...) { return false; }
        ret = ca_array_put(DBR_DOUBLE, 1, e.chan, &v);
    } else if (e.type == "uchar") {
        // legacy HANDSHAKE（UCHAR record）
        dbr_char_t v = (value == "1" || value == "true") ? 1 : 0;
        ret = ca_array_put(DBR_CHAR, 1, e.chan, &v);
    } else {
        double v = 0;
        try {
            v = std::stod(value);
        } catch (...) {
            return false;
        }
        ret = ca_array_put(DBR_DOUBLE, 1, e.chan, &v);
    }
    ca_flush_io();
    return ret == ECA_NORMAL;
}

// 厂商用 caget 子进程（-t 3）；这里直接用 libca：临时开 channel、等连接、
// 读一次、关 channel。PV 不存在时等满 3s 超时（同厂商 3s 预算）。
static bool caGetOnce(const std::string& pv, void* buf, int dbrType,
                      int connectTimeoutMs = 3000, int readTimeoutS = 3) {
    chid chan = nullptr;
    if (ca_create_channel(pv.c_str(), nullptr, nullptr,
                          CA_PRIORITY_OPI, &chan) != ECA_NORMAL || !chan)
        return false;
    bool ok = false;
    int steps = connectTimeoutMs / 10;
    for (int i = 0; i < steps && ca_state(chan) != cs_conn; i++)
        ca_pend_event(0.01);
    if (ca_state(chan) == cs_conn) {
        int st = ca_array_get(dbrType, 1u, chan, buf);
        if (st == ECA_NORMAL) st = ca_pend_io(readTimeoutS);
        ok = (st == ECA_NORMAL);
    }
    ca_clear_channel(chan);
    return ok;
}

// ─── task 027.2：外部 run 参数读取（仅在 app_config.extModeEnable=true 时启用）───
// 保底：任一外部 PV 读不到/超时/值非法 → 回退 FEL 并告警（不建兜底目录，不弹框）
static bool fetchExtRunParams(std::string& outSetCmd) {
    dbr_long_t v = 0;
    long extInfo = 0;
    if (!g_extInfoPv.empty() && caGetOnce(g_extInfoPv, &v, DBR_LONG, 1000, 1))
        extInfo = (long)v;
    if (extInfo == 0) return false;

    auto t0 = std::chrono::steady_clock::now();
    auto budgetLeft = [&]() {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        return ms < 2000;
    };
    auto giveUp = [](const char* what) {
        std::cerr << "[epics] 外部参数 " << what
                  << " 读取失败/超时，本次回退 FEL 存盘（不写实验站目录）\n";
        return false;
    };

    int runMode = 0;
    dbr_string_t sbuf = {0};
    if (!budgetLeft()) return giveUp("BE-FEL2-DAA:RUNMODE");
    if (!caGetOnce("BE-FEL2-DAA:RUNMODE", sbuf, DBR_STRING, 1000, 1))
        return giveUp("BE-FEL2-DAA:RUNMODE");
    {
        std::string m((const char*)sbuf);
        while (!m.empty() && (m.back() == ' ' || m.back() == '\r' || m.back() == '\n'))
            m.pop_back();
        if (m == "AMO_COL")      runMode = 0;
        else if (m == "AMO_MBS") runMode = 1;
        else if (m == "SES_TAP") runMode = 2;
        else if (m == "SES_PEM") runMode = 3;
        else if (m == "SSS")     runMode = 4;
        else return giveUp("RUNMODE 值未识别");
    }
    static const char* beams[] = {"AMO-COL", "AMO-MBS", "SES-TAP", "SES-PEM", "SSS"};
    const char* be = beams[runMode];

    long runId = 0;
    if (!budgetLeft()) return giveUp("RUNID");
    if (!caGetOnce(std::string("BE-FEL2-") + be + ":RUNID", &v, DBR_LONG, 1000, 1))
        return giveUp("RUNID");
    runId = (long)v;
    if (runId < 1 || runId > 99999) return giveUp("RUNID 值越界");

    long propId = 0;
    if (!budgetLeft()) return giveUp("PROPOSALID");
    if (!caGetOnce(std::string("BE-FEL2-") + be + ":PROPOSALID", &v, DBR_LONG, 1000, 1))
        return giveUp("PROPOSALID");
    propId = (long)v;
    if (propId < 1) return giveUp("PROPOSALID 值非法");

    char pbuf[16];
    snprintf(pbuf, sizeof(pbuf), "p%06ld", propId);
    outSetCmd = "SETSTORAGERUN extInfo=" + std::to_string(extInfo) +
        " runMode=" + std::to_string(runMode) +
        " runId=" + std::to_string(runId) +
        " proposalId=" + pbuf;
    return true;
}

// 当前生效配置（pending 优先，runtime 兜底）
static json loadCurrentCfg();

// ─── 控制通道：订阅 / 分发 ─────────────────────────────────

static void ctrlEventCb(struct event_handler_args args) {
    auto* e = static_cast<PvEntry*>(ca_puser(args.chid));
    if (!e) return;
    std::string val;
    if (args.type == DBR_STRING) {
        val = (const char*)args.dbr;
    } else if (args.type == DBR_SHORT) {
        val = std::to_string(*(const dbr_short_t*)args.dbr);
    } else if (args.type == DBR_LONG) {
        val = std::to_string(*(const dbr_long_t*)args.dbr);
    } else if (args.type == DBR_DOUBLE) {
        char b[32];
        snprintf(b, sizeof b, "%g", *(const double*)args.dbr);
        val = b;
    } else if (args.type == DBR_CHAR) {
        // legacy HANDSHAKE（UCHAR record，客户端每 2s 写 0 报存活）
        val = std::to_string((int)*(const dbr_char_t*)args.dbr);
    }
    std::lock_guard<std::mutex> lk(g_ctrlMux);
    g_ctrlQueue.emplace_back(e->pv, val);
}

static void ctrlSubscribe() {
    for (size_t i = 0; i < g_ctrlIns.size(); i++) {
        CtrlIn& in = g_ctrlIns[i];
        PvEntry& e = g_ctrlAll[in.pvIdx];
        if (!e.chan || ca_state(e.chan) != cs_conn) {
            std::cerr << "[epics] control pv not connected: " << e.pv << "\n";
            continue;
        }
        long reqType = (in.kind == CK_STARTACQ)  ? DBR_DOUBLE
                     : (in.kind == CK_HANDSHAKE) ? DBR_CHAR
                                                 : DBR_SHORT;
        int ret = ca_create_subscription(reqType, 1, e.chan, DBE_VALUE,
                                         ctrlEventCb, nullptr, &in.sub);
        if (ret != ECA_NORMAL)
            std::cerr << "[epics] subscribe failed: " << e.pv
                      << " (" << ca_message(ret) << ")\n";
    }
    ca_flush_io();
}

// 处理队列里的控制事件。不能在 CA 回调线程里发 IPC（会阻塞网络回调），
// 所以统一在主循环做。
static int ctrlDrain(IPCClient& ipc) {
    std::deque<std::pair<std::string, std::string>> batch;
    {
        std::lock_guard<std::mutex> lk(g_ctrlMux);
        batch.swap(g_ctrlQueue);
    }
    int n = 0;
    for (auto& ev : batch) {
        const std::string& pv = ev.first;
        const std::string& val = ev.second;
        auto it = g_ctrlInIdx.find(pv);
        if (it == g_ctrlInIdx.end()) continue;
        CtrlIn& in = g_ctrlIns[it->second];
        PvEntry& e = g_ctrlAll[in.pvIdx];

        // 订阅会立刻投递一次初值：初值不是用户操作，全部跳过
        if (!in.seenInitial) {
            in.seenInitial = true;
            continue;
        }

        std::string cmd;
        if (in.kind == CK_STARTACQ) {
            // legacy：写 "1"=启动 / "0"=停止（DOUBLE record，初值事件已被跳过）
            if (val == "1") {
                // task 027.2：START 前一次性取外部 run 参数（同厂商）；
                // EXTINFO≠0 才发 SETSTORAGERUN，后端据此走实验站命名
                // 存盘模式总开关 app_config.extModeEnable：
                // 默认关（固定 FEL + 本地路径，不碰外部 PV）；打开才读 EXTINFO/外部 PV
                {
                    json cur = loadCurrentCfg();
                    bool extOn = false;
                    try {
                        auto ac = cur.find("app_config");
                        if (ac != cur.end() && ac->is_object())
                            extOn = ac->value("extModeEnable", false);
                    } catch (...) {}
                    if (extOn) {
                        std::string setCmd;
                        if (fetchExtRunParams(setCmd)) {
                            std::cout << "[epics] " << setCmd << "\n";
                            ipc.send(setCmd);
                        }
                    }
                }
                cmd = "START";
            } else if (val == "0") cmd = "STOP";
            else continue;
            // 不复位：record 值表达客户端的显式状态
        } else {  // CK_HANDSHAKE
            // 客户端存活写：只记 0 的时间戳，不发 IPC（桥自己 @1Hz 复位 1）
            if (val == "0") {
                std::time_t tt = std::time(nullptr);
                char ts[32];
                std::tm tmv{};
                localtime_r(&tt, &tmv);
                std::strftime(ts, sizeof ts, "%F %T", &tmv);
                std::cout << "[epics] HANDSHAKE: client alive @ " << ts
                          << std::endl;
            }
            continue;
        }

        std::string resp = ipc.send(cmd);
        std::cout << "[epics] ctrl " << pv << " -> " << cmd
                  << " : " << resp << std::endl;
        n++;
    }
    return n;
}

// ─── Base64 / waveform ─────────────────────────────────────────

static int b64v(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static std::vector<unsigned char> b64decode(const std::string& in) {
    // 标准实现：valb 是当前累积的“多余位数”，取值 0..5 或初始 -8。
    // 注意必须用 (val >> bits)，写成 (bits - 8) 在 bits=4 时是移位 -4（UB），
    // 会把解出来的字节序列整体错位。
    std::vector<unsigned char> out;
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        int d = b64v(c);
        if (d < 0) continue;
        val = (val << 6) + d;
        bits += 6;
        if (bits >= 0) {
            out.push_back((unsigned char)((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

// 推送一条波形到 waveform record（ULONG 元素）。
// data 是 little-endian uint16 序列。
//
// 只写实际长度 n（不是写满 nelm）：CA 写数组时 element count 就是 NORD，
// 若写满 nelm，NORD 恒为 4096，PyDM 横坐标就被拉到 0..4095，而真实采样
// 只有前 TrigLength 点，曲线会挤在最左边一小条。NELM（记录容量）仍由 .db
// 固定，不受影响。
static bool caPutWave(PvEntry& e, const std::vector<unsigned char>& raw) {
    if (!e.chan || ca_state(e.chan) != cs_conn) return false;
    size_t n = raw.size() / sizeof(uint16_t);
    if (n > e.nelm) n = e.nelm;
    if (n == 0) return true;             // 没有数据就别把 NORD 打成 0

    static std::vector<uint32_t> buf;
    buf.assign(n, 0);
    for (size_t i = 0; i < n; i++) {
        const unsigned char* p = &raw[i * 2];
        buf[i] = (uint32_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
    }
    int ret = ca_array_put(DBR_LONG, n, e.chan, buf.data());
    ca_flush_io();
    if (std::getenv("MSM_EPICS_DEBUG"))
        std::cerr << "[epics] put-wave " << e.pv << " n=" << n << "\n";
    return ret == ECA_NORMAL;
}

// ─── legacy 兼容层（task 025）：ZkcxClient ────────────────────
//
// 外部客户端 PV 面：${P}CARDx... / CARDCOUNT / CARD1-4 / STARTACQ / HANDSHAKE。
// 波形 PV 推"重构原始帧"：64B 头 + 采样（大端）+ 64B 尾。客户端只读头的
// 3 段 ADC 参数（[38:41]/[42:45]/[46:49] = U32@37/41/45 的低 3 字节）与
// 采样点（2B/点，大端）——这两处必须与真实固件帧严格一致；头的其余字段
// 客户端不读，拿不到的填 0。
// 头里 scale/offset/range 三个值优先用 Process 从真实帧头解析出的
// chN_feat_wave_scale/offset/range（硬件侧真值），拿不到再落 app 配置。

struct LegacyChCfg {
    int chan = 1;             // 卡内通道号 1..4
    int slot = 0;             // 板卡 slot（config）
    int sampleRateMHz = 1000; // 有效采样率（MHz）
    long downsampleNsPt = 1;  // ns/点（客户端画 x 轴）
    int scale = 1 << 20;      // PreGain（U32，= K×2^20）
    int offset = 32768;       // 原始码偏移（16 位中点，实测自真实卡帧头）
    int range = 1000;         // 电压满量程（mV）
};

static std::map<int, LegacyChCfg> g_legacyCh;            // N=1..16，N=(x-1)*4+y
static std::map<int, std::string> g_legacyCardModel;     // legacy 卡号 → CardType
static std::vector<std::pair<PvEntry*, std::string>> g_legacyStatic;  // 启动后写一次
static PvEntry* g_handshake = nullptr;                   // HANDSHAKE（桥 @1Hz 复位 1）
static std::vector<PvEntry*> g_cardRun;                   // CARDRUN1-4（卡运行状态，变化时写 1/0）

// config 里数值全存成字符串（"512"、"1.00"），统一按数字读
static double jnum(const json& j, const std::string& key, double def) {
    auto it = j.find(key);
    if (it == j.end()) return def;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) {
        try { return std::stod(it->get<std::string>()); } catch (...) { return def; }
    }
    return def;
}

static void loadLegacyCfg(const std::string& path) {
    json j;
    try {
        std::ifstream f(path);
        if (!f.is_open()) {
            std::cerr << "[epics] app config not found: " << path
                      << " (legacy 用默认值)\n";
            return;
        }
        f >> j;
    } catch (const std::exception& e) {
        std::cerr << "[epics] app config parse error: " << e.what() << "\n";
        return;
    }
    auto dp = j.find("DaqParameter");
    if (dp == j.end() || !dp->is_object()) return;
    auto cc = dp->find("Cards");
    if (cc == dp->end() || !cc->is_object()) return;
    int cardNo = 0;
    for (auto& [cname, card] : cc->items()) {
        auto chj = card.find("Channels");
        if (chj == card.end() || !chj->is_object()) continue;  // 3010 等非波形卡不计
        cardNo++;
        double ct = jnum(card, "CardType", 0);
        g_legacyCardModel[cardNo] = (ct == 0) ? "0" : std::to_string((long long)ct);
        int slot = (int)jnum(card, "Slot", 0);
        for (auto& [hname, ch] : chj->items()) {
            int y = (int)jnum(ch, "channel", 0);
            if (y < 1) continue;
            int n = (cardNo - 1) * 4 + y;
            LegacyChCfg c;
            c.chan = y;
            c.slot = (int)jnum(ch, "slot", slot);
            // DownSample "1GSa/s" → 1000MHz / 1ns每点；"100MSa/s" → 10ns每点
            std::string ds;
            auto dit = ch.find("DownSample");
            if (dit != ch.end() && dit->is_string()) ds = dit->get<std::string>();
            double hz = 1e9;
            if (!ds.empty()) {
                try {
                    double m = std::stod(ds);
                    hz = (ds.find("M") != std::string::npos) ? m * 1e6 : m * 1e9;
                } catch (...) {}
            }
            if (hz > 0) {
                c.sampleRateMHz = (int)(hz / 1e6);
                c.downsampleNsPt = (long)(1e9 / hz + 0.5);
                if (c.downsampleNsPt < 1) c.downsampleNsPt = 1;
            }
            c.scale = (int)llround(jnum(ch, "K", 1.0) * 1048576.0);
            c.range = (int)llround(jnum(ch, "VoltageRange", 1000.0));
            // offset 恒 32768（中点）：config 的 VoltageOffset 是用户电压，不是原始码偏移
            g_legacyCh[n] = c;
        }
    }
}

static void putU16BE(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static void putU32BE(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static void putU48BE(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 6; i++) p[i] = (uint8_t)(v >> (8 * (5 - i)));
}
static void putDBLBE(uint8_t* p, double d) {
    uint64_t u;
    std::memcpy(&u, &d, sizeof u);
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(u >> (8 * (7 - i)));
}
static uint16_t satU16(double d) {
    if (d <= 0) return 0;
    if (d >= 65535) return 65535;
    return (uint16_t)(d + 0.5);
}
static uint32_t satU32(double d) {
    if (d <= 0) return 0;
    if (d >= 4294967295.0) return 4294967295u;
    return (uint32_t)(d + 0.5);
}

// 字节串波形（legacy 原始帧，UCHAR record）：NORD = 实际帧长
static bool caPutRaw(PvEntry& e, const std::vector<unsigned char>& bytes) {
    if (!e.chan || ca_state(e.chan) != cs_conn) return false;
    size_t n = bytes.size();
    if (n > e.nelm) n = e.nelm;
    if (n == 0) return true;
    int ret = ca_array_put(DBR_CHAR, n, e.chan, (void*)bytes.data());
    ca_flush_io();
    return ret == ECA_NORMAL;
}

// 向 legacy 波形 PV 推一帧"重构原始帧"。e.from = "Process:wave_chN"，
// 变化检测按采样 b64。trailer 的 Min/Max/Sum/Vpp 客户端不读，填标定值截断。
static void pushLegacyFrame(PvEntry& e, const json& status) {
    std::string chPart = e.from.substr(e.from.rfind("ch") + 2);
    int n = 0;
    try { n = std::stoi(chPart); } catch (...) { return; }

    // 采样点（必需）：chN_feat_wave_raw（base64，内存里是小端 uint16）
    std::string key = "ch" + chPart + "_feat_wave_raw";
    auto it = status.find("Process:" + key);
    if (it == status.end()) it = status.find(key);
    if (it == status.end() || !it->is_string()) return;
    const std::string& b64 = it->get_ref<const std::string&>();
    if (b64.empty() || (e.hasValue && b64 == e.lastValue)) return;

    auto feat = [&](const std::string& f, double def) -> double {
        std::string v;
        if (lookupVar(status, "Process:ch" + chPart + "_" + f, v)) {
            try { return std::stod(v); } catch (...) { return def; }
        }
        return def;
    };
    auto hdr3 = [&](const std::string& f, int def) -> int {
        std::string v;
        if (lookupVar(status, "Process:ch" + chPart + "_feat_wave_" + f, v)) {
            try { return (int)std::stod(v); } catch (...) { return def; }
        }
        return def;
    };

    const LegacyChCfg* lc = nullptr;
    auto lcIt = g_legacyCh.find(n);
    if (lcIt != g_legacyCh.end()) lc = &lcIt->second;

    auto raw = b64decode(b64);
    size_t nsamp = raw.size() / 2;
    if (nsamp == 0) return;

    static std::vector<uint8_t> frame;   // 复用缓冲（主循环单线程）
    const size_t H = 64, T = 64;
    frame.assign(H + nsamp * 2 + T, 0);
    uint8_t* hdr = frame.data();
    hdr[0] = 0xEB; hdr[1] = 0x91;
    putU32BE(hdr + 2, (uint32_t)frame.size());
    hdr[6] = 0;                                        // 包类型
    putU32BE(hdr + 7, 0x10730000);                     // 板卡类型
    putU16BE(hdr + 11, (uint16_t)(lc ? lc->sampleRateMHz : 1000));
    hdr[13] = 16;                                      // 分辨率
    putU16BE(hdr + 14, (uint16_t)((lc ? lc->chan : 1) - 1));  // 卡内通道号（0 起）
    hdr[16] = (uint8_t)(lc ? lc->slot : 0);
    putU32BE(hdr + 17, (uint32_t)feat("trig_id", 0));
    // 21-36：时间戳/开窗，客户端不读，填 0
    putU32BE(hdr + 37, (uint32_t)hdr3("scale", lc ? lc->scale : (1 << 20)));
    putU32BE(hdr + 41, (uint32_t)hdr3("offset", lc ? lc->offset : 32768));
    putU32BE(hdr + 45, (uint32_t)hdr3("range", lc ? lc->range : 1000));
    hdr[49] = 16;   // 位宽
    hdr[50] = 0;    // 解码模式：大端
    hdr[51] = 0;    // 触发位置
    hdr[52] = 1;    // 固件版本

    // 采样：内存小端 → 线上大端（客户端按 (b1<<8)|b2 解析）
    uint8_t* s = hdr + H;
    for (size_t i = 0; i < nsamp; i++) {
        s[i * 2]     = raw[i * 2 + 1];
        s[i * 2 + 1] = raw[i * 2];
    }

    uint8_t* tr = frame.data() + H + nsamp * 2;
    tr[0] = 0xEB; tr[1] = 0x92;
    putU48BE(tr + 2, (uint64_t)feat("bunch_id", 0));
    putU16BE(tr + 8,  satU16(feat("min", 0)));
    putU16BE(tr + 10, satU16(feat("max", 0)));
    putU32BE(tr + 12, satU32(feat("sum_l", 0)));
    putU32BE(tr + 16, satU32(feat("sum_h", 0)));
    putU16BE(tr + 20, satU16(feat("vpp", 0)));
    if (n == 1) {   // X/Y/I 仅通道 1
        std::string v;
        if (lookupVar(status, "Process:x_pos", v))
            { try { putDBLBE(tr + 24, std::stod(v)); } catch (...) {} }
        if (lookupVar(status, "Process:y_pos", v))
            { try { putDBLBE(tr + 32, std::stod(v)); } catch (...) {} }
        if (lookupVar(status, "Process:intensity", v))
            { try { putDBLBE(tr + 40, std::stod(v)); } catch (...) {} }
    }

    if (!caPutRaw(e, frame)) return;
    e.lastValue = b64;
    e.hasValue = true;
    if (std::getenv("MSM_EPICS_DEBUG"))
        std::cerr << "[epics] put-legacy-frame " << e.pv << " n=" << frame.size() << "\n";
}

// ─── 配置 PV 面（task 028）：逐通道配置 readback + CARDCONFIG 协议 ───
//
// 现场 py_client 用法（zkcxConfig.py）：
//   readback：CARD{x}CHANNEL{y}{KEY}（数字按整型读；SAVEPATH/FILENAME 按字符串读）
//   下发：拼 "CARDINDEX:n;CHANNEL:ch;KEY:v;..." 写 CARDCONFIG → 脉冲
//         CARDCONFIGCHANGE=1 → 轮询等回 0（IOC 应用后复位，5s 超时）
// 本桥 = 现场"IOC"这一侧：解析 CARDCONFIG → 写 pending 配置（msm_cli_config，
// 与 WebUI 同一存储、同一校验）→ 回写 readback → 复位 CHANGE=0。
// 配置下次 Start 生效（后端 start 链每次重载 pending→runtime）。
// 逐通道 PV 直写（OPI 直写）也认：轮询比对上次已知值，变了就应用。

struct CfgKeyDef {
    std::string key;        // PV 后缀（TRIGLENGTH）
    std::string field;      // 配置 JSON 键（TrigLength / dataSavePath）
    bool isApp = false;     // app_config 字段（全局存储四项 + trigDelayTimeFix）
    bool isStr = false;     // CHAR 字符串 PV（SAVEPATH / FILENAME）
    bool isBool = false;    // 布尔字段（runEnable：PV 0/1 ↔ 配置 true/false）
    std::string ftvl;       // LONG / DOUBLE（写 readback 用）
    std::map<std::string, std::string> enumToStr;
    std::map<std::string, std::string> strToEnum;
};

struct CfgPv {
    int card = 0, ch = 0;
    const CfgKeyDef* def = nullptr;
    PvEntry* e = nullptr;           // 指向 gCfg.vars 里对应的 PvEntry（deque 稳定）
    bool hasLast = false;
    std::string lastVal;            // 上次已知的 PV 字符串值
};

static std::vector<CfgKeyDef> g_cfgKeys;
static std::vector<CfgPv> g_cfgPvs;             // 全部配置 PV（16 通道 × 35 键）
static PvEntry* g_cardConfigPv = nullptr;       // CARDCONFIG（CHAR 数组，指向 gCfg.vars 元素）
static PvEntry* g_cardConfigChangePv = nullptr; // CARDCONFIGCHANGE（LONG）
static std::string g_pendingCfgPath;
static std::string g_runtimeCfgPath;
static std::string g_cfgCliPath;

// 当前生效配置 JSON（pending 优先，否则 runtime）
static json loadCurrentCfg() {
    for (const auto& p : {g_pendingCfgPath, g_runtimeCfgPath}) {
        if (p.empty()) continue;
        std::ifstream f(p);
        if (!f.is_open()) continue;
        try {
            json j;
            f >> j;
            if (j.is_object()) return j;
        } catch (...) {
            continue;
        }
    }
    return json::object();
}

static const json* findCardJson(const json& cfg, int cardIndex) {
    auto dp = cfg.find("DaqParameter");
    if (dp == cfg.end() || !dp->is_object()) return nullptr;
    auto cards = dp->find("Cards");
    if (cards == dp->end() || !cards->is_object()) return nullptr;
    for (auto& [cname, card] : cards->items()) {
        if (card.contains("CardIndex") && card["CardIndex"].is_number_integer() &&
            card["CardIndex"].get<int>() == cardIndex)
            return &card;
    }
    return nullptr;
}

static const json* findChJson(const json& cfg, int cardIndex, int ch) {
    const json* card = findCardJson(cfg, cardIndex);
    if (!card) return nullptr;
    auto chs = card->find("Channels");
    if (chs == card->end() || !chs->is_object()) return nullptr;
    for (auto& [name, chj] : chs->items()) {
        if (chj.contains("channel") && chj["channel"].is_number_integer() &&
            chj["channel"].get<int>() == ch)
            return &chj;
    }
    return nullptr;
}

// 配置 JSON 值 → 字符串（数字/布尔/字符串统一成串）
static std::string jsonValToStr(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_float()) {
        double d = v.get<double>();
        char b[64];
        if (d == (double)(long long)d) snprintf(b, sizeof b, "%lld", (long long)d);
        else snprintf(b, sizeof b, "%.10g", d);
        return b;
    }
    return "";
}

// 配置串 → PV 值字符串（enum 反查 int；数值：int 字段取整、str 原样）
static std::string cfgToPvStr(const CfgKeyDef& d, const std::string& cfgVal) {
    if (d.isStr) return cfgVal;
    if (!d.strToEnum.empty()) {
        auto it = d.strToEnum.find(cfgVal);
        if (it != d.strToEnum.end()) return it->second;
    }
    if (d.ftvl == "LONG" || d.ftvl.empty()) {
        if (cfgVal == "true") return "1";
        if (cfgVal == "false") return "0";
        char* end = nullptr;
        double dv = std::strtod(cfgVal.c_str(), &end);
        if (end && *end == '\0' && !cfgVal.empty())
            return std::to_string((long long)std::llround(dv));
        return cfgVal;
    }
    return cfgVal;
}

// PV 值字符串 → 配置串（enum 正查；数值原样）
static std::string pvToCfgStr(const CfgKeyDef& d, const std::string& pvVal) {
    if (d.isStr) return pvVal;
    if (d.isBool) return (pvVal == "1" || pvVal == "true") ? "true" : "false";
    if (!d.enumToStr.empty()) {
        auto it = d.enumToStr.find(pvVal);
        if (it != d.enumToStr.end()) return it->second;
        return pvVal;
    }
    return pvVal;
}

// 读取配置 JSON 中某 (card, ch, key) 的当前配置串（app 字段 = 全局）
static bool readCfgStr(const json& cfg, const CfgKeyDef& d, int card, int ch,
                       std::string& out) {
    if (d.isApp) {
        auto ac = cfg.find("app_config");
        if (ac == cfg.end() || !ac->is_object()) return false;
        auto it = ac->find(d.field);
        if (it == ac->end()) return false;
        out = jsonValToStr(*it);
        return true;
    }
    const json* chj = findChJson(cfg, card, ch);
    if (!chj) return false;
    auto it = chj->find(d.field);
    if (it == chj->end()) { out = "0"; return true; }   // 缺省（如积分窗口）= 0，同 SDK 默认
    out = jsonValToStr(*it);
    return true;
}

// 写 readback PV：把当前配置 (cfg) 的每个键对应 PV 值写进去（变化才写）
static void writeCfgReadback(const json& cfg, bool force) {
    for (auto& cp : g_cfgPvs) {
        const CfgKeyDef& d = *cp.def;
        std::string cfgVal;
        if (!readCfgStr(cfg, d, cp.card, cp.ch, cfgVal)) continue;
        std::string pvVal = cfgToPvStr(d, cfgVal);
        if (!force && cp.hasLast && cp.lastVal == pvVal) continue;
        bool ok = false;
        if (d.isStr) ok = caPutRaw(*cp.e, std::vector<unsigned char>(pvVal.begin(), pvVal.end()));
        else if (d.ftvl == "DOUBLE") ok = caPut(*cp.e, pvVal);
        else ok = caPut(*cp.e, pvVal);
        if (ok) {
            cp.lastVal = pvVal;
            cp.hasLast = true;
        }
    }
}

// 读一个配置 PV 的当前值（直写检测用）。返回 false = 读不到。
static bool readCfgPv(const CfgPv& cp, std::string& out) {
    if (!cp.e || !cp.e->chan || ca_state(cp.e->chan) != cs_conn) return false;
    const CfgKeyDef& d = *cp.def;
    if (d.isStr) {
        dbr_char_t buf[1025];
        memset(buf, 0, sizeof buf);
        if (ca_array_get(DBR_CHAR, 1024u, cp.e->chan, buf) != ECA_NORMAL) return false;
        if (ca_pend_io(1) != ECA_NORMAL) return false;
        size_t n = strnlen((const char*)buf, 1024);
        out.assign((const char*)buf, n);
        return true;
    }
    double v = 0;
    if (ca_array_get(DBR_DOUBLE, 1u, cp.e->chan, &v) != ECA_NORMAL) return false;
    if (ca_pend_io(1) != ECA_NORMAL) return false;
    if (d.ftvl == "LONG") out = std::to_string((long long)std::llround(v));
    else { char b[64]; snprintf(b, sizeof b, "%.10g", v); out = b; }
    return true;
}

static bool applyCfgChanges(int card, int ch,
                            const std::vector<std::pair<const CfgKeyDef*, std::string>>& changes);

// 直写检测（OPI 直写逐通道 PV）：每轮 ca_get 所有配置 PV，与上次已知值
// 比较，变了就应用（pv→配置串 → pending），并刷新 lastVal。
// 注意 readback 写后 lastVal 已同步，因此自己写的回写不会误判。
static void pollCfgDirectWrites() {
    // 配置里没这张卡/通道（如卡数 < 4）→ 该通道 PV 恒 0，不做直写检测
    json cur = loadCurrentCfg();
    // 按 (card, ch) 聚合变更，一轮一次 CLI 调用
    std::map<std::pair<int,int>, std::vector<std::pair<const CfgKeyDef*, std::string>>> batch;
    for (auto& cp : g_cfgPvs) {
        const CfgKeyDef& d = *cp.def;
        std::string curVal;
        if (!readCfgStr(cur, d, cp.card, cp.ch, curVal)) continue;
        std::string v;
        if (!readCfgPv(cp, v)) continue;
        if (cp.hasLast && v == cp.lastVal) continue;
        if (std::getenv("MSM_EPICS_DEBUG"))
            std::cerr << "[epics] direct-write ch" << cp.card << "-" << cp.ch
                      << " " << d.key << ": '" << (cp.hasLast ? cp.lastVal : "<none>")
                      << "' -> '" << v << "'\n";
        cp.lastVal = v;
        cp.hasLast = true;
        batch[{cp.card, cp.ch}].emplace_back(&d, pvToCfgStr(d, v));
    }
    if (batch.empty()) return;
    bool any = false;
    for (auto& [k, changes] : batch) {
        bool ok = applyCfgChanges(k.first, k.second, changes);
        std::cout << "[epics] direct-write apply ch" << k.first << "-" << k.second
                  << " keys=" << changes.size()
                  << (ok ? " ok" : " FAILED") << std::endl;
        any = true;
    }
    if (any) writeCfgReadback(loadCurrentCfg(), false);
}

// 调 msm_cli_config（fork/exec，不经 shell；argv 数组传参）
static bool runCfgCli(const std::vector<std::string>& args, std::string* out = nullptr) {
    int pfd[2];
    if (pipe(pfd) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return false; }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        std::vector<char*> av;
        av.push_back((char*)g_cfgCliPath.c_str());
        for (auto& a : args) av.push_back((char*)a.c_str());
        av.push_back(nullptr);
        execv(g_cfgCliPath.c_str(), av.data());
        _exit(127);
    }
    close(pfd[1]);
    std::string buf;
    char tmp[512];
    ssize_t n;
    while ((n = ::read(pfd[0], tmp, sizeof tmp)) > 0) buf.append(tmp, n);
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (out) *out = buf;
    bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (!ok)
        std::cerr << "[epics] cfg-cli failed: " << buf << "\n";
    return ok;
}

// 应用一组键值（已转成配置串）到 pending：通道键一次 save 调用；app 键一次 save-app。
// 返回 true = CLI 接受（pending 已原子写回）。
static bool applyCfgChanges(int card, int ch,
                            const std::vector<std::pair<const CfgKeyDef*, std::string>>& changes) {
    std::vector<std::string> chArgs, appJsonParts;
    for (auto& [d, cfgVal] : changes) {
        if (d->isApp) {
            // 字符串字段用 JSON 字符串，数字/布尔字段也传对应类型
            json v = cfgVal;
            if (d->field == "startStorage") v = (cfgVal == "1" || cfgVal == "true");
            else if (d->field == "maxSaveSizeMB" || d->field == "trigDelayTimeFix") {
                try { v = std::stoi(cfgVal); } catch (...) {}
            }
            appJsonParts.push_back("\"" + d->field + "\":" + v.dump());
        } else {
            chArgs.push_back("--set");
            chArgs.push_back(d->field + "=" + cfgVal);
        }
    }
    bool ok = true;
    if (!chArgs.empty()) {
        std::vector<std::string> args = {"save", "--config", g_pendingCfgPath,
                                         "--scope", "channel",
                                         "--card", std::to_string(card),
                                         "--channel", std::to_string(ch)};
        args.insert(args.end(), chArgs.begin(), chArgs.end());
        std::string out;
        ok = runCfgCli(args, &out) && ok;
        std::cout << "[epics] cfg apply ch" << card << "-" << ch << ": "
                  << out.substr(0, 120) << std::endl;
    }
    if (!appJsonParts.empty()) {
        std::string js = "{";
        for (size_t i = 0; i < appJsonParts.size(); i++) {
            if (i) js += ",";
            js += appJsonParts[i];
        }
        js += "}";
        std::string out;
        ok = runCfgCli({"save-app", "--config", g_pendingCfgPath, "--json", js}, &out) && ok;
        std::cout << "[epics] cfg apply app: " << out.substr(0, 120) << std::endl;
    }
    return ok;
}

// 读 CHAR 波形 PV（CARDCONFIG）：按 NORD 截 NUL，返回字符串
static bool readCharPv(PvEntry& e, std::string& out) {
    if (!e.chan || ca_state(e.chan) != cs_conn) return false;
    size_t maxLen = e.nelm > 0 ? e.nelm : 10240;
    if (maxLen > 10240) maxLen = 10240;   // 协议上限 10240B
    std::vector<char> buf(maxLen + 1, 0);
    if (ca_array_get(DBR_CHAR, (unsigned long)maxLen, e.chan, buf.data()) != ECA_NORMAL)
        return false;
    if (ca_pend_io(1) != ECA_NORMAL) return false;
    size_t n = strnlen(buf.data(), maxLen);
    out.assign(buf.data(), n);
    return true;
}

// 解析 CARDCONFIG 串：CARDINDEX:n;CHANNEL:ch;KEY:v;...
static bool parseCardConfig(const std::string& s, int& card, int& ch,
                            std::vector<std::pair<std::string, std::string>>& kvs) {
    size_t i = 0, n = s.size();
    while (i < n && (unsigned char)s[i] == 0) i++;
    while (i < n) {
        size_t semi = s.find(';', i);
        std::string tok = (semi == std::string::npos) ? s.substr(i) : s.substr(i, semi - i);
        i = (semi == std::string::npos) ? n : semi + 1;
        // 去掉尾部 NUL/空白（CHAR 数组末尾补零）
        while (!tok.empty() && (tok.back() == '\0' || tok.back() == '\n' || tok.back() == '\r'))
            tok.pop_back();
        if (tok.empty()) continue;
        size_t c = tok.find(':');
        if (c == std::string::npos) continue;
        std::string k = tok.substr(0, c), v = tok.substr(c + 1);
        std::string ku;
        for (char& ch2 : k) ku += (char)std::toupper((unsigned char)ch2);
        if (ku == "CARDINDEX") {
            try { card = std::stoi(v); } catch (...) {}
        } else if (ku == "CHANNEL") {
            try { ch = std::stoi(v); } catch (...) {}
        } else {
            kvs.emplace_back(ku, v);
        }
    }
    return card > 0 && ch > 0;
}

// 应用 CARDCONFIG 串（协议主路径）
static void applyCardConfigString(const std::string& s) {
    int card = 0, ch = 0;
    std::vector<std::pair<std::string, std::string>> kvs;
    if (!parseCardConfig(s, card, ch, kvs)) {
        std::cerr << "[epics] CARDCONFIG parse failed: " << s.substr(0, 80) << "\n";
        return;
    }
    std::vector<std::pair<const CfgKeyDef*, std::string>> changes;
    for (auto& [ku, v] : kvs) {
        const CfgKeyDef* found = nullptr;
        for (auto& d : g_cfgKeys)
            if (d.key == ku) { found = &d; break; }
        if (!found) {
            std::cerr << "[epics] CARDCONFIG unknown key: " << ku << "\n";
            continue;
        }
        changes.emplace_back(found, pvToCfgStr(*found, v));
    }
    if (changes.empty()) return;
    bool ok = applyCfgChanges(card, ch, changes);
    std::cout << "[epics] CARDCONFIG card=" << card << " ch=" << ch
              << " keys=" << changes.size() << (ok ? " applied" : " FAILED") << std::endl;
    writeCfgReadback(loadCurrentCfg(), true);
}

// ─── main ───────────────────────────────────────────────────

int main(int argc, char** argv) {
    std::string mapPath = "config/pv_map.json";
    std::string prefixCfg = "config/pre.cfg";
    std::string appCfgPath = "config/app_initial_config.json";
    std::string ipcPath;
    g_pendingCfgPath = "config/app_pending_config.json";
    g_runtimeCfgPath = "config/app_runtime_config.json";
    g_cfgCliPath = "main_cli/build/msm_cli_config";

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--map" && i + 1 < argc) mapPath = argv[++i];
        else if (a == "--prefix-cfg" && i + 1 < argc) prefixCfg = argv[++i];
        else if (a == "--app-config" && i + 1 < argc) appCfgPath = argv[++i];
        else if (a == "--pending-config" && i + 1 < argc) g_pendingCfgPath = argv[++i];
        else if (a == "--runtime-config" && i + 1 < argc) g_runtimeCfgPath = argv[++i];
        else if (a == "--cfg-cli" && i + 1 < argc) g_cfgCliPath = argv[++i];
        else if (a == "--ipc" && i + 1 < argc) ipcPath = argv[++i];
        else if (a == "-h" || a == "--help") {
            std::cout << "usage: msm_epics [--map FILE] [--prefix-cfg FILE]"
                         " [--app-config FILE] [--pending-config FILE]"
                         " [--runtime-config FILE] [--cfg-cli PATH] [--ipc PATH]\n";
            return 0;
        }
    }

    signal(SIGINT, [](int) { g_stop = true; });
    signal(SIGTERM, [](int) { g_stop = true; });
    signal(SIGPIPE, SIG_IGN);

    // 前缀优先级：环境变量 > pre.cfg
    auto env = loadPrefixCfg(prefixCfg);
    if (const char* p = getenv("MSM_P")) env["P"] = p;
    if (const char* i = getenv("MSM_I")) env["I"] = i;

    json cfg;
    try {
        std::ifstream f(mapPath);
        if (!f.is_open()) {
            std::cerr << "[epics] cannot open " << mapPath << "\n";
            return 1;
        }
        f >> cfg;
    } catch (const std::exception& e) {
        std::cerr << "[epics] pv_map parse error: " << e.what() << "\n";
        return 1;
    }

    if (ipcPath.empty()) ipcPath = cfg.value("ipc", "/tmp/msm_daq.sock");
    std::string addrList = cfg.value("ioc", json::object()).value("addr_list", "127.0.0.1:5064");
    setenv("EPICS_CA_ADDR_LIST", addrList.c_str(), 0);
    setenv("EPICS_CA_AUTO_ADDR_LIST", "NO", 0);

    // ─── site 段：现场 PV 面（GMD∪PD 全集）───────────────
    // pv_map.site 描述 PV 名，桥里给每个 PV 挂源（status 变量或静态值）。
    // 分组：card(10Hz)：卡级 OFFSETX/OFFSETY/LIGHT + CARDRUN；
    //       feat(2Hz)：通道级特征值；wave(5Hz)：通道波形（重构原始帧）；
    //       cfg：配置 PV（由 writeCfgReadback 写，不走 status 轮询）
    int siteCards = 4, siteCpc = 4, siteWaveNelm = 1048576;
    {
        auto sj = cfg.value("site", json::object());
        siteCards = sj.value("cards", 4);
        siteCpc = sj.value("channels_per_card", 4);
        siteWaveNelm = (int)sj.value("wave_nelm", 1048576);
        loadLegacyCfg(appCfgPath);
    }
    std::deque<Group> groups;
    auto mkGroup = [&](const std::string& name, double hz) -> Group& {
        Group g;
        g.name = name;
        g.rateHz = hz;
        g.periodMs = (int)(1000.0 / hz);
        if (g.periodMs < 1) g.periodMs = 1;
        groups.push_back(std::move(g));
        return groups.back();
    };
    Group& gCard = mkGroup("card", 10);
    Group& gFeat = mkGroup("feat", 2);
    Group& gWave = mkGroup("wave", 5);
    Group& gCfg  = mkGroup("cfg", 2);
    gCfg.isCfg = true;
    auto addSiteVar = [&](Group& g, const std::string& from,
                          const std::string& pvName, const std::string& type,
                          size_t nelm = 1) {
        PvEntry e;
        e.from = from;
        e.pv = expandPrefix(pvName, env);
        e.type = type;
        e.nelm = nelm;
        g.vars.push_back(std::move(e));
    };
    for (int x = 1; x <= siteCards; x++) {
        // 卡级别名：新版只有全局单值（Ch1 解码），4 卡重复同值
        addSiteVar(gCard, "Process:x_pos",
                   "${P}CARD" + std::to_string(x) + "OFFSETX", "ai");
        addSiteVar(gCard, "Process:y_pos",
                   "${P}CARD" + std::to_string(x) + "OFFSETY", "ai");
        addSiteVar(gCard, "Process:intensity",
                   "${P}CARD" + std::to_string(x) + "LIGHT", "ai");
        for (int y = 1; y <= siteCpc; y++) {
            int n = (x - 1) * siteCpc + y;
            std::string b = "${P}CARD" + std::to_string(x) + "CHANNEL" +
                            std::to_string(y);
            std::string cn = "Process:ch" + std::to_string(n);
            // N>8 时后端无此变量，lookupVar 查不到 → PV 恒 0（轮空）
            addSiteVar(gFeat, cn + "_bunch_id", b + "BUNCHID", "uint64");
            addSiteVar(gFeat, cn + "_max", b + "MAXVALUE", "ai");
            addSiteVar(gFeat, cn + "_min", b + "MINVALUE", "ai");
            addSiteVar(gFeat, cn + "_sum_h", b + "HIGHVALUE", "ai");
            addSiteVar(gFeat, cn + "_sum_l", b + "LOWVALUE", "ai");
            addSiteVar(gFeat, cn + "_vpp", b + "VPP", "ai");
            // GMD 帧特征（task 026 并案），PD 模式源变量恒 0
            addSiteVar(gFeat, cn + "_integration", b + "INTEGRATION", "ai");
            addSiteVar(gFeat, cn + "_abs_integration", b + "ABSOLUTEINTEGRATION", "ai");
            addSiteVar(gWave, "Process:wave_ch" + std::to_string(n), b,
                       "wave_raw", (size_t)siteWaveNelm);
        }
    }
    // 静态 PV（from 为空，正常推送路径跳过；桥启动后写一次）
    auto addLegacyStatic = [&](const std::string& pvName, const std::string& value) {
        PvEntry e;
        e.from = "";
        e.pv = expandPrefix(pvName, env);
        e.type = "long";
        gCard.vars.push_back(e);
        g_legacyStatic.emplace_back(&gCard.vars.back(), value);
    };
    addLegacyStatic("${P}CARDCOUNT", std::to_string(g_legacyCardModel.size()));
    for (int x = 1; x <= siteCards; x++) {
        auto it = g_legacyCardModel.find(x);
        addLegacyStatic("${P}CARD" + std::to_string(x),
                        it != g_legacyCardModel.end() ? it->second : "0");
    }
    for (int x = 1; x <= siteCards; x++)
        for (int y = 1; y <= siteCpc; y++) {
            auto it = g_legacyCh.find((x - 1) * siteCpc + y);
            long nspt = it != g_legacyCh.end() ? it->second.downsampleNsPt : 1;
            addLegacyStatic("${P}CARD" + std::to_string(x) + "CHANNEL" +
                                 std::to_string(y) + "DOWNSAMPLE",
                            std::to_string(nspt));
        }
    // CARDRUN1-4：卡运行状态（旧客户端 binary indicator）。本栈 start/stop 为
    // 全局 → 各卡同值；桥跟踪 DAQ:running，变化时写（见主循环）
    for (int x = 1; x <= siteCards; x++) {
        PvEntry e;
        e.from = "";
        e.pv = expandPrefix("${P}CARDRUN" + std::to_string(x), env);
        e.type = "long";
        gCard.vars.push_back(e);
        g_cardRun.push_back(&gCard.vars.back());
    }
    // STARTACQ：1→START / 0→STOP，不复位（record 值即客户端显式状态）
    {
        PvEntry e;
        e.from = "CTRL:startacq";
        e.pv = expandPrefix("${P}STARTACQ", env);
        e.type = "ai";
        g_ctrlAll.push_back(e);
        CtrlIn in;
        in.pvIdx = g_ctrlAll.size() - 1;
        in.kind = CK_STARTACQ;
        g_ctrlInIdx[e.pv] = g_ctrlIns.size();
        g_ctrlIns.push_back(in);
    }
    // task 027.2：EXTINFO（外部 run 参数开关，STARTACQ 时一次性读取；
    // 现场来自外部 IOC，sim 由 msm_ext_run.db 代管）
    g_extInfoPv = expandPrefix("${P}EXTINFO", env);
    // HANDSHAKE：桥 @1Hz 复位 1；客户端写 0 记时间戳（存活检测）
    {
        PvEntry e;
        e.from = "CTRL:handshake";
        e.pv = expandPrefix("${P}HANDSHAKE", env);
        e.type = "uchar";
        g_ctrlAll.push_back(e);
        g_handshake = &g_ctrlAll.back();
        CtrlIn in;
        in.pvIdx = g_ctrlAll.size() - 1;
        in.kind = CK_HANDSHAKE;
        g_ctrlInIdx[e.pv] = g_ctrlIns.size();
        g_ctrlIns.push_back(in);
    }
    if (!g_legacyStatic.empty())
        std::cout << "[epics] site: " << g_legacyStatic.size()
                  << " static PV(s), cards=" << siteCards
                  << "x" << siteCpc << " ch, app-cfg cards="
                  << g_legacyCardModel.size() << "\n";

    // ─── 配置 PV 面（task 028）：37 键 × 通道 + CARDCONFIG 协议 ───
    {
        auto cj = cfg.value("config", json::object());
        int cfgCards = cj.value("cards", siteCards);
        int cfgCpc = cj.value("channels_per_card", siteCpc);
        for (auto& kj : cj.value("keys", json::array())) {
            CfgKeyDef d;
            d.key = kj.value("key", "");
            d.field = kj.value("field", "");
            d.isApp = kj.value("app", false);
            d.isStr = kj.value("str", false);
            d.isBool = kj.value("bool", false);
            d.ftvl = kj.value("ftvl", "LONG");
            if (kj.contains("enum") && kj["enum"].is_object()) {
                for (auto& [iv, sv] : kj["enum"].items()) {
                    d.enumToStr[iv] = sv.get<std::string>();
                    d.strToEnum[sv.get<std::string>()] = iv;
                }
            }
            g_cfgKeys.push_back(d);
        }
        for (int x = 1; x <= cfgCards; x++) {
            for (int y = 1; y <= cfgCpc; y++) {
                for (const auto& d : g_cfgKeys) {
                    PvEntry e;
                    e.from = "";
                    e.pv = expandPrefix("${P}CARD" + std::to_string(x) +
                                        "CHANNEL" + std::to_string(y) + d.key, env);
                    e.type = d.isStr ? "chararr" : (d.ftvl == "DOUBLE" ? "ai" : "long");
                    e.nelm = d.isStr ? 1024 : 1;
                    gCfg.vars.push_back(e);
                    CfgPv cp;
                    cp.card = x; cp.ch = y; cp.def = &d;
                    cp.e = &gCfg.vars.back();
                    g_cfgPvs.push_back(cp);
                }
            }
        }
        auto pj = cj.value("protocol", json::object());
        {
            PvEntry e;
            e.from = "";
            e.pv = expandPrefix(pj.value("cardconfig", "${P}CARDCONFIG"), env);
            e.type = "chararr";
            e.nelm = 100000;
            gCfg.vars.push_back(e);
            g_cardConfigPv = &gCfg.vars.back();
        }
        {
            PvEntry e;
            e.from = "";
            e.pv = expandPrefix(pj.value("cardconfigchange", "${P}CARDCONFIGCHANGE"), env);
            e.type = "long";
            e.nelm = 1;
            gCfg.vars.push_back(e);
            g_cardConfigChangePv = &gCfg.vars.back();
        }
        std::cout << "[epics] config: " << g_cfgPvs.size()
                  << " PV(s) + CARDCONFIG + CARDCONFIGCHANGE\n";
    }


    if (groups.empty()) {
        std::cerr << "[epics] no PVs configured\n";
        return 1;
    }

    if (!caInit(groups)) {
        std::cerr << "[epics] no channel connected — is the IOC running?\n";
        caShutdown(groups);
        return 1;
    }

    ctrlSubscribe();

    // 配置 readback 初始化：先把当前配置（pending 优先）写进配置 PV 面
    {
        std::string lastCfgMtime;
        json cur = loadCurrentCfg();
        writeCfgReadback(cur, true);
        // CHANGE 波形初始 NORD=0（读回是空数组，客户端 `status == 0` 会抛
        // "truth value of empty array is ambiguous"）→ 启动写一次 0，NORD=1
        if (g_cardConfigChangePv) caPut(*g_cardConfigChangePv, "0");
        std::cout << "[epics] config readback initialized\n";
    }

    IPCClient ipc;
    bool ipcOk = ipc.connect(ipcPath);
    if (!ipcOk)
        std::cerr << "[epics] IPC not available yet: " << ipcPath
                  << " (will retry)\n";

    std::cout << "[epics] running; ipc=" << ipcPath << std::endl;

    auto nextDue = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point lastIpcRetry = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point lastHandshake{};

    // 每个分组独立计时
    std::vector<std::chrono::steady_clock::time_point> due(groups.size(),
                                                           std::chrono::steady_clock::now());

    while (!g_stop.load()) {
        auto now = std::chrono::steady_clock::now();

        // 先处理 PyDM 下发的控制命令（START/STOP/QUIT/SetFrameIndex...）
        ctrlDrain(ipc);

        // IPC 重连
        if (!ipc.isConnected()) {
            if (now - lastIpcRetry > std::chrono::seconds(2)) {
                lastIpcRetry = now;
                if (ipc.connect(ipcPath))
                    std::cout << "[epics] IPC reconnected\n";
            }
        }

        // 取一次状态（1s 轮询，足够 — 推送节拍独立）
        // 轮询三个 backend 模块并合并到一张扁平表。
        // 键冲突说明同名变量被多个模块暴露，此时以第一个为准。
        json status = json::object();
        if (ipc.isConnected()) {
            static const char* mods[] = {"DAQModule", "Process", "Storage"};
            for (const char* m : mods) {
                std::string r = ipc.send(std::string("MSG Status >> -@ ") + m);
                json j;
                try {
                    j = json::parse(r);
                } catch (...) {
                    continue;
                }
                if (!j.is_object()) continue;
                std::string ns = (std::string(m) == "DAQModule") ? "DAQ" : m;
                for (auto& [k, v] : j.items()) {
                    if (v.is_structured()) continue;   // 跳过嵌套对象
                    std::string nk = ns + ":" + k;
                    if (!status.contains(nk)) status[nk] = v;
                }
            }
        }

        // DAQ 运行状态：CARDRUN1-4（变化才写）
        {
            bool running = false;
            auto rit = status.find("DAQ:running");
            if (rit != status.end()) {
                std::string s = rit->is_string() ? rit->get<std::string>()
                                                 : rit->dump();
                running = (s == "true" || s == "1");
            }
            static std::string lastCardRun;
            std::string cr = running ? "1" : "0";
            if (cr != lastCardRun) {
                lastCardRun = cr;
                for (auto* e : g_cardRun)
                    if (e->chan) caPut(*e, cr);
            }
        }

        // 配置面：CARDCONFIGCHANGE 脉冲检测（0→1 时取 CARDCONFIG 串应用后复位 0）
        if (g_cardConfigChangePv && g_cardConfigChangePv->chan &&
            ca_state(g_cardConfigChangePv->chan) == cs_conn) {
            double cv = 0;
            if (ca_array_get(DBR_DOUBLE, 1u, g_cardConfigChangePv->chan, &cv) == ECA_NORMAL &&
                ca_pend_io(0.5) == ECA_NORMAL && (long)std::llround(cv) == 1) {
                std::string cfgStr;
                bool got = readCharPv(*g_cardConfigPv, cfgStr);
                std::cout << "[epics] CARDCONFIGCHANGE=1, CARDCONFIG len="
                          << cfgStr.size() << (got ? "" : " (read failed)") << std::endl;
                if (got) applyCardConfigString(cfgStr);
                caPut(*g_cardConfigChangePv, "0");   // 应用完立即复位（客户端等回 0）
            }
        }
        // 逐通道 PV 直写检测 + pending 文件变化重读（各 500ms 一次）
        static auto lastDirectPoll = std::chrono::steady_clock::now();
        if (now - lastDirectPoll >= std::chrono::milliseconds(500)) {
            lastDirectPoll = now;
            pollCfgDirectWrites();
            // pending 配置被外部（WebUI / msm_cli_config）改动 → 重刷 readback
            static long long lastMtime = -1;
            struct stat st{};
            if (stat(g_pendingCfgPath.c_str(), &st) == 0 &&
                (long long)st.st_mtime != lastMtime) {
                lastMtime = (long long)st.st_mtime;
                writeCfgReadback(loadCurrentCfg(), false);
            }
        }

        // legacy：静态 PV 连接建立后逐个写一次（成功即移出列表）
        for (size_t i = 0; i < g_legacyStatic.size(); ) {
            PvEntry* e = g_legacyStatic[i].first;
            if (e->chan && ca_state(e->chan) == cs_conn &&
                caPut(*e, g_legacyStatic[i].second)) {
                std::cout << "[epics] legacy static " << e->pv << " = "
                          << g_legacyStatic[i].second << "\n";
                g_legacyStatic.erase(g_legacyStatic.begin() + i);
            } else {
                i++;
            }
        }
        // legacy：HANDSHAKE @1Hz 复位 1（客户端每 2s 写 0 报存活）
        if (g_handshake && now - lastHandshake >= std::chrono::seconds(1)) {
            lastHandshake = now;
            caPut(*g_handshake, "1");
        }

        // 各分组按自己的 deadline 推送
        for (size_t gi = 0; gi < groups.size(); gi++) {
            if (groups[gi].isCfg) continue;   // 配置 PV 由 writeCfgReadback 写
            if (now < due[gi]) continue;
            due[gi] = now + std::chrono::milliseconds(groups[gi].periodMs);
            for (auto& e : groups[gi].vars) {
                if (e.type == "wave") {
                    // from = "Process:wave_chN" → Status 里 chN_feat_wave_raw (base64)
                    std::string chPart = e.from.substr(e.from.rfind("ch") + 2);
                    std::string key = "ch" + chPart + "_feat_wave_raw";
                    // 合并表带命名空间，优先 Process:chN_feat_wave_raw
                    std::string nsKey = "Process:" + key;
                    auto it = status.find(nsKey);
                    if (it == status.end()) it = status.find(key);
                    if (it == status.end() || !it->is_string()) continue;
                    const std::string& b64 = it->get_ref<const std::string&>();
                    if (b64.empty() || (e.hasValue && b64 == e.lastValue)) continue;
                    auto raw = b64decode(b64);
                    if (caPutWave(e, raw)) {
                        e.lastValue = b64;
                        e.hasValue = true;
                    }
                    continue;
                }
                if (e.type == "wave_raw") {
                    // legacy 波形：重构原始帧（task 025）
                    pushLegacyFrame(e, status);
                    continue;
                }
                std::string val;
                if (!lookupVar(status, e.from, val)) continue;
                if (e.hasValue && val == e.lastValue) continue;
                if (caPut(e, val)) {
                    e.lastValue = val;
                    e.hasValue = true;
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "[epics] stopping\n";
    ipc.close();
    caShutdown(groups);
    return 0;
}
