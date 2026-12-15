/**
 * -*- coding: utf-8 -*-
 * KafkaPublisher —— 移植自厂商 qtProgram/ExternalModule/KafkaPublisher
 * （Author: zhangxf2@shanghaitech.edu.cn, Jul 14 2026, BSD-3-Clause librdkafka 1.8.0）。
 *
 * 移植改动（task 027.3）：
 *   - 去掉 nlohmann/json 依赖（我方载荷是纯字符串最终路径，不用 publish_json）
 *   - 其余逻辑（异步队列 + 独立 producer 线程 + dr_cb + 本地备份）与厂商一致
 *
 * 语义（同厂商）：publish_msg 非阻塞——入队即返回；发送失败（produce 立即失败
 * 或 dr_cb 报告）记日志，backup 开启时落本地文件。stop(drain=true) 排空队列。
 */
#pragma once
#include <string>
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <memory>
#include <librdkafka/rdkafkacpp.h>

class KafkaPublisher {
    public:
        // 消息结构
        struct Message {
            std::string topic;
            std::string payload;
        };

        explicit KafkaPublisher(const std::string& broker_list = "localhost:9092",
                                size_t max_queue_size = 10000,
                                size_t max_msg_bytes = 1000000,
                                const std::string& backup_dir = "kafka_backup",
                                bool backup_enabled = false,
                                int linger_ms = 5);
        ~KafkaPublisher();

        // 已由构造函数自动调用；保留此接口以兼容需要显式控制的旧代码。
        bool start();
        void stop(bool drain = true); // drain=true 表示排空队列后再退出

        void set_backup(bool enabled) { backup_enabled_ = enabled; }

        // 非阻塞：传入已序列化的字符串（我方载荷 = 文件最终完整路径）
        bool publish_msg(const std::string& topic, const std::string& payload);

    private:
        void run();
        // 发送失败，在本地进行备份，可选
        void save_to_local_backup(const std::string& topic, const std::string& payload, const std::string& reason);

        // librdkafka 核心对象
        RdKafka::Conf* conf_;
        RdKafka::Producer* producer_;

        // 异步队列机制
        std::queue<Message> msg_queue_;
        std::mutex queue_mutex_;
        std::condition_variable queue_cv_;

        std::thread producer_thread_;
        std::atomic<bool> running_;
        std::atomic<bool> accepting_;

        size_t max_queue_size_;
        size_t max_msg_bytes_;
        std::string backup_dir_;
        std::atomic<bool> backup_enabled_;

        // 内部类，处理 Kafka 的异步回调报告
        class DeliveryReporter : public RdKafka::DeliveryReportCb {
            public:
                DeliveryReporter(KafkaPublisher* parent) : parent_(parent) {}
                void dr_cb(RdKafka::Message& msg) override;
            private:
                KafkaPublisher* parent_;
        } delivery_reporter_;
};
