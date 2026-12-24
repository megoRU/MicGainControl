#include "ConfigManager.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <shlobj.h>
#include <utility>

namespace fs = std::filesystem;
using Microsoft::WRL::Wrappers::Event;
using Microsoft::WRL::Wrappers::FileHandle;

namespace {
std::wstring DefaultPath() {
    PWSTR path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &path))) {
        const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> profile(path, CoTaskMemFree);
        return std::wstring(path) + L"\\.MicGainControl.json";
    }
    std::wstring exe(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!length || length >= exe.size()) return {};
    exe.resize(length);
    return (fs::path(exe).parent_path() / L".MicGainControl.json").wstring();
}

bool WriteFileAtomically(const fs::path& path, const Config& config) {
    const fs::path temporary = path.wstring() + L".tmp";
    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
    if (!stream) return false;
    stream << "{\n  \"microphoneVolume\": " << std::lround(config.microphoneVolume * 100.0f)
           << ",\n  \"enabled\": " << (config.enabled ? "true" : "false") << "\n}\n";
    stream.close();
    if (stream && MoveFileExW(temporary.c_str(), path.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(temporary.c_str());
    return false;
}

// One outstanding read at a time. Always drain it before releasing its storage.
class DirectoryWatch {
public:
    ~DirectoryWatch() {
        if (m_pending) {
            CancelIoEx(m_directory.Get(), &m_io);
            DWORD ignored = 0;
            GetOverlappedResult(m_directory.Get(), &m_io, &ignored, TRUE);
        }
    }

    HANDLE Start(const fs::path& path) {
        if (m_pending) return m_event.Get();
        if (!m_event.Get()) return nullptr;
        if (!m_directory.IsValid()) {
            m_directory.Attach(CreateFileW(path.c_str(), FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
            if (!m_directory.IsValid()) return nullptr;
        }

        ResetEvent(m_event.Get());
        m_io = {};
        m_io.hEvent = m_event.Get();
        m_pending = ReadDirectoryChangesW(m_directory.Get(), m_buffer.data(),
            static_cast<DWORD>(m_buffer.size()), FALSE,
            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME,
            nullptr, &m_io, nullptr) || GetLastError() == ERROR_IO_PENDING;
        if (!m_pending) m_directory.Close();
        return m_pending ? m_event.Get() : nullptr;
    }

    bool Changed(const std::wstring& name) {
        DWORD bytes = 0;
        m_pending = false;
        if (!GetOverlappedResult(m_directory.Get(), &m_io, &bytes, FALSE)) {
            m_directory.Close();
            return true;
        }
        if (!bytes) return true; // Overflow: rescan the configuration.
        for (DWORD offset = 0; offset < bytes;) {
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(m_buffer.data() + offset);
            const size_t count = info->FileNameLength / sizeof(wchar_t);
            if (count == name.size() && _wcsnicmp(info->FileName, name.c_str(), count) == 0) return true;
            if (info->NextEntryOffset == 0) break;
            offset += info->NextEntryOffset;
        }
        return false;
    }

private:
    FileHandle m_directory;
    Event m_event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED m_io{};
    alignas(DWORD) std::array<BYTE, 16 * 1024> m_buffer{};
    bool m_pending = false;
};
}

ConfigManager::ConfigManager() : ConfigManager(DefaultPath()) {}

ConfigManager::ConfigManager(std::wstring path) :
    m_configPath(std::move(path)), m_wake(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

ConfigManager::~ConfigManager() {
    StopWatching();
}

bool ConfigManager::Load() {
    if (Reload()) return true;
    // Do not force 100% on startup if the user's settings are unreadable.
    std::lock_guard<std::mutex> lock(m_mutex);
    m_config.enabled = false;
    return false;
}

bool ConfigManager::Reload() {
    if (m_configPath.empty()) return false;
    std::error_code error;
    if (!fs::exists(m_configPath, error)) {
        if (error) return false;
        std::lock_guard<std::mutex> lock(m_mutex);
        QueueSaveLocked();
        return true;
    }

    std::ifstream stream(fs::path(m_configPath), std::ios::binary);
    if (!stream) return false;
    constexpr size_t limit = 16 * 1024;
    std::array<char, limit + 1> buffer;
    stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (stream.bad() || !stream.eof()) return false;
    Config loaded;
    if (!ParseConfig({buffer.data(), static_cast<size_t>(stream.gcount())}, loaded)) return false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // The worker serializes disk reads and writes. A newer UI edit wins
        // over a read that was already in flight.
        if (m_dirty || (loaded.enabled == m_config.enabled &&
            loaded.microphoneVolume == m_config.microphoneVolume)) return true;
        m_config = loaded;
    }
    if (m_changed) m_changed();
    return true;
}

Config ConfigManager::GetConfig() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_config;
}

void ConfigManager::QueueSaveLocked() {
    // Match the exact whole-percent representation written to disk.
    m_config.microphoneVolume = std::round(m_config.microphoneVolume * 100.0f) / 100.0f;
    m_dirty = true;
    if (m_wake.Get()) SetEvent(m_wake.Get());
}

void ConfigManager::SetEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_config.enabled == enabled) return;
    m_config.enabled = enabled;
    QueueSaveLocked();
}

void ConfigManager::SetMicrophoneVolume(float volume) {
    if (!std::isfinite(volume)) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    volume = std::clamp(volume, 0.0f, 1.0f);
    if (m_config.microphoneVolume == volume) return;
    m_config.microphoneVolume = volume;
    QueueSaveLocked();
}

bool ConfigManager::WritePending() {
    Config snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_dirty) return true;
        snapshot = m_config;
    }
    if (!WriteFileAtomically(m_configPath, snapshot)) {
        OutputDebugStringW(L"MicGainControl: configuration save failed.\n");
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (snapshot.enabled == m_config.enabled && snapshot.microphoneVolume == m_config.microphoneVolume)
        m_dirty = false;
    return true;
}

bool ConfigManager::StartWatching(std::function<void()> changed) {
    if (!m_wake.Get() || m_configPath.empty() || m_worker.joinable()) return false;
    m_changed = std::move(changed);
    m_stopping = false;
    try {
        m_worker = std::thread(&ConfigManager::WatchThread, this);
        return true;
    } catch (...) {
        m_changed = {};
        return false;
    }
}

void ConfigManager::StopWatching() {
    if (!m_worker.joinable()) return;
    m_stopping = true;
    SetEvent(m_wake.Get());
    m_worker.join();
    m_changed = {};
}

void ConfigManager::WatchThread() {
    const fs::path file(m_configPath);
    const auto directory = file.parent_path();
    const auto name = file.filename().wstring();
    DirectoryWatch watch;
    ULONGLONG readAt = GetTickCount64(); // Close the gap between Load and StartWatching.
    ULONGLONG writeAt = 0;
    while (!m_stopping) {
        HANDLE handles[] = {m_wake.Get(), watch.Start(directory)};
        const auto now = GetTickCount64();
        if (writeAt && now >= writeAt) {
            writeAt = WritePending() ? 0 : GetTickCount64() + 2000;
        }
        if (readAt && now >= readAt) {
            Reload();
            readAt = 0;
        }
        // Poll only when directory notifications are unavailable.
        if (!handles[1] && !readAt) readAt = now + 2000;
        const auto next = readAt && writeAt ? (std::min)(readAt, writeAt) : (std::max)(readAt, writeAt);
        const auto current = GetTickCount64();
        const DWORD timeout = !next ? INFINITE : next <= current ? 0 : static_cast<DWORD>(next - current);
        const DWORD wait = WaitForMultipleObjects(handles[1] ? 2 : 1, handles, FALSE, timeout);
        if (wait == WAIT_OBJECT_0) {
            if (!m_stopping) writeAt = WritePending() ? 0 : GetTickCount64() + 2000;
        } else if (wait == WAIT_OBJECT_0 + 1) {
            if (watch.Changed(name)) readAt = GetTickCount64() + 100;
        } else if (wait != WAIT_TIMEOUT) {
            OutputDebugStringW(L"MicGainControl: configuration watcher failed.\n");
            break;
        }
    }
    WritePending();
}
