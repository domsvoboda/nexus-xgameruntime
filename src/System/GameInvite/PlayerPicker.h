// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "Dialog.h"
#include "../../Runtime/Configuration.h"
#include <charconv>
#include <set>

namespace nexus::invites
{
// Selection only. This protocol never dispatches an invitation, even if a peer
// does not support it. All game-owned inputs are copied before returning.
struct PlayerPicker
{
    std::set<UINT64> allowed;
    UINT32 minimum{}, maximum{};
    std::vector<std::string> present;

    bool Prepare( const char *prompt, UINT32 count, const UINT64 *players, UINT32 initialCount,
                  const UINT64 *initial, UINT32 min, UINT32 max )
    {
        // A CSV with N nonempty IDs requires at least 2*N-1 bytes (NXSI field limit 8192).
        if ( !prompt || !players || !count || count > 4096 || ( initialCount && !initial ) ||
             !max || min > max || min > count || initialCount > count || initialCount > max ) return false;
        const auto size = strnlen( prompt, 8193 );
        if ( size > 8192 || ( size && !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, prompt, static_cast<int>( size ), nullptr, 0 ) ) ) return false;
        for ( size_t i = 0; i < size; ++i )
        {
            const auto c = static_cast<unsigned char>( prompt[i] );
            if ( ( c < 32 && c != '\r' && c != '\n' && c != '\t' ) || c == 127 ) return false;
            if ( c == 0xc2 && static_cast<unsigned char>( prompt[i + 1] ) <= 0x9f ) return false;
        }
        minimum = min; maximum = max;
        present = { "present-players-v1", "", prompt, std::to_string( min ), std::to_string( max ), "", "" };
        std::set<UINT64> selected;
        for ( UINT32 i = 0; i < count; ++i )
        {
            if ( !players[i] || !allowed.insert( players[i] ).second ) return false;
            if ( i ) present[5] += ',';
            present[5] += std::to_string( players[i] );
            if ( present[5].size() > 8192 ) return false;
        }
        for ( UINT32 i = 0; i < initialCount; ++i )
        {
            if ( !allowed.contains( initial[i] ) || !selected.insert( initial[i] ).second ) return false;
            if ( i ) present[6] += ',';
            present[6] += std::to_string( initial[i] );
        }
        return true;
    }

    HRESULT Decode( const std::string &csv, std::vector<UINT64> &result ) const
    {
        if ( csv.size() > 8192 ) return E_INVALIDARG;
        std::vector<UINT64> values;
        std::set<UINT64> seen;
        const auto end = csv.data() + csv.size();
        for ( auto p = csv.data(); p != end; )
        {
            UINT64 value{};
            const auto parsed = std::from_chars( p, end, value );
            if ( *p == '0' || parsed.ec != std::errc{} || !allowed.contains( value ) ||
                 !seen.insert( value ).second || values.size() >= maximum ) return E_INVALIDARG;
            values.push_back( value );
            if ( parsed.ptr == end ) break;
            if ( *parsed.ptr != ',' || parsed.ptr + 1 == end ) return E_INVALIDARG;
            p = parsed.ptr + 1;
        }
        if ( values.size() < minimum ) return E_INVALIDARG;
        result = std::move( values );
        return S_OK;
    }

    template<class Active>
    HRESULT Run( Transport &bridge, UINT64 owner, UINT32 title, Active active, std::vector<UINT64> &result ) const
    {
        std::vector<std::string> reply;
        const std::vector<std::string> poll{ "selection-players-v1", present[1] }, cancel{ "cancel-players-v1", present[1] };
        auto hr = PickerHello( bridge, owner, title, active );
        if ( FAILED( hr ) ) return hr;
        if ( !active() ) return E_ABORT;
        hr = bridge.Exchange( present, reply );
        if ( hr != S_OK ) return hr == E_PENDING ? E_ABORT : FAILED( hr ) ? hr : E_FAIL;
        const auto deadline = GetTickCount64() + 180000;
        while ( active() && GetTickCount64() < deadline )
        {
            reply.clear();
            hr = bridge.Exchange( poll, reply );
            if ( hr == E_PENDING ) { Sleep( 200 ); continue; }
            if ( !active() || GetTickCount64() >= deadline ) break;
            if ( hr == S_OK ) return reply.size() == 1 ? Decode( reply[0], result ) : E_INVALIDARG;
            bridge.Exchange( cancel, reply );
            return FAILED( hr ) ? hr : E_FAIL;
        }
        bridge.Exchange( cancel, reply );
        return E_ABORT;
    }
};

inline HRESULT ShowPlayers( XAsyncBlock *async, XUserHandle user, const char *prompt, UINT32 count, const UINT64 *players,
                            UINT32 initialCount, const UINT64 *initial, UINT32 minimum, UINT32 maximum )
try
{
    if ( !async || !user ) return E_INVALIDARG;
    auto picker = std::make_shared<PlayerPicker>();
    if ( !picker->Prepare( prompt, count, players, initialCount, initial, minimum, maximum ) ) return E_INVALIDARG;
    if ( !BridgeAvailable() ) return E_NOTIMPL;
    const auto *config = nexus::GetGameConfiguration();
    if ( !config || !config->titleId || !xuser_is_current_account( user ) ) return E_ACCESSDENIED;
    picker->present[1] = NewId();
    if ( picker->present[1].empty() ) return E_FAIL;
    XUserHandle copy{};
    const auto hr = x_user_impl->XUserDuplicateHandle( user, &copy );
    if ( FAILED( hr ) ) return hr;
    const std::shared_ptr<XUser> held( copy, []( XUserHandle handle ) { x_user_impl->XUserCloseHandle( handle ); } );
    auto result = std::make_shared<std::vector<UINT64>>();
    return ScheduleDialog( async, false, [picker, held, title = config->titleId, result]( const std::atomic<bool> &canceled ) {
        return picker->Run( GetBridge(), xuser_get_xuid( held.get() ), title,
                            [&] { return !canceled && xuser_is_current_account( held.get() ); }, *result );
    }, result );
}
catch ( ... ) { return E_OUTOFMEMORY; }
}
