#pragma once

#include "MtaPerfProfiler.h"
#include "MtaPerfSettings.h"
#include <string>

namespace MtaPerf
{
    class RecordSink
    {
    public:
        virtual ~RecordSink() = default;
        virtual bool CanRecord() const noexcept = 0;
        virtual bool Write( const std::string& line ) noexcept = 0;
    };

    void ReportAndReset( RecordSink& sink ) noexcept;

    inline void OnFrameBoundary( RecordSink& sink ) noexcept
    {
        if ( IsEnabled() && Profiler::Instance().RecordFrame() )
            ReportAndReset( sink );
    }
}
