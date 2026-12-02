/*
 * Xbox Game runtime Library
 *  GDK Component: System API -> XUser
 *
 * Copyright 2026 Olivia Ryan
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "User/XUserImpl.h"
#include "User/Presence.h"
#include "User/OfflineIdentity.h"
#include "../Runtime/Configuration.h"
#include "../Runtime/LegacyStoreIdentity.h"
#include "../Runtime/TitleIdentityDiagnostics.h"
#include "Store/CollectionMetadata.h"
#include <afunix.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include "../HttpClient.h"

#include <atomic>
#include <new>
#include <type_traits>
#include <cmath>

static const char *GetMsaAppId()
{
    const auto *config = nexus::GetGameConfiguration();
    return config && !config->msaAppId.empty() ? config->msaAppId.c_str() : nullptr;
}
static const char *GetStoreId()
{
    const auto *config = nexus::GetGameConfiguration();
    if ( !config ) return legacy_store_product_id();
    return !config->storeId.empty() ? config->storeId.c_str() : nullptr;
}

static BOOLEAN GetFullTrust()
{
    const auto *config = nexus::GetGameConfiguration();
    return config && config->fullTrust;
}

static bool GetLegacyFullTrust()
{
    const auto *config = nexus::GetGameConfiguration();
    return config && nexus::UsesLegacyFullTrust( *config );
}

#include "User/Privileges.h"
static const WCHAR *ACCEPT_JSON[] = { L"application/json", nullptr };

/* Identity metadata is optional and never controls authentication success. */
#include "User/AccountMetadata.h"
#include "User/AuthRejectionMetadata.h"
#include "User/TokenEndpoint.h"

#include "User/BackendRequest.h"
#include "User/SessionWire.h"

class DefaultUserTransport final : public UserTransport
{
public:
    HRESULT ResolveSession( const nexus::auth::TicketRequest &request, nexus::auth::Binding &binding,
                            const std::atomic<bool> &cancel ) override
    { return nexus::auth::wire::Resolve( *this, request, binding, cancel ); }
    HRESULT SessionTickets( const nexus::auth::TicketRequest &request, nexus::auth::Tickets &tickets,
                            const std::atomic<bool> &cancel ) override
    { return nexus::auth::wire::TicketsFor( *this, request, tickets, cancel ); }
    HRESULT ValidateSession( const nexus::auth::TicketRequest &request, const std::atomic<bool> &cancel ) override
    { return nexus::auth::wire::Validate( *this, request, cancel ); }
    HRESULT Backend( UINT16 type, const char *body, UINT16 size, char **response, UINT16 *responseSize ) override
    {
        return xodus_request( type, body, size, response, responseSize );
    }
    HRESULT BackendCancellable( UINT16 type, const char *body, UINT16 size, char **response, UINT16 *responseSize,
                                const std::atomic<bool> &cancel ) override
    {
        return xodus_request( type, body, size, response, responseSize, 95000, &cancel );
    }
    HRESULT Http( const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers, const WCHAR **accept,
                  BYTE **response, SIZE_T *responseSize ) override
    {
        return http_request( method, url, body, headers, accept, response, responseSize );
    }
    HRESULT HttpCancellable( const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers,
                             const WCHAR **accept, BYTE **response, SIZE_T *responseSize,
                             const std::atomic<bool> &cancel ) override
    {
        return http_request_cancellable( method, url, body, headers, accept, response, responseSize, cancel );
    }
    HRESULT SessionHttp( const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers,
                         DWORD *status, BYTE **response, SIZE_T *size, const std::atomic<bool> &cancel ) override try
    {
        *response = nullptr; *size = 0; *status = 0;
        if ( cancel ) return E_ABORT;
        std::wstring combined = L"Accept: application/json\r\n";
        if ( headers ) combined += headers;
        auto hr = http_request_raw( method, url, combined.c_str(), body, body ? strlen( body ) : 0, status, response, size );
        if ( cancel ) { free( *response ); *response = nullptr; *size = 0; return E_ABORT; }
        return hr;
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    catch ( ... ) { return E_FAIL; }
    HRESULT HttpRaw( const WCHAR *method, const WCHAR *url, const WCHAR *headers, const void *body, DWORD bodySize,
                     DWORD *status, BYTE **response, SIZE_T *responseSize ) override
    {
        return http_request_raw( method, url, headers, body, bodySize, status, response, responseSize );
    }
};

UserTransport &GetUserTransport() noexcept
{
    static DefaultUserTransport transport;
    return transport;
}

static char *xml_child_content( xmlNodePtr root, const char *name )
{
    xmlNodePtr child;
    xmlChar *content;
    char *value;

    for ( child = root ? root->children : NULL; child; child = child->next )
    {
        if ( child->type != XML_ELEMENT_NODE || strcmp( ( const char * )child->name, name ) ) continue;
        if ( !( content = xmlNodeGetContent( child ) ) ) return NULL;
        value = strdup( ( const char * )content );
        xmlFree( content );
        return value;
    }
    return NULL;
}

HRESULT xodus_store_package_updates_xml( const char *request, SIZE_T request_size, char **response, UINT16 *size,
                                         DWORD timeout_ms )
{
    if ( !request || !request_size || request_size > 0xffff || !response || !size ) return E_INVALIDARG;
    *response = NULL;
    *size = 0;
    return xodus_request( 9, request, request_size, response, size, timeout_ms );
}

HRESULT xodus_store_license_body( const char **product_ids, SIZE_T count, const char *nonce, char **body,
                                  BOOL include_collection_data )
{
    xmlDocPtr doc;
    xmlNodePtr root;
    xmlChar *xml = NULL;
    int size;
    SIZE_T i;

    *body = NULL;
    if ( !GetStoreId() || !*GetStoreId() ) return E_GAME_MISSING_GAME_CONFIG;
    if ( !( doc = xmlNewDoc( BAD_CAST "1.0" ) ) ) return E_OUTOFMEMORY;
    root = xmlNewNode( NULL, BAD_CAST "StoreLicenseTokenRequest" );
    if ( !root )
    {
        xmlFreeDoc( doc );
        return E_OUTOFMEMORY;
    }
    xmlDocSetRootElement( doc, root );
    xmlNewTextChild( root, NULL, BAD_CAST "ParentProductId", BAD_CAST GetStoreId() );
    for ( i = 0; i < count; i++ )
        xmlNewTextChild( root, NULL, BAD_CAST "ProductId", BAD_CAST product_ids[i] );
    xmlNewTextChild( root, NULL, BAD_CAST "CustomDeveloperString", BAD_CAST nonce );
    if ( include_collection_data )
        xmlNewTextChild( root, NULL, BAD_CAST "IncludeCollectionData", BAD_CAST "true" );
    xmlDocDumpMemory( doc, &xml, &size );
    xmlFreeDoc( doc );
    if ( !xml ) return E_OUTOFMEMORY;
    if ( size <= 0 || size > 0xffff )
    {
        xmlFree( xml );
        return E_INVALIDARG;
    }
    *body = strdup( ( char * )xml );
    xmlFree( xml );
    return *body ? S_OK : E_OUTOFMEMORY;
}

void xodus_store_license_note( const char *phase, HRESULT hr )
{
    auth_metadata( phase, NULL, hr, 0, FALSE, FALSE );
}

HRESULT xodus_store_license_xml( const char *request, SIZE_T request_size, char **token,
                                LONG *canceled, ULONGLONG entitlement_deadline,
                                struct store_collection_metadata *metadata )
{
    char *response = NULL, *code = NULL, *end;
    UINT16 response_size = 0;
    xmlDocPtr doc = NULL;
    xmlNodePtr root;
    HRESULT hr;
    unsigned long value;
    DWORD timeout = 95000;

    *token = NULL;
    if ( metadata ) memset( metadata, 0, sizeof( *metadata ) );
    if ( request_size > 0xffff || ( !request && request_size ) ) return E_INVALIDARG;
    if ( canceled && InterlockedCompareExchange( canceled, 0, 0 ) ) return E_ABORT;
    if ( entitlement_deadline )
    {
        const auto now = GetTickCount64();
        if ( now >= entitlement_deadline ) return HRESULT_FROM_WIN32( ERROR_TIMEOUT );
        timeout = static_cast<DWORD>( std::min<ULONGLONG>( timeout, entitlement_deadline - now ) );
    }
    /* Request 5 returns only a genuine Microsoft licensing token, request 6.
     * Older services cannot provide it and must fail, never fabricate success. */
    if ( FAILED( hr = xodus_request_with_shared_cancellation( 5, request, request_size, &response, &response_size, timeout, nullptr, canceled ) ) ) goto cleanup;
    if ( !( doc = xmlReadMemory( response, response_size, NULL, NULL, XML_PARSE_NONET ) ) )
    {
        hr = E_UNEXPECTED;
        goto cleanup;
    }
    root = xmlDocGetRootElement( doc );
    if ( !root || strcmp( ( char * )root->name, "StoreLicenseTokenResponse" ) ||
         !( code = xml_child_content( root, "Hresult" ) ) )
    {
        hr = E_UNEXPECTED;
        goto cleanup;
    }
    value = strtoul( code, &end, 10 );
    if ( !*code || *end )
    {
        hr = E_UNEXPECTED;
        goto cleanup;
    }
    hr = ( HRESULT )( UINT32 )value;
    if ( SUCCEEDED( hr ) )
    {
        *token = xml_child_content( root, "Token" );
        if ( !*token || !**token )
        {
            free( *token );
            *token = NULL;
            hr = E_UNEXPECTED;
        }
        else if ( metadata && FAILED( hr = store_collection_parse( root, metadata ) ) )
        {
            /* The genuine token is never published with a malformed adjunct. */
            SecureZeroMemory( *token, strlen( *token ) );
            free( *token );
            *token = NULL;
        }
    }
cleanup:
    auth_metadata( "store-license", NULL, hr, 0, FALSE, FALSE );
    if ( doc ) xmlFreeDoc( doc );
    if ( response )
    {
        SecureZeroMemory( response, response_size );
        free( response );
    }
    free( code );
    return hr;
}

// Direct token queries retain their original IPC budget and behavior.
HRESULT xodus_store_license_xml( const char *request, SIZE_T request_size, char **token,
                                LONG *canceled, ULONGLONG entitlement_deadline )
{
    return xodus_store_license_xml( request, request_size, token, canceled, entitlement_deadline, nullptr );
}

HRESULT xodus_store_license_xml( const char *request, SIZE_T request_size, char **token )
{
    return xodus_store_license_xml( request, request_size, token, nullptr, 0 );
}



/* After a complete network sign-in: keep the identity only when the backend
 * says Microsoft issued this device an offline lease on this launch; remove
 * it when offline play is not (or no longer) granted. */
void XUser::RememberOfflineIdentity( const BYTE *defaults, SIZE_T defaultsSize, const BYTE *current,
                                     SIZE_T currentSize ) noexcept
{
    try
    {
        const auto mode = nexus::user::ReadOfflineIdentityMode();
        const auto store = nexus::user::OfflineIdentityStore::ForAccount();
        if ( !store || mode == nexus::user::OfflineIdentityMode::Use ) return;
        if ( mode == nexus::user::OfflineIdentityMode::None )
        {
            store->Remove();
            return;
        }
        nexus::user::OfflineIdentity identity{ xuid, static_cast<unsigned>( age_group ), nexus::user::FileTimeNow(),
                                               gamertag, modernGamertag, modernGamertagSuffix, uniqueModernGamertag };
        if ( !store->Save( identity, std::string_view( reinterpret_cast<const char *>( defaults ), defaultsSize ),
                           std::string_view( reinterpret_cast<const char *>( current ), currentSize ) ) )
            WARN( "offline identity not stored.\n" );
    }
    catch ( ... )
    {
        WARN( "offline identity not stored.\n" );
    }
}

/* Microsoft unreachable on a launch the backend runs on a validated offline
 * license: complete the sign-in from the cached identity. Every other failure
 * stands. */
HRESULT XUser::SignInOffline( HRESULT failure ) noexcept
{
    if ( !nexus::user::IsConnectivityFailure( failure ) ||
         nexus::user::ReadOfflineIdentityMode() != nexus::user::OfflineIdentityMode::Use )
        return failure;
    try
    {
        const auto store = nexus::user::OfflineIdentityStore::ForAccount();
        nexus::user::OfflineIdentity identity;
        std::string defaults, current;
        if ( !store || !store->Load( nexus::user::FileTimeNow(), identity, defaults, current ) ) return failure;
        ResetNetworkState();
        if ( FAILED( LoadEndpoints( reinterpret_cast<const BYTE *>( defaults.data() ), defaults.size() ) ) ||
             FAILED( LoadEndpoints( reinterpret_cast<const BYTE *>( current.data() ), current.size() ) ) )
        {
            ResetNetworkState();
            return failure;
        }
        xuid = identity.xuid;
        age_group = static_cast<XUserAgeGroup>( identity.ageGroup );
        lstrcpynA( gamertag, identity.gamertag.c_str(), sizeof( gamertag ) );
        lstrcpynA( modernGamertag, identity.modernGamertag.c_str(), sizeof( modernGamertag ) );
        lstrcpynA( modernGamertagSuffix, identity.modernGamertagSuffix.c_str(), sizeof( modernGamertagSuffix ) );
        lstrcpynA( uniqueModernGamertag, identity.uniqueModernGamertag.c_str(), sizeof( uniqueModernGamertag ) );
        offline = true;
        WARN( "Microsoft is unreachable (hr %#lx); continuing with the cached offline identity.\n", failure );
        return S_OK;
    }
    catch ( ... )
    {
        ResetNetworkState();
        return failure;
    }
}

static void set_signed_in_user( struct XUser *user );

struct XUserAddContext
{
    std::atomic<ULONG> refs{ 1 };
    std::atomic<bool> completed{ false };
    SRWLOCK lock{};
    UserTransport *transport{};
    XUserAddOptions options{};
    XUserHandle user{};
    XAsyncBlock *async{};
    void AddRef() noexcept
    {
        ++refs;
    }
    void Release() noexcept
    {
        if ( --refs == 0 )
        {
            if ( user ) user->Release();
            delete this;
        }
    }
    void Complete( IXThreadingImpl *threading, HRESULT result )
    {
        bool expected = false;
        if ( !completed.compare_exchange_strong( expected, true ) ) return;
        AcquireSRWLockExclusive( &lock );
        if ( user )
        {
            if ( result == E_ABORT ) user->cancelled = true;
            EnterCriticalSection( &user->deviceAuthSection );
            user->initResult = result;
            user->initDone = 1;
            LeaveCriticalSection( &user->deviceAuthSection );
            WakeAllConditionVariable( &user->initCv );
            if ( SUCCEEDED( result ) )
            {
                account_metadata_publish( user->xuid, user->xbox_msa_id, user->store_msa_id );
                set_signed_in_user( user );
            }
        }
        ReleaseSRWLockExclusive( &lock );
        auth_metadata( "init-complete", user, result, 0, FALSE, FALSE );
        // Completion may free/reuse the title's block. The losing worker must
        // never access it after cancellation wins the terminal-state race.
        threading->XAsyncComplete( async, result, SUCCEEDED( result ) ? sizeof( XUserHandle ) : 0 );
    }
};
struct UserAddContextRef
{
    XUserAddContext *context;
    explicit UserAddContextRef( XUserAddContext *context ) : context( context )
    {
        context->AddRef();
    }
    ~UserAddContextRef()
    {
        context->Release();
    }
};
static SRWLOCK signInWorkerLock = SRWLOCK_INIT;
static CONDITION_VARIABLE signInWorkerCv = CONDITION_VARIABLE_INIT;
static ULONG signInWorkerCount = 0;
static thread_local bool isSignInWorker = false;
static void ChangeSignInWorkers( bool add )
{
    AcquireSRWLockExclusive( &signInWorkerLock );
    if ( add )
        ++signInWorkerCount;
    else
        --signInWorkerCount;
    WakeAllConditionVariable( &signInWorkerCv );
    ReleaseSRWLockExclusive( &signInWorkerLock );
}
HRESULT WaitForUserSignInWorkers( DWORD timeout ) noexcept
{
    if ( isSignInWorker ) return HRESULT_FROM_WIN32( ERROR_BUSY );
    const auto start = GetTickCount64();
    AcquireSRWLockExclusive( &signInWorkerLock );
    while ( signInWorkerCount )
    {
        const auto elapsed = GetTickCount64() - start;
        if ( elapsed >= timeout || !SleepConditionVariableSRW( &signInWorkerCv, &signInWorkerLock,
                                                               static_cast<DWORD>( timeout - elapsed ), 0 ) )
        {
            ReleaseSRWLockExclusive( &signInWorkerLock );
            return HRESULT_FROM_WIN32( ERROR_TIMEOUT );
        }
    }
    ReleaseSRWLockExclusive( &signInWorkerLock );
    return S_OK;
}
struct UserNetworkInit
{
    XUserHandle user;
    XUserAddContext *context;
    IXThreadingImpl *threading;
};
// These results require the caller to correct its request/configuration or
// release resources, or explicitly cancel the operation. Restarting the whole
// handshake cannot repair them. Remote/transport/authentication failures retain
// the existing bounded retry policy; no failure is cached across XUserAdd calls.
static bool sign_in_retryable( HRESULT result ) noexcept
{
    return result != E_ABORT && result != E_INVALIDARG && result != E_OUTOFMEMORY &&
           result != E_GAME_MISSING_GAME_CONFIG;
}

static DWORD WINAPI UserNetworkInitThread( void *arg )
{
    auto init = static_cast<UserNetworkInit *>( arg );
    auto user = init->user;
    auto context = init->context;
    auto threading = init->threading;
    delete init;
    isSignInWorker = true;
    const auto com = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    HRESULT hr = FAILED( com ) ? com : E_ABORT;
    auth_metadata( "init-worker-begin", user, E_PENDING, 0, FALSE, FALSE );
    for ( unsigned attempt = 0; attempt < 5 && !user->cancelled && SUCCEEDED( com ); ++attempt )
    {
        auth_metadata( "init-attempt-begin", user, E_PENDING, 0, FALSE, FALSE );
        hr = user->InitializeNetwork( context->options );
        auth_metadata( "init-attempt-end", user, hr, 0, FALSE, FALSE );
        if ( SUCCEEDED( hr ) || user->cancelled || !sign_in_retryable( hr ) ) break;
        /* An unreachable Microsoft on an offline-licensed launch is not a
         * start race: the cached identity takes over without the retry waits. */
        if ( nexus::user::IsConnectivityFailure( hr ) &&
             nexus::user::ReadOfflineIdentityMode() == nexus::user::OfflineIdentityMode::Use )
            break;
        if ( attempt < 4 )
        {
            auth_metadata( "init-retry", user, hr, 0, FALSE, FALSE );
            for ( unsigned delay = 0; delay < 30 && !user->cancelled; ++delay )
                user->transport.WaitForSignInRetry( 100 );
        }
    }
    if ( user->cancelled ) hr = E_ABORT;
    else if ( FAILED( hr ) && SUCCEEDED( com ) ) hr = user->SignInOffline( hr );
    if ( SUCCEEDED( com ) ) CoUninitialize();
    context->Complete( threading, hr );
    user->Release();
    context->Release();
    threading->Release();
    isSignInWorker = false;
    ChangeSignInWorkers( false );
    return 0;
}

/* Bounded wait for the background identity/network initialization. */
HRESULT WINAPI XUserImpl::XUserDuplicateHandle( XUserHandle handle, XUserHandle *duplicatedHandle )
{

    if ( !duplicatedHandle ) return E_INVALIDARG;
    *duplicatedHandle = NULL;
    if ( !handle ) return E_INVALIDARG;
    ( handle )->AddRef();
    *duplicatedHandle = handle;
    return S_OK;
}

void WINAPI XUserImpl::XUserCloseHandle( XUserHandle user )
{

    if ( user ) ( user )->Release();
}

INT32 WINAPI XUserImpl::XUserCompare( XUserHandle user1, XUserHandle user2 )
{
    UINT64 a = user1 ? user1->xuid : 0, b = user2 ? user2->xuid : 0;

    if ( user1 == user2 ) return 0;
    return a < b ? -1 : a > b ? 1 : 0;
}

HRESULT WINAPI XUserImpl::XUserGetMaxUsers( UINT32 *maxUsers )
{

    if ( !maxUsers ) return E_INVALIDARG;
    *maxUsers = 1;
    return S_OK;
}

static struct XUser *signed_in_user;
static SRWLOCK signed_in_section = SRWLOCK_INIT;

static void set_signed_in_user( struct XUser *user )
{
    AcquireSRWLockExclusive( &signed_in_section );
    ( user )->AddRef();
    if ( signed_in_user ) ( signed_in_user )->Release();
    signed_in_user = user;
    nexus::user::offlineIdentityInUse = user->offline;
    ReleaseSRWLockExclusive( &signed_in_section );
}

BOOL xuser_is_current_user( XUserHandle user )
{
    BOOL current;
    AcquireSRWLockExclusive( &signed_in_section );
    current = user && user == signed_in_user;
    ReleaseSRWLockExclusive( &signed_in_section );
    return current;
}

static HRESULT find_signed_in_user( UINT64 xuid, UINT64 localId, XUserHandle *handle )
{
    HRESULT hr = E_GAMEUSER_USER_NOT_FOUND;
    if ( !handle ) return E_INVALIDARG;
    *handle = NULL;
    AcquireSRWLockExclusive( &signed_in_section );
    if ( signed_in_user && ( ( xuid && signed_in_user->xuid == xuid ) || ( localId && localId == 1 ) ) )
    {
        ( signed_in_user )->AddRef();
        *handle = signed_in_user;
        hr = S_OK;
    }
    ReleaseSRWLockExclusive( &signed_in_section );
    return hr;
}

static const char UserAddIdentity = 0;
static HRESULT WINAPI XUserAddProvider( XAsyncOp op, const XAsyncProviderData *data )
{
    auto context = static_cast<XUserAddContext *>( data->context );
    if ( op == XAsyncOp::Cleanup )
    {
        context->Release();
        return S_OK;
    }
    UserAddContextRef retained( context );
    IXThreadingImpl *threading = nullptr;
    auto hr =
        QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) );
    if ( FAILED( hr ) ) return hr;
    switch ( op )
    {
    case XAsyncOp::Begin:
        hr = threading->XAsyncSchedule( data->async, 0 );
        break;
    case XAsyncOp::GetResult:
        memcpy( data->buffer, &context->user, sizeof( XUserHandle ) );
        context->user = nullptr;
        break;
    case XAsyncOp::DoWork:
    {
        AcquireSRWLockExclusive( &context->lock );
        if ( context->completed )
        {
            ReleaseSRWLockExclusive( &context->lock );
            break;
        }
        context->user = new ( std::nothrow ) XUser( *context->transport );
        auto user = context->user;
        if ( user ) user->ref = 1;
        ReleaseSRWLockExclusive( &context->lock );
        if ( !user )
        {
            context->Complete( threading, E_OUTOFMEMORY );
            break;
        }
        const auto com = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
        hr = user->Initialize( context->options );
        if ( SUCCEEDED( com ) ) CoUninitialize();
        if ( SUCCEEDED( hr ) && !context->completed )
        {
            auto init = new ( std::nothrow ) UserNetworkInit{ user, context, threading };
            if ( !init )
                hr = E_OUTOFMEMORY;
            else
            {
                user->AddRef();
                context->AddRef();
                threading->AddRef();
                ChangeSignInWorkers( true );
                auto thread = CreateThread( nullptr, 0, UserNetworkInitThread, init, 0, nullptr );
                if ( thread )
                {
                    CloseHandle( thread );
                    hr = E_PENDING;
                }
                else
                {
                    hr = HRESULT_FROM_WIN32( GetLastError() );
                    user->Release();
                    context->Release();
                    threading->Release();
                    delete init;
                    ChangeSignInWorkers( false );
                }
            }
        }
        if ( hr != E_PENDING )
        {
            context->Complete( threading, hr );
            hr = S_OK;
        }
        break;
    }
    case XAsyncOp::Cancel:
        context->Complete( threading, E_ABORT );
        break;
    case XAsyncOp::Cleanup:
        break;
    }
    threading->Release();
    return hr;
}
HRESULT WINAPI XUserImpl::XUserAddAsync( XUserAddOptions options, XAsyncBlock *async )
{
    if ( !async ) return E_POINTER;
    IXThreadingImpl *threading = nullptr;
    auto hr =
        QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) );
    if ( FAILED( hr ) ) return hr;
    auto context = new ( std::nothrow ) XUserAddContext;
    if ( !context )
    {
        threading->Release();
        return E_OUTOFMEMORY;
    }
    context->options = options;
    context->transport = &transport;
    context->async = async;
    hr = threading->XAsyncBegin( async, context, &UserAddIdentity, "XUserAddAsync", XUserAddProvider );
    threading->Release();
    if ( FAILED( hr ) ) context->Release();
    return hr;
}
HRESULT WINAPI XUserImpl::XUserAddResult( XAsyncBlock *async, XUserHandle *newUser )
{
    if ( !async || !newUser ) return E_POINTER;
    *newUser = nullptr;
    IXThreadingImpl *threading = nullptr;
    auto hr =
        QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) );
    if ( FAILED( hr ) ) return hr;
    SIZE_T size = 0;
    hr = threading->XAsyncGetResultSize( async, &size );
    if ( SUCCEEDED( hr ) )
        hr = size == sizeof( *newUser )
                 ? threading->XAsyncGetResult( async, &UserAddIdentity, sizeof( *newUser ), newUser, nullptr )
                 : E_INVALIDARG;
    threading->Release();
    if ( SUCCEEDED( hr ) && *newUser ) nexus::presence::Start( *newUser );
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetLocalId( XUserHandle user, XUserLocalId *userLocalId )
{

    if ( !user || !userLocalId ) return E_INVALIDARG;
    userLocalId->value = 1;
    return S_OK;
}

HRESULT WINAPI XUserImpl::XUserFindUserByLocalId( XUserLocalId userLocalId, XUserHandle *handle )
{

    return find_signed_in_user( 0, userLocalId.value, handle );
}

HRESULT WINAPI XUserImpl::XUserGetId( XUserHandle user, UINT64 *userId )
{

    if ( !user || !userId ) return E_INVALIDARG;
    if ( FAILED( user_wait_init( user ) ) ) return E_GAMEUSER_NO_DEFAULT_USER;
    *userId = user->xuid;
    return S_OK;
}

HRESULT WINAPI XUserImpl::XUserFindUserById( UINT64 userId, XUserHandle *handle )
{

    return find_signed_in_user( userId, 0, handle );
}

HRESULT WINAPI XUserImpl::XUserGetIsGuest( XUserHandle user, BOOLEAN *isGuest )
{

    if ( !user || !isGuest ) return E_INVALIDARG;
    /* This provider creates authenticated Xbox users, not guest users. */
    *isGuest = FALSE;
    return S_OK;
}

HRESULT WINAPI XUserImpl::XUserGetState( XUserHandle user, XUserState *state )
{

    if ( !user || !state ) return E_INVALIDARG;
    /* SignedIn describes platform identity, not network connectivity. Preserve
     * the PR#28 XUser handle and its real identity/token/cloud-save data. */
    *state = user->xuid ? XUserState::SignedIn : XUserState::SignedOut;
    return S_OK;
}

HRESULT WINAPI XUserImpl::__PADDING__()
{

    return E_NOTIMPL;
}

struct XUserGetGamerPictureContext
{
    LONG refs, canceled;
    XUserHandle user;
    XUserGamerPictureSize pictureSize;
    SIZE_T bufferSize;
    BYTE *buffer;
};

static void gamer_picture_release( struct XUserGetGamerPictureContext *context )
{
    if ( !InterlockedDecrement( &context->refs ) )
    {
        ( context->user )->Release();
        free( context->buffer );
        free( context );
    }
}

static HRESULT WINAPI gamer_picture_phase( XAsyncOp op, const XAsyncProviderData *data )
{
    IJsonObject *object = NULL, *profile = NULL, *setting = NULL;
    static const WCHAR *accept[] = { L"image/png", NULL };
    WCHAR *auth = NULL, *headers = NULL, *url = NULL;
    WCHAR signatureW[104] = { 0 };
    char *authA = NULL, signature[104];
    struct endpoint info;
    static const char profileUrlA[] = "https://profile.xboxlive.com/users/me/profile/settings?settings=PublicGamerpic";
    static const WCHAR profileUrlW[] =
        L"https://profile.xboxlive.com/users/me/profile/settings?settings=PublicGamerpic";
    IJsonArray *profiles = NULL, *settings = NULL;
    struct XUserGetGamerPictureContext *context;
    const WCHAR *suffix, *valueBuffer;
    IXThreadingImpl *xthreading;
    HSTRING value = NULL;
    BYTE *buffer = NULL;
    SIZE_T size;
    HRESULT hr;

    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    context = ( struct XUserGetGamerPictureContext * )data->context;

    switch ( op )
    {
    case XAsyncOp::Begin:
        hr = ( xthreading )->XAsyncSchedule( data->async, 0 );
        break;

    case XAsyncOp::GetResult:
        memcpy( data->buffer, context->buffer, context->bufferSize );
        break;

    case XAsyncOp::DoWork:
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) { hr = E_ABORT; goto cleanup; }
        switch ( context->pictureSize )
        {
        case XUserGamerPictureSize::Small:
            suffix = L"&format=png&w=64&h=64";
            break;
        case XUserGamerPictureSize::Medium:
            suffix = L"&format=png&w=208&h=208";
            break;
        case XUserGamerPictureSize::Large:
            suffix = L"&format=png&w=424&h=424";
            break;
        case XUserGamerPictureSize::ExtraLarge:
            suffix = L"&format=png&w=1080&h=1080";
            break;
        default:
            hr = E_INVALIDARG;
            goto cleanup;
        }

        if ( FAILED( hr = ( context->user )->GetAuthorization( L"http://xboxlive.com", &auth ) ) ) goto cleanup;
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) { hr = E_ABORT; goto cleanup; }
        /* This internal call needs the same proof-of-possession signature
         * as title requests, and the profile service's v2 contract. Never
         * forward the Xbox credential or signature to the image CDN. */
        if ( FAILED( hr = ( context->user )->GetEndpointInfo( profileUrlA, &info ) ) ) goto cleanup;
        if ( info.policy )
        {
            int authLength = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, auth, -1, NULL, 0, NULL, NULL );
            if ( !authLength )
            {
                hr = HRESULT_FROM_WIN32( GetLastError() );
                goto cleanup;
            }
            if ( !( authA = static_cast<std::remove_reference_t<decltype( authA )>>( calloc( authLength, 1 ) ) ) )
            {
                hr = E_OUTOFMEMORY;
                goto cleanup;
            }
            if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, auth, -1, authA, authLength, NULL, NULL ) )
            {
                hr = HRESULT_FROM_WIN32( GetLastError() );
                goto cleanup;
            }
            if ( FAILED(
                     hr = ( context->user )
                              ->GetSignature( info.policy->version, "GET", profileUrlA, authA, 0, NULL, signature ) ) )
                goto cleanup;
            if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, signature, 104, signatureW, 104 ) )
            {
                hr = HRESULT_FROM_WIN32( GetLastError() );
                goto cleanup;
            }
        }
        if ( !( headers = static_cast<std::remove_reference_t<decltype( headers )>>(
                    calloc( wcslen( auth ) + wcslen( signatureW ) + 96, sizeof( WCHAR ) ) ) ) )
        {
            hr = E_OUTOFMEMORY;
            goto cleanup;
        }
        wcscpy( headers, L"Authorization: " );
        wcscat( headers, auth );
        wcscat( headers, L"\r\nx-xbl-contract-version: 2\r\n" );
        if ( signatureW[0] )
        {
            wcscat( headers, L"Signature: " );
            wcscat( headers, signatureW );
            wcscat( headers, L"\r\n" );
        }
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) { hr = E_ABORT; goto cleanup; }
        if ( FAILED( hr = context->user->transport.Http( L"GET", profileUrlW, NULL, headers, ACCEPT_JSON, &buffer,
                                                         &size ) ) )
            goto cleanup;
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) { hr = E_ABORT; goto cleanup; }
        if ( FAILED( hr = parse_json( ( char * )buffer, size, &object ) ) ) goto cleanup;
        if ( FAILED( hr = get_json_array( object, L"profileUsers", &profiles ) ) ) goto cleanup;
        if ( FAILED( hr = ( profiles )->GetObjectAt( 0, &profile ) ) ) goto cleanup;
        if ( FAILED( hr = get_json_array( profile, L"settings", &settings ) ) ) goto cleanup;
        if ( FAILED( hr = ( settings )->GetObjectAt( 0, &setting ) ) ) goto cleanup;
        if ( FAILED( hr = get_json_string( setting, L"value", &value ) ) ) goto cleanup;
        valueBuffer = WindowsGetStringRawBuffer( value, NULL );
        if ( !( url = static_cast<std::remove_reference_t<decltype( url )>>(
                    calloc( wcslen( valueBuffer ) + wcslen( suffix ) + 1, sizeof( WCHAR ) ) ) ) )
        {
            hr = E_OUTOFMEMORY;
            goto cleanup;
        }

        wcscpy( url, valueBuffer );
        wcscat( url, suffix );
        if ( !wcschr( valueBuffer, '?' ) ) url[wcslen( valueBuffer )] = '?';
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) { hr = E_ABORT; goto cleanup; }
        hr = context->user->transport.Http( L"GET", url, NULL, NULL, accept, &context->buffer, &context->bufferSize );

    cleanup:
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) hr = E_ABORT;
        ( xthreading )->XAsyncComplete( data->async, hr, SUCCEEDED( hr ) ? context->bufferSize : 0 );
        if ( profiles ) ( profiles )->Release();
        if ( settings ) ( settings )->Release();
        if ( profile ) ( profile )->Release();
        if ( setting ) ( setting )->Release();
        if ( object ) ( object )->Release();
        if ( value ) WindowsDeleteString( value );
        if ( headers ) free( headers );
        if ( buffer ) free( buffer );
        if ( auth ) free( auth );
        free( authA );
        if ( url ) free( url );
        hr = S_OK;
        break;

    case XAsyncOp::Cleanup:
        gamer_picture_release( context );
        break;

    case XAsyncOp::Cancel:
        InterlockedExchange( &context->canceled, TRUE );
        break;
    }

    ( xthreading )->Release();
    return hr;
}

struct gamer_picture_worker
{
    XAsyncProviderData data;
    IXThreadingImpl *threading;
};

static DWORD WINAPI gamer_picture_worker_thread( void *arg )
{
    struct gamer_picture_worker *worker = static_cast<struct gamer_picture_worker *>( arg );
    auto *context = static_cast<XUserGetGamerPictureContext *>( worker->data.context );
    HRESULT hr, com = CoInitializeEx( NULL, COINIT_MULTITHREADED );
    hr = InterlockedCompareExchange( &context->canceled, 0, 0 )
             ? E_ABORT
             : gamer_picture_phase( XAsyncOp::DoWork, &worker->data );
    if ( FAILED( hr ) ) ( worker->threading )->XAsyncComplete( worker->data.async, hr, 0 );
    if ( SUCCEEDED( com ) ) CoUninitialize();
    gamer_picture_release( context );
    ( worker->threading )->Release();
    free( worker );
    return 0;
}

static HRESULT WINAPI XUserGetGamerPictureProvider( XAsyncOp op, const XAsyncProviderData *data )
{
    struct XUserGetGamerPictureContext *context = static_cast<struct XUserGetGamerPictureContext *>( data->context );
    struct gamer_picture_worker *worker;
    HANDLE thread;
    HRESULT hr;
    if ( op != XAsyncOp::DoWork ) return gamer_picture_phase( op, data );
    if ( !( worker = static_cast<std::remove_reference_t<decltype( worker )>>( calloc( 1, sizeof( *worker ) ) ) ) )
        return E_OUTOFMEMORY;
    worker->data = *data;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&worker->threading ) ) )
    {
        free( worker );
        return hr;
    }
    InterlockedIncrement( &context->refs );
    if ( !( thread = CreateThread( NULL, 0, gamer_picture_worker_thread, worker, 0, NULL ) ) )
    {
        hr = HRESULT_FROM_WIN32( GetLastError() );
        gamer_picture_release( context );
        ( worker->threading )->Release();
        free( worker );
        return hr;
    }
    CloseHandle( thread );
    return E_PENDING;
}

HRESULT WINAPI XUserImpl::XUserGetGamerPictureAsync( XUserHandle user, XUserGamerPictureSize pictureSize,
                                                     XAsyncBlock *async )
{
    struct XUserGetGamerPictureContext *context;
    IXThreadingImpl *xthreading;
    HRESULT hr;

    if ( !user || !async ) return E_POINTER;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    if ( !( context = static_cast<std::remove_reference_t<decltype( context )>>( calloc( 1, sizeof( *context ) ) ) ) )
    {
        ( xthreading )->Release();
        return E_OUTOFMEMORY;
    }

    context->refs = 1;
    context->pictureSize = pictureSize;
    if ( FAILED( hr = this->XUserDuplicateHandle( user, &context->user ) ) )
    {
        ( xthreading )->Release();
        free( context );
        return hr;
    }

    hr = ( xthreading )->XAsyncBegin( async, context, NULL, "XUserGetGamerPictureAsync", XUserGetGamerPictureProvider );
    ( xthreading )->Release();
    if ( FAILED( hr ) ) gamer_picture_release( context );
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetGamerPictureResultSize( XAsyncBlock *async, SIZE_T *bufferSize )
{
    IXThreadingImpl *xthreading;
    HRESULT hr;

    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    hr = ( xthreading )->XAsyncGetResultSize( async, bufferSize );
    ( xthreading )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetGamerPictureResult( XAsyncBlock *async, SIZE_T bufferSize, void *buffer,
                                                      SIZE_T *bufferUsed )
{
    IXThreadingImpl *xthreading;
    HRESULT hr;

    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    hr = ( xthreading )->XAsyncGetResult( async, NULL, bufferSize, buffer, bufferUsed );
    ( xthreading )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetAgeGroup( XUserHandle user, XUserAgeGroup *ageGroup )
{
    HRESULT hr;

    if ( !user || !ageGroup ) return E_INVALIDARG;
    *ageGroup = XUserAgeGroup::Unknown;
    if ( FAILED( hr = user_wait_init( user ) ) ) return hr;
    *ageGroup = user->age_group;
    return S_OK;
}

HRESULT XUser::CheckPrivilege( XUserPrivilege privilege, BOOLEAN *granted, XUserPrivilegeDenyReason *reason )
{
    if ( !granted ) return E_INVALIDARG;
    *granted = FALSE;
    if ( reason ) *reason = XUserPrivilegeDenyReason::Unknown;
    if ( !privilege_valid( privilege ) ) return E_INVALIDARG;
    HRESULT hr = user_wait_init( this );
    if ( FAILED( hr ) ) return hr;
    AcquireSRWLockShared( &privilegeLock );
    bool cached = privilegesKnown && GetTickCount64() - privilegesCheckedAt < 60000;
    if ( cached ) *granted = grantedPrivileges[static_cast<UINT32>( privilege )];
    ReleaseSRWLockShared( &privilegeLock );
    if ( !cached )
    {
        char *authorization = nullptr;
        hr = auth_xsts_authorize( this, "http://xboxlive.com", TRUE, &authorization, privilege, granted );
        free( authorization );
        if ( FAILED( hr ) ) return hr;
    }
    if ( reason && *granted ) *reason = XUserPrivilegeDenyReason::None;
    return S_OK;
}

HRESULT WINAPI XUserImpl::XUserCheckPrivilege( XUserHandle user, XUserPrivilegeOptions options,
                                               XUserPrivilege privilege, BOOLEAN *hasPrivilege,
                                               XUserPrivilegeDenyReason *reason )
{
    if ( !hasPrivilege ) return E_INVALIDARG;
    *hasPrivilege = FALSE;
    if ( reason ) *reason = XUserPrivilegeDenyReason::Unknown;
    if ( !user || ( options != XUserPrivilegeOptions::None && options != XUserPrivilegeOptions::AllUsers ) )
        return E_INVALIDARG;
    return user->CheckPrivilege( privilege, hasPrivilege, reason );
}

static HRESULT user_verify_privilege( XUser *iface, XUserPrivilege privilege )
{
    XUserHandle user = iface;
    BOOLEAN granted = FALSE;
    char *auth = NULL;
    HRESULT hr;
    if ( FAILED( hr = user_wait_init( user ) ) ) return hr;
    if ( !user->xuid || !user->userToken || !user->deviceToken || !user->proofKey ) return E_GAMEUSER_NO_AUTH_USER;
    hr = auth_xsts_authorize( user, "http://xboxlive.com", TRUE, &auth, privilege, &granted );
    free( auth );
    if ( SUCCEEDED( hr ) && !granted ) hr = E_GAMEUSER_FAILED_TO_RESOLVE;
    /* Parent/ban/subscription remediation UI is not implemented. Never claim
     * resolution, or change account settings, when the service denies access. */
    auth_metadata( "resolve-privilege", user, hr, 0, TRUE, !!user->titleToken );

    return hr;
}

HRESULT WINAPI XUserImpl::XUserResolvePrivilegeWithUiAsync( XUserHandle user, XUserPrivilegeOptions options,
                                                            XUserPrivilege privilege, XAsyncBlock *async )
{
    IXThreadingImpl *threading;
    HRESULT hr;

    if ( !user || !async || !xuser_is_current_user( user ) ) return E_INVALIDARG;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&threading ) ) ) return hr;
    hr = privilege_begin( threading, user, options, privilege, async, user_verify_privilege );
    ( threading )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserResolvePrivilegeWithUiResult( XAsyncBlock *async )
{
    IXThreadingImpl *threading;
    HRESULT hr;

    if ( !async ) return E_INVALIDARG;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&threading ) ) ) return hr;
    hr = privilege_result( threading, async );
    ( threading )->Release();
    return hr;
}

static const char tokenSignatureIdentity = 0, tokenSignatureUtf16Identity = 0;

static bool AddTokenContextSize( SIZE_T &size, SIZE_T extra ) noexcept
{
    if ( extra > SIZE_MAX - size ) return false;
    size += extra;
    return true;
}

struct XUserGetTokenAndSignatureContext
{
    LONG refs;
    LONG canceled;
    XUserHandle user;
    XUserGetTokenAndSignatureOptions options;
    char *url;
    char *method;
    SIZE_T headersSize;
    char *headers;
    SIZE_T bodySize;
    void *bodyBuffer;
    BOOLEAN isUtf16;
    SIZE_T dataSize;
    union
    {
        XUserGetTokenAndSignatureData *data;
        XUserGetTokenAndSignatureUtf16Data *dataUtf16;
    };
};

static void token_signature_release( struct XUserGetTokenAndSignatureContext *context )
{
    if ( !InterlockedDecrement( &context->refs ) )
    {
        ( context->user )->Release();
        free( context->data );
        free( context );
    }
}

/* Work is invoked only by the retained background worker below. Other provider
 * phases still execute on the caller's requested queue, including completion. */
static HRESULT WINAPI token_signature_phase( XAsyncOp op, const XAsyncProviderData *data )
{
    struct XUserGetTokenAndSignatureContext *context;
    char *buffer = NULL, signature[104];
    IXThreadingImpl *xthreading;
    struct endpoint info;
    WCHAR *auth = NULL;
    SIZE_T size = 0;
    HRESULT hr;

    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    context = ( struct XUserGetTokenAndSignatureContext * )data->context;

    switch ( op )
    {
    case XAsyncOp::Begin:
        hr = ( xthreading )->XAsyncSchedule( data->async, 0 );
        break;

    case XAsyncOp::GetResult:
    {
        char *base = ( char * )context->data, *out = static_cast<char *>( data->buffer );
        memcpy( out, base, context->dataSize );
        if ( context->isUtf16 )
        {
            XUserGetTokenAndSignatureUtf16Data *result =
                static_cast<XUserGetTokenAndSignatureUtf16Data *>( data->buffer );
            if ( result->token ) result->token = ( WCHAR * )( out + ( ( char * )result->token - base ) );
            if ( result->signature ) result->signature = ( WCHAR * )( out + ( ( char * )result->signature - base ) );
        }
        else
        {
            XUserGetTokenAndSignatureData *result = static_cast<XUserGetTokenAndSignatureData *>( data->buffer );
            if ( result->token ) result->token = out + ( result->token - base );
            if ( result->signature ) result->signature = out + ( result->signature - base );
        }
        break;
    }

    case XAsyncOp::DoWork:
    {
        HSTRING ownedParty = nullptr, ownedType = nullptr;
        BOOLEAN configured = FALSE;
        auth_metadata( "get-token-begin", context->user, E_PENDING, 0, TRUE, !!context->user->titleToken );
        if ( FAILED( hr = ( context->user )->GetEndpointInfo( context->url, &info ) ) )
        {
            memset( &info, 0, sizeof( info ) );
            if ( FAILED( hr = token_fallback_party( context->url, &ownedParty ) ) ||
                 FAILED( hr = WindowsCreateString( L"JWT", 3, &ownedType ) ) ) goto complete;
            info.relyingParty = ownedParty;
            info.tokenType = ownedType;
            /* Only the unmatched-URL fallback above leaves this FALSE. */
        }
        else configured = TRUE;
        /* A configured endpoint with neither a token type nor a signature
         * policy explicitly requires neither, so report the documented
         * "no token required" instead of succeeding with a null token. The
         * unmatched-URL fallback keeps its existing JWT audience behaviour.
         * https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xuser/xuser_members */
        if ( configured && !info.tokenType && !info.policy )
        {
            hr = E_GAMEUSER_NO_TOKEN_REQUIRED;
            goto complete;
        }
        if ( info.tokenType &&
             FAILED( hr = ( context->user )
                              ->GetAuthorization( WindowsGetStringRawBuffer( info.relyingParty, NULL ), &auth,
                                  ( static_cast<UINT32>( context->options ) &
                                    static_cast<UINT32>( XUserGetTokenAndSignatureOptions::ForceRefresh ) ) != 0 ) ) )
            goto complete;

        if ( context->isUtf16 )
        {
            /* The working community stand-in returns a present, empty
             * signature (count 1, L"") when no signature policy applies;
             * consumers treat NULL as a hard failure on this title. */
            /* XUser writes 104 base64 characters, without a terminator.
             * Public results are C strings, including the trailing NUL in
             * their buffer counts, just like the authorization token. */
            context->dataSize = sizeof( *context->dataUtf16 ) +
                                ( auth ? ( wcslen( auth ) + 1 ) * sizeof( WCHAR ) : 0 ) +
                                ( info.policy ? 105 * sizeof( WCHAR ) : sizeof( WCHAR ) );
            if ( !( context->dataUtf16 = static_cast<std::remove_reference_t<decltype( context->dataUtf16 )>>(
                        calloc( 1, context->dataSize ) ) ) )
            {
                hr = E_OUTOFMEMORY;
                goto complete;
            }
            if ( auth )
            {
                context->dataUtf16->tokenCount = wcslen( auth ) + 1;
                context->dataUtf16->token = ( WCHAR * )( context->dataUtf16 + 1 );
                wcscpy( ( WCHAR * )context->dataUtf16->token, auth );
            }
            if ( info.policy )
            {
                if ( auth )
                {
                    if ( !( size =
                                WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, auth, -1, NULL, 0, NULL, NULL ) ) )
                        goto error;
                    if ( !( buffer = static_cast<std::remove_reference_t<decltype( buffer )>>( calloc( 1, size ) ) ) )
                    {
                        hr = E_OUTOFMEMORY;
                        goto complete;
                    }
                    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, auth, -1, buffer, size, NULL, NULL ) )
                        goto error;
                }
                context->dataUtf16->signatureCount = 105;
                context->dataUtf16->signature =
                    ( WCHAR * )( context->dataUtf16 + 1 ) + ( auth ? wcslen( auth ) + 1 : 0 );
                if ( FAILED( hr = ( context->user )
                                      ->GetSignature( info.policy->version, context->method, context->url,
                                                      ( auth ? buffer : "" ),
                                                      std::min<SIZE_T>( context->bodySize, info.policy->maxBodyBytes ),
                                                      context->bodyBuffer, signature ) ) )
                    goto complete;
                if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, signature, 104,
                                           ( WCHAR * )context->dataUtf16->signature, 104 ) )
                    goto error;
            }
            else
            {
                context->dataUtf16->signatureCount = 1;
                context->dataUtf16->signature =
                    ( WCHAR * )( context->dataUtf16 + 1 ) + ( auth ? wcslen( auth ) + 1 : 0 );
            }
        }
        else
        {
            if ( auth && !( size = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, auth, wcslen( auth ), NULL, 0,
                                                        NULL, NULL ) ) )
                goto error;
            context->dataSize = sizeof( *context->data ) + ( auth ? size + 1 : 0 ) + ( info.policy ? 105 : 1 );
            if ( !( context->data = static_cast<std::remove_reference_t<decltype( context->data )>>(
                        calloc( 1, context->dataSize ) ) ) )
            {
                hr = E_OUTOFMEMORY;
                goto complete;
            }
            if ( auth )
            {
                context->data->tokenSize = size + 1;
                context->data->token = ( char * )( context->data + 1 );
                if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, auth, wcslen( auth ),
                                           ( char * )context->data->token, size, NULL, NULL ) )
                    goto error;
            }
            if ( info.policy )
            {
                context->data->signatureSize = 105;
                context->data->signature = ( char * )( context->data + 1 ) + ( auth ? size + 1 : 0 );
                if ( FAILED( hr = ( context->user )
                                      ->GetSignature( info.policy->version, context->method, context->url,
                                                      ( auth ? context->data->token : "" ),
                                                      std::min<SIZE_T>( context->bodySize, info.policy->maxBodyBytes ),
                                                      context->bodyBuffer, ( char * )context->data->signature ) ) )
                    goto complete;
            }
            else
            {
                context->data->signatureSize = 1;
                context->data->signature = ( char * )( context->data + 1 ) + ( auth ? size + 1 : 0 );
            }
        }
        goto complete;

    error:
        hr = HRESULT_FROM_WIN32( GetLastError() );
    complete:
        WindowsDeleteString( ownedParty );
        WindowsDeleteString( ownedType );
        auth_metadata( "get-token-complete", context->user, hr, 0, TRUE, !!context->user->titleToken );
        if ( FAILED( hr ) )
        {
            free( context->data );
            context->data = NULL;
        }
        if ( buffer ) free( buffer );
        if ( auth ) free( auth );
        /* Completion can synchronously consume/free this context. */
        ( xthreading )->XAsyncComplete( data->async, hr, SUCCEEDED( hr ) ? context->dataSize : 0 );
        hr = S_OK;
        break;
    }

    case XAsyncOp::Cleanup:
        token_signature_release( context );
        break;

    case XAsyncOp::Cancel:
        InterlockedExchange( &context->canceled, TRUE );
        break;
    }

    ( xthreading )->Release();
    return hr;
}

struct token_signature_worker
{
    XAsyncProviderData data;
    IXThreadingImpl *threading;
};

static DWORD WINAPI token_signature_worker_thread( void *arg )
{
    struct token_signature_worker *worker = static_cast<struct token_signature_worker *>( arg );
    auto *context = static_cast<XUserGetTokenAndSignatureContext *>( worker->data.context );
    HRESULT hr, com = CoInitializeEx( NULL, COINIT_MULTITHREADED );
    if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) )
        hr = E_ABORT;
    else
        hr = token_signature_phase( XAsyncOp::DoWork, &worker->data );
    /* The normal phase completes with the real network result. Cover failures
     * before it can complete too; XAsyncComplete is idempotent after cancel. */
    if ( FAILED( hr ) ) ( worker->threading )->XAsyncComplete( worker->data.async, hr, 0 );
    if ( SUCCEEDED( com ) ) CoUninitialize();
    token_signature_release( context );
    ( worker->threading )->Release();
    free( worker );
    return 0;
}

static HRESULT WINAPI XUserGetTokenAndSignatureProvider( XAsyncOp op, const XAsyncProviderData *data )
{
    struct XUserGetTokenAndSignatureContext *context =
        static_cast<struct XUserGetTokenAndSignatureContext *>( data->context );
    struct token_signature_worker *worker;
    HANDLE thread;
    HRESULT hr;
    if ( op != XAsyncOp::DoWork ) return token_signature_phase( op, data );
    if ( !( worker = static_cast<std::remove_reference_t<decltype( worker )>>( calloc( 1, sizeof( *worker ) ) ) ) )
        return E_OUTOFMEMORY;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&worker->threading ) ) )
    {
        free( worker );
        return hr;
    }
    worker->data = *data; /* Runtime-owned async block, not caller stack memory. */
    InterlockedIncrement( &context->refs );
    if ( !( thread = CreateThread( NULL, 0, token_signature_worker_thread, worker, 0, NULL ) ) )
    {
        hr = HRESULT_FROM_WIN32( GetLastError() );
        token_signature_release( context );
        ( worker->threading )->Release();
        free( worker );
        return hr;
    }
    CloseHandle( thread );
    return E_PENDING;
}

HRESULT WINAPI XUserImpl::XUserGetTokenAndSignatureAsync( XUserHandle user, XUserGetTokenAndSignatureOptions options,
                                                          const char *method, const char *url, SIZE_T headerCount,
                                                          const XUserGetTokenAndSignatureHttpHeader *headers,
                                                          SIZE_T bodySize, const void *bodyBuffer, XAsyncBlock *async )
{
    struct XUserGetTokenAndSignatureContext *context;
    SIZE_T contextSize, headersSize = 0;
    IXThreadingImpl *xthreading;
    HRESULT hr;
    char *ptr;

    if ( !user || !async || !method || !url || !*method || !*url || ( headerCount && !headers ) ||
         ( bodySize && !bodyBuffer ) || headerCount > SIZE_MAX / sizeof( *headers ) )
        return E_INVALIDARG;
    contextSize = sizeof( *context );
    if ( !AddTokenContextSize( contextSize, bodySize ) || !AddTokenContextSize( contextSize, strlen( url ) ) ||
         !AddTokenContextSize( contextSize, strlen( method ) ) || !AddTokenContextSize( contextSize, 2 ) )
        return E_INVALIDARG;
    for ( SIZE_T i = 0; i < headerCount; ++i )
    {
        if ( !headers[i].value || !AddTokenContextSize( headersSize, strlen( headers[i].value ) ) ||
             !AddTokenContextSize( headersSize, 1 ) )
            return E_INVALIDARG;
    }
    if ( !AddTokenContextSize( contextSize, headersSize ) ) return E_INVALIDARG;

    if ( !( context = static_cast<std::remove_reference_t<decltype( context )>>( calloc( 1, contextSize ) ) ) )
        return E_OUTOFMEMORY;
    context->refs = 1;
    ( user )->AddRef();
    context->user = user;
    context->options = options;
    context->headersSize = headersSize;
    context->bodySize = bodySize;
    context->isUtf16 = FALSE;

    /* url */
    ptr = ( char * )context + sizeof( *context );
    ptr += strlen( strcpy( ( context->url = ptr ), url ) ) + 1;
    /* method */
    ptr += ( strlen( strcpy( ( context->method = ptr ), method ) ) + 1 );
    /* headers */
    context->headers = ptr;
    for ( SIZE_T i = 0; i < headerCount; i++ )
        ptr += ( strlen( strcpy( ptr, headers[i].value ) ) + 1 );
    /* body */
    context->bodyBuffer = ptr;
    if ( bodySize ) memcpy( ptr, bodyBuffer, bodySize );

    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) goto error;
    hr = ( xthreading )
             ->XAsyncBegin( async, context, &tokenSignatureIdentity, "XUserGetTokenAndSignatureAsync",
                            XUserGetTokenAndSignatureProvider );
    ( xthreading )->Release();
    if ( FAILED( hr ) ) goto error;
    return hr;
error:
    free( context );
    ( user )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetTokenAndSignatureResultSize( XAsyncBlock *async, SIZE_T *bufferSize )
{
    IXThreadingImpl *xthreading;
    HRESULT hr;

    if ( !async || !bufferSize ) return E_POINTER;
    *bufferSize = 0;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    hr = ( xthreading )->XAsyncGetResultSize( async, bufferSize );
    ( xthreading )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetTokenAndSignatureResult( XAsyncBlock *async, SIZE_T bufferSize, void *buffer,
                                                           XUserGetTokenAndSignatureData **ptrToBuffer,
                                                           SIZE_T *bufferUsed )
{
    IXThreadingImpl *xthreading;
    HRESULT hr;

    if ( !ptrToBuffer ) return E_POINTER;
    *ptrToBuffer = nullptr;
    if ( bufferUsed ) *bufferUsed = 0;
    if ( !async || ( bufferSize && !buffer ) ) return E_INVALIDARG;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    hr = ( xthreading )->XAsyncGetResult( async, &tokenSignatureIdentity, bufferSize, buffer, bufferUsed );
    if ( SUCCEEDED( hr ) ) *ptrToBuffer = ( XUserGetTokenAndSignatureData * )buffer;
    ( xthreading )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetTokenAndSignatureUtf16Async(
    XUserHandle user, XUserGetTokenAndSignatureOptions options, const WCHAR *method, const WCHAR *url,
    SIZE_T headerCount, const XUserGetTokenAndSignatureUtf16HttpHeader *headers, SIZE_T bodySize,
    const void *bodyBuffer, XAsyncBlock *async )
{
    SIZE_T contextSize, headersSize = 0, methodLen, urlLen;
    struct XUserGetTokenAndSignatureContext *context;
    IXThreadingImpl *xthreading;
    HRESULT hr;
    char *ptr;
    int size;

    if ( !user || !async || !method || !url || !*method || !*url || ( headerCount && !headers ) ||
         ( bodySize && !bodyBuffer ) || headerCount > SIZE_MAX / sizeof( *headers ) )
        return E_INVALIDARG;
    contextSize = sizeof( *context );
    if ( !AddTokenContextSize( contextSize, bodySize ) ) return E_INVALIDARG;
    if ( !( methodLen = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, method, -1, NULL, 0, NULL, NULL ) ) )
        return HRESULT_FROM_WIN32( GetLastError() );
    if ( !( urlLen = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, url, -1, NULL, 0, NULL, NULL ) ) )
        return HRESULT_FROM_WIN32( GetLastError() );
    if ( !AddTokenContextSize( contextSize, urlLen ) || !AddTokenContextSize( contextSize, methodLen ) )
        return E_INVALIDARG;
    for ( SIZE_T i = 0; i < headerCount; i++ )
    {
        if ( !headers[i].value ) return E_INVALIDARG;
        if ( !( size =
                    WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, headers[i].value, -1, NULL, 0, NULL, NULL ) ) )
            return HRESULT_FROM_WIN32( GetLastError() );
        if ( !AddTokenContextSize( headersSize, size ) ) return E_INVALIDARG;
    }

    if ( !AddTokenContextSize( contextSize, headersSize ) ) return E_INVALIDARG;
    if ( !( context = static_cast<std::remove_reference_t<decltype( context )>>( calloc( 1, contextSize ) ) ) )
        return E_OUTOFMEMORY;
    context->refs = 1;
    ( user )->AddRef();
    context->user = user;
    context->options = options;
    context->headersSize = headersSize;
    context->bodySize = bodySize;
    context->isUtf16 = TRUE;

    /* url */
    ptr = ( char * )context + sizeof( *context );
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, url, -1, ( context->url = ptr ), urlLen, NULL, NULL ) )
        goto error_win32;
    ptr += urlLen;
    /* method */
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, method, -1, ( context->method = ptr ), methodLen, NULL,
                               NULL ) )
        goto error_win32;
    ptr += methodLen;
    /* headers */
    context->headers = ptr;
    for ( SIZE_T i = 0; i < headerCount; i++ )
    {
        if ( !( size =
                    WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, headers[i].value, -1, NULL, 0, NULL, NULL ) ) )
            goto error_win32;
        if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, headers[i].value, -1, ptr, size, NULL, NULL ) )
            goto error_win32;
        ptr += size;
    }
    /* body */
    context->bodyBuffer = ptr;
    if ( bodySize ) memcpy( ptr, bodyBuffer, bodySize );

    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) goto error;
    hr = ( xthreading )
             ->XAsyncBegin( async, context, &tokenSignatureUtf16Identity, "XUserGetTokenAndSignatureUtf16Async",
                            XUserGetTokenAndSignatureProvider );
    ( xthreading )->Release();
    if ( FAILED( hr ) ) goto error;
    return hr;

error_win32:
    hr = HRESULT_FROM_WIN32( GetLastError() );
error:
    free( context );
    ( user )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetTokenAndSignatureUtf16ResultSize( XAsyncBlock *async, SIZE_T *bufferSize )
{
    IXThreadingImpl *xthreading;
    HRESULT hr;

    if ( !async || !bufferSize ) return E_POINTER;
    *bufferSize = 0;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    hr = ( xthreading )->XAsyncGetResultSize( async, bufferSize );
    ( xthreading )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserGetTokenAndSignatureUtf16Result( XAsyncBlock *async, SIZE_T bufferSize, void *buffer,
                                                                XUserGetTokenAndSignatureUtf16Data **ptrToBuffer,
                                                                SIZE_T *bufferUsed )
{
    IXThreadingImpl *xthreading;
    HRESULT hr;

    if ( !ptrToBuffer ) return E_POINTER;
    *ptrToBuffer = nullptr;
    if ( bufferUsed ) *bufferUsed = 0;
    if ( !async || ( bufferSize && !buffer ) ) return E_INVALIDARG;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&xthreading ) ) ) return hr;
    hr = ( xthreading )->XAsyncGetResult( async, &tokenSignatureUtf16Identity, bufferSize, buffer, bufferUsed );
    if ( SUCCEEDED( hr ) ) *ptrToBuffer = ( XUserGetTokenAndSignatureUtf16Data * )buffer;
    ( xthreading )->Release();
    return hr;
}

HRESULT WINAPI XUserImpl::XUserResolveIssueWithUiAsync( XUserHandle user, const char *url, XAsyncBlock *async )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserResolveIssueWithUiResult( XAsyncBlock *async )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserResolveIssueWithUiUtf16Async( XUserHandle user, const WCHAR *url, XAsyncBlock *async )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserResolveIssueWithUiUtf16Result( XAsyncBlock *async )
{

    return E_NOTIMPL;
}

struct user_change_registration
{
    struct user_change_registration *next;
    UINT64 token;
    IXThreadingImpl *threading;
    XTaskQueueHandle queue;
    void *context;
    XUserChangeEventCallback *callback;
};

static struct user_change_registration *user_change_registrations;
static UINT64 next_user_change_token;

HRESULT WINAPI XUserImpl::XUserRegisterForChangeEvent( XTaskQueueHandle queue, void *context,
                                                       XUserChangeEventCallback *callback,
                                                       XTaskQueueRegistrationToken *token )
{
    struct user_change_registration *registration;
    IXThreadingImpl *threading;
    HRESULT hr;

    if ( !token ) return E_INVALIDARG;
    token->token = 0;
    if ( !callback ) return E_INVALIDARG;
    if ( FAILED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, ( void ** )&threading ) ) ) return hr;
    if ( !( registration = static_cast<std::remove_reference_t<decltype( registration )>>(
                calloc( 1, sizeof( *registration ) ) ) ) )
    {
        ( threading )->Release();
        return E_OUTOFMEMORY;
    }
    if ( queue )
        hr = ( threading )->XTaskQueueDuplicateHandle( queue, &registration->queue );
    else
        hr = ( threading )->XTaskQueueGetCurrentProcessTaskQueue( &registration->queue )
                 ? S_OK
                 : HRESULT_FROM_WIN32( ERROR_NO_TASK_QUEUE );
    if ( FAILED( hr ) )
    {
        free( registration );
        ( threading )->Release();
        return hr;
    }
    registration->threading = threading;
    registration->context = context;
    registration->callback = callback;
    AcquireSRWLockExclusive( &signed_in_section );
    if ( !++next_user_change_token ) ++next_user_change_token;
    token->token = registration->token = next_user_change_token;
    registration->next = user_change_registrations;
    user_change_registrations = registration;
    /* Registration observes future changes; adding the initial account is
     * completed by XUserAddAsync, not by a synthetic SignedInAgain event. */
    ReleaseSRWLockExclusive( &signed_in_section );
    return S_OK;
}

BOOLEAN WINAPI XUserImpl::XUserUnregisterForChangeEvent( XTaskQueueRegistrationToken token, BOOLEAN wait )
{
    struct user_change_registration **cursor, *registration = NULL;

    AcquireSRWLockExclusive( &signed_in_section );
    for ( cursor = &user_change_registrations; *cursor; cursor = &( *cursor )->next )
    {
        if ( ( *cursor )->token != token.token ) continue;
        registration = *cursor;
        *cursor = registration->next;
        break;
    }
    ReleaseSRWLockExclusive( &signed_in_section );
    if ( registration )
    {
        ( registration->threading )->XTaskQueueCloseHandle( registration->queue );
        ( registration->threading )->Release();
        free( registration );
    }
    /* No change callbacks are dispatched by the current single-account
     * provider, so there are no in-flight callbacks to wait for. If a future
     * provider dispatches them, add execution refs and cancellation/wait here. */
    return TRUE;
}

HRESULT WINAPI XUserImpl::XUserGetSignOutDeferral( XUserSignOutDeferralHandle *deferral )
{

    *deferral = NULL;
    return E_GAMEUSER_DEFERRAL_NOT_AVAILABLE;
}

void WINAPI XUserImpl::XUserCloseSignOutDeferralHandle( XUserSignOutDeferralHandle deferral ) {}

HRESULT WINAPI XUserImpl::XUserAddByIdWithUiAsync( UINT64 userId, XAsyncBlock *async )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserAddByIdWithUiResult( XAsyncBlock *async, XUserHandle *newUser )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserGetMsaTokenSilentlyAsync( XUserHandle user, XUserGetMsaTokenSilentlyOptions options,
                                                         const char *scope, XAsyncBlock *async )
{

    NEXUS_STORE_META( 11, E_NOTIMPL, 0, NULL );
    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserGetMsaTokenSilentlyResult( XAsyncBlock *async, SIZE_T resultTokenSize, char *resultToken,
                                                          SIZE_T *resultTokenUsed )
{

    NEXUS_STORE_META( 12, E_NOTIMPL, 0, NULL );
    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserGetMsaTokenSilentlyResultSize( XAsyncBlock *async, SIZE_T *tokenSize )
{

    NEXUS_STORE_META( 13, E_NOTIMPL, 0, NULL );
    return E_NOTIMPL;
}

BOOLEAN XUser::IsStoreUser()
{
    if ( FAILED( user_wait_init( this ) ) ) return FALSE;
    return xuid && xbox_msa_id[0] && store_msa_id[0] && !strcmp( xbox_msa_id, store_msa_id );
}

BOOLEAN WINAPI XUserImpl::XUserIsStoreUser( XUserHandle user )
{
    return user && xuser_is_current_user( user ) && user->IsStoreUser();
}

/* Remote-connect and SPoP prompt registrations are accepted and never
 * raised: this runtime has no remote device pairing or subscription
 * prompts to deliver. Refusing them in the session-setup window left the
 * title's platform state incomplete (observed in the Gears online
 * transition right before the queue/token flow). */
HRESULT WINAPI XUserImpl::XUserPlatformRemoteConnectSetEventHandlers(
    XTaskQueueHandle queue, XUserPlatformRemoteConnectEventHandlers *handlers )
{

    if ( !handlers ) return E_INVALIDARG;
    return S_OK;
}

HRESULT WINAPI XUserImpl::XUserPlatformRemoteConnectCancelPrompt( XUserPlatformOperation operation )
{

    return S_OK;
}

HRESULT WINAPI XUserImpl::XUserPlatformSpopPromptSetEventHandlers( XTaskQueueHandle queue,
                                                                   XUserPlatformSpopPromptEventHandler *handler,
                                                                   void *context )
{

    if ( !handler ) return E_INVALIDARG;
    return S_OK;
}

HRESULT WINAPI XUserImpl::XUserPlatformSpopPromptComplete( XUserPlatformOperation operation,
                                                           XUserPlatformOperationResult result )
{

    return S_OK;
}

BOOLEAN WINAPI XUserImpl::XUserIsSignOutPresent()
{

    return FALSE;
}

HRESULT WINAPI XUserImpl::XUserSignOutAsync( XUserHandle user, XAsyncBlock *async )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserSignOutResult( XAsyncBlock *async )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserGetGamertag( XUserHandle user, XUserGamertagComponent gamertagComponent,
                                            SIZE_T gamertagSize, char *gamertag, SIZE_T *gamertagUsed )
{

    if ( FAILED( user_wait_init( user ) ) ) return E_GAMEUSER_NO_DEFAULT_USER;

    switch ( gamertagComponent )
    {
    case XUserGamertagComponent::Classic:
        if ( gamertagSize <= strlen( user->gamertag ) ) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
        strcpy( gamertag, user->gamertag );
        if ( gamertagUsed ) *gamertagUsed = strlen( user->gamertag ) + 1;
        return S_OK;

    case XUserGamertagComponent::Modern:
        if ( gamertagSize <= strlen( user->modernGamertag ) ) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
        strcpy( gamertag, user->modernGamertag );
        if ( gamertagUsed ) *gamertagUsed = strlen( user->modernGamertag ) + 1;
        return S_OK;

    case XUserGamertagComponent::ModernSuffix:
        if ( gamertagSize <= strlen( user->modernGamertagSuffix ) )
            return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
        strcpy( gamertag, user->modernGamertagSuffix );
        if ( gamertagUsed ) *gamertagUsed = strlen( user->modernGamertagSuffix ) + 1;
        return S_OK;

    case XUserGamertagComponent::UniqueModern:
        if ( gamertagSize <= strlen( user->uniqueModernGamertag ) )
            return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
        strcpy( gamertag, user->uniqueModernGamertag );
        if ( gamertagUsed ) *gamertagUsed = strlen( user->uniqueModernGamertag ) + 1;
        return S_OK;
    }

    return E_INVALIDARG;
}

HRESULT WINAPI XUserImpl::XUserFindForDevice( const APP_LOCAL_DEVICE_ID *deviceId, XUserHandle *handle )
{

    return E_NOTIMPL;
}

#include "User/DeviceAssociations.h"

static BOOL audio_current_user( XUserLocalId *local )
{
    BOOL available;
    AcquireSRWLockExclusive( &signed_in_section );
    available = signed_in_user != NULL;
    if ( available ) local->value = 1;
    ReleaseSRWLockExclusive( &signed_in_section );
    return available;
}
#include "User/Audio.h"

HRESULT WINAPI XUserImpl::XUserRegisterForDeviceAssociationChanged( XTaskQueueHandle queue, void *context,
                                                                    XUserDeviceAssociationChangedCallback *callback,
                                                                    XTaskQueueRegistrationToken *token )
{

    return device_association_register( queue, context, callback, token );
}

BOOLEAN WINAPI XUserImpl::XUserUnregisterForDeviceAssociationChanged( XTaskQueueRegistrationToken token, BOOLEAN wait )
{

    return device_association_unregister( token, wait );
}

HRESULT WINAPI XUserImpl::XUserGetDefaultAudioEndpointUtf16( XUserLocalId user,
                                                             XUserDefaultAudioEndpointKind defaultAudioEndpointKind,
                                                             SIZE_T endpointIdUtf16Count, WCHAR *endpointIdUtf16,
                                                             SIZE_T *endpointIdUtf16Used )
{
    return audio_get_default( user, defaultAudioEndpointKind, endpointIdUtf16Count, endpointIdUtf16,
                              endpointIdUtf16Used );
}

HRESULT WINAPI XUserImpl::XUserRegisterForDefaultAudioEndpointUtf16Changed(
    XTaskQueueHandle queue, void *context, XUserDefaultAudioEndpointUtf16ChangedCallback *callback,
    XTaskQueueRegistrationToken *token )
{
    return audio_register( queue, context, callback, token );
}

BOOLEAN WINAPI XUserImpl::XUserUnregisterForDefaultAudioEndpointUtf16Changed( XTaskQueueRegistrationToken token,
                                                                              BOOLEAN wait )
{
    return audio_unregister( token, wait );
}

HRESULT WINAPI XUserImpl::XUserFindControllerForUserWithUiAsync( XUserHandle user, XAsyncBlock *async )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XUserImpl::XUserFindControllerForUserWithUiResult( XAsyncBlock *async, APP_LOCAL_DEVICE_ID *deviceId )
{

    return E_NOTIMPL;
}

UINT64 xuser_get_xuid( XUserHandle user ) { return user->xuid; }

HRESULT xuser_signed_request( XUserHandle user, const char *method, const char *url, const char *auth,
                              const char *headers, const void *body, DWORD size, DWORD *status,
                              BYTE **buffer, SIZE_T *bufferSize )
{
    return auth_signed_request( user, method, url, auth, headers, body, size, status, buffer, bufferSize );
}

HRESULT xuser_signed_get_bounded( XUserHandle user, const char *url, const char *auth, const char *extraHeaders,
                                 SIZE_T limit, SRWLOCK *signatureLock, DWORD *status, BYTE **buffer, SIZE_T *bufferSize )
{
    if ( !limit ) return E_INVALIDARG;
    return auth_signed_get_bounded( user, url, auth, extraHeaders, limit, signatureLock, status, buffer, bufferSize );
}

HRESULT xuser_device_authorization( XUserHandle user, const char *relyingParty, char **auth )
{
    HRESULT hr;

    EnterCriticalSection( &user->deviceAuthSection );
    if ( user->deviceAuth && user->deviceAuthAudience && !strcmp( user->deviceAuthAudience, relyingParty ) &&
         GetTickCount64() - user->deviceAuthTime < 3600 * 1000 )
        hr = ( *auth = strdup( user->deviceAuth ) ) ? S_OK : E_OUTOFMEMORY;
    else if ( SUCCEEDED( hr = auth_xsts_authorize( user, relyingParty, FALSE, auth, static_cast<XUserPrivilege>( 0 ), nullptr ) ) )
    {
        free( user->deviceAuth );
        free( user->deviceAuthAudience );
        user->deviceAuth = strdup( *auth );
        user->deviceAuthAudience = strdup( relyingParty );
        user->deviceAuthTime = GetTickCount64();
    }
    LeaveCriticalSection( &user->deviceAuthSection );
    return hr;
}

static XUserImpl x_user;
IXUserImpl *x_user_impl = static_cast<IXUserImpl6 *>( &x_user );
IXUserDeviceImpl *x_user_device_impl = static_cast<IXUserDeviceImpl2 *>( &x_user );
