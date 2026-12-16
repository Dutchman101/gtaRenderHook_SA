#pragma once

#include "MtaPerfTypes.h"
#include <array>

namespace MtaPerf
{
    class RouteMetrics final
    {
    public:
        RouteMetrics() noexcept = default;

        void IncrementFrame() noexcept;
        std::uint64_t Frames() const noexcept;

        void Increment( RouteCounter counter ) noexcept;
        std::uint64_t Counter( RouteCounter counter ) const noexcept;

        void SetFlag( RouteFlag flag, bool value ) noexcept;
        bool Flag( RouteFlag flag ) const noexcept;

        void SetDeviceResult( DeviceResultField field, std::int32_t result ) noexcept;
        std::int32_t DeviceResult( DeviceResultField field ) const noexcept;

    private:
        std::uint64_t frames_ = 0;
        std::array<std::uint64_t, kRouteCounterCount> counters_{};
        std::array<bool, kRouteFlagCount> flags_{};
        std::array<std::int32_t, kDeviceResultFieldCount> deviceResults_{};
    };
}
