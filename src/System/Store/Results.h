/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Typed XAsync consumers. These do not start a transaction, create an
 * entitlement or make an absent UI/download provider available. */
#pragma once
#include "../Threading/AsyncIdentity.h"

namespace store_result
{
inline constexpr char balance{}, fulfillment{}, purchase{}, review{}, redeem{}, gifting{}, associated{}, product_page{};
inline constexpr char download{}, install_updates{}, install_packages{}, selected_updates{};

inline HRESULT status( XAsyncBlock *async, const void *identity )
{
    SIZE_T size;
    HRESULT hr = nexus::GetAsyncResultSizeForIdentity( async, identity, &size );
    return SUCCEEDED( hr ) && size ? E_UNEXPECTED : hr;
}

template<class T>
HRESULT count( XAsyncBlock *async, const void *identity, UINT32 *out )
{
    if ( !out ) return E_INVALIDARG;
    *out = 0;
    SIZE_T size;
    HRESULT hr = nexus::GetAsyncResultSizeForIdentity( async, identity, &size );
    if ( FAILED( hr ) ) return hr;
    if ( size % sizeof( T ) || size / sizeof( T ) > UINT32_MAX ) return E_UNEXPECTED;
    *out = static_cast<UINT32>( size / sizeof( T ) );
    return hr;
}

template<class T>
HRESULT read( XAsyncBlock *async, const void *identity, UINT32 capacity, T *out, bool scalar = false )
{
    if ( capacity && !out ) return E_INVALIDARG;
    UINT32 needed;
    HRESULT hr = count<T>( async, identity, &needed );
    if ( FAILED( hr ) ) return hr;
    if ( scalar && needed != 1 ) return E_UNEXPECTED;
    if ( capacity < needed ) return E_NOT_SUFFICIENT_BUFFER;
    if ( !needed ) return hr;
    return x_threading_impl->XAsyncGetResult( async, identity, needed * sizeof( T ), out, nullptr );
}
}
