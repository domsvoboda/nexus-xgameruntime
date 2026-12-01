// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "AuthSession.h"
#include <nexus/auth-session.h>

// Internal dependency seam for closed deterministic transports; never exported.
HRESULT OpenAuthSession( const NexusAuthContextV1 *, UserTransport &, NexusAuthSession ** );

HRESULT OpenAuthSessionMode( const NexusAuthContextV1 *, UserTransport &, NexusAuthSession **, bool userOnly );

// S_OK restores current user-only credentials into an independently cancelable
// session. S_FALSE means the caller must initialize normally. No title state is shared.
HRESULT RestoreUserOnlySession( AuthSession &target, std::string_view accountId );
