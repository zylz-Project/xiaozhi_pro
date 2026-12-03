#ifndef SSID_MANAGER_H
#define SSID_MANAGER_H

#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct SsidItem {
    std::string ssid;
    std::string password;
};

class SsidManager {
public:
    static SsidManager& GetInstance() {
        static SsidManager instance;
        return instance;
    }
    static SsidManager* InitializedInstance() { return initialized_.load(); }

    void AddSsid(const std::string& ssid, const std::string& password);
    void RemoveSsid(int index);
    void SetDefaultSsid(int index);
    void Clear();
    bool AddSsidChecked(const std::string& ssid, const std::string& password);
    bool ClearChecked();
    bool RestoreListChecked(const std::vector<SsidItem>& snapshot);
    bool HasCredentials(std::string_view ssid, std::string_view password) const;
    bool GetSavedPassword(std::string_view ssid, std::string& password) const;
    bool HasSavedNetworks() const { return SavedNetworkCount() != 0; }
    size_t SavedNetworkCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return ssid_list_.size();
    }
    std::vector<SsidItem> GetSsidList() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return ssid_list_;
    }

private:
    SsidManager();
    ~SsidManager();

    void LoadFromNvs();
    void SaveToNvs();
    bool SaveToNvsChecked();
    bool WritePortalBackup(const std::vector<SsidItem>& snapshot);
    bool ClearPortalBackup();
    bool RecoverPortalBackup();
    bool SavePortalTransaction(const std::vector<SsidItem>& fallback);

    static std::atomic<SsidManager*> initialized_;
    mutable std::mutex mutex_;
    std::vector<SsidItem> ssid_list_;
};

#endif  // SSID_MANAGER_H
