#pragma once
#include <atomic>

namespace RemakeWeather
{
    inline std::atomic_bool replacingPrecipitation{false};
    // [remake] Session-only A/B switch. Never override an explicit config disable.
    inline std::atomic_bool forceNative{false};
    inline std::atomic<int> profile{0};
    inline std::atomic<float> sunlight{-1.f};
    inline std::atomic_bool nativePrecipitation{false};
}
