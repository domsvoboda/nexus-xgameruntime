// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "XUser.h"
#include <string>
#include <vector>
#include <mutex>

namespace nexus::presence
{
// The launcher owns HTTP deadlines and cleanup after the game process exits.
HRESULT Prepare( AuthSession *user, UINT32 title, std::vector<std::string> &fields ) noexcept;
void Start( XUserHandle user ) noexcept;
// Private WinRT sessions use the same title proof and host cleanup protocol.
// The worker retains the session; the mutex serializes its credential access.
bool StartPrivate( AuthSession *user, std::mutex &operation ) noexcept;
void Stop() noexcept;
}
