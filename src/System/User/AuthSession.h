// SPDX-License-Identifier: LGPL-2.1-or-later
// Authentication protocol and identity handling adapted from Olivia Ryan's
// XUser implementation and the tested Nexus session corrections.
#pragma once
#include "../../private.h"
#include <bcrypt.h>
#include <atomic>
#include "Transport.h"
#include "../../Runtime/Configuration.h"
#include "AuthorizationCache.h"

struct policy
{
    UINT32 version{};
    UINT32 maxBodyBytes{};
    bool authorizationOnly{};
};

struct endpoint
{
    HSTRING protocol, host, path, relyingParty, tokenType;
    struct policy policyValue{};
    struct policy *policy{};
    BOOL wildcard;
};

class AuthSession
{
public:
    UserTransport &transport;
    bool selectedAccount = false;
    nexus::auth::TicketRequest ticketRequest;
    nexus::auth::Tickets tickets;
    DWORD serviceStatus{};
    HRESULT ValidateBinding();
    HRESULT ProtocolRequest( const WCHAR *, const WCHAR *, char *, const WCHAR *, const WCHAR **,
                             BYTE **, SIZE_T *, const std::atomic<bool> & );
    void ClearTicketSecrets() noexcept
    {
        for ( auto *value : { &tickets.user, &tickets.device } )
        {
            if ( !value->empty() ) SecureZeroMemory( value->data(), value->size() );
            value->clear();
        }
    }
    nexus::user::AuthorizationCache authorizationCache;
    SRWLOCK privilegeLock{};
    BYTE grantedPrivileges[256]{};
    BOOL privilegesKnown{};
    ULONGLONG privilegesCheckedAt{};
    LONG ref{};
private:
    std::atomic<bool> cancellationState{ false };
public:
    std::atomic<bool> &cancelled;

    BCRYPT_ALG_HANDLE signingAlgorithm{};
    BCRYPT_KEY_HANDLE key{};
    char *proofKey{};
    char *userToken{};
    char *deviceToken{};
    char *titleToken{};
    /* Title id asserted by the title token's server claims. Zero means no
     * token is bound to this launch's configured title. */
    UINT32 titleTokenTitleId{};
    UINT64 credentialExpiry{};
    char *deviceAuth{};
    char *deviceAuthAudience{};
    ULONGLONG deviceAuthTime{};
    CRITICAL_SECTION deviceAuthSection;
    CONDITION_VARIABLE initCv{};
    LONG initDone{};
    HRESULT initResult{};
    UINT64 xuid{};
    /* Issuer user hash bound to the complete profile established in this session. */
    std::wstring authenticatedUserHash;
    char xbox_msa_id[17]{}, store_msa_id[17]{};
    XUserAgeGroup age_group{};
    UINT32 policiesLen{};
    UINT32 endpointsLen{};
    struct policy *policies{};
    struct endpoint *endpoints{};

    char gamertag[16]{};
    char modernGamertag[97]{};
    char modernGamertagSuffix[15]{};
    char uniqueModernGamertag[101]{};
    /* Signed in from the offline identity cache: no tokens exist, and token
     * requests report Microsoft as unreachable (User/OfflineIdentity.h). */
    bool offline{};
    AuthSession() : AuthSession( GetUserTransport() ) {}
    // A subordinate session can share its retained owner's cancellation state.
    explicit AuthSession( UserTransport &transport, std::atomic<bool> *cancellation = nullptr )
        : transport( transport ), cancelled( cancellation ? *cancellation : cancellationState )
    {
        InitializeCriticalSection( &deviceAuthSection );
    }
    HRESULT InitializeNetwork( XUserAddOptions options );
    HRESULT LoadEndpoints( const BYTE *buffer, SIZE_T size );
    void ResetNetworkState() noexcept;
    void ClearEndpoints() noexcept;
    virtual ~AuthSession();
    AuthSession( const AuthSession & ) = delete;
    AuthSession &operator=( const AuthSession & ) = delete;
    virtual void RememberOfflineIdentity( const BYTE *, SIZE_T, const BYTE *, SIZE_T ) noexcept {}
    const nexus::GameConfiguration *Configuration() const noexcept
    { return explicitConfiguration ? &configuration : nexus::GetGameConfiguration(); }
    void SetConfiguration( const nexus::GameConfiguration &value ) { configuration = value; explicitConfiguration = true; }
    const char *MsaAppId() const noexcept
    { auto c = Configuration(); return c && !c->msaAppId.empty() ? c->msaAppId.c_str() : nullptr; }
    bool FullTrust() const noexcept { auto c = Configuration(); return c && c->fullTrust; }
    bool LegacyFullTrust() const noexcept { auto c = Configuration(); return c && nexus::UsesLegacyFullTrust( *c ); }
private:
    nexus::GameConfiguration configuration;
    bool explicitConfiguration = false;
public:
    HRESULT CachePrivileges( const WCHAR *xid, UINT32 xidSize, const WCHAR *privileges, UINT32 privilegesSize );
    ULONG WINAPI AddRef();
    ULONG WINAPI Release();
    HRESULT WINAPI Initialize( const XUserAddOptions options );
    HRESULT WINAPI GetEndpointInfo( const char *url, struct endpoint *info );
    HRESULT WINAPI GetAuthorization( const WCHAR *relyingParty, WCHAR **auth, bool forceRefresh = false );
    HRESULT GetPresenceAuthorization( const char *url, char **auth, UINT32 *signatureVersion, UINT32 expectedTitle );
    HRESULT WINAPI GetSignature( UINT32 version, const char *method, const char *url, const char *auth, UINT32 bodySize,
                                 const void *body, char signature[104] );
};


HRESULT parse_json( const char *, SIZE_T, IJsonObject ** );
void auth_metadata( const char *, AuthSession *, HRESULT, DWORD, BOOL, BOOL );
HRESULT user_wait_init( AuthSession * );
char *hstring_to_utf8( HSTRING );
WCHAR *utf8_to_wide( const char * );
HRESULT auth_signed_request( AuthSession *, const char *, const char *, const char *, const char *,
                             const void *, DWORD, DWORD *, BYTE **, SIZE_T * );
HRESULT auth_xsts_authorize( AuthSession *, const char *, BOOL, char **, XUserPrivilege, BOOLEAN *,
                             bool presence = false, UINT64 *expires = nullptr, std::string *privileges = nullptr, const std::atomic<bool> *cancel = nullptr );

HRESULT auth_signed_get_bounded( AuthSession *, const char *, const char *, const char *, SIZE_T, SRWLOCK *,
                                 DWORD *, BYTE **, SIZE_T * );
