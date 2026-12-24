#include "ConfigManager.hpp"
#include "VolumeControl.hpp"
#include "AudioManager.hpp"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void TestVolume() {
    // No mute methods: changing system mute would break this test at compile time.
    struct Driver {
        bool enabled = true;
        bool disableDuringRead = false;
        int writes = 0;
        HRESULT readResult = S_OK;
        float level = 0.5f;

        HRESULT GetMasterVolumeLevelScalar(float* value) {
            if (disableDuringRead) enabled = false;
            *value = level;
            return readResult;
        }

        HRESULT SetMasterVolumeLevelScalar(float target, const GUID*) {
            ++writes;
            level = target;
            return S_OK;
        }
    } driver;
    const auto apply = [&] {
        return EnforceVolume(driver, GUID_NULL, [&](float& target) {
            target = 0.75f;
            return driver.enabled;
        });
    };
    driver.readResult = E_FAIL;
    Check(apply() == E_FAIL && !driver.writes, "read error ignored");
    driver.readResult = S_OK;
    driver.disableDuringRead = true;
    Check(apply() == S_OK && !driver.writes, "disabled during read");
    driver.disableDuringRead = false;
    driver.enabled = true;
    Check(apply() == S_OK && driver.level == 0.75f && driver.writes == 1, "wrong target");
    Check(apply() == S_OK && driver.writes == 1, "redundant driver write");

    AudioManager audio;
    for (int i = 0; i < 10; ++i) {
        audio.Configure(0.5f, false);
        Check(audio.Initialize(), "COM worker start");
        audio.Shutdown();
    }
}

void TestParsing() {
    Config config;
    for (const auto& test : {std::pair{"0", 0}, {"1", 1}, {"1.0", 100}, {"0.85", 85},
                            {"85", 85}, {"85.0", 85}, {"100", 100}, {"7e-1", 70}}) {
        const auto text = std::string("\xEF\xBB\xBF { \"enabled\": false, \"microphoneVolume\": ") +
            test.first + " }\n";
        Check(ParseConfig(text, config), test.first);
        Check(!config.enabled && std::lround(config.microphoneVolume * 100) == test.second, test.first);
    }

    for (auto invalid : {"{}", "{\"enabled\":true}", "{\"microphoneVolume\":80}",
             R"({"enabled":true,"microphoneVolume":})",
             R"({"enabled":true,"microphoneVolume":80,})",
             R"({"enabled":true,"enabled":false,"microphoneVolume":80})",
             R"({"enabled":true,"microphoneVolume":80} trailing)",
             R"({"enabled":true "microphoneVolume":80})",
             R"({"enabled":true,"microphoneVolume":101})",
             R"({"enabled":true,"microphoneVolume":-1})",
             R"({"enabled":true,"microphoneVolume":1.1})",
             R"({"enabled":true,"microphoneVolume":01})",
             R"({"enabled":true,"microphoneVolume":1.e0})",
             R"({"enabled":true,"microphoneVolume":NaN})",
             R"({"enabled":"false","microphoneVolume":80})"}) {
        Check(!ParseConfig(invalid, config), invalid);
        Check(!config.enabled && std::lround(config.microphoneVolume * 100) == 70,
            "invalid input changed config");
    }
}

template<class Predicate>
void WaitUntil(Predicate ready, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (!ready()) {
        Check(std::chrono::steady_clock::now() < deadline, message);
        std::this_thread::sleep_for(25ms);
    }
}

void TestFiles(const fs::path& path) {
    std::atomic<int> changes{0};
    ConfigManager manager(path.wstring());
    std::ofstream(path, std::ios::binary) << std::string(16385, ' ');
    Check(!manager.Load() && !manager.GetConfig().enabled, "oversized file enabled control");
    fs::remove(path);
    Check(manager.Load(), "missing file");
    Check(manager.StartWatching([&changes] { ++changes; }), "worker start");
    WaitUntil([&] { return fs::exists(path); }, "first save");
    manager.SetMicrophoneVolume(0.37f);
    WaitUntil([&] {
        ConfigManager disk(path.wstring());
        return disk.Load() && disk.GetConfig().microphoneVolume == 0.37f;
    }, "volume not persisted");
    std::this_thread::sleep_for(300ms);
    Check(changes == 0, "own save triggered external update");

    std::ofstream(path) << R"({"enabled":false,"microphoneVolume":64})";
    WaitUntil([&] { return changes == 1; }, "external update missing");
    Check(!manager.GetConfig().enabled && manager.GetConfig().microphoneVolume == 0.64f,
        "external settings lost");
    std::ofstream(path) << "{}";
    std::this_thread::sleep_for(300ms);
    Check(changes == 1 && !manager.GetConfig().enabled, "malformed update applied");

    // Block the temporary file, then remove the obstacle without making another UI edit.
    const fs::path temp = path.wstring() + L".tmp";
    fs::create_directory(temp);
    manager.SetEnabled(true);
    std::this_thread::sleep_for(400ms);
    fs::remove(temp);
    WaitUntil([&] {
        ConfigManager disk(path.wstring());
        return disk.Load() && disk.GetConfig().enabled && disk.GetConfig().microphoneVolume == 0.64f;
    }, "save did not retry");

    for (int i = 0; i < 100; ++i) manager.SetMicrophoneVolume(i / 100.0f);
    manager.SetEnabled(false);
    manager.StopWatching();
    ConfigManager disk(path.wstring());
    Check(disk.Load() && !disk.GetConfig().enabled && disk.GetConfig().microphoneVolume == 0.99f,
        "shutdown lost latest edit");
    Check(!fs::exists(temp), "temporary file left behind");
}
}

int main() {
    try {
        TestVolume();
        TestParsing();
        const auto directory = fs::temp_directory_path() /
            (L"MicGainControl-tests-" + std::to_wstring(GetCurrentProcessId()));
        Check(fs::create_directory(directory), "test directory exists");
        const auto path = directory / L"settings.json";
        TestFiles(path);
        fs::remove(path);
        fs::remove(directory);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
