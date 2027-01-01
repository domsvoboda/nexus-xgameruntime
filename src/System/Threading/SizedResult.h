// SPDX-License-Identifier: MIT
#pragma once
#include <xasyncprovider.h>
#include "AsyncIdentity.h"

namespace nexus
{
// Some typed readers support retry. Check their caller's capacity before the
// one-shot XAsyncGetResult, not in the provider after ownership has moved.
inline HRESULT ReadWithCapacity( IXThreadingImpl *threads, XAsyncBlock *async, const void *identity,
                                 SIZE_T required, SIZE_T size, void *buffer, SIZE_T *used )
{
    if ( required && !buffer ) return E_INVALIDARG;
    if ( size < required ) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    return threads->XAsyncGetResult( async, identity, size, buffer, used );
}
inline HRESULT ReadSizedResult( IXThreadingImpl *threads, XAsyncBlock *async, const void *identity,
                                SIZE_T size, void *buffer, SIZE_T *used )
{
    SIZE_T required = 0;
    HRESULT hr = GetAsyncResultSizeForIdentity( async, identity, &required );
    if ( FAILED( hr ) ) return hr;
    return ReadWithCapacity( threads, async, identity, required, size, buffer, used );
}
}
