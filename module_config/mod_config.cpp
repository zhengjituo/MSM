#include "mod_config.h"
#include "MessageBus.h"
#include <iostream>
#include <sstream>
#include <sys/stat.h>

ConfigModule::ConfigModule()
    : Module("ConfigModule")
{
    idleDelayMs_ = 100;
    registerVars();
}

void ConfigModule::registerVars() {
    declareVar("frame_size", config_.frame_size);
    declareVar("auto_acq", config_.auto_acq_on_start);
}

msm::ModuleVars* ConfigModule::getVars() {
    return &tableVars_;
}

void ConfigModule::handleState(const msm::Message& msg) {
    if (msg.cmd == "LoadFromJson") {
        std::string path = msg.data.get("path");
        if (path.empty()) {
            path = msg.data.get("", ""); // maybe passed as unnamed arg
            if (path.empty()) {
                std::cerr << "[ConfigModule] LoadFromJson: no path\n";
                return;
            }
        }
        onLoadFromJson(path);

    } else if (msg.cmd == "LoadFromJsonString") {
        std::string jsonStr = msg.data.get("json");
        if (!jsonStr.empty())
            onLoadFromJsonString(jsonStr);

    } else if (msg.cmd == "SaveToJson") {
        std::string path = msg.data.get("path");
        if (path.empty()) {
            std::cerr << "[ConfigModule] SaveToJson: no path\n";
            return;
        }
        onSaveToJson(path);

    } else if (msg.cmd == "Distribute") {
        onDistribute(msg.data.getBool("isInit", false));

    } else if (msg.cmd == "DistributeTo") {
        onDistributeTo(msg.data.data);

    } else if (msg.cmd == "SetParam") {
        std::string kv = msg.data.get("value");
        if (!kv.empty()) onSetParam(kv);

    } else if (msg.cmd == "GetParam") {
        std::string path = msg.data.get("path");
        if (!path.empty()) onGetParam(path);

    } else if (msg.cmd == "Status") {
        msm::Message response("Response");
        response.setTarget(msg.getSender());
        response.setCorrelationId(msg.getCorrelationId());
        response.data.set("n_cards", (int)config_.cards.size());
        response.data.set("frame_size", (int)config_.frame_size);
        msm::MessageBus::instance().send(response);
    }
}

void ConfigModule::onLoadFromJson(const std::string& path) {
    if (config_.loadFromJson(path))
        std::cout << "[ConfigModule] loaded from " << path << "\n";
    else
        std::cerr << "[ConfigModule] load failed: " << path << "\n";
}

void ConfigModule::onLoadFromJsonString(const std::string& jsonStr) {
    if (config_.loadFromJsonString(jsonStr))
        std::cout << "[ConfigModule] loaded from string\n";
    else
        std::cerr << "[ConfigModule] load from string failed\n";
}

void ConfigModule::onSaveToJson(const std::string& path) const {
    config_.saveToJson(path);
}

int ConfigModule::bumpRunId(const std::string& pendingPath, const std::string& runtimePath) {
    config_.run_id += 1;
    std::cout << "[ConfigModule] runId auto-increment -> " << config_.run_id << "\n";
    // 启动时 pending 会覆盖 runtime，故持久化到权威来源（pending 存在则 pending）
    std::string target = runtimePath;
    if (!pendingPath.empty()) {
        struct stat st;
        if (stat(pendingPath.c_str(), &st) == 0) target = pendingPath;
    }
    if (!target.empty() && !config_.saveToJson(target))
        std::cerr << "[ConfigModule] runId persist failed: " << target << "\n";
    return config_.run_id;
}

void ConfigModule::onDistribute(bool isInit) {
    if (config_.cards.empty()) {
        std::cerr << "[ConfigModule] no config to distribute\n";
        return;
    }

    // Distribute to DAQModule
    {
        msm::Message daqMsg(isInit ? "Init" : "Configure");
        daqMsg.data.data = config_.toKeyValues();
        daqMsg.setTarget("DAQModule");
        daqMsg.setSender("ConfigModule");
        msm::MessageBus::instance().send(daqMsg);
    }

    // 批次 = 触发频率 × 100ms（DefaultTrigRate 单位 kHz，默认 100kHz → 10000 帧）
    long batchFromRate = std::lround(config_.default_trig_rate_khz * 100.0);
    if (batchFromRate < 1) batchFromRate = 1;
    if (batchFromRate > 10000) batchFromRate = 10000;
    int batchSizeCfg = (int)batchFromRate;

    // Distribute to Process
    {
        msm::Message procMsg("Configure");
        procMsg.setTarget("Process");
        procMsg.setSender("ConfigModule");
        procMsg.data.set("BatchSize", batchSizeCfg);
        procMsg.data.set("FrameSize", (int)config_.frame_size);
        procMsg.data.set("StorageTarget", "Storage");
        procMsg.data.set("FrameFormat", config_.frame_format);
        msm::MessageBus::instance().send(procMsg);
    }

    // Distribute to Storage
    {
        msm::Message storMsg("Configure");
        storMsg.setTarget("Storage");
        storMsg.setSender("ConfigModule");
        storMsg.data.set("SavePath", config_.data_save_path);
        storMsg.data.set("FileName", config_.file_name);
        storMsg.data.set("FileType", config_.file_type);
        storMsg.data.set("MaxSaveSizeMB", config_.max_save_size_mb);
        storMsg.data.set("RunId", config_.run_id);
        storMsg.data.set("BatchSize", batchSizeCfg);
        storMsg.data.set("FrameSize", (int)config_.frame_size);
        storMsg.data.set("Slot", config_.slot);
        // 每通道卡槽号（task 027 文件名 CardN 段），逗号分隔：与 DAQ 建 ring 同序
        // （卡序 × 通道序，仅 runEnable，module_daq.cpp:335-337 同逻辑）
        std::string cardSlots;
        for (const auto& card : config_.cards)
            for (const auto& ch : card.channels)
                if (ch.runEnable)
                    cardSlots += (cardSlots.empty() ? "" : ",") + std::to_string(card.slot);
        storMsg.data.set("CardSlots", cardSlots);
        // Kafka 文件完成通知（task 027.3，同厂商键名）
        storMsg.data.set("KafkaEnabled", config_.kafka_enabled);
        storMsg.data.set("KafkaBroker", config_.kafka_broker);
        storMsg.data.set("KafkaRenameTopic", config_.kafka_rename_topic);
        msm::MessageBus::instance().send(storMsg);
    }

    std::cout << "[ConfigModule] distributed config"
              << (isInit ? " (Init)" : " (Configure)") << "\n";
}

void ConfigModule::onDistributeTo(std::map<std::string, std::string> kv) {
    std::string target;
    auto it = kv.find("target");
    if (it != kv.end()) {
        target = it->second;
        kv.erase(it);
    }

    msm::Message msg("Configure");
    msg.setTarget(target);
    msg.setSender("ConfigModule");
    msg.data.data = kv;
    msm::MessageBus::instance().send(msg);
}

void ConfigModule::onSetParam(const std::string& pathVal) {
    // format: "/path/to/param=value"
    size_t eq = pathVal.find('=');
    if (eq == std::string::npos) {
        std::cerr << "[ConfigModule] SetParam: need key=value, got " << pathVal << "\n";
        return;
    }
    std::string path = pathVal.substr(0, eq);
    std::string val = pathVal.substr(eq + 1);

    // Parse path and update config_
    // Format: /card<N>/ch<N>/field  or  /<app_field>
    if (path.substr(0, 6) == "/card_") {
        size_t next = path.find('/', 6);
        if (next == std::string::npos) return;
        int cardIdx = std::stoi(path.substr(6, next - 6)) - 1;
        if (cardIdx < 0 || cardIdx >= (int)config_.cards.size()) return;

        std::string rest = path.substr(next + 1);
        if (rest.substr(0, 3) == "ch_") {
            size_t sep = rest.find('/', 3);
            int chIdx = std::stoi(rest.substr(3, sep - 3)) - 1;
            if (chIdx < 0 || chIdx >= (int)config_.cards[cardIdx].channels.size()) return;
            std::string field = rest.substr(sep + 1);
            auto& ch = config_.cards[cardIdx].channels[chIdx];

            if (field == "trig_length") ch.trig_length = val;
            else if (field == "wave_data_enable") ch.wave_data_enable = val;
            else if (field == "trig_source") ch.trig_source = val;
            else if (field == "trig_mode") ch.trig_mode = val;
            else if (field == "trig_level") ch.trig_level = val;
            else if (field == "trig_pulse_width") ch.trig_pulse_width = val;
            else if (field == "trig_polarity") ch.trig_polarity = val;
            else if (field == "trig_delay_time") ch.trig_delay_time = val;
            else if (field == "trig_position") ch.trig_position = val;
            else if (field == "trig_window_start") ch.trig_window_start = val;
            else if (field == "voltage_range") ch.voltage_range = val;
            else if (field == "voltage_offset") ch.voltage_offset = val;
            else if (field == "dead_time") ch.dead_time = val;
            else if (field == "finite_trig_num") ch.finite_trig_num = val;
            else if (field == "work_mode") ch.work_mode = val;
            else if (field == "down_sample") ch.down_sample = val;
            else if (field == "runEnable") ch.runEnable = (val == "1" || val == "true");
            else { std::cerr << "[ConfigModule] unknown field " << field << "\n"; return; }

            std::cout << "[ConfigModule] set " << path << " = " << val << "\n";
            return;
        }
    }

    // app_config fields
    if (path == "/data_save_path") config_.data_save_path = val;
    else if (path == "/file_name") config_.file_name = val;
    else if (path == "/run_id") config_.run_id = std::stoi(val);
    else if (path == "/max_save_size_mb") config_.max_save_size_mb = std::stoi(val);
    else if (path == "/trig_delay_time_fix") config_.trig_delay_time_fix = std::stoi(val);
    else if (path == "/auto_acq_on_start") config_.auto_acq_on_start = (val == "1" || val == "true");
    else if (path == "/kafka_enabled") config_.kafka_enabled = (val == "1" || val == "true");
    else if (path == "/kafka_broker") config_.kafka_broker = val;
    else if (path == "/kafka_rename_topic") config_.kafka_rename_topic = val;
    else {
        std::cerr << "[ConfigModule] unknown path " << path << "\n";
        return;
    }

    std::cout << "[ConfigModule] set " << path << " = " << val << "\n";
}

void ConfigModule::onGetParam(const std::string& path) {
    // For now, just print to stdout. Could send a response message.
    std::string val;
    if (path == "/frame_size") val = std::to_string(config_.frame_size);
    else if (path == "/data_save_path") val = config_.data_save_path;
    else if (path == "/file_name") val = config_.file_name;
    else if (path == "/run_id") val = std::to_string(config_.run_id);
    else if (path == "/n_cards") val = std::to_string(config_.cards.size());
    else if (path == "/kafka_enabled") val = config_.kafka_enabled ? "true" : "false";
    else if (path == "/kafka_broker") val = config_.kafka_broker;
    else if (path == "/kafka_rename_topic") val = config_.kafka_rename_topic;
    else val = "unknown";

    std::cout << "[ConfigModule] " << path << " = " << val << "\n";
}
