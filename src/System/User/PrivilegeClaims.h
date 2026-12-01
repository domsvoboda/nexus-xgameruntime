// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

static BOOL privilege_valid( XUserPrivilege privilege )
{
    switch ( privilege )
    {
    case XUserPrivilege::CrossPlay:
    case XUserPrivilege::Clubs:
    case XUserPrivilege::Sessions:
    case XUserPrivilege::Broadcast:
    case XUserPrivilege::ManageProfilePrivacy:
    case XUserPrivilege::GameDvr:
    case XUserPrivilege::MultiplayerParties:
    case XUserPrivilege::CloudManageSession:
    case XUserPrivilege::CloudJoinSession:
    case XUserPrivilege::CloudSavedGames:
    case XUserPrivilege::SocialNetworkSharing:
    case XUserPrivilege::UserGeneratedContent:
    case XUserPrivilege::Communications:
    case XUserPrivilege::Multiplayer:
    case XUserPrivilege::AddFriends:
        return TRUE;
    default:
        return FALSE;
    }
}

/* Lengths come from HSTRING, not strlen. Reject embedded NUL, signs, partial
 * numbers, overflow and malformed suffixes even after a matching privilege. */
static HRESULT privilege_claim( const WCHAR *xid, UINT32 xid_len, UINT64 expected, const WCHAR *prv, UINT32 prv_len,
                                XUserPrivilege privilege, BOOLEAN *granted )
{
    UINT64 actual = 0;
    UINT32 i, number;
    BOOL found = FALSE;
    if ( !granted ) return E_INVALIDARG;
    *granted = FALSE;
    if ( !expected || !xid || !xid_len || xid_len > 20 || !prv || prv_len > 16384 || !privilege_valid( privilege ) )
        return HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
    for ( i = 0; i < xid_len; ++i )
    {
        if ( xid[i] < '0' || xid[i] > '9' || actual > ( ~( UINT64 )0 - ( xid[i] - '0' ) ) / 10 )
            return HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
        actual = actual * 10 + xid[i] - '0';
    }
    if ( actual != expected ) return E_GAMEUSER_NO_AUTH_USER;
    for ( i = 0; i < prv_len; )
    {
        if ( prv[i] == ' ' )
        {
            ++i;
            continue;
        }
        number = 0;
        do
        {
            if ( prv[i] < '0' || prv[i] > '9' || number > ( ~( UINT32 )0 - ( prv[i] - '0' ) ) / 10 )
                return HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
            number = number * 10 + prv[i++] - '0';
        } while ( i < prv_len && prv[i] != ' ' );
        if ( number == ( UINT32 )privilege ) found = TRUE;
    }
    *granted = found;
    return S_OK;
}
