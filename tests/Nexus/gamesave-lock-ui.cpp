/* SPDX-License-Identifier: MIT
 * Actual two-step lock-recovery UI with synthetic controller states; no
 * account, network or saves. */
#include <algorithm>
#include <string.h>
#include <windows.h>
#include <xinput.h>
#include <stdio.h>
#include <wchar.h>

enum class SaveLockChoice { Cancel, Break };
static volatile LONG buttons;
static unsigned checks, failures;
#define CHECK(label,expr) do { ++checks; if(!(expr)) { ++failures; printf("FAIL %s\n",label); fflush(stdout); } } while(0)
static DWORD WINAPI fake_state( DWORD index, XINPUT_STATE *out )
{
    if ( index ) return ERROR_DEVICE_NOT_CONNECTED;
    *out = {};
    out->Gamepad.wButtons = ( WORD )InterlockedCompareExchange( &buttons, 0, 0 );
    return ERROR_SUCCESS;
}
static FARPROC proc( HMODULE module, LPCSTR name )
{
    return !strcmp( name, "XInputGetState" ) ? ( FARPROC )fake_state : GetProcAddress( module, name );
}
#define GetProcAddress proc
#include "../../src/System/GameSave/LockConflictDialog.h"
#undef GetProcAddress

static HWND parent;
static unsigned scenario;
static void press( WORD button )
{
    InterlockedExchange( &buttons, button );
    Sleep( 180 );
    InterlockedExchange( &buttons, 0 );
    Sleep( 180 );
}
static void press_enter( HWND dialog )
{
    PostMessageW( dialog, WM_KEYDOWN, VK_RETURN, 0 );
    PostMessageW( dialog, WM_KEYUP, VK_RETURN, 0 );
    Sleep( 250 );
}
static bool button_is( HWND dialog, int id, const WCHAR *text )
{
    HWND button = GetDlgItem( dialog, id );
    WCHAR label[128] = {};
    if ( !button ) return false;
    GetWindowTextW( button, label, ( int )( sizeof( label ) / sizeof( label[0] ) ) );
    return !wcscmp( label, text );
}
static HWND wait_dialog( const WCHAR *secondary )
{
    for ( int i = 0; i < 100; i++ )
    {
        HWND dialog = FindWindowW( NULL, L"Nexus - Cloud saves" );
        if ( dialog && button_is( dialog, SAVE_LOCK_SECONDARY, secondary ) &&
             GetDlgItem( dialog, SAVE_LOCK_PRIMARY ) )
        {
            Sleep( 300 );
            return dialog;
        }
        Sleep( 50 );
    }
    return NULL;
}
static void close_any_dialog( void )
{
    for ( int i = 0; i < 20; i++ )
    {
        HWND dialog = FindWindowW( NULL, L"Nexus - Cloud saves" );
        if ( !dialog ) break;
        PostMessageW( dialog, WM_CLOSE, 0, 0 );
        Sleep( 100 );
    }
}
static void check_dialog( HWND dialog, const WCHAR *primary, const WCHAR *secondary )
{
    CHECK( "dialog-visible", dialog != NULL );
    if ( !dialog ) return;
    CHECK( "modal-owned-by-game", GetWindow( dialog, GW_OWNER ) == parent );
    CHECK( "dialog-has-foreground", GetForegroundWindow() == dialog );
    GUITHREADINFO gui = { sizeof( gui ) };
    GetGUIThreadInfo( GetWindowThreadProcessId( dialog, NULL ), &gui );
    CHECK( "default-safe-button", gui.hwndFocus == GetDlgItem( dialog, SAVE_LOCK_SECONDARY ) );
    RECT work, rectangle;
    SystemParametersInfoW( SPI_GETWORKAREA, 0, &work, 0 );
    GetWindowRect( dialog, &rectangle );
    CHECK( "fits-screen", rectangle.left >= work.left && rectangle.top >= work.top &&
                          rectangle.right <= work.right && rectangle.bottom <= work.bottom );
    for ( int id : { SAVE_LOCK_PRIMARY, SAVE_LOCK_SECONDARY } )
    {
        RECT child;
        HWND control = GetDlgItem( dialog, id );
        CHECK( "button-visible", control && IsWindowVisible( control ) );
        if ( !control ) continue;
        GetWindowRect( control, &child );
        CHECK( "button-inside-dialog", child.left >= rectangle.left && child.right <= rectangle.right &&
                                       child.top >= rectangle.top && child.bottom <= rectangle.bottom );
    }
    RECT safe, action;
    GetWindowRect( GetDlgItem( dialog, SAVE_LOCK_SECONDARY ), &safe );
    GetWindowRect( GetDlgItem( dialog, SAVE_LOCK_PRIMARY ), &action );
    CHECK( "safe-first", safe.right < action.left && safe.top == action.top );
    CHECK( "device-label", button_is( dialog, 112, L"workstation" ) );
    CHECK( "primary-label", button_is( dialog, SAVE_LOCK_PRIMARY, primary ) );
    CHECK( "secondary-label", button_is( dialog, SAVE_LOCK_SECONDARY, secondary ) );
}
static DWORD WINAPI exercise( void * )
{
    HWND dialog = NULL;
    if ( scenario == 0 )
    {
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) return 1;
        press( XINPUT_GAMEPAD_A );
    }
    else if ( scenario == 1 )
    {
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) return 1;
        press( XINPUT_GAMEPAD_DPAD_LEFT );
        press( XINPUT_GAMEPAD_A );
        dialog = wait_dialog( L"Go back" );
        check_dialog( dialog, L"Stop sync and continue", L"Go back" );
        if ( !dialog ) { close_any_dialog(); return 1; }
        press( XINPUT_GAMEPAD_DPAD_LEFT );
        press( XINPUT_GAMEPAD_A );
    }
    else if ( scenario == 2 )
    {
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) return 1;
        press( XINPUT_GAMEPAD_B );
    }
    else if ( scenario == 3 )
    {
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) return 1;
        Sleep( 300 );
        CHECK( "held-A-does-not-dismiss", IsWindow( dialog ) );
        InterlockedExchange( &buttons, 0 );
        Sleep( 200 );
        press( XINPUT_GAMEPAD_B );
    }
    else if ( scenario == 4 )
    {
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) return 1;
        press( XINPUT_GAMEPAD_DPAD_LEFT );
        press( XINPUT_GAMEPAD_A );
        dialog = wait_dialog( L"Go back" );
        check_dialog( dialog, L"Stop sync and continue", L"Go back" );
        if ( !dialog ) { close_any_dialog(); return 1; }
        press_enter( dialog );
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) { close_any_dialog(); return 1; }
        press_enter( dialog );
    }
    else if ( scenario == 5 )
    {
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) return 1;
        press( XINPUT_GAMEPAD_DPAD_LEFT );
        press( XINPUT_GAMEPAD_A );
        dialog = wait_dialog( L"Go back" );
        check_dialog( dialog, L"Stop sync and continue", L"Go back" );
        if ( !dialog ) { close_any_dialog(); return 1; }
        PostMessageW( dialog, WM_KEYDOWN, VK_ESCAPE, 0 );
        PostMessageW( dialog, WM_KEYUP, VK_ESCAPE, 0 );
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) { close_any_dialog(); return 1; }
        press( XINPUT_GAMEPAD_B );
    }
    else if ( scenario == 6 )
    {
        dialog = wait_dialog( L"Play offline" );
        check_dialog( dialog, L"Continue here", L"Play offline" );
        if ( !dialog ) return 1;
        press_enter( dialog );
    }
    for ( int i = 0; i < 20 && IsWindow( dialog ); i++ ) Sleep( 100 );
    CHECK( "input-dismissed-dialog", !IsWindow( dialog ) );
    if ( IsWindow( dialog ) ) PostMessageW( dialog, WM_CLOSE, 0, 0 );
    return 0;
}

static SaveLockChoice cross_thread_result;
static DWORD WINAPI show_cross_thread( void * )
{
    cross_thread_result = show_save_lock_conflict( L"workstation", L"2026-11-20T09:29:32.8379619Z" );
    return 0;
}

int main( void )
{
    WNDCLASSW cls = {};
    cls.lpfnWndProc = DefWindowProcW;
    cls.hInstance = GetModuleHandleW( NULL );
    cls.lpszClassName = L"SaveLockFixture";
    RegisterClassW( &cls );
    parent = CreateWindowExW( 0, cls.lpszClassName, L"Synthetic game window", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              10, 10, 500, 350, NULL, NULL, cls.hInstance, NULL );
    {
        WCHAR utc[128] = {}, offset[128] = {}, invalid[128] = {}, label[128] = {};
        save_lock_time_text( L"2026-11-20T09:29:32.8379619Z", utc, sizeof( utc ) / sizeof( utc[0] ) );
        save_lock_time_text( L"2026-11-20T11:29:32.8379619+02:00", offset, sizeof( offset ) / sizeof( offset[0] ) );
        CHECK( "offset-time-equal", utc[0] && !wcscmp( utc, offset ) );
        save_lock_time_text( L"2026-11-20T09:29:32.8379619", invalid, sizeof( invalid ) / sizeof( invalid[0] ) );
        CHECK( "timezone-required", !invalid[0] );
        save_lock_label( L"\u202Eevil", label, sizeof( label ) / sizeof( label[0] ) );
        CHECK( "bidi-control-stripped", !wcschr( label, 0x202E ) );
        save_lock_label( L"\u202E", label, sizeof( label ) / sizeof( label[0] ) );
        CHECK( "bidi-only-fallback", !wcscmp( label, L"another device" ) );
    }
    static const SaveLockChoice expected[] = { SaveLockChoice::Cancel, SaveLockChoice::Break, SaveLockChoice::Cancel,
                                               SaveLockChoice::Cancel, SaveLockChoice::Cancel, SaveLockChoice::Cancel,
                                               SaveLockChoice::Cancel };
    for ( scenario = 0; scenario < sizeof( expected ) / sizeof( expected[0] ); scenario++ )
    {
        SetForegroundWindow( parent );
        InterlockedExchange( &buttons, scenario == 3 ? XINPUT_GAMEPAD_A : 0 );
        HANDLE worker = CreateThread( NULL, 0, exercise, NULL, 0, NULL );
        SaveLockChoice result = show_save_lock_conflict( L"workstation", L"2026-11-20T09:29:32.8379619Z" );
        DWORD finished = WaitForSingleObject( worker, 15000 );
        CloseHandle( worker );
        close_any_dialog();
        CHECK( "worker-finished", finished == WAIT_OBJECT_0 );
        CHECK( "selected-expected-choice", result == expected[scenario] );
    }
    /* A foreground window owned by another game thread must not become the
     * dialog owner: disabling it while that thread waits for initialization
     * would deadlock. */
    close_any_dialog();
    SetForegroundWindow( parent );
    CHECK( "cross-thread-parent-foreground", GetForegroundWindow() == parent );
    InterlockedExchange( &buttons, 0 );
    HANDLE cross = CreateThread( NULL, 0, show_cross_thread, NULL, 0, NULL );
    HWND dialog = wait_dialog( L"Play offline" );
    CHECK( "cross-thread-dialog-visible", dialog != NULL );
    if ( dialog )
    {
        CHECK( "cross-thread-ownerless", GetWindow( dialog, GW_OWNER ) == NULL );
        CHECK( "cross-thread-primary-label", button_is( dialog, SAVE_LOCK_PRIMARY, L"Continue here" ) );
        CHECK( "cross-thread-secondary-label", button_is( dialog, SAVE_LOCK_SECONDARY, L"Play offline" ) );
        GUITHREADINFO gui = { sizeof( gui ) };
        GetGUIThreadInfo( GetWindowThreadProcessId( dialog, NULL ), &gui );
        CHECK( "cross-thread-default-safe", gui.hwndFocus == GetDlgItem( dialog, SAVE_LOCK_SECONDARY ) );
        PostMessageW( dialog, WM_CLOSE, 0, 0 );
    }
    DWORD cross_finished = WaitForSingleObject( cross, 5000 );
    if ( cross_finished != WAIT_OBJECT_0 ) TerminateThread( cross, 0 );
    CloseHandle( cross );
    close_any_dialog();
    CHECK( "cross-thread-worker-finished", cross_finished == WAIT_OBJECT_0 );
    CHECK( "cross-thread-cancel", cross_thread_result == SaveLockChoice::Cancel );
    DestroyWindow( parent );
    printf( "CHECKS %u FAILURES %u\n", checks, failures );
    return failures ? 1 : 0;
}
