#include "AudioManager.hpp"
#include "VolumeControl.hpp"
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <wrl/implements.h>
#include <algorithm>
#include <cmath>
#include <cwchar>

namespace {
using namespace Microsoft::WRL;
using Microsoft::WRL::Wrappers::Event;

constexpr DWORD kRetryMs = 2000;
constexpr DWORD kHealthCheckMs = 30000;
constexpr GUID kContext = { 0xa316e243, 0x764d, 0x4700, { 0x94, 0x23, 0x93, 0xe1, 0x3, 0xf, 0x55, 0x22 } };

void LogFailure(const wchar_t* operation, HRESULT result) {
    if (FAILED(result)) {
        wchar_t message[160] = {};
        swprintf_s(message, L"MicGainControl: %s failed (0x%08X)\n", operation,
            static_cast<unsigned int>(result));
        OutputDebugStringW(message);
    }
}

// This COM object owns only the wake event. A late callback cannot access
// the application, the window, or a released endpoint.
class Notifications final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
    IAudioEndpointVolumeCallback, IMMNotificationClient> {
public:
    explicit Notifications(const std::shared_ptr<Event>& wake) : m_wake(wake) {}

    bool TakeDeviceChange() { return m_deviceChanged.exchange(false); }

    STDMETHODIMP OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA data) override {
        if (!data) return E_INVALIDARG;
        if (data->guidEventContext != kContext) SetEvent(m_wake->Get());
        return S_OK;
    }

    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        return flow == eCapture && role == eConsole ? DeviceChanged() : S_OK;
    }

    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return DeviceChanged(); }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return DeviceChanged(); }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return DeviceChanged(); }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    HRESULT DeviceChanged() {
        m_deviceChanged = true;
        SetEvent(m_wake->Get());
        return S_OK;
    }

    std::shared_ptr<Event> m_wake;
    std::atomic<bool> m_deviceChanged{true};
};

class Endpoint {
public:
    explicit Endpoint(Notifications* notifications) : m_notifications(notifications) {}
    ~Endpoint() { Reset(); }

    void Reset() {
        Disconnect();
        if (m_enumerator) {
            LogFailure(L"UnregisterEndpointNotificationCallback",
                m_enumerator->UnregisterEndpointNotificationCallback(m_notifications.Get()));
            m_enumerator.Reset();
        }
    }

    HRESULT Refresh() {
        if (!m_enumerator) {
            ComPtr<IMMDeviceEnumerator> enumerator;
            HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(enumerator.GetAddressOf()));
            if (FAILED(hr)) return hr;
            hr = enumerator->RegisterEndpointNotificationCallback(m_notifications.Get());
            if (FAILED(hr)) return hr;
            m_enumerator = std::move(enumerator);
        }

        ComPtr<IMMDevice> device;
        HRESULT hr = m_enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
        if (FAILED(hr)) {
            Disconnect();
            return hr;
        }

        LPWSTR id = nullptr;
        hr = device->GetId(&id);
        if (FAILED(hr)) return hr;
        std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> deviceId(id, CoTaskMemFree);
        // Unrelated device events must not tear down the current microphone.
        if (m_id && wcscmp(m_id.get(), id) == 0) return S_OK;

        Disconnect();
        ComPtr<IAudioEndpointVolume> volume;
        hr = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(volume.GetAddressOf()));
        if (FAILED(hr)) return hr;
        hr = volume->RegisterControlChangeNotify(m_notifications.Get());
        if (FAILED(hr)) return hr;
        m_volume = std::move(volume);
        m_id = std::move(deviceId);
        return S_OK;
    }

    IAudioEndpointVolume* Volume() const { return m_volume.Get(); }

private:
    void Disconnect() {
        if (m_volume) {
            LogFailure(L"UnregisterControlChangeNotify",
                m_volume->UnregisterControlChangeNotify(m_notifications.Get()));
            m_volume.Reset();
        }
        m_id.reset();
    }

    ComPtr<Notifications> m_notifications;
    ComPtr<IMMDeviceEnumerator> m_enumerator;
    ComPtr<IAudioEndpointVolume> m_volume;
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> m_id{nullptr, CoTaskMemFree};
};
}

AudioManager::~AudioManager() {
    Shutdown();
}

bool AudioManager::Initialize() {
    if (m_worker.joinable()) return false;
    m_stopping = false;
    try {
        m_wake = std::make_shared<Event>();
        m_wake->Attach(CreateEventW(nullptr, FALSE, TRUE, nullptr));
        if (!m_wake->Get()) return false;
        std::promise<bool> started;
        auto ready = started.get_future();
        m_worker = std::thread(&AudioManager::Run, this, std::move(started));
        return ready.get();
    } catch (...) {
        return false;
    }
}

void AudioManager::Shutdown() {
    m_stopping = true;
    if (m_worker.joinable()) {
        SetEvent(m_wake->Get());
        m_worker.join();
    }
    m_wake.reset();
}

void AudioManager::Configure(float volume, bool enabled) {
    if (!std::isfinite(volume)) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (volume == m_volume && enabled == m_enabled) return;
        m_volume = std::clamp(volume, 0.0f, 1.0f);
        m_enabled = enabled;
    }
    if (m_wake) SetEvent(m_wake->Get());
}

void AudioManager::Run(std::promise<bool> started) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(init)) {
        started.set_value(false);
        LogFailure(L"CoInitializeEx", init);
        return;
    }

    {
        auto notifications = Make<Notifications>(m_wake);
        started.set_value(notifications.Get() != nullptr);
        if (notifications) {
            Endpoint endpoint(notifications.Get());
            DWORD timeout = INFINITE;
            while (!m_stopping) {
                const DWORD wait = WaitForSingleObject(m_wake->Get(), timeout);
                if (m_stopping || wait == WAIT_FAILED) break;
                const bool changed = notifications->TakeDeviceChange();
                bool enabled;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    enabled = m_enabled;
                }
                if (!enabled) {
                    endpoint.Reset();
                    timeout = INFINITE;
                    continue;
                }

                // Recheck on enable, device events and a slow health check in
                // case the audio service restarted without sending a callback.
                HRESULT hr = S_OK;
                if (changed || wait == WAIT_TIMEOUT || !endpoint.Volume()) {
                    hr = endpoint.Refresh();
                }
                if (SUCCEEDED(hr)) {
                    hr = EnforceVolume(*endpoint.Volume(), kContext, [this](float& target) {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (!m_enabled || m_stopping) return false;
                        target = m_volume;
                        return true;
                    });
                }
                if (FAILED(hr)) {
                    if (hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
                        LogFailure(L"microphone update", hr);
                        endpoint.Reset();
                    }
                    timeout = kRetryMs;
                } else {
                    timeout = kHealthCheckMs;
                }
            }
        }
    }
    CoUninitialize();
}
