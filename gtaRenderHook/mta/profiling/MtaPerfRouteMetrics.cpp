#include "stdafx.h"
#include "MtaPerfRouteMetrics.h"

namespace MtaPerf
{
    void RouteMetrics::IncrementFrame() noexcept
    {
        ++frames_;
    }

    std::uint64_t RouteMetrics::Frames() const noexcept
    {
        return frames_;
    }

    void RouteMetrics::Increment( RouteCounter counter ) noexcept
    {
        const auto index = ToIndex( counter );
        if ( index < counters_.size() )
            ++counters_[index];
    }

    std::uint64_t RouteMetrics::Counter( RouteCounter counter ) const noexcept
    {
        const auto index = ToIndex( counter );
        return index < counters_.size() ? counters_[index] : 0;
    }

    void RouteMetrics::SetFlag( RouteFlag flag, bool value ) noexcept
    {
        const auto index = ToIndex( flag );
        if ( index < flags_.size() )
            flags_[index] = value;
    }

    bool RouteMetrics::Flag( RouteFlag flag ) const noexcept
    {
        const auto index = ToIndex( flag );
        return index < flags_.size() && flags_[index];
    }

    void RouteMetrics::SetDeviceResult( DeviceResultField field, std::int32_t result ) noexcept
    {
        const auto index = ToIndex( field );
        if ( index < deviceResults_.size() )
            deviceResults_[index] = result;
    }

    std::int32_t RouteMetrics::DeviceResult( DeviceResultField field ) const noexcept
    {
        const auto index = ToIndex( field );
        return index < deviceResults_.size() ? deviceResults_[index] : 0;
    }
}
