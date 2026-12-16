#include "stdafx.h"
#include "SettingsHolder.h"
#include "MtaPerfSettings.h"

namespace
{
    class MtaProfilingSettingsBlock final : public SettingsBlock
    {
    public:
        MtaProfilingSettingsBlock()
            : m_enabledField( "Enabled", true, false, false, "MtaProfiling", false )
        {
            m_sName = "MtaProfiling";
            m_aFields["Enabled"] = &m_enabledField;
            Reset();
        }

        void Load( const tinyxml2::XMLDocument& doc ) override
        {
            SettingsBlock::Reset();
            SettingsBlock::Load( doc );
            MtaPerf::SetEnabled( GetToggleField( "Enabled" ) );
        }

        void Reset() override
        {
            SettingsBlock::Reset();
            MtaPerf::SetEnabled( GetToggleField( "Enabled" ) );
        }

    private:
        ToggleSField m_enabledField;
    };

    MtaProfilingSettingsBlock gMtaProfilingSettings;
}

namespace MtaPerf
{
    void SetEnabled( bool enabled ) noexcept
    {
        Detail::g_enabled.store( enabled, std::memory_order_release );
    }
}
