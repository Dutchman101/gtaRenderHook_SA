#pragma once

#include <atomic>

namespace MtaPerf
{
    namespace Detail
    {
        inline std::atomic<bool> g_enabled{ false };
    }

    inline bool IsEnabled() noexcept
    {
        return Detail::g_enabled.load( std::memory_order_acquire );
    }

    void SetEnabled( bool enabled ) noexcept;
}
