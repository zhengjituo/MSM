/**
 * -*- coding: utf-8 -*-
 * KafkaPublisher 实现 —— 移植自厂商 qtProgram/ExternalModule/KafkaPublisher/KafkaPublisher.cc
 * （Author: zhangxf2@shanghaitech.edu.cn, Jul 14 2026）。
 * 移植改动（task 027.3）：去掉 nlohmann/json（publish_json 删除），其余与厂商一致。
 */

#include "kafka_publisher.h"
#include <iostream>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <iomanip>
#include <sstream>

namespace fs = std::filesystem;

// 内部类 Delivery Report 回调实现
void KafkaPublisher::DeliveryReporter::dr_cb(RdKafka::Message& msg) {
    if (msg.err() == RdKafka::ERR_NO_ERROR) {
        // 消息成功发送
        return;
    }

    // 消息发送失败，提取失败原因并触发本地备份
    std::string reason = msg.errstr();
    std::string payload_str;
    if (msg.payload() && msg.len()){
        payload_str.assign(static_cast<const char*>(msg.payload()), msg.len());
    }

    std::cerr << "[KafkaPublisher] Delivery failed for topic " << msg.topic_name() << " [" << msg.partition()
            << "] at offset " << msg.offset() << ": " << reason << std::endl;

    if (parent_->backup_enabled_.load()) {
        parent_->save_to_local_backup(msg.topic_name(), payload_str, reason);
    }
}

KafkaPublisher::KafkaPublisher(const std::string& broker_list, size_t max_queue_size,
                size_t max_msg_bytes, const std::string& backup_dir, bool backup_enabled, int linger_)
    : conf_(nullptr), producer_(nullptr), running_(false), accepting_(false),
      max_queue_size_(max_queue_size), max_msg_bytes_(max_msg_bytes), backup_dir_(backup_dir),
      backup_enabled_(backup_enabled), delivery_reporter_(this) {
    std::string errstr;
    // 1. 全局配置
    conf_ = RdKafka::Conf::create(RdKafka::Conf::CONF_GLOBAL);

    // 2. 配置 Broker 地址
    if (conf_->set("bootstrap.servers", broker_list, errstr) != RdKafka::Conf::CONF_OK) {
        throw std::runtime_error("Failed to set bootstrap.servers: " + errstr);
    }

    // 3. 消息大小上限，必须与服务端的message.max.bytes一致或更小
    if (conf_->set("message.max.bytes", std::to_string(max_msg_bytes), errstr) != RdKafka::Conf::CONF_OK) {
        throw std::runtime_error("Failed to set message.max.bytes: " + errstr);
    }

    // 4. 配置批量发送延迟（优化吞吐量）
    if (conf_->set("linger.ms", std::to_string(linger_), errstr) != RdKafka::Conf::CONF_OK) {
        throw std::runtime_error("Failed to set linger.ms: " + errstr);
    }

    // 5. 注册 Delivery Report 回调
    if (conf_->set("dr_cb", &delivery_reporter_, errstr) != RdKafka::Conf::CONF_OK) {
        throw std::runtime_error("Failed to set dr_cb: " + errstr);
    }

    // 6. 创建 Producer 实例
    producer_ = RdKafka::Producer::create(conf_, errstr);
    if (!producer_) {
        throw std::runtime_error("Failed to create producer: " + errstr);
    }

    // 7. 创建本地备份目录
    if (backup_enabled_ && !backup_dir_.empty() && !fs::exists(backup_dir_)) {
        fs::create_directories(backup_dir_);
    }

    std::cout << "[KafkaPublisher] KafkaPublisher initialized successfully. Broker: " << broker_list
              << ", Max Queue Size: " << max_queue_size_ << ", Max Msg Bytes: " << max_msg_bytes << std::endl;

    // 面向简单使用场景：构造后即可发布消息，无需额外调用 start()。
    start();
}

KafkaPublisher::~KafkaPublisher() {
    stop(false);
    if (producer_) delete producer_;
    if (conf_) delete conf_;
}

bool KafkaPublisher::start() {
    bool excepted = false;
    if (!running_.compare_exchange_strong(excepted, true)) return true;
    accepting_ = true;
    producer_thread_ = std::thread(&KafkaPublisher::run, this);
    return true;
}

void KafkaPublisher::stop(bool drain) {
    accepting_.store(false);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!drain) {
            std::queue<Message> empty;
            std::swap(msg_queue_, empty);
        }
        running_.store(false);
    }
    queue_cv_.notify_all();

    if (producer_thread_.joinable()) {
        producer_thread_.join();
    }

    // 等待剩余消息发送完毕或超时 (3秒)
    if (producer_) {
        producer_->flush(3000);
    }
}

bool KafkaPublisher::publish_msg(const std::string& topic, const std::string& payload) {
    if (!accepting_.load()) return false;

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!accepting_.load()) return false;

        if (msg_queue_.size() >= max_queue_size_) {
            if (!backup_enabled_.load()) {
                std::cerr << "[KafkaPublisher] Message queue is full. Dropping message."
                        << " use set_backup(true) to save message to local file." << std::endl;
            } else {
                std::cout << "[KafkaPublisher] Message queue is full. save message to local file." << std::endl;
                save_to_local_backup(topic, payload, "Message queue is full.");
            }
            return false;
        }
        msg_queue_.push(Message{topic, payload});
        queue_cv_.notify_one();
        return true;
    }
}

void KafkaPublisher::run() {
    std::cout << "[KafkaPublisher] publisher thread started." << std::endl;

    while (true) {
        Message msg;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] { return !running_.load() || !msg_queue_.empty(); });
            if (!running_.load() && msg_queue_.empty()) break;

            msg = std::move(msg_queue_.front());
            msg_queue_.pop();
        }

        // 调用 librdkafka 的异步 produce
        // RK_MSG_COPY: 让 librdkafka 内部拷贝 payload，这样我们可以立即释放 msg.payload 的内存
        RdKafka::ErrorCode err = producer_->produce(msg.topic, RdKafka::Topic::PARTITION_UA,
                                                RdKafka::Producer::RK_MSG_COPY,
                                                const_cast<char*>(msg.payload.data()), msg.payload.size(),
                                                nullptr, 0, // 无 key
                                                0,          // 无 opaque
                                                nullptr     // 无 headers
        );

        if (err != RdKafka::ERR_NO_ERROR) {
            // produce 立即失败 (例如：队列满、Topic 不存在等),与网络层无关
            // 注意：此时 dr_cb 不会被触发，必须在这里手动备份
            std::string reason = RdKafka::err2str(err);
            std::cerr << "[KafkaPublisher] Producer failed for topic '" << msg.topic << "'. Reson: "
                      << reason << std::endl;
            if (!backup_enabled_.load()) {
                std::cerr << "[KafkaPublisher] use set_backup(true) to save message to local file." << std::endl;
            } else {
                std::cout << "[KafkaPublisher] save message to local file." << std::endl;
                save_to_local_backup(msg.topic, msg.payload, reason);
            }
        }

        // 触发 Delivery Report 回调 (处理网络层的异步成功/失败)
        producer_->poll(0);
    }

    // 退出前最后一次 poll，确保所有回调被处理
    producer_->poll(100);
    std::cout << "[KafkaPublisher] publisher thread stopped." << std::endl;
}

void KafkaPublisher::save_to_local_backup(const std::string& topic,
                                          const std::string& payload,
                                          const std::string& reason) {
    if (!backup_enabled_.load() || backup_dir_.empty()) return;

    try{
        auto now = std::chrono::system_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();

        // 生成防冲突的文件名
        std::stringstream ss;
        ss << backup_dir_ << "/" << topic << "_" << ms << ".json";
        std::string filepath = ss.str();

        std::ofstream ofs(filepath);
        if (ofs.is_open()) {
            ofs << "// KAFKA SEND FAILED. Reason: " << reason << "\n";
            ofs << payload;
            std::cout << "[KafkaPublisher] Message saved to local file: " << filepath << std::endl;
        }
    } catch (const std::exception& e) {
        std::cerr << "[KafkaPublisher] Failed to save message to local file. Reason: " << e.what() << std::endl;
    }
}
