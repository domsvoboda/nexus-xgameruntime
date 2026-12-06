// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "AuthSession.h"

// GDK lifecycle and offline identity remain outside the reusable online session.
class XUser : public AuthSession
{
public:
    XUser() = default;
    explicit XUser( UserTransport &transport ) : AuthSession( transport ) {}
    void RememberOfflineIdentity( const BYTE *, SIZE_T, const BYTE *, SIZE_T ) noexcept override;
    HRESULT SignInOffline( HRESULT failure ) noexcept;
    HRESULT CheckPrivilege( XUserPrivilege, BOOLEAN *, XUserPrivilegeDenyReason * );
    BOOLEAN IsStoreUser();
};
HRESULT WaitForUserSignInWorkers( DWORD timeout ) noexcept;
