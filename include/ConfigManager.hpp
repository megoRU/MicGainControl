#pragma once

#include <windows.h>
#include <wrl/wrappers/corewrappers.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

struct Config {
    float microphoneVolume = 1.0f;
    bool enabled = true;
};

bool ParseConfig(std::string_view json, Config& config);

class ConfigManager {
public:
    ConfigManager();
    explicit ConfigManager(std::wstring path);
    ~ConfigManager();

    bool Load();
    Config GetConfig() const;
    void SetEnabled(bool enabled);
    void SetMicrophoneVolume(float volume);

    bool StartWatching(std::function<void()> changed);
    void StopWatching();

private:
    bool Reload();
    void WatchThread();
    bool WritePending();
    void QueueSaveLocked();

    const std::wstring m_configPath;
    mutable std::mutex m_mutex;
    Config m_config;
    bool m_dirty = false;
    std::function<void()> m_changed;

    Microsoft::WRL::Wrappers::Event m_wake;
    std::atomic<bool> m_stopping{false};
    std::thread m_worker;
};
