#ifndef MOD_CONFIG_H
#define MOD_CONFIG_H

#include "Module.h"
#include "config_impl.h"
#include <string>

class ConfigModule : public msm::Module {
public:
    ConfigModule();

    void handleState(const msm::Message& msg) override;
    msm::ModuleVars* getVars() override;

    ConfigImpl& config() { return config_; }
    const ConfigImpl& config() const { return config_; }

    // FEL 模式 runId（task 027 决策 5，同厂商）：每次 start 自增 +1 并持久化。
    // 落盘目标 = 启动交接链的权威来源（pending 优先，否则 runtime）
    int bumpRunId(const std::string& pendingPath, const std::string& runtimePath);

private:
    void onLoadFromJson(const std::string& path);
    void onLoadFromJsonString(const std::string& jsonStr);
    void onSaveToJson(const std::string& path) const;
    void onDistribute(bool isInit);
    void onDistributeTo(std::map<std::string, std::string> kv);
    void onSetParam(const std::string& pathVal);
    void onGetParam(const std::string& path);
    void registerVars();

    ConfigImpl config_;
};

#endif
