// SPDX-License-Identifier: LGPL-2.1-or-later
// Title-provided UI only. Never display native UI after accepting a custom call.
#include <array>
#include <condition_variable>
#include "XSystem.h"
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace
{
namespace custom
{
enum class Kind { Message, Text, Error };
using Button = XGameUiMessageDialogButton;
const char errorIdentity{};
struct Request
{
    Kind kind;
    std::array<std::optional<std::string>, 5> inputs;
    const char *input( unsigned i ) const { return inputs[i] ? inputs[i]->c_str() : nullptr; }
    Button def{}, cancel{}, selected{};
    XGameUiTextEntryInputScope scope{};
    UINT32 maximum{};
    HRESULT error{};
    std::string answer;
    XGameUiCallbackHandle token{};
    XAsyncBlock *provider{};
    bool claimed{}, revoked{};
    Request *next{};
};
std::mutex lock;
std::condition_variable drained;
unsigned active{};
XGameUiUiCallbacks callbacks{};
Request *pending{};
uintptr_t serial{};

HRESULT install( const XGameUiUiCallbacks &value )
{
    if ( value.showPlayerProfileCardCallback || value.showPlayerPickerCallback || value.showSendGameInviteCallback ||
         value.showAchievementsCallback || value.showMultiplayerActivityGameInviteCallback ) return E_NOTIMPL;
    std::lock_guard guard( lock );
    // Keep the title's callback context stable through dispatch, even if a
    // response or cancellation synchronously reenters the runtime.
    if ( active ) return E_PENDING;
    for ( auto r = pending; r; r = r->next ) if ( !r->revoked && !r->claimed ) return E_PENDING;
    callbacks = value;
    return S_OK;
}

void reset()
{
    std::unique_lock guard( lock );
    callbacks = {};
    // Queued requests must never borrow a later registration. Already answered
    // payloads belong to the caller, not to the callback registration.
    for ( auto r = pending; r; r = r->next ) r->revoked = true;
    for ( ;; )
    {
        auto r = pending;
        while ( r && ( !r->revoked || r->claimed || !r->provider ) ) r = r->next;
        if ( !r ) break;
        r->claimed = true;
        auto async = r->provider;
        guard.unlock();
        x_threading_impl->XAsyncComplete( async, E_ABORT, 0 );
        guard.lock();
    }
    if ( !nexus::titleCallbackDepth ) drained.wait( guard, [] { return !active; } );
}

void release( Request *request )
{
    {
        std::lock_guard guard( lock );
        Request **link = &pending;
        while ( *link != request ) link = &( *link )->next;
        *link = request->next;
    }
    delete request;
}

HRESULT respond( XGameUiCallbackHandle token, Kind kind, Button button = {}, const char *text = nullptr )
{
    if ( !token ) return E_INVALIDARG;
    XAsyncBlock *async;
    SIZE_T size = 0;
    {
        std::lock_guard guard( lock );
        auto r = pending;
        while ( r && r->token != token ) r = r->next;
        if ( !r || r->kind != kind || !r->provider || r->claimed || r->revoked ) return E_INVALIDARG;
        if ( kind == Kind::Message )
        {
            unsigned index = static_cast<unsigned>( button );
            if ( index >= 3 ) return E_INVALIDARG;
            bool defaults = true;
            for ( unsigned i = 2; i < 5; ++i ) if ( r->input( i ) && *r->input( i ) ) defaults = false;
            if ( button != r->cancel && !( defaults && !index ) &&
                 ( !r->input( index + 2 ) || !*r->input( index + 2 ) ) ) return E_INVALIDARG;
            r->selected = button;
            size = sizeof( button );
        }
        if ( kind == Kind::Text )
        {
            const UINT32 limit = !r->maximum || static_cast<unsigned>( r->scope ) == 31 ? 1024 : r->maximum;
            if ( !text || strnlen( text, 4ull * limit + 1 ) > 4ull * limit ) return E_INVALIDARG;
            int units = MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0 );
            if ( !units || static_cast<UINT32>( units - 1 ) > limit ) return E_INVALIDARG;
            try { r->answer = text; }
            catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
            size = r->answer.size() + 1;
        }
        r->claimed = true;
        async = r->provider;
    }
    // A reply and cancellation compete for the same claim. No title code or
    // completion runs under lock; the provider block survives until completion.
    x_threading_impl->XAsyncComplete( async, S_OK, size );
    return S_OK;
}

HRESULT WINAPI provider( XAsyncOp op, const XAsyncProviderData *data )
{
    auto r = static_cast<Request *>( data->context );
    switch ( op )
    {
    case XAsyncOp::Begin: return x_threading_impl->XAsyncSchedule( data->async, 0 );
    case XAsyncOp::DoWork:
    {
        XGameUiUiCallbacks cb;
        {
            std::lock_guard guard( lock );
            if ( r->claimed ) return E_PENDING;
            if ( r->revoked ) return E_ABORT;
            r->provider = data->async;
            cb = callbacks;
            ++active;
            ++nexus::titleCallbackDepth;
        }
        auto queue = data->async->queue;
        if ( r->kind == Kind::Message )
            cb.showMessageDialogCallback( r->token, queue, r->input( 0 ), r->input( 1 ), r->input( 2 ),
                                          r->input( 3 ), r->input( 4 ), r->def, r->cancel, cb.context );
        else if ( r->kind == Kind::Text )
            cb.showTextEntryCallback( r->token, queue, r->input( 0 ), r->input( 1 ), r->input( 2 ), r->scope,
                                      r->maximum, cb.context );
        else cb.showErrorDialogCallback( r->token, queue, r->error, r->input( 0 ), cb.context );
        {
            std::lock_guard guard( lock );
            --nexus::titleCallbackDepth;
            if ( !--active ) drained.notify_all();
        }
        return E_PENDING;
    }
    case XAsyncOp::Cancel:
    {
        {
            std::lock_guard guard( lock );
            if ( r->claimed ) return S_OK;
            r->claimed = true;
        }
        x_threading_impl->XAsyncComplete( data->async, E_ABORT, 0 );
        return S_OK;
    }
    case XAsyncOp::GetResult:
        if ( r->kind == Kind::Message ) memcpy( data->buffer, &r->selected, sizeof( r->selected ) );
        else if ( r->kind == Kind::Text ) memcpy( data->buffer, r->answer.c_str(), r->answer.size() + 1 );
        else return E_UNEXPECTED;
        return S_OK;
    case XAsyncOp::Cleanup: release( r ); return S_OK;
    default: return E_NOTIMPL;
    }
}

// S_FALSE means the existing native path owns this call.
HRESULT begin( XAsyncBlock *async, const void *identity, Kind kind, std::array<const char *, 5> args,
               Button def = {}, Button cancel = {}, XGameUiTextEntryInputScope scope = {},
               UINT32 maximum = 0, HRESULT error = S_OK )
{
    std::unique_ptr<Request> r;
    {
        std::lock_guard guard( lock );
        if ( ( kind == Kind::Message && !callbacks.showMessageDialogCallback ) ||
             ( kind == Kind::Text && !callbacks.showTextEntryCallback ) ||
             ( kind == Kind::Error && !callbacks.showErrorDialogCallback ) ) return S_FALSE;
        if ( serial == UINTPTR_MAX ) return E_OUTOFMEMORY;
        try
        {
            r = std::make_unique<Request>();
            for ( unsigned i = 0; i < args.size(); ++i ) if ( args[i] ) r->inputs[i] = args[i];
        }
        catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
        r->kind = kind;
        r->def = def;
        r->cancel = cancel;
        r->scope = scope;
        r->maximum = maximum;
        r->error = error;
        r->token = reinterpret_cast<XGameUiCallbackHandle>( ++serial );
        r->next = pending;
        pending = r.get();
    }
    auto request = r.release();
    HRESULT hr = x_threading_impl->XAsyncBegin( async, request, identity, "CustomDialog", provider );
    if ( FAILED( hr ) ) release( request );
    return hr;
}
}
}
