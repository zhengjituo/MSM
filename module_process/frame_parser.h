#pragma once
#include <cstdint>
#include <vector>
#include <cstddef>

static constexpr size_t HEADER_SIZE = 64;
static constexpr size_t TRAILER_SIZE = 64;
static constexpr size_t MIN_FRAME_SIZE = HEADER_SIZE + TRAILER_SIZE;

static constexpr double POW_20 = 1048576.0;
static constexpr double FFFF  = 65535.0;
static constexpr double POW_16 = 65536.0;  // GMD X/Y: S16 / 2^16

// 帧格式：逐帧自描述判定（task 026），模块不持格式状态。
// 尾 [22:24] = 0xDDDD → gmd（GMD 固件 16–23 恒 AABBBBCCCCDDDD 填充，实测稳定）；
// 其他 → pd（PD 固件未定义该 2 字节，实测随固件版本出现 0x6000/0x8000/0x0000）。
enum class FrameFormat { pd, gmd };

inline const char* frameFormatName(FrameFormat f) {
    return f == FrameFormat::gmd ? "gmd" : "pd";
}

struct FrameHeader {
    uint16_t magic;            // 0-1: 0xEB91
    uint32_t packet_length;    // 2-5
    uint8_t  packet_type;      // 6
    uint32_t board_type;       // 7-10
    uint16_t sample_rate;      // 11-12
    uint8_t  resolution;       // 13
    uint16_t channel_num;      // 14-15
    uint8_t  slot;             // 16
    uint32_t trig_id;          // 17-20
    uint64_t timestamp_sec;    // 21-26 (48 bits)
    uint64_t timestamp_ns;     // 27-31 (40 bits)
    uint8_t  fine_ts;          // 32
    uint32_t ext_window;       // 33-36
    uint32_t adc_scale;        // 37-40 (PreGain)
    uint16_t adc_offset;       // 43-44 (Offset, ref data_save_parameter_define.cpp:98 reads as unsigned)
    uint16_t adc_range;        // 47-48 (ref: line 99)
    uint8_t  adc_precision;    // 49
    uint8_t  adc_decode_mode;  // 50
    uint8_t  position;         // 51
    uint8_t  fw_version;       // 52
};

struct FrameTrailer {
    uint16_t magic;            // 0-1: 0xEB92
    uint64_t bunch_id;         // 2-7 (48 bits)
    FrameFormat layout = FrameFormat::pd;  // 尾 [22:24] 指纹判定（见 FrameFormat）
    // ── PD 布局：PD 固件预算 min/max/sum/vpp ──
    int16_t  min_raw;          // 8-9
    int16_t  max_raw;          // 10-11
    int32_t  sum_l;            // 12-15
    int32_t  sum_h;            // 16-19
    uint16_t vpp_raw;          // 20-21
    int64_t  x_raw;            // 24-31 (ref data_save_parameter_define.cpp:125)
    int64_t  y_raw;            // 32-39 (ref: line 127)
    int64_t  i_raw;            // 40-47 (ref: line 130)
    // ── GMD 布局：GMD 固件预算积分值，X/Y 为 S16、I 为 U32 ──
    int32_t  integration_raw;      // 8-11（×PreGain/2^20×Range/65535，厂商公式）
    int32_t  abs_integration_raw;  // 12-15（实测恒为 integration 的相反数）
    int16_t  gmd_x_raw;            // 28-29（S16/2^16；[24-27] 为其符号扩展，偶有异常）
    int16_t  gmd_y_raw;            // 36-37（S16/2^16；[32-35] 恒 FF 填充）
    uint32_t gmd_i_raw;            // 40-43（U32 原始值，精确公式待板卡方确认）
    uint32_t gmd_i_flag;           // 44-47（U32，仅最高位使用，含义待确认）
    // 22-23: 格式指纹（GMD 固件填充 0xDDDD；PD 固件未定义，实测 0x6000/0x8000/0x0000）
};

struct WaveformRaw {
    std::vector<uint16_t> samples;
    uint16_t offset;
    uint32_t scale;
    uint16_t range;
};

struct CalibratedFrame {
    double bunch_id;
    double min_val;
    double max_val;
    double sum_l;
    double sum_h;
    double vpp;
    double integration;     // GMD 特征，PD 布局恒 0（轮空）
    double abs_integration; // GMD 特征，PD 布局恒 0（轮空）
    double x;
    double y;
    double i;
};

bool parseHeader(const uint8_t* data, size_t len, FrameHeader& hdr);
bool parseTrailer(const uint8_t* data, size_t len, FrameTrailer& tlr);
CalibratedFrame calibrate(const FrameHeader& hdr, const FrameTrailer& tlr);
std::vector<double> extractWaveform(const uint8_t* data, size_t len, const FrameHeader& hdr);
WaveformRaw extractWaveformRaw(const uint8_t* data, size_t len, const FrameHeader& hdr);

// Lower-level helpers
inline uint16_t readU16BE(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] << 8) | (uint16_t)p[1];
}
inline int16_t readI16BE(const uint8_t* p) {
    return (int16_t)((uint16_t)p[0] << 8) | (uint16_t)p[1];
}
inline uint32_t readU32BE(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
inline int32_t readI32BE(const uint8_t* p) {
    return (int32_t)readU32BE(p);
}
inline uint64_t readU48BE(const uint8_t* p) {
    return ((uint64_t)p[0] << 40) | ((uint64_t)p[1] << 32) |
           ((uint64_t)p[2] << 24) | ((uint64_t)p[3] << 16) |
           ((uint64_t)p[4] << 8)  | (uint64_t)p[5];
}
inline uint64_t readU64BE(const uint8_t* p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  | (uint64_t)p[7];
}
inline int64_t readI64BE(const uint8_t* p) {
    return (int64_t)readU64BE(p);
}
