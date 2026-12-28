// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "Bridge.h"
#include <atomic>
#include <functional>
#include <memory>
namespace nexus::invites
{
// Core can still be resolving the authenticated player at the first UI call.
// Only retry this read-only handshake. A presentation or a send is never replayed.
template<class Active>
HRESULT PickerHello( Transport &bridge, UINT64 owner, UINT32 title, Active active, DWORD waitMs = 20000 )
{
    const std::vector<std::string> hello{ "hello", std::to_string( owner ), std::to_string( title ) };
    std::vector<std::string> reply;
    const auto deadline = GetTickCount64() + waitMs;
    while ( active() )
    {
        if ( GetTickCount64() >= deadline ) return HRESULT_FROM_WIN32( ERROR_TIMEOUT );
        const auto hr = bridge.Exchange( hello, reply );
        if ( GetTickCount64() >= deadline ) return HRESULT_FROM_WIN32( ERROR_TIMEOUT );
        if ( hr != E_PENDING ) return hr == S_OK || FAILED( hr ) ? hr : E_FAIL;
        Sleep( 250 );
    }
    return E_ABORT;
}
// Internal async UI scheduling. The task owns any request/user resources and
// must finish before the caller's block is completed. Not a DLL export.
using DialogTask = std::function<HRESULT( const std::atomic<bool> & )>;
using PlayerResults = std::shared_ptr<std::vector<UINT64>>;
HRESULT ScheduleDialog( XAsyncBlock *async, bool activity, DialogTask task, PlayerResults players = {} );
HRESULT PlayerResultCount( XAsyncBlock *async, UINT32 *count );
HRESULT PlayerResult( XAsyncBlock *async, UINT32 capacity, UINT64 *players, UINT32 *used );
}
