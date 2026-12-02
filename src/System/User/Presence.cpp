// SPDX-License-Identifier: LGPL-2.1-or-later
#include "Presence.h"
#include "SessionWire.h"
#include "../GameInvite/Bridge.h"
#include "../../Runtime/Configuration.h"
#include "../Threading/Atomic64.h"
#include <memory>
#include <new>

namespace nexus::presence
{
namespace
{
Atomic64<UINT64> generation{ 0 };
struct Worker
{
    XUserHandle user;
    HMODULE module;
    UINT64 generation;
    UINT32 title;
    ~Worker() { user->Release(); }
};
void Erase( std::vector<std::string> &fields ) noexcept
{
    for ( auto &field : fields ) SecureZeroMemory( field.data(), field.size() );
    fields.clear();
}
DWORD WINAPI Run( void *context )
{
    std::unique_ptr<Worker> worker( static_cast<Worker *>( context ) );
    const auto com = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    while ( SUCCEEDED( com ) && generation == worker->generation && xuser_is_current_user( worker->user ) )
    {
        std::vector<std::string> fields, reply;
        // An older launcher must not cause background token requests for a
        // feature it cannot publish or clean up.
        if ( FAILED( invites::GetBridge().Exchange( { "presence-ready" }, reply ) ) ) break;
        const auto hr = Prepare( worker->user, worker->title, fields );
        if ( SUCCEEDED( hr ) && generation == worker->generation && xuser_is_current_user( worker->user ) )
            invites::GetBridge().Exchange( fields, reply );
        Erase( fields );
        // Renew signatures as well as presence. Never hold up XUserAddResult or
        // a title callback, and stop promptly when runtime shutdown is requested.
        for ( unsigned i = 0; i < 60 && generation == worker->generation; ++i ) Sleep( 1000 );
    }
    if ( SUCCEEDED( com ) ) CoUninitialize();
    const auto module = worker->module;
    worker.reset();
    FreeLibraryAndExitThread( module, 0 );
}
struct PrivateWorker
{
    AuthSession *user;
    std::mutex *operation;
    HMODULE module;
    std::unique_ptr<AuthSession> renewed;
    ~PrivateWorker() { renewed.reset(); user->Release(); }
    HRESULT PrepareFields( std::vector<std::string> &fields )
    {
        // Keep the caller's projected account lease unchanged. Presence owns
        // replacement leases and accepts only the original authenticated MSA
        // account, Xbox user and issuer-bound title, even after lease expiry.
        auto active = renewed ? renewed.get() : user;
        auto hr = active->ValidateBinding();
        const auto expires = std::min( active->tickets.expires, active->credentialExpiry );
        if ( hr == nexus::auth::wire::Expired ||
             ( SUCCEEDED( hr ) && expires <= active->transport.SessionTime() + 1200000000ull ) )
        {
            auto replacement = std::make_unique<AuthSession>( user->transport, &user->cancelled );
            replacement->selectedAccount = true;
            replacement->ticketRequest = user->ticketRequest;
            auto &request = replacement->ticketRequest;
            request.account.clear(); request.generation = 0;
            request.ticketGeneration = 0; request.refresh = false;
            nexus::auth::Binding binding;
            hr = nexus::auth::wire::Resolve( user->transport, request, binding, user->cancelled );
            if ( FAILED( hr ) ) return hr;
            if ( binding.accountId != user->tickets.accountId ) return E_ACCESSDENIED;
            request.account = binding.account; request.generation = binding.generation;
            replacement->SetConfiguration( *user->Configuration() );
            hr = replacement->Initialize( XUserAddOptions::AddDefaultUserSilently );
            if ( FAILED( hr ) ) return hr;
            hr = replacement->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently );
            replacement->initResult = hr; replacement->initDone = 1;
            if ( FAILED( hr ) ) return hr;
            if ( user->cancelled || replacement->tickets.accountId != user->tickets.accountId ||
                 replacement->xuid != user->xuid ||
                 replacement->titleTokenTitleId != user->ticketRequest.title ) return E_ACCESSDENIED;
            renewed = std::move( replacement ); active = renewed.get();
        }
        if ( FAILED( hr ) ) return hr;
        return Prepare( active, user->ticketRequest.title, fields );
    }
};
DWORD WINAPI RunPrivate( void *context )
{
    std::unique_ptr<PrivateWorker> worker( static_cast<PrivateWorker *>( context ) );
    const auto com = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    try
    {
        while ( SUCCEEDED( com ) && !worker->user->cancelled )
        {
            std::vector<std::string> fields, reply;
            if ( FAILED( invites::GetBridge().Exchange( { "presence-ready" }, reply ) ) ) break;
            HRESULT hr = E_ABORT;
            {
                std::lock_guard lock( *worker->operation );
                if ( !worker->user->cancelled ) hr = worker->PrepareFields( fields );
            }
            if ( SUCCEEDED( hr ) && !worker->user->cancelled )
                invites::GetBridge().Exchange( fields, reply );
            Erase( fields );
            for ( unsigned i = 0; i < 60 && !worker->user->cancelled; ++i ) Sleep( 1000 );
        }
    }
    catch ( ... ) { /* Optional presence must not fail the title. */ }
    if ( SUCCEEDED( com ) ) CoUninitialize();
    const auto module = worker->module;
    worker.reset();
    FreeLibraryAndExitThread( module, 0 );
}
}
HRESULT Prepare( AuthSession *user, UINT32 title, std::vector<std::string> &fields ) noexcept
{
    fields.clear();
    if ( !user || !title || !user->xuid || user->cancelled ) return E_INVALIDARG;
    char *authorization = nullptr;
    HRESULT result = E_FAIL;
    try
    {
        const auto url = "https://userpresence.xboxlive.com/users/xuid(" + std::to_string( user->xuid ) + ")/devices/current/titles/current";
        constexpr char body[] = "{\"state\":\"active\"}";
        UINT32 version = 0;
        result = user->GetPresenceAuthorization( url.c_str(), &authorization, &version, title );
        if ( SUCCEEDED( result ) )
        {
            char post[104]{}, remove[104]{};
            result = user->GetSignature( version, "POST", url.c_str(), authorization, sizeof( body ) - 1, body, post );
            if ( SUCCEEDED( result ) ) result = user->GetSignature( version, "DELETE", url.c_str(), authorization, 0, nullptr, remove );
            if ( SUCCEEDED( result ) ) fields = { "presence", std::to_string( user->xuid ), std::to_string( title ), authorization, std::string( post, 104 ), std::string( remove, 104 ) };
            SecureZeroMemory( post, sizeof( post ) ); SecureZeroMemory( remove, sizeof( remove ) );
        }
    }
    catch ( ... ) { result = E_OUTOFMEMORY; }
    if ( authorization ) { SecureZeroMemory( authorization, strlen( authorization ) ); free( authorization ); }
    if ( FAILED( result ) ) Erase( fields );
    return result;
}
void Start( XUserHandle user ) noexcept
{
    const auto *config = GetGameConfiguration();
    if ( !user || !config || !config->titleId || !invites::BridgeAvailable() ) return;
    HMODULE module = nullptr;
    if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<const WCHAR *>( &Run ), &module ) ) return;
    auto worker = new ( std::nothrow ) Worker{ user, module, ++generation, config->titleId };
    if ( !worker ) { FreeLibrary( module ); return; }
    user->AddRef();
    const auto thread = CreateThread( nullptr, 0, Run, worker, 0, nullptr );
    if ( thread ) CloseHandle( thread );
    else { delete worker; FreeLibrary( module ); }
}
bool StartPrivate( AuthSession *user, std::mutex &operation ) noexcept
{
    if ( !user || !invites::BridgeAvailable() || !user->titleToken ||
         !user->ticketRequest.title || user->titleTokenTitleId != user->ticketRequest.title ) return false;
    HMODULE module = nullptr;
    if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<const WCHAR *>( &RunPrivate ), &module ) ) return false;
    auto worker = new ( std::nothrow ) PrivateWorker{ user, &operation, module };
    if ( !worker ) { FreeLibrary( module ); return false; }
    user->AddRef();
    const auto thread = CreateThread( nullptr, 0, RunPrivate, worker, 0, nullptr );
    if ( thread ) { CloseHandle( thread ); return true; }
    delete worker; FreeLibrary( module ); return false;
}
void Stop() noexcept { ++generation; }
}
