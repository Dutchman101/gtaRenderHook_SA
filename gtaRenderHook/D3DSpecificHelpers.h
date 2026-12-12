#pragma once
#include "CDebug.h"
#include <cstdio>
// Fixed buffer on purpose: this is thrown on D3D failure, often an out-of-memory one, so it cant allocate.
class CD3DApiFailure
{
  public:
    explicit CD3DApiFailure( const char* message ) noexcept
    {
        size_t written = 0;
        if ( message != nullptr )
        {
            for ( ; written + 1 < sizeof( m_szMessage ) && message[written] != '\0'; ++written )
                m_szMessage[written] = message[written];
        }
        m_szMessage[written] = '\0';
    }
    const char* what() const noexcept { return m_szMessage; }

  private:
    char m_szMessage[256]{};
};

// No heap on this path: call sites pass literals, and the code line is formatted on the stack because a failed allocation cant report itself.
inline void CALL_D3D_API( HRESULT callResult, const char* errorMessage )
{
    if ( FAILED( callResult ) )
    {
        char codeLine[64];
        std::snprintf( codeLine, sizeof( codeLine ), "ERROR_CODE:%ld\n", static_cast<long>( callResult ) );
        MessageBoxA( nullptr, errorMessage, "RUNTIME ERROR", 0 );
        g_pDebug->printMsg( errorMessage, 0 );
        // TODO: add more readable results(for ex. convert HRESULT to string, based on result description)
        g_pDebug->printError( codeLine );
        // Throw stays here: call sites dont inspect the result and depend on a failed call stopping before a half-created resource is used.
        throw CD3DApiFailure( errorMessage );
    }
}

inline bool CALL_D3D_API_SILENT( HRESULT callResult, const char* errorMessage )
{
    if ( FAILED( callResult ) )
    {
        g_pDebug->printMsg( errorMessage, 0 );
        // TODO: add more readable results(for ex. convert HRESULT to string, based on result description)
        g_pDebug->printMsg( "ERROR_CODE:" + std::to_string( callResult ), 0 );
        MessageBoxA( nullptr, errorMessage, "RUNTIME SILENT ERROR", 0 );
        return false;
    }
    return true;
}