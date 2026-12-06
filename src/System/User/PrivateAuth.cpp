// SPDX-License-Identifier: LGPL-2.1-or-later
#include "PrivateAuth.h"
#include "SessionWire.h"
#include "Presence.h"
#include <mutex>
#include <map>
#include "../Threading/Atomic64.h"
#include <memory>
#include <cstring>

struct NexusAuthSession : AuthSession
{
    explicit NexusAuthSession( UserTransport &transport ) : AuthSession( transport ) { ref = 1; selectedAccount = true; }
    std::mutex operation;
    nexus::Atomic64<UINT64> generation{ 1 };
    std::map<std::string, std::string> legacyPrivileges;
    bool ready = false, presenceStarted = false;
    UINT64 readyGeneration = 0;
};
namespace
{
// One completed account-only session, retained only while this module is loaded.
// Acquisition pins its lifetime before taking its operation lock; never hold
// this lock while validating a lease or performing network work.
struct ReadySession
{
    std::mutex lock;
    NexusAuthSession *value=nullptr;
    ~ReadySession() { if (value) value->Release(); }
} ready_session;
void remember_ready_session(NexusAuthSession *session)
{
    if (!session->ticketRequest.userOnly || !session->ready) return;
    NexusAuthSession *old;
    {
        std::lock_guard lock(ready_session.lock);
        if (session->cancelled || session->generation.load()!=session->readyGeneration || ready_session.value==session) return;
        session->AddRef(); old=ready_session.value; ready_session.value=session;
    }
    if (old) old->Release();
}
void forget_ready_session(NexusAuthSession *session)
{
    bool release=false;
    {
        std::lock_guard lock(ready_session.lock);
        if (ready_session.value==session) { ready_session.value=nullptr; release=true; }
    }
    if (release) session->Release();
}
struct Result
{
    NexusAuthResultV1 value{};
    std::string token, signature, privileges;
    ~Result()
    {
        if ( !token.empty() ) SecureZeroMemory( token.data(), token.size() );
        if ( !signature.empty() ) SecureZeroMemory( signature.data(), signature.size() );
    }
};
struct Apartment
{
    HRESULT status = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    ~Apartment() { if ( SUCCEEDED( status ) ) CoUninitialize(); }
};
bool Text( const char *value, size_t max, bool required = true )
{
    if ( !value ) return !required;
    const auto size = strnlen( value, max + 1 );
    return size <= max && ( !required || size ) &&
        std::all_of( value, value + size, []( unsigned char c ) { return c >= 0x20 && c < 0x7f; } );
}
bool ServiceUrl( const char *url )
{
    // Endpoint tables do not bind alternate ports, userinfo or fragments.
    if ( strncmp( url, "https://", 8 ) || strpbrk( url, "#\\ \t\r\n" ) ) return false;
    const auto *authority = url + 8;
    const auto length = strcspn( authority, "/?" );
    return length && !memchr( authority, '@', length ) && !memchr( authority, ':', length );
}
bool Headers( const char *value )
{
    if ( !value ) return true;
    auto size = strnlen( value, 65537 );
    return size <= 65536 && std::all_of( value, value + size, []( unsigned char c ) {
        return ( c >= 0x20 && c < 0x7f ) || c == '\r' || c == '\n' || c == '\t';
    } );
}
// Preserve original caller headers in the request. For the understood default
// authorization-only NSAL policy these fields are not selected for hashing;
// the caller keeps them when applying the returned Authorization/Signature.
// Reject ambiguity and credential conflicts instead of silently rewriting them.
bool OriginalHeaders( const char *value )
{
    if ( !value || !*value ) return true;
    auto token = []( unsigned char c ) {
        return ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ) || ( c >= '0' && c <= '9' ) ||
            strchr("!#$%&'*+-.^_`|~",c);
    };
    std::set<std::string> names;
    std::string_view remaining(value);
    while ( !remaining.empty() )
    {
        const auto end = remaining.find("\r\n");
        const auto line = remaining.substr(0,end);
        const auto colon = line.find(':');
        if ( !colon || colon == std::string_view::npos ||
            !std::all_of(line.begin(),line.begin()+colon,token) ) return false;
        std::string name(line.substr(0,colon));
        for ( auto &c : name ) if ( c >= 'A' && c <= 'Z' ) c += 'a'-'A';
        if ( name == "authorization" || name == "signature" || !names.insert(name).second ) return false;
        for ( unsigned char c : line.substr(colon+1) )
            if ( c != '\t' && (c < 0x20 || c >= 0x7f) ) return false;
        if ( end == std::string_view::npos ) break;
        remaining.remove_prefix(end+2);
    }
    return true;
}
bool Empty( const char *value ) { return !value || !*value; }
void NEXUS_AUTH_CALL Cancel( NexusAuthSession *session )
{
    if ( !session ) return;
    session->cancelled = true;
    ++session->generation;
    session->authorizationCache.Clear();
    forget_ready_session(session);
}
void NEXUS_AUTH_CALL Invalidate( NexusAuthSession *session )
{
    if ( !session ) return;
    ++session->generation;
    session->authorizationCache.Clear();
    forget_ready_session(session);
}
void NEXUS_AUTH_CALL Close( NexusAuthSession *session )
{
    if ( session ) { Cancel( session ); session->Release(); }
}
void NEXUS_AUTH_CALL FreeResult( NexusAuthResultV1 *result )
{
    // value is the first member; only results from this module may be freed.
    delete reinterpret_cast<Result *>( result );
}
int32_t NEXUS_AUTH_CALL Open( const NexusAuthContextV1 *context, NexusAuthSession **out )
{
    return OpenAuthSession( context, GetUserTransport(), out );
}
NexusAuthOutcome Failure( HRESULT hr )
{
    if ( hr == nexus::auth::wire::InteractionRequired ) return NexusAuthInteractionRequired;
    if ( hr == nexus::auth::wire::ClaimsUnavailable ) return NexusAuthClaimsUnavailable;
    if ( hr == nexus::auth::wire::Expired ) return NexusAuthExpired;
    if ( hr == nexus::auth::wire::ProviderFailure ) return NexusAuthProviderError;
    if ( hr == E_NOTIMPL ) return NexusAuthBackendRequired;
    if ( hr == E_ACCESSDENIED || hr == E_GAMEUSER_NO_AUTH_USER ) return NexusAuthAccountChanged;
    if ( hr == E_ABORT ) return NexusAuthCancelled;
    return NexusAuthNone;
}
int32_t NEXUS_AUTH_CALL Request( NexusAuthSession *session, const NexusAuthRequestV1 *request,
                               NexusAuthResultV1 **out )
{
    if ( !out ) return E_POINTER;
    *out = nullptr;
    if ( !session || !request || request->size != sizeof( *request ) || request->version != 1 ||
         request->reserved || request->force_refresh > 1 || request->intent < NexusAuthSilent ||
         request->intent > NexusAuthSwitch || !Text( request->method, 64 ) || !Text( request->url, 65536 ) ||
         !Headers( request->headers ) || ( request->body_size && !request->body ) ||
         request->body_size > 16 * 1024 * 1024 || !Text( request->scope, 4096, false ) ||
         !Text( request->client_id, 256, false ) || !Text( request->target, 4096, false ) ||
         !Text( request->policy, 4096, false ) ) return E_INVALIDARG;
    session->AddRef();
    std::unique_ptr<AuthSession, void(*)(AuthSession *)> retained( session, []( AuthSession *s ) { s->Release(); } );
    try
    {
        std::lock_guard lock( session->operation );
        auto owned = std::make_unique<Result>();
        auto &result = owned->value;
        result.size = sizeof( result ); result.version = 1;
        result.correlation_id = request->correlation_id;
        result.account_generation = session->ticketRequest.generation;
        const auto generation = session->generation.load();
        result.cache_generation = generation;
        auto complete = [&]( NexusAuthOutcome outcome, HRESULT detail ) -> int32_t {
            if ( outcome == NexusAuthSuccess )
            {
                auto status = session->ValidateBinding();
                if ( FAILED( status ) ) { outcome = Failure( status ); detail = status; }
                if ( session->cancelled || generation != session->generation.load() )
                { outcome = NexusAuthCancelled; detail = E_ABORT; }
                if ( outcome == NexusAuthNone ) return detail;
                if ( outcome == NexusAuthSuccess && result.expires_filetime <= session->transport.SessionTime() + 600000000ull )
                { outcome = NexusAuthExpired; detail = E_ACCESSDENIED; session->authorizationCache.Clear(); }
            }
            result.outcome = outcome; result.detail = detail;
            if ( outcome != NexusAuthSuccess )
            {
                if ( !owned->token.empty() ) SecureZeroMemory( owned->token.data(), owned->token.size() );
                if ( !owned->signature.empty() ) SecureZeroMemory( owned->signature.data(), owned->signature.size() );
                owned->token.clear(); owned->signature.clear(); owned->privileges.clear();
                result.profile_provenance = 0;
                SecureZeroMemory( result.xbox_user_id, sizeof( result.xbox_user_id ) );
                SecureZeroMemory( result.gamertag, sizeof( result.gamertag ) );
                SecureZeroMemory( result.age_group, sizeof( result.age_group ) );
                SecureZeroMemory( result.environment, sizeof( result.environment ) );
                SecureZeroMemory( result.sandbox, sizeof( result.sandbox ) );
                SecureZeroMemory( result.account_id, sizeof( result.account_id ) );
            }
            if ( outcome == NexusAuthSuccess )
            {
                remember_ready_session(session);
                if ( !session->ticketRequest.userOnly && !session->presenceStarted )
                    session->presenceStarted = nexus::presence::StartPrivate( session, session->operation );
                result.token = owned->token.c_str(); result.signature = owned->signature.c_str();
            }
            *out = &owned.release()->value;
            return S_OK;
        };
        auto failed = [&]( HRESULT hr ) -> int32_t {
            if ( session->serviceStatus && session->serviceStatus != 200 )
            { result.http_status = session->serviceStatus; return complete( NexusAuthProviderError, hr ); }
            const auto outcome = Failure( hr );
            if ( outcome != NexusAuthNone ) return complete( outcome, hr );
            return hr; // Transport/async failure, no completed provider result.
        };
        session->serviceStatus = 0;
        if ( session->cancelled ) return complete( NexusAuthCancelled, E_ABORT );
        if ( request->account_generation != session->ticketRequest.generation )
            return complete( NexusAuthAccountChanged, E_ACCESSDENIED );
        // Interactive requests may reuse the already selected account silently.
        // Switching accounts requires a UI/selection implementation.
        if ( request->intent == NexusAuthSwitch ) return complete( NexusAuthInteractionRequired, E_NOTIMPL );
        // XSAPI's identity-provider requests use either delegation or compact
        // RPS policy hints. Both request an Xbox service token and signature;
        // these hints do not change the NSAL audience or release an RPS ticket.
        // Keep the accepted pairs explicit and the endpoint checks below intact.
        const bool userOnly = session->ticketRequest.userOnly;
        const bool legacy = userOnly || session->ticketRequest.client.starts_with("S-1-15-2-");
        const bool legacyPolicy = request->target && request->policy &&
            ((!strcmp( request->target, "xboxlive.signin" ) && !strcmp( request->policy, "DELEGATION" )) ||
             ((!strcmp( request->target, "user.auth.xboxlive.com" ) ||
               !strcmp( request->target, "open-user.auth.xboxlive.com" )) && !strcmp( request->policy, "MBI_SSL" )));
        if ( ( legacy ? !OriginalHeaders(request->headers) : !Empty(request->headers) ) || !Empty( request->scope ) ||
             ( legacy ? ( !legacyPolicy || !Empty( request->client_id ) ) :
               ( !Empty( request->target ) || !Empty( request->policy ) ||
                 ( !Empty( request->client_id ) && session->ticketRequest.client != request->client_id ) ) ) )
            return complete( NexusAuthUnsupported, E_NOTIMPL );
        if ( request->force_refresh || generation != session->readyGeneration ) session->ready = false;
        session->ticketRequest.correlation = request->correlation_id;
        if ( !session->ready ) session->ticketRequest.ticketGeneration = 0;
        auto hr = session->ValidateBinding();
        if ( FAILED( hr ) ) return failed( hr );
        if ( session->ready && std::min( session->tickets.expires, session->credentialExpiry ) <=
             session->transport.SessionTime() + 600000000ull )
            session->ready = false;
        Apartment apartment;
        if ( FAILED( apartment.status ) && apartment.status != RPC_E_CHANGED_MODE ) return apartment.status;
        if ( !session->ready )
        {
            session->legacyPrivileges.clear();
            session->ticketRequest.refresh = request->force_refresh != 0;
            hr = session->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently );
            session->initResult = hr; session->initDone = 1;
            if ( FAILED( hr ) ) return failed( hr );
            session->ready = true; session->readyGeneration = generation;
        }
        if ( session->credentialExpiry <= session->transport.SessionTime() + 600000000ull )
            return complete( NexusAuthExpired, E_ACCESSDENIED );
        // A secure WebSocket starts with an authenticated HTTPS upgrade.
        // Use that transport URL for NSAL matching and signing, preserving the
        // caller's authority, path and query and the existing URL restrictions.
        const std::string upgradeUrl = legacy && !strncmp(request->url, "wss://", 6) ?
            std::string("https://") + (request->url + 6) : request->url;
        const auto *serviceUrl = upgradeUrl.c_str();
        endpoint endpointInfo{};
        if ( FAILED( session->GetEndpointInfo( serviceUrl, &endpointInfo ) ) ||
             (!endpointInfo.policy && !legacy) ||
             (endpointInfo.policy && (endpointInfo.policy->version != 1 || !endpointInfo.policy->authorizationOnly)) ||
             !endpointInfo.tokenType || wcscmp( WindowsGetStringRawBuffer( endpointInfo.tokenType, nullptr ), L"JWT" ) ||
             !ServiceUrl( serviceUrl ) ||
             (endpointInfo.policy && request->body_size > endpointInfo.policy->maxBodyBytes) )
            return complete( NexusAuthUnsupported, E_NOTIMPL );
        if ( ( !userOnly && ( !session->titleToken || session->titleTokenTitleId != session->ticketRequest.title ) ) ||
             ( session->tickets.bindingVersion == 1 && session->xuid != session->tickets.xuid ) ) return complete( NexusAuthAccountChanged, E_ACCESSDENIED );
        char *audience = hstring_to_utf8( endpointInfo.relyingParty );
        std::unique_ptr<char, decltype( &free )> party( audience, free );
        if ( !audience ) return E_OUTOFMEMORY;
        UINT64 expires = 0;
        hr = session->authorizationCache.Get( audience, false, session->cancelled,
            [&]( std::string &value, UINT64 &expiry ) {
                char *authorization = nullptr;
                std::string privileges;
                // Legacy service audiences may omit the XUID even when a title token is sent.
                // The shared profile path still verifies their user hash against the selected account.
                const auto status = auth_xsts_authorize( session, audience, !userOnly, &authorization,
                    static_cast<XUserPrivilege>( 0 ), nullptr, !legacy, &expiry, legacy ? &privileges : nullptr );
                std::unique_ptr<char, decltype( &free )> token( authorization, free );
                if ( SUCCEEDED( status ) )
                {
                    value = authorization;
                    if ( legacy ) session->legacyPrivileges[audience] = std::move( privileges );
                }
                return status;
            }, owned->token, [&] { return nexus::user::AuthorizationClock::Time{ session->transport.SessionTime(), GetTickCount64() }; }, &expires );
        if ( FAILED( hr ) ) return failed( hr );
        if ( legacy ) owned->privileges = session->legacyPrivileges[audience];
        const auto *authorization = owned->token.c_str();
        if ( expires <= session->transport.SessionTime() + 600000000ull )
            return complete( NexusAuthExpired, E_ACCESSDENIED );
        hr = session->ValidateBinding();
        if ( FAILED( hr ) ) return failed( hr );
        char signature[105]{};
        if ( endpointInfo.policy )
        {
            hr = session->GetSignature( 1, request->method, serviceUrl, authorization,
                                        request->body_size, request->body, signature );
            if ( FAILED( hr ) ) return failed( hr );
        }
        hr = session->ValidateBinding();
        if ( FAILED( hr ) ) return failed( hr );
        if ( session->cancelled || generation != session->generation.load() )
            return complete( NexusAuthCancelled, E_ABORT );
        if ( !*session->gamertag || session->age_group == XUserAgeGroup::Unknown )
            return complete( NexusAuthClaimsUnavailable, E_NOTIMPL );
        if ( endpointInfo.policy ) owned->signature.assign( signature, 104 );
        result.expires_filetime = std::min( { expires, session->tickets.expires, session->credentialExpiry } );
        result.profile_provenance = ( userOnly ? NEXUS_AUTH_PROFILE_USER_ONLY : NEXUS_AUTH_PROFILE_SISU ) | NEXUS_AUTH_PROFILE_XSTS |
            ( session->tickets.bindingVersion == 2 ? NEXUS_AUTH_PROFILE_MSA_BINDING : NEXUS_AUTH_PROFILE_BROKER );
        if ( !endpointInfo.policy ) result.profile_provenance |= NEXUS_AUTH_PROFILE_UNSIGNED_ENDPOINT;
        snprintf( result.xbox_user_id, sizeof( result.xbox_user_id ), "%llu", static_cast<unsigned long long>( session->xuid ) );
        strcpy( result.gamertag, session->gamertag );
        strcpy( result.age_group, session->age_group == XUserAgeGroup::Adult ? "Adult" :
                                  session->age_group == XUserAgeGroup::Teen ? "Teen" : "Child" );
        strcpy( result.environment, session->tickets.environment.c_str() );
        strcpy( result.sandbox, session->tickets.sandbox.c_str() );
        strcpy( result.account_id, session->tickets.accountId.c_str() );
        if ( legacy )
        {
            // The issuer accepted RETAIL at the pinned production XSTS URL.
            // These describe the accepted deployment, not additional user claims.
            strcpy( result.environment, "prod" ); strcpy( result.sandbox, "RETAIL" );
            // Provider-owned opaque identity, distinct from XUID, MSA PUID and
            // Windows' opaque WebAccount.Id. Stable over launch/session epochs.
            std::string identity = "nexus:xsts:web-account:v1:" + session->tickets.accountId + ":" + result.xbox_user_id;
            BYTE digest[32]{}; BCRYPT_ALG_HANDLE algorithm = nullptr;
            auto status = BCryptOpenAlgorithmProvider( &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0 );
            if ( status >= 0 )
            {
                status = BCryptHash( algorithm, nullptr, 0, reinterpret_cast<BYTE *>( identity.data() ),
                    identity.size(), digest, sizeof(digest) );
                BCryptCloseAlgorithmProvider( algorithm, 0 );
            }
            SecureZeroMemory( identity.data(), identity.size() );
            if ( status < 0 ) return HRESULT_FROM_NT(status);
            strcpy( result.account_id, "nexus-xsts-v1:" );
            for ( unsigned i = 0; i < sizeof(digest); ++i ) snprintf( result.account_id + 14 + i*2, 3, "%02x", digest[i] );
            result.profile_provenance |= NEXUS_AUTH_PROFILE_ACCEPTED_DEPLOYMENT | NEXUS_AUTH_PROFILE_PROVIDER_ID;
        }
        return complete( NexusAuthSuccess, S_OK );
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    catch ( ... ) { return E_FAIL; }
}
}
HRESULT OpenAuthSessionMode( const NexusAuthContextV1 *context, UserTransport &transport, NexusAuthSession **out, bool userOnly )
{
    if ( !out ) return E_POINTER;
    *out = nullptr;
    if ( !context || context->size != sizeof( *context ) || context->version != 1 || context->reserved ||
         !Text( context->provider, 128 ) || strcmp( context->provider, "https://xsts.auth.xboxlive.com" ) ||
         !Text( context->account_handle, 256 ) || !Text( context->package_family, 256 ) ||
         ( userOnly ? !Empty( context->client_id ) : !Text( context->client_id, 256 ) ) || !context->account_generation || !context->title_id ) return E_INVALIDARG;
    try
    {
        auto session = std::make_unique<NexusAuthSession>( transport );
        session->ticketRequest = { context->provider, context->account_handle, context->package_family,
                                  context->client_id ? context->client_id : "", context->account_generation, context->title_id, false };
        session->ticketRequest.userOnly = userOnly;
        nexus::GameConfiguration config;
        if ( !userOnly ) { config.titleId = context->title_id; config.msaAppId = context->client_id; }
        config.packageFamilyName = context->package_family;
        session->SetConfiguration( config );
        auto hr = session->Initialize( XUserAddOptions::AddDefaultUserSilently );
        if ( FAILED( hr ) ) return hr;
        *out = session.release();
        return S_OK;
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    catch ( ... ) { return E_FAIL; }
}
HRESULT OpenAuthSession( const NexusAuthContextV1 *context, UserTransport &transport, NexusAuthSession **out )
{ return OpenAuthSessionMode( context, transport, out, false ); }
static int32_t NEXUS_AUTH_CALL OpenUserOnly( const NexusAuthContextV1 *context, NexusAuthSession **out )
{ return OpenAuthSessionMode( context, GetUserTransport(), out, true ); }
extern "C" int32_t NEXUS_AUTH_CALL NexusAuthGetUserOnlyApi( uint32_t version, NexusAuthApiV1 *api )
{
    if ( !api ) return E_POINTER;
    if ( version != NEXUS_AUTH_VERSION || api->size != sizeof( *api ) ) return E_INVALIDARG;
    *api = { sizeof( *api ), 1, OpenUserOnly, Request, Cancel, Invalidate, Close, FreeResult };
    return S_OK;
}
extern "C" int32_t NEXUS_AUTH_CALL NexusAuthGetApi( uint32_t version, NexusAuthApiV1 *api )
{
    if ( !api ) return E_POINTER;
    if ( version != NEXUS_AUTH_VERSION || api->size != sizeof( *api ) ) return E_INVALIDARG;
    *api = { sizeof( *api ), 1, Open, Request, Cancel, Invalidate, Close, FreeResult };
    return S_OK;
}

// Resolve only the already selected account under the backend's authorized
// context policy. This creates no UI and never changes the selected account.
static int32_t ResolveAccountMode( const NexusAuthContextV1 *context,
    uint64_t correlation, NexusAuthBindingV1 *out, bool userOnly )
{
    if ( !out ) return E_POINTER;
    if ( out->size != sizeof( *out ) || out->version != 1 ) return E_INVALIDARG;
    *out = { sizeof( *out ), 1 };
    if ( !context || context->size != sizeof( *context ) || context->version != 1 || context->reserved ||
         !Text( context->provider, 128 ) || strcmp( context->provider, "https://xsts.auth.xboxlive.com" ) ||
         !Text( context->package_family, 256 ) || ( userOnly ? !Empty( context->client_id ) : !Text( context->client_id, 256 ) ) || !context->title_id ||
         !Empty( context->account_handle ) || context->account_generation ) return E_INVALIDARG;
    try
    {
        nexus::auth::TicketRequest request{ context->provider, "", context->package_family, context->client_id ? context->client_id : "", 0, context->title_id };
        request.correlation = correlation;
        request.userOnly = userOnly;
        nexus::auth::Binding binding;
        const std::atomic<bool> cancel{false};
        const auto hr = GetUserTransport().ResolveSession( request, binding, cancel );
        if ( FAILED( hr ) ) return hr;
        if ( binding.account.size() != 64 || binding.accountId.size() >= sizeof( out->account_id ) ||
             !binding.generation || !binding.expires ) return E_UNEXPECTED;
        strcpy( out->account_handle, binding.account.c_str() );
        strcpy( out->account_id, binding.accountId.c_str() );
        out->account_generation = binding.generation; out->expires_filetime = binding.expires;
        return S_OK;
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    catch ( ... ) { return E_FAIL; }
}

// Resolve only the service host's unique explicit package/title policy entry.
// This operation does not select an account or obtain a ticket.
extern "C" int32_t NEXUS_AUTH_CALL NexusAuthResolveClient( const NexusAuthContextV1 *context,
    uint64_t correlation, NexusAuthClientV1 *out )
{
    if ( !out ) return E_POINTER;
    if ( out->size != sizeof( *out ) || out->version != 1 ) return E_INVALIDARG;
    *out = { sizeof( *out ), 1 };
    if ( !context || context->size != sizeof( *context ) || context->version != 1 || context->reserved ||
         !Text( context->provider, 128 ) || strcmp( context->provider, "https://xsts.auth.xboxlive.com" ) ||
         !Text( context->package_family, 256 ) || !context->title_id || !Empty( context->client_id ) ||
         !Empty( context->account_handle ) || context->account_generation ) return E_INVALIDARG;
    try
    {
        nexus::auth::TicketRequest request{ context->provider, "", context->package_family, "", 0, context->title_id };
        request.correlation = correlation;
        std::string client;
        const std::atomic<bool> cancel{false};
        auto hr = nexus::auth::wire::ResolveClient( GetUserTransport(), request, client, cancel );
        if ( FAILED( hr ) ) return hr;
        memcpy( out->client_id, client.c_str(), client.size() + 1 );
        return S_OK;
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    catch ( ... ) { return E_FAIL; }
}

extern "C" int32_t NEXUS_AUTH_CALL NexusAuthResolveAccount( const NexusAuthContextV1 *context,
    uint64_t correlation, NexusAuthBindingV1 *out )
{ return ResolveAccountMode( context, correlation, out, false ); }
extern "C" int32_t NEXUS_AUTH_CALL NexusAuthResolveUserOnlyAccount( const NexusAuthContextV1 *context,
    uint64_t correlation, NexusAuthBindingV1 *out )
{ return ResolveAccountMode( context, correlation, out, true ); }

// Validate an existing lease in its original credential mode without creating
// another binding or issuing credentials. Used by provider account lookup.
static int32_t ValidateAuthAccount( const NexusAuthContextV1 *context, uint64_t correlation, bool userOnly )
{
    if ( !context || context->size != sizeof(*context) || context->version != 1 || context->reserved ||
         !Text(context->provider,128) || strcmp(context->provider,"https://xsts.auth.xboxlive.com") ||
         !Text(context->package_family,256) || (userOnly ? !Empty(context->client_id) : !Text(context->client_id,256)) || !context->title_id ||
         !Text(context->account_handle,64) || !context->account_generation ) return E_INVALIDARG;
    try
    {
        nexus::auth::TicketRequest request{context->provider, context->account_handle, context->package_family,
            context->client_id ? context->client_id : "", context->account_generation, context->title_id};
        request.userOnly = userOnly; request.correlation = correlation;
        const std::atomic<bool> cancel{false};
        return GetUserTransport().ValidateSession(request,cancel);
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    catch ( ... ) { return E_FAIL; }
}

extern "C" int32_t NEXUS_AUTH_CALL NexusAuthValidateUserOnlyAccount(const NexusAuthContextV1 *context, uint64_t correlation)
{ return ValidateAuthAccount(context, correlation, true); }
extern "C" int32_t NEXUS_AUTH_CALL NexusAuthValidateAccount(const NexusAuthContextV1 *context, uint64_t correlation)
{ return ValidateAuthAccount(context, correlation, false); }

extern "C" int32_t NEXUS_AUTH_CALL NexusAuthGetResultClaims( uint32_t version, const NexusAuthResultV1 *result,
                                                           NexusAuthResultClaimsV1 *claims )
{
    if ( !claims ) return E_POINTER;
    if ( version != 1 || claims->size != sizeof( *claims ) ) return E_INVALIDARG;
    *claims = { sizeof( *claims ), 1, nullptr };
    if ( !result || result->size != sizeof( *result ) || result->version != 1 ) return E_INVALIDARG;
    if ( result->outcome != NexusAuthSuccess ) return E_ACCESSDENIED;
    const auto *owned = reinterpret_cast<const Result *>( result );
    if ( !owned->privileges.empty() ) claims->privileges = owned->privileges.c_str();
    return S_OK;
}

HRESULT RestoreUserOnlySession( AuthSession &target, std::string_view accountId )
{
    if (!target.selectedAccount || !target.ticketRequest.userOnly || target.cancelled ||
        target.userToken || target.deviceToken || target.endpoints) return S_FALSE;
    NexusAuthSession *candidate;
    {
        std::lock_guard lock(ready_session.lock);
        candidate=ready_session.value;
        if (candidate) candidate->AddRef();
    }
    if (!candidate) return S_FALSE;
    auto release=[](NexusAuthSession *value) { value->Release(); };
    std::unique_ptr<NexusAuthSession,decltype(release)> retained(candidate,release);
    std::lock_guard lock(candidate->operation);
    const auto &origin=candidate->ticketRequest;
    const auto &request=target.ticketRequest;
    const auto generation=candidate->generation.load();
    if (candidate->cancelled || !candidate->ready || generation!=candidate->readyGeneration ||
        &candidate->transport!=&target.transport || !origin.userOnly || candidate->titleToken ||
        origin.provider!=request.provider || origin.package!=request.package ||
        origin.title!=request.title || origin.client!=request.client ||
        accountId.empty() || candidate->tickets.accountId!=accountId ||
        !candidate->key || !candidate->proofKey || !candidate->deviceToken || !candidate->userToken ||
        !candidate->xuid || !candidate->endpointsLen ||
        std::min(candidate->tickets.expires,candidate->credentialExpiry)<=target.transport.SessionTime()+600000000ull)
        return S_FALSE;
    /* Both independently issued leases must still identify the backend's actual
     * selected account. A matching package or caller-supplied XUID is not enough.
     * Keep the destination lease and cancellation state, never the source's
     * ticket revision. No MSA ticket is transferred; only fresh completed XSTS
     * entries may be copied after the proof key, with their original lifetime. */
    if (FAILED(candidate->ValidateBinding()) || FAILED(target.ValidateBinding())) return S_FALSE;
    struct key_blob
    {
        BYTE bytes[sizeof(BCRYPT_ECCKEY_BLOB)+96]{};
        ~key_blob() { SecureZeroMemory(bytes,sizeof(bytes)); }
    } blob;
    ULONG size=0;
    auto status=BCryptExportKey(candidate->key,nullptr,BCRYPT_ECCPRIVATE_BLOB,blob.bytes,sizeof(blob.bytes),&size,0);
    if (status<0) return HRESULT_FROM_NT(status);
    BCRYPT_KEY_HANDLE key=nullptr;
    status=BCryptImportKeyPair(target.signingAlgorithm,nullptr,BCRYPT_ECCPRIVATE_BLOB,&key,blob.bytes,size,0);
    if (status<0) return HRESULT_FROM_NT(status);
    BCryptDestroyKey(target.key); target.key=key;
    free(target.proofKey); target.proofKey=strdup(candidate->proofKey);
    target.deviceToken=strdup(candidate->deviceToken); target.userToken=strdup(candidate->userToken);
    if (!target.proofKey || !target.deviceToken || !target.userToken) return E_OUTOFMEMORY;
    target.endpoints=static_cast<endpoint *>(calloc(candidate->endpointsLen,sizeof(endpoint)));
    if (!target.endpoints) return E_OUTOFMEMORY;
    target.endpointsLen=candidate->endpointsLen;
    for (UINT32 i=0;i<target.endpointsLen;++i)
    {
        const auto &source=candidate->endpoints[i]; auto &destination=target.endpoints[i];
        destination.wildcard=source.wildcard;
        if (source.policy) { destination.policyValue=*source.policy; destination.policy=&destination.policyValue; }
        for (auto member : {&endpoint::protocol,&endpoint::host,&endpoint::path,&endpoint::relyingParty,&endpoint::tokenType})
        {
            auto hr=WindowsDuplicateString(source.*member,&(destination.*member));
            if (FAILED(hr)) return hr;
        }
    }
    target.tickets={};
    target.tickets.accountId=candidate->tickets.accountId;
    target.tickets.environment=candidate->tickets.environment; target.tickets.sandbox=candidate->tickets.sandbox;
    target.tickets.xuid=candidate->tickets.xuid; target.tickets.generation=request.generation;
    target.tickets.expires=candidate->tickets.expires; target.tickets.bindingVersion=candidate->tickets.bindingVersion;
    target.tickets.userOnly=true;
    target.ticketRequest.ticketGeneration=0;
    target.credentialExpiry=candidate->credentialExpiry; target.xuid=candidate->xuid; target.age_group=candidate->age_group;
    strcpy(target.gamertag,candidate->gamertag);
    target.authenticatedUserHash=candidate->authenticatedUserHash;
    strcpy(target.xbox_msa_id,candidate->xbox_msa_id); strcpy(target.store_msa_id,candidate->store_msa_id);
    auto copied=candidate->authorizationCache.CopyFreshTo(target.authorizationCache,
        {target.transport.SessionTime(),GetTickCount64()});
    if (FAILED(copied)) return copied;
    if (candidate->cancelled || generation!=candidate->generation.load() ||
        FAILED(candidate->ValidateBinding()) || FAILED(target.ValidateBinding()))
    { target.ResetNetworkState(); return S_FALSE; }
    target.initResult=S_OK; target.initDone=1;
    return S_OK;
}
