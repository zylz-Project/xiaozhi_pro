#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "wzh_web_console.h"

namespace wzh {

class FactoryReset {
public:
    explicit FactoryReset(WebConsole::Options& options) : options_(options) {}
    bool StartFactoryReset(std::string& code, std::string& message, uint32_t* request = nullptr);
    void FactoryResetStatus(cJSON* out);
    bool ResetActive() const { return reset_running_.load(); }

private:
    static void ResetTask(void* arg);
    void RunReset();

    WebConsole::Options& options_;
    std::mutex mutex_;
    std::atomic<bool> reset_running_{false};
    std::string reset_phase_ = "idle";
    std::string reset_error_;
    uint32_t reset_request_ = 0;
    size_t reset_current_ = 0;
    size_t reset_total_ = 0;
};

}  // namespace wzh
