// SPDX-License-Identifier: LGPL-2.1-or-later
#include "Events.h"
#include "Network.h"
#include "Dialog.h"
#include "../Threading/AsyncIdentity.h"
#include "../../Runtime/Configuration.h"
#include <new>
namespace nexus::invites
{
static const char inviteIdentity = 0, activityIdentity = 0, playersIdentity = 0;
struct UiWork
{
    LONG refs = 1;
    std::atomic<bool> canceled{ false }, completed{ false };
    IXThreadingImpl *threading = nullptr;
    XAsyncBlock *async = nullptr;
    DialogTask task;
    PlayerResults players;
    bool activity = false;
    void Retain() { InterlockedIncrement( &refs ); }
    void Release() { if ( !InterlockedDecrement( &refs ) ) delete this; }
    ~UiWork() { if ( threading ) threading->Release(); }
    void Complete( HRESULT hr )
    {
        if ( !completed.exchange( true ) )
        {
            // A zero-byte completion discards provider state. Keep even an empty
            // selection consumable exactly once using a private one-byte result.
            const SIZE_T bytes = players && SUCCEEDED( hr ) ? ( players->empty() ? 1 : players->size() * sizeof( UINT64 ) ) : 0;
            threading->XAsyncComplete( async, hr, bytes );
        }
    }
};
struct UiWorker { UiWork *work; HMODULE module; };
static DWORD WINAPI RunUi( void *context )
{
    const auto start = *static_cast<UiWorker *>( context ); delete static_cast<UiWorker *>( context );
    auto *work = start.work;
    HRESULT hr = E_ABORT;
    const auto com = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    try { if ( !work->canceled ) hr = work->task( work->canceled ); }
    catch ( ... ) { hr = E_OUTOFMEMORY; }
    // XAsyncComplete ignores E_PENDING. An unexpected pending status after
    // polling has ended must not strand the caller's block indefinitely.
    if ( hr == E_PENDING ) hr = E_FAIL;
    if ( work->canceled ) hr = E_ABORT;
    work->task = {};
    work->Complete( hr ); work->Release();
    if ( SUCCEEDED( com ) ) CoUninitialize();
    FreeLibraryAndExitThread( start.module, 0 );
}
static HRESULT CALLBACK Provider( XAsyncOp operation, const XAsyncProviderData *data )
{
    auto *work = static_cast<UiWork *>( data->context );
    switch ( operation )
    {
    case XAsyncOp::Begin: return work->threading->XAsyncSchedule( data->async, 0 );
    case XAsyncOp::DoWork:
    {
        HMODULE module = nullptr;
        if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<const WCHAR *>( &RunUi ), &module ) ) return E_FAIL;
        auto *start = new ( std::nothrow ) UiWorker{ work, module };
        if ( !start ) { FreeLibrary( module ); return E_OUTOFMEMORY; }
        work->Retain(); const auto thread = CreateThread( nullptr, 0, RunUi, start, 0, nullptr );
        if ( !thread ) { work->Release(); delete start; FreeLibrary( module ); return E_OUTOFMEMORY; }
        CloseHandle( thread );
        return E_PENDING;
    }
    case XAsyncOp::Cancel: work->canceled = true; return S_OK;
    case XAsyncOp::GetResult:
        if ( work->players && !work->players->empty() )
            memcpy( data->buffer, work->players->data(), work->players->size() * sizeof( UINT64 ) );
        return S_OK;
    case XAsyncOp::Cleanup: work->Release(); return S_OK;
    default: return E_NOTIMPL;
    }
}
HRESULT ScheduleDialog( XAsyncBlock *async, bool activity, DialogTask task, PlayerResults players )
{
    if ( !async || !task ) return E_INVALIDARG;
    auto *work = new ( std::nothrow ) UiWork; if ( !work ) return E_OUTOFMEMORY;
    HRESULT hr = E_OUTOFMEMORY;
    try
    {
        work->task = std::move( task ); work->async = async; work->activity = activity;
        work->players = std::move( players );
        hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, reinterpret_cast<void **>( &work->threading ) );
        const auto identity = work->players ? &playersIdentity : activity ? &activityIdentity : &inviteIdentity;
        const auto name = work->players ? "XGameUiShowPlayerPickerAsync" : activity ? "XGameUiShowMultiplayerActivityGameInviteAsync" : "XGameUiShowSendGameInviteAsync";
        if ( SUCCEEDED( hr ) ) hr = work->threading->XAsyncBegin( async, work, identity, name, Provider );
    }
    catch ( ... ) { hr = E_OUTOFMEMORY; }
    if ( FAILED( hr ) ) work->Release();
    return hr;
}
HRESULT PlayerResultCount( XAsyncBlock *async, UINT32 *count )
{
    if ( !count ) return E_INVALIDARG;
    *count = 0;
    auto hr = nexus::GetAsyncStatusForIdentity( async, &playersIdentity );
    if ( FAILED( hr ) ) return hr;
    SIZE_T bytes = 0;
    hr = x_threading_impl->XAsyncGetResultSize( async, &bytes );
    if ( FAILED( hr ) ) return hr;
    if ( !bytes ) return E_ILLEGAL_METHOD_CALL;
    *count = static_cast<UINT32>( bytes / sizeof( UINT64 ) );
    return S_OK;
}
HRESULT PlayerResult( XAsyncBlock *async, UINT32 capacity, UINT64 *players, UINT32 *used )
{
    if ( used ) *used = 0;
    UINT32 count = 0;
    auto hr = PlayerResultCount( async, &count );
    if ( FAILED( hr ) ) return hr;
    if ( capacity < count ) return E_NOT_SUFFICIENT_BUFFER;
    if ( count && !players ) return E_INVALIDARG;
    BYTE empty{};
    hr = x_threading_impl->XAsyncGetResult( async, &playersIdentity, count ? count * sizeof( UINT64 ) : 1,
                                          count ? static_cast<void *>( players ) : &empty, nullptr );
    if ( SUCCEEDED( hr ) && used ) *used = count;
    return hr;
}
struct InviteRequest
{
    XUserHandle user = nullptr;
    UINT32 title = 0;
    bool activity = false;
    std::string id;
    std::vector<std::string> session;
    ~InviteRequest() { if ( user ) x_user_impl->XUserCloseHandle( user ); }
    HRESULT Run( const std::atomic<bool> &canceled )
    {
        std::vector<std::string> reply;
        auto hr = PickerHello( GetBridge(), xuser_get_xuid( user ), title, [&] { return !canceled && xuser_is_current_account( user ); } );
        if ( FAILED( hr ) ) return hr;
        if ( canceled || !xuser_is_current_account( user ) ) return E_ABORT;
        bool many = true;
        {
            auto request = session; request.insert( request.begin(), id ); request.insert( request.begin(), "present-many-v1" );
            if ( activity ) request = { "present-activity-many-v1", id };
            hr = GetBridge().Exchange( request, reply );
            // Only old Core's explicit unknown-operation reply allows a fresh
            // single-user presentation, never a timeout, denial or failed send.
            if ( hr == E_NOTIMPL && reply.empty() )
            {
                if ( canceled || !xuser_is_current_account( user ) ) return E_ABORT;
                many = false;
                request[0] = activity ? "present-activity" : "present";
                hr = GetBridge().Exchange( request, reply );
            }
            // A rejected presentation does not own the ID and must not cancel
            // a pre-existing request that happens to have the same ID.
            if ( hr != S_OK ) return hr == E_PENDING ? E_ABORT : FAILED( hr ) ? hr : E_FAIL;
            const auto deadline = GetTickCount64() + 180000;
            for ( ;; )
            {
                if ( canceled || !xuser_is_current_account( user ) || GetTickCount64() >= deadline ) { hr = E_ABORT; break; }
                hr = GetBridge().Exchange( { many ? "selection-many-v1" : "selection", id }, reply );
                if ( hr == E_PENDING ) { Sleep( 200 ); continue; }
                if ( hr != S_OK && SUCCEEDED( hr ) ) hr = E_FAIL;
                if ( hr == S_OK )
                {
                    InviteProgress progress;
                    if ( reply.size() != 1 ) hr = E_INVALIDARG;
                    else if ( canceled || !xuser_is_current_account( user ) || GetTickCount64() >= deadline ) hr = E_ABORT;
                    else
                    {
                        const auto sendDeadline = GetTickCount64() + 180000;
                        hr = SendPickerSelection( GetNetwork(), user, xuser_get_xuid( user ), title, session, activity, many, reply[0],
                            [&] { return !canceled && xuser_is_current_account( user ) && GetTickCount64() < sendDeadline; }, progress );
                    }
                    if ( hr == E_PENDING ) hr = E_FAIL;
                    std::vector<std::string> complete{ many ? "complete-many-v1" : "complete", id, std::to_string( static_cast<UINT32>( hr ) ) };
                    if ( many )
                    {
                        complete.push_back( std::to_string( progress.accepted ) );
                        complete.push_back( std::to_string( progress.attempted ) );
                    }
                    GetBridge().Exchange( complete, reply );
                    return hr;
                }
                break;
            }
        }
        if ( FAILED( hr ) || canceled ) GetBridge().Exchange( { many ? "cancel-many-v1" : "cancel", id }, reply );
        return hr;
    }
};
static HRESULT StartRequest( XAsyncBlock *async, XUserHandle user, bool activity, std::vector<std::string> session )
{
    if ( !BridgeAvailable() ) return E_NOTIMPL;
    const auto *config = nexus::GetGameConfiguration(); if ( !config || !config->titleId || !xuser_is_current_account( user ) ) return E_ACCESSDENIED;
    try
    {
        auto request = std::make_shared<InviteRequest>(); request->activity = activity; request->title = config->titleId; request->session = std::move( session ); request->id = NewId();
        if ( request->id.empty() ) return E_FAIL;
        const auto hr = x_user_impl->XUserDuplicateHandle( user, &request->user ); if ( FAILED( hr ) ) return hr;
        return ScheduleDialog( async, activity, [request]( const std::atomic<bool> &canceled ) { return request->Run( canceled ); } );
    }
    catch ( ... ) { return E_OUTOFMEMORY; }
}
HRESULT ShowInvite( XAsyncBlock *async, XUserHandle user, const char *scid, const char *name, const char *session, const char *text, const char *context )
{
    if ( !async || !user || !scid || strlen( scid ) != 36 || !name || !*name || strlen( name ) > 100 || !session || !*session || strlen( session ) > 100 || ( text && strlen( text ) > 1024 ) || ( context && strlen( context ) > 1024 ) ) return E_INVALIDARG;
    try { return StartRequest( async, user, false, { scid, name, session, text ? text : "", context ? context : "" } ); }
    catch ( ... ) { return E_OUTOFMEMORY; }
}
HRESULT ShowInviteResult( XAsyncBlock *async ) { return nexus::GetAsyncStatusForIdentity( async, &inviteIdentity ); }
HRESULT ShowActivityInvite( XAsyncBlock *async, XUserHandle user ) { return !async || !user ? E_INVALIDARG : StartRequest( async, user, true, {} ); }
HRESULT ShowActivityInviteResult( XAsyncBlock *async ) { return nexus::GetAsyncStatusForIdentity( async, &activityIdentity ); }
}
