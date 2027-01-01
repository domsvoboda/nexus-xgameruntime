// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <xasyncprovider.h>
namespace nexus
{
// Providers acquire private queue references, sometimes under a registration
// lock. These are never returned to the title. Tag the allocation, not the
// eventual close (which may run on another thread), and do not call observers.
struct PrivateQueueAllocation
{
    inline static thread_local unsigned depth;
    PrivateQueueAllocation() { ++depth; }
    ~PrivateQueueAllocation() { --depth; }
    PrivateQueueAllocation( const PrivateQueueAllocation & ) = delete;
};
inline HRESULT CopyPrivateQueue( IXThreadingImpl *threads, XTaskQueueHandle source, XTaskQueueHandle *out,
                                 HRESULT missing = E_FAIL )
{
    PrivateQueueAllocation scope;
    return source ? threads->XTaskQueueDuplicateHandle( source, out ) :
           threads->XTaskQueueGetCurrentProcessTaskQueue( out ) ? S_OK : missing;
}
inline HRESULT PrivatePoolQueue( IXThreadingImpl *threads, XTaskQueueHandle *out )
{
    PrivateQueueAllocation scope;
    return threads->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::ThreadPool, out );
}
}
