#pragma once

#include <windows.h>
#include <wrl/wrappers/corewrappers.h>
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

class AudioManager {
public:
    ~AudioManager();
    bool Initialize();
    void Shutdown();
    void Configure(float volume, bool enabled);

private:
    void Run(std::promise<bool> started);

    // Only the worker accesses Core Audio. UI changes replace the pending state.
    std::shared_ptr<Microsoft::WRL::Wrappers::Event> m_wake;
    std::atomic<bool> m_stopping{false};
    std::thread m_worker;
    std::mutex m_mutex;
    float m_volume = 1.0f;
    bool m_enabled = false;
};
