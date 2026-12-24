#pragma once

#include <windows.h>
#include <cmath>

// Reading the driver can block. Ask for the latest target after the read,
// and hold no application locks during either Core Audio call.
template<class Volume, class GetTarget>
HRESULT EnforceVolume(Volume& volume, const GUID& context, GetTarget getTarget) {
    float current = 0.0f;
    HRESULT hr = volume.GetMasterVolumeLevelScalar(&current);
    if (FAILED(hr)) return hr;
    float target;
    if (!getTarget(target) || std::abs(current - target) <= 0.001f) return S_OK;
    return volume.SetMasterVolumeLevelScalar(target, &context);
}
