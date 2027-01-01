// SPDX-License-Identifier: LGPL-2.1-or-later
#include "Threading/AsyncIdentity.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <new>
#include <string>

namespace
{
constexpr UINT kCancelDialog = WM_APP + 0x4d44;
constexpr UINT_PTR kCancelTimer = 1;
constexpr int kFirstButton = 100;
constexpr int kLayoutError = 200;
constexpr int kDismissedWithoutButton = 201;
const char message_dialog_identity{};
using DialogButton = XGameUiMessageDialogButton;

class DialogLock
{
    SRWLOCK &lock_;
public:
    explicit DialogLock( SRWLOCK &lock ) : lock_( lock ) { AcquireSRWLockExclusive( &lock_ ); }
    ~DialogLock() { ReleaseSRWLockExclusive( &lock_ ); }
    DialogLock( const DialogLock & ) = delete;
    DialogLock &operator=( const DialogLock & ) = delete;
};

struct MessageDialog
{
    std::wstring title, content;
    std::array<std::wstring, 3> labels;
    unsigned default_button{}, cancel_button{};
    DialogButton result{};
    IXThreadingImpl *threading{};
    XAsyncBlock *provider_async{};
    std::atomic<unsigned> references{ 1 };
    SRWLOCK lock = SRWLOCK_INIT;
    HWND window{};
    bool canceled{}, finished{};

    ~MessageDialog() { if ( threading ) threading->Release(); }
    void Retain() noexcept { ++references; }
    void Release() noexcept { if ( --references == 0 ) delete this; }
    void Cancel() noexcept
    {
        DialogLock guard( lock );
        if ( finished ) return;
        canceled = true;
        if ( window ) PostMessageW( window, kCancelDialog, 0, 0 );
    }
};

bool copy_dialog_text( const char *text, std::wstring &result, size_t limit )
{
    if ( !text ) return true;
    const size_t length = strnlen( text, limit + 1 );
    if ( length > limit ) return false;
    if ( length == 0 ) return true;
    const auto bytes = static_cast<int>( length );
    const int size = MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, text, bytes, nullptr, 0 );
    if ( !size ) return false;
    result.resize( static_cast<size_t>( size ) );
    return MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, text, bytes, result.data(), size ) == size;
}

bool init_message_dialog( HWND window, const MessageDialog &state ) noexcept
{
    RECT work{ 0, 0, 640, 480 };
    SystemParametersInfoW( SPI_GETWORKAREA, 0, &work, 0 );
    const int width = static_cast<int>( std::clamp<LONG>( work.right - work.left - 32, 240, 560 ) );
    const int height = static_cast<int>( std::clamp<LONG>( work.bottom - work.top - 64, 210, 370 ) );
    const int rows = static_cast<int>( std::count_if( state.labels.begin(), state.labels.end(),
        []( const std::wstring &label ) { return !label.empty(); } ) );
    const int body_height = height - 32 - rows * 36;
    RECT frame{ 0, 0, width, height };
    AdjustWindowRectEx( &frame, GetWindowLongW( window, GWL_STYLE ), FALSE, GetWindowLongW( window, GWL_EXSTYLE ) );
    const int outer_width = frame.right - frame.left, outer_height = frame.bottom - frame.top;
    SetWindowPos( window, nullptr, work.left + ( work.right - work.left - outer_width ) / 2,
                  work.top + ( work.bottom - work.top - outer_height ) / 2, outer_width, outer_height, SWP_NOZORDER );
    SetWindowTextW( window, state.title.c_str() );
    const HFONT font = static_cast<HFONT>( GetStockObject( DEFAULT_GUI_FONT ) );
    const HWND body = CreateWindowExW( 0, L"EDIT", state.content.c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_READONLY,
        16, 16, width - 32, body_height, window, nullptr, nullptr, nullptr );
    if ( !body ) return false;
    SendMessageW( body, WM_SETFONT, reinterpret_cast<WPARAM>( font ), TRUE );
    for ( unsigned i = 0, row = 0; i < state.labels.size(); ++i )
    {
        if ( state.labels[i].empty() ) continue;
        const auto button = CreateWindowExW( 0, L"BUTTON", state.labels[i].c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_MULTILINE | ( i == state.default_button ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON ),
            16, body_height + 24 + static_cast<int>( row++ ) * 36, width - 32, 30, window,
            reinterpret_cast<HMENU>( static_cast<INT_PTR>( kFirstButton + i ) ), nullptr, nullptr );
        if ( !button ) return false;
        SendMessageW( button, WM_SETFONT, reinterpret_cast<WPARAM>( font ), TRUE );
    }
    const int default_id = kFirstButton + static_cast<int>( state.default_button );
    SendMessageW( window, DM_SETDEFID, static_cast<WPARAM>( default_id ), 0 );
    SetFocus( GetDlgItem( window, default_id ) );
    return true;
}

INT_PTR CALLBACK message_dialog_proc( HWND window, UINT message, WPARAM wparam, LPARAM lparam )
{
    auto *state = reinterpret_cast<MessageDialog *>( GetWindowLongPtrW( window, DWLP_USER ) );
    if ( message == WM_INITDIALOG )
    {
        state = reinterpret_cast<MessageDialog *>( lparam );
        SetWindowLongPtrW( window, DWLP_USER, lparam );
        bool canceled;
        {
            DialogLock guard( state->lock );
            state->window = window;
            canceled = state->canceled;
        }
        // The timer also checks sticky cancellation if the posted notification could not be queued.
        if ( canceled || !init_message_dialog( window, *state ) || !SetTimer( window, kCancelTimer, 150, nullptr ) )
            EndDialog( window, kLayoutError );
        return FALSE; // Focus was set explicitly (or the dialog was ended).
    }
    if ( !state ) return FALSE;
    if ( message == WM_NCDESTROY )
    {
        DialogLock guard( state->lock );
        state->window = nullptr;
        KillTimer( window, kCancelTimer );
        return FALSE;
    }
    if ( message == kCancelDialog || ( message == WM_TIMER && wparam == kCancelTimer ) )
    {
        bool canceled;
        {
            DialogLock guard( state->lock );
            canceled = state->canceled;
        }
        if ( canceled ) EndDialog( window, kLayoutError );
        return TRUE;
    }
    if ( message == WM_CLOSE || ( message == WM_COMMAND && LOWORD( wparam ) == IDCANCEL ) )
    {
        // A missing optional label is not a button the user selected.
        EndDialog( window, state->labels[state->cancel_button].empty()
            ? kDismissedWithoutButton : kFirstButton + state->cancel_button );
        return TRUE;
    }
    if ( message == WM_COMMAND && HIWORD( wparam ) == BN_CLICKED )
    {
        const unsigned selected = LOWORD( wparam ) - kFirstButton;
        if ( selected < state->labels.size() && !state->labels[selected].empty() )
        {
            EndDialog( window, kFirstButton + selected );
            return TRUE;
        }
    }
    return FALSE;
}

DWORD WINAPI message_dialog_worker( void *context )
{
    auto *state = static_cast<MessageDialog *>( context );
    struct alignas(DWORD) { DLGTEMPLATE dialog; WORD menu, window_class, title; } data{};
    data.dialog.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME;
    data.dialog.cx = 300;
    data.dialog.cy = 180;
    const INT_PTR selected = DialogBoxIndirectParamW( GetModuleHandleW( nullptr ), &data.dialog, nullptr,
        message_dialog_proc, reinterpret_cast<LPARAM>( state ) );
    HRESULT hr = E_FAIL;
    {
        DialogLock guard( state->lock );
        state->finished = true;
        if ( state->canceled || selected == kDismissedWithoutButton ) hr = E_ABORT;
        else if ( selected >= kFirstButton && selected < kFirstButton + static_cast<INT_PTR>( state->labels.size() ) )
        {
            state->result = static_cast<DialogButton>( selected - kFirstButton );
            hr = S_OK;
        }
    }
    state->threading->XAsyncComplete( state->provider_async, hr, SUCCEEDED( hr ) ? sizeof( DialogButton ) : 0 );
    state->Release(); // Completion can already have released the provider reference.
    return 0;
}

HRESULT WINAPI message_dialog_provider( XAsyncOp operation, const XAsyncProviderData *data )
{
    auto *state = static_cast<MessageDialog *>( data->context );
    switch ( operation )
    {
    case XAsyncOp::Begin: return state->threading->XAsyncSchedule( data->async, 0 );
    case XAsyncOp::DoWork:
    {
        {
            DialogLock guard( state->lock );
            if ( state->canceled ) return E_ABORT;
        }
        // Use the stable provider block, not the caller's possibly reused XAsyncBlock.
        state->provider_async = data->async;
        state->Retain();
        const HANDLE thread = CreateThread( nullptr, 0, message_dialog_worker, state, 0, nullptr );
        if ( !thread )
        {
            const DWORD error = GetLastError();
            state->Release();
            return error ? HRESULT_FROM_WIN32( error ) : E_FAIL;
        }
        CloseHandle( thread );
        return E_PENDING;
    }
    case XAsyncOp::Cancel: state->Cancel(); return S_OK;
    case XAsyncOp::GetResult:
        if ( !data->buffer || data->bufferSize < sizeof( DialogButton ) ) return E_INVALIDARG;
        memcpy( data->buffer, &state->result, sizeof( state->result ) );
        return S_OK;
    case XAsyncOp::Cleanup: state->Release(); return S_OK;
    default: return E_NOTIMPL;
    }
}
} // namespace

HRESULT WINAPI XGameUiImpl::XGameUiShowMessageDialogAsync( XAsyncBlock *async, const char *titleText,
    const char *contentText, const char *firstButtonText, const char *secondButtonText, const char *thirdButtonText,
    XGameUiMessageDialogButton defaultButton, XGameUiMessageDialogButton cancelButton )
{
    const auto def = static_cast<unsigned>( defaultButton ), cancel = static_cast<unsigned>( cancelButton );
    if ( !async || !titleText || !contentText || def >= 3 || cancel >= 3 ) return E_INVALIDARG;
    const auto release = []( MessageDialog *state ) { state->Release(); };
    std::unique_ptr<MessageDialog, decltype( release )> state{ new ( std::nothrow ) MessageDialog, release };
    if ( !state ) return E_OUTOFMEMORY;
    try
    {
        if ( !copy_dialog_text( titleText, state->title, 4096 ) || !copy_dialog_text( contentText, state->content, 65535 ) ||
             !copy_dialog_text( firstButtonText, state->labels[0], 1024 ) ||
             !copy_dialog_text( secondButtonText, state->labels[1], 1024 ) ||
             !copy_dialog_text( thirdButtonText, state->labels[2], 1024 ) ) return E_INVALIDARG;
        if ( std::all_of( state->labels.begin(), state->labels.end(), []( const auto &s ) { return s.empty(); } ) )
            state->labels[0] = L"OK";
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    if ( state->labels[def].empty() ) return E_INVALIDARG;
    HRESULT customResult = custom::begin( async, &message_dialog_identity, custom::Kind::Message,
        { titleText, contentText, firstButtonText, secondButtonText, thirdButtonText }, defaultButton, cancelButton );
    if ( customResult != S_FALSE ) return customResult;
    state->default_button = def;
    state->cancel_button = cancel;
    HRESULT hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, reinterpret_cast<void **>( &state->threading ) );
    if ( FAILED( hr ) ) return hr;
    // The async provider can be invoked after the UI worker exits or after the caller releases
    // its DLL reference. Keep this process-wide SDK resident once a dialog is started.
    HMODULE module{};
    if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                             reinterpret_cast<LPCWSTR>( &message_dialog_proc ), &module ) )
        return HRESULT_FROM_WIN32( GetLastError() );
    state->Retain(); // Prospective provider reference, separate from the caller-side reference.
    hr = state->threading->XAsyncBegin( async, state.get(), &message_dialog_identity,
        "XGameUiShowMessageDialogAsync", message_dialog_provider );
    if ( FAILED( hr ) ) state->Release(); // Allocation failed before provider ownership.
    return hr;
}

HRESULT WINAPI XGameUiImpl::XGameUiShowMessageDialogResult( XAsyncBlock *async, XGameUiMessageDialogButton *resultButton )
{
    if ( !async || !resultButton ) return E_INVALIDARG;
    HRESULT hr = nexus::GetAsyncStatusForIdentity( async, &message_dialog_identity );
    if ( FAILED( hr ) ) return hr;
    IXThreadingImpl *threading{};
    hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, reinterpret_cast<void **>( &threading ) );
    if ( FAILED( hr ) ) return hr;
    DialogButton result{};
    hr = threading->XAsyncGetResult( async, &message_dialog_identity, sizeof( result ), &result, nullptr );
    threading->Release();
    if ( SUCCEEDED( hr ) ) *resultButton = result;
    return hr;
}
