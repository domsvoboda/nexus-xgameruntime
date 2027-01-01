// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <unknwn.h>
#include <xsystem.h>
namespace nexus
{
IUnknown *GetSystemInterface() noexcept;
IUnknown *GetSystemAnalyticsInterface() noexcept;
bool IsPublicQueue( XSystemHandle handle ) noexcept;
bool IsStoreContext( XSystemHandle handle ) noexcept;
void ObserveHandle( XSystemHandle handle, XSystemHandleType type, XSystemHandleCallbackReason reason ) noexcept;
// Reentrant shutdown must not join its own callback or another callback that
// is concurrently shutting down. Outside callbacks we drain actual dispatches.
inline thread_local unsigned titleCallbackDepth;
void StopHandleTracking() noexcept;
}
