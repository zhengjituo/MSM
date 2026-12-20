#ifndef CONFIG_IMPL_H
#define CONFIG_IMPL_H

#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <cstddef>

struct ChannelConfig {
    bool runEnable = true;
    int channel = 1;
    int cardIndex = 1;
    int slot = 5;

    std::string trig_source = "global";
    std::string trig_mode = "normal";
    std::string trig_length = "1024";
    std::string trig_level = "50";
    std::string trig_pulse_width = "16";
    std::string trig_polarity = "Rising";
    std::string trig_delay_time = "0";
    std::string trig_position = "0";
    std::string trig_window_start = "0";

    // GMD 积分范围（task 026）：通道级 SDK 配置项，空 = 不下发（PD 站不填即无行为）
    std::string integration_start;
    std::string integration_end;
    // GMD 基线模式（task 028，同厂商 ChannelConfig::TrigBaselineMode）：
    // 0=Fixed Baseline 1=Baseline Tracking；DS 侧暂不消费，readback 保真
    std::string trig_baseline_mode = "Fixed Baseline";

    std::string voltage_range = "1000";
    std::string voltage_offset = "0";

    std::string dead_time = "0";
    std::string finite_trig_num = "0";
    std::string wave_data_enable = "1";
    std::string work_mode = "vpp";

    std::string k = "1";
    std::string k1st = "1";
    std::string kx = "1";
    std::string ky = "1";
    std::string offset_x = "1";
    std::string offset_y = "1";
    std::string b1st = "1";

    std::string value_threshold_high = "20";
    std::string value_threshold_low = "-20";
    std::string external_trig_polarity = "RisingE";
    std::string down_sample = "1GSa/s";

    std::string ip_global_rst = "0";
    std::string ip_logic_rst = "0";

    int nsPerPoint() const {
        if (down_sample == "500MSa/s") return 2;
        if (down_sample == "250MSa/s") return 4;
        if (down_sample == "125MSa/s") return 8;
        if (down_sample == "62.5MSa/s") return 16;
        if (down_sample == "31.25MSa/s") return 32;
        return 1; // "1GSa/s" or default
    }

    int GetFrameLength() const {
        if (wave_data_enable == "0" || wave_data_enable == "false") return 128;
        return (std::stoi(trig_length) / nsPerPoint()) * 2 + 128;
    }

    size_t ring_buffer_size_mb = 64;
    size_t recv_buffer_size = 16 * 1024 * 1024;
    int read_timeout_ms = 10;
};

struct CardConfig {
    int card_index = 0;
    std::string card_type;
    int slot = 0;
    std::vector<ChannelConfig> channels;
};

struct ConfigImpl {
    int chassis_no = 1;
    std::vector<CardConfig> cards;

    bool auto_acq_on_start = false;
    std::string data_save_path = "/mnt/localssd";
    std::string file_name = "PD";
    std::string file_type = "dat";
    bool epics_control_mode = true;
    int max_save_size_mb = 1024;
    int pv_info_freq_hz = 2;
    int run_id = 234;
    bool start_storage = false;
    // 存盘模式总开关（app_config.extModeEnable，默认 false）：
    // false = 固定 FEL + 本地路径（不依赖 EPICS）；true = 启用桥下发的实验站模式
    bool ext_mode_enable = false;
    // 触发频率 kHz（批次 = 本值×100 帧，约 100ms）。默认取大（100kHz）更安全：
    // 设小了而实际高触发时，单批帧数太少、消费跟不上会顶爆缓存；
    // 设大了而实际低触发只影响出数延迟，运行时探测会在启动时/60s 内自动纠正。
    double default_trig_rate_khz = 100.0;
    // Kafka 文件完成通知（task 027.3，同厂商键名）；我方默认关
    bool kafka_enabled = false;
    std::string kafka_broker;
    std::string kafka_rename_topic;

    int slot = 0;
    size_t frame_size = 0;
    int trig_delay_time_fix = 450;
    size_t ring_size_mb = 256;   // 每通道 ring 大小（app_config.RingSizeMB）
    std::string frame_format = "pd";  // 期望帧格式（app_config.frame_format，task 026）

    bool loadFromJson(const std::string& path);
    bool loadFromJsonString(const std::string& json);
    bool saveToJson(const std::string& path) const;
    std::map<std::string, std::string> toKeyValues() const;

    int findCardByType(const std::string& card_type) const;
    int findCardByIndex(int card_index) const;

    const ChannelConfig* getChannel(int card_index, int channel) const;
    ChannelConfig* getChannel(int card_index, int channel);
};

#endif
