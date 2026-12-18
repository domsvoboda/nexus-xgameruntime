/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Explicit recovery from a cloud-save lease held by a previous session.
 * The caller defines SaveLockChoice (Transport.h in production). */
#pragma once
#include <algorithm>
#include <windows.h>
#include <xinput.h>
#include <wchar.h>
#include <stdio.h>
#include "cloud-choice.h"

enum { SAVE_LOCK_PRIMARY = 100, SAVE_LOCK_SECONDARY = 101 };

struct SaveLockDialogState
{
    const WCHAR *heading;
    const WCHAR *body;
    const WCHAR *primary;
    const WCHAR *secondary;
    bool confirm;
    int dpi;
    const WCHAR *device, *timestamp;
    HFONT heading_font, body_font, button_font, time_font;
    int pulse;
    int px( int value ) const { return MulDiv( value, dpi, 96 ); }
    DWORD ( WINAPI *get_state )( DWORD, XINPUT_STATE * );
    DWORD previous[4];
    bool connected[4];
};

static void save_lock_label( const WCHAR *input, WCHAR *out, SIZE_T count )
{
    SIZE_T i = 0;
    if ( count ) out[0] = 0;
    if ( input )
    {
        for ( ; input[i] && i + 1 < count; i++ )
        {
            WCHAR character = input[i];
            if ( character < 0x20 || character == 0x7f || character == 0x061c || character == 0x200e ||
                 character == 0x200f || ( character >= 0x202a && character <= 0x202e ) ||
                 ( character >= 0x2066 && character <= 0x2069 ) || character == 0x2028 || character == 0x2029 ||
                 character == 0xfeff )
                character = L' ';
            out[i] = character;
        }
        while ( i && out[i - 1] == L' ' ) i--;
        out[i] = 0;
    }
    if ( !count ) return;
    if ( !out[0] )
    {
        const WCHAR fallback[] = L"another device";
        SIZE_T j = 0;
        while ( fallback[j] && j + 1 < count ) out[j] = fallback[j], j++;
        out[j] = 0;
    }
}

static BOOL save_lock_two_digits( const WCHAR *text, int *value )
{
    if ( text[0] < L'0' || text[0] > L'9' || text[1] < L'0' || text[1] > L'9' ) return FALSE;
    *value = ( text[0] - L'0' ) * 10 + ( text[1] - L'0' );
    return TRUE;
}

static BOOL save_lock_utc_offset( const WCHAR *suffix, int *offset_minutes )
{
    int sign = 1, hours = 0, minutes = 0;
    if ( *suffix == L'+' )
        sign = 1;
    else if ( *suffix == L'-' )
        sign = -1;
    else
        return FALSE;
    suffix++;
    if ( !save_lock_two_digits( suffix, &hours ) ) return FALSE;
    suffix += 2;
    if ( *suffix == L':' ) suffix++;
    if ( !save_lock_two_digits( suffix, &minutes ) ) return FALSE;
    suffix += 2;
    if ( hours > 23 || minutes > 59 ) return FALSE;
    while ( *suffix == L' ' || *suffix == L'\t' || *suffix == L'\r' || *suffix == L'\n' ) suffix++;
    if ( *suffix ) return FALSE;
    *offset_minutes = sign * ( hours * 60 + minutes );
    return TRUE;
}

static BOOL save_parse_utc( const WCHAR *iso, FILETIME &file )
{
    unsigned year, month, day, hour, minute, second;
    SYSTEMTIME utc = {};
    int consumed = 0, offset_minutes = 0;
    const WCHAR *suffix;
    ULARGE_INTEGER value;
    LONGLONG ticks;
    if ( !iso || !*iso ||
         swscanf( iso, L"%u-%u-%uT%u:%u:%u%n", &year, &month, &day, &hour, &minute, &second, &consumed ) != 6 ||
         consumed <= 0 )
        return FALSE;
    if ( year < 1601 || year > 9999 || !month || month > 12 || !day || day > 31 || hour > 23 || minute > 59 ||
         second > 59 )
        return FALSE;
    suffix = iso + consumed;
    if ( *suffix == L'.' )
    {
        suffix++;
        if ( *suffix < L'0' || *suffix > L'9' ) return FALSE;
        while ( *suffix >= L'0' && *suffix <= L'9' ) suffix++;
    }
    if ( *suffix == L'Z' || *suffix == L'z' )
    {
        suffix++;
        while ( *suffix == L' ' || *suffix == L'\t' || *suffix == L'\r' || *suffix == L'\n' ) suffix++;
        if ( *suffix ) return FALSE;
    }
    else if ( *suffix == L'+' || *suffix == L'-' )
    {
        if ( !save_lock_utc_offset( suffix, &offset_minutes ) ) return FALSE;
    }
    else return FALSE;
    utc.wYear = year; utc.wMonth = month; utc.wDay = day;
    utc.wHour = hour; utc.wMinute = minute; utc.wSecond = second;
    if ( !SystemTimeToFileTime( &utc, &file ) ) return FALSE;
    if ( offset_minutes )
    {
        value.LowPart = file.dwLowDateTime;
        value.HighPart = file.dwHighDateTime;
        ticks = ( LONGLONG )value.QuadPart - ( LONGLONG )offset_minutes * 60 * 10000000LL;
        if ( ticks < 0 ) return FALSE;
        value.QuadPart = ( ULONGLONG )ticks;
        file.dwLowDateTime = value.LowPart;
        file.dwHighDateTime = value.HighPart;
    }
    return TRUE;
}

static void save_lock_time_text( const WCHAR *iso, WCHAR *out, SIZE_T count )
{
    SYSTEMTIME local = {};
    FILETIME file, local_file;
    WCHAR date[64], time[64];
    if ( count ) out[0] = 0;
    if ( !save_parse_utc( iso, file ) ) return;
    if ( !FileTimeToLocalFileTime( &file, &local_file ) ||
         !FileTimeToSystemTime( &local_file, &local ) ) return;
    if ( !GetDateFormatW( LOCALE_USER_DEFAULT, DATE_SHORTDATE, &local, NULL, date, 64 ) ||
         !GetTimeFormatW( LOCALE_USER_DEFAULT, 0, &local, NULL, time, 64 ) ) return;
    swprintf( out, count, L"%ls %ls", date, time );
}

static HFONT save_lock_font( int dpi, int points, int weight )
{
    LOGFONTW font = {};
    font.lfHeight = -MulDiv( points, dpi, 72 );
    font.lfWeight = weight;
    /* Proton ships these faces. Regular Arial disables grayscale at 9-17 px. */
    font.lfOutPrecision = OUT_TT_ONLY_PRECIS;
    font.lfPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
    font.lfQuality = ANTIALIASED_QUALITY;
    wcscpy( font.lfFaceName, weight >= FW_BOLD ? L"Arial" : L"Microsoft Sans Serif" );
    return CreateFontIndirectW( &font );
}

// Nexus Cloud uses the launcher's dialog, control and focus colors. Keep real
// buttons and static text so dialog navigation and accessibility stay native.
static constexpr COLORREF lock_surface = RGB( 41, 45, 51 ), lock_focus = RGB( 169, 215, 146 ),
                          lock_muted = RGB( 180, 184, 191 ), lock_card = RGB( 32, 35, 41 );

static void lock_art( HDC target, const SaveLockDialogState &s )
{
    NexusCloudArt art;
    HDC dc = nc_begin_art( &art, target );
    int saved = SaveDC( dc );
    auto px = [&]( int n ) { return s.px( n ) * art.scale; };
    auto box = [&]( int x, int y, int w, int h, int r, COLORREF fill, COLORREF edge ) {
        nc_box( dc, px( x ), px( y ), px( w ), px( h ), px( r ), fill, edge, art.scale );
    };
    auto path = [&]( COLORREF color, std::initializer_list<POINT> points ) {
        HPEN pen = CreatePen( PS_SOLID, px( 2 ), color );
        HGDIOBJ old = SelectObject( dc, pen );
        auto first = points.begin();
        MoveToEx( dc, px( first->x ), px( first->y ), NULL );
        for ( auto it = first + 1; it != points.end(); ++it ) LineTo( dc, px( it->x ), px( it->y ) );
        SelectObject( dc, old );
        DeleteObject( pen );
    };
    box( 0, 0, 548, 396, 15, lock_surface, RGB( 99, 105, 113 ) );
    box( 28, 230, 492, 65, 10, lock_card, RGB( 64, 69, 76 ) );
    for ( int x : { 150, 334 } ) box( x, 30, 64, 64, 17, RGB( 51, 58, 64 ), RGB( 73, 81, 89 ) );
    auto monitor = [&]( int x, int y, int w, COLORREF c ) {
        int h = w * 2 / 3;
        path( c, { { x, y }, { x + w, y }, { x + w, y + h }, { x, y + h }, { x, y } } );
        path( c, { { x + w / 2, y + h }, { x + w / 2, y + h + 6 } } );
        path( c, { { x + w / 2 - 7, y + h + 6 }, { x + w / 2 + 7, y + h + 6 } } );
    };
    monitor( 165, 49, 34, RGB( 217, 227, 218 ) );
    monitor( 47, 253, 22, lock_muted );
    POINT cloud[] = { { 355, 73 }, { 343, 73 }, { 342, 56 }, { 355, 56 }, { 358, 43 },
                      { 376, 45 }, { 378, 59 }, { 389, 59 }, { 389, 73 }, { 377, 73 },
                      { 377, 73 }, { 355, 73 }, { 355, 73 } };
    for ( auto &p : cloud ) p = { px( p.x ), px( p.y ) };
    HPEN pen = CreatePen( PS_SOLID, px( 2 ), lock_focus );
    HGDIOBJ old = SelectObject( dc, pen );
    PolyBezier( dc, cloud, 13 );
    SelectObject( dc, old );
    DeleteObject( pen );
    for ( int i = -5; i <= 5; i++ )
    {
        if ( i >= -1 && i <= 1 ) continue;
        COLORREF dot = !s.confirm && s.pulse == i + 5 ? lock_focus : RGB( 133, 148, 138 );
        box( 272 + 10 * i, 60, 4, 4, 2, dot, dot );
    }
    COLORREF badge = s.confirm ? RGB( 69, 63, 52 ) : RGB( 53, 73, 60 );
    box( 257, 45, 34, 34, 17, badge, badge );
    if ( s.confirm )
    {
        COLORREF amber = RGB( 227, 189, 105 );
        path( amber, { { 264, 70 }, { 274, 52 }, { 284, 70 }, { 264, 70 } } );
        path( amber, { { 274, 59 }, { 274, 64 } } );
        box( 273, 66, 2, 2, 1, amber, amber );
    }
    else for ( int x : { 269, 276 } ) box( x, 55, 3, 14, 1, lock_focus, lock_focus );
    RestoreDC( dc, saved );
    nc_end_art( &art );
}

static void save_lock_pad( HWND window, SaveLockDialogState *state )
{
    if ( !state || !state->get_state ) return;
    HWND foreground = GetForegroundWindow();
    bool active = foreground == window || IsChild( window, foreground );
    for ( DWORD index = 0; index < 4; index++ )
    {
        XINPUT_STATE xinput = {};
        if ( state->get_state( index, &xinput ) != ERROR_SUCCESS )
        {
            state->connected[index] = false;
            continue;
        }
        DWORD buttons = xinput.Gamepad.wButtons;
        if ( xinput.Gamepad.sThumbLX < -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE ) buttons |= XINPUT_GAMEPAD_DPAD_LEFT;
        if ( xinput.Gamepad.sThumbLX > XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE ) buttons |= XINPUT_GAMEPAD_DPAD_RIGHT;
        if ( xinput.Gamepad.sThumbLY < -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE ) buttons |= XINPUT_GAMEPAD_DPAD_DOWN;
        if ( xinput.Gamepad.sThumbLY > XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE ) buttons |= XINPUT_GAMEPAD_DPAD_UP;
        DWORD pressed = active && state->connected[index] ? buttons & ~state->previous[index] : 0;
        state->previous[index] = buttons;
        state->connected[index] = true;
        if ( pressed & XINPUT_GAMEPAD_B ) { EndDialog( window, IDCANCEL ); return; }
        const int ids[] = { SAVE_LOCK_PRIMARY, SAVE_LOCK_SECONDARY };
        int position = 1;
        for ( int i = 0; i < 2; i++ ) if ( GetFocus() == GetDlgItem( window, ids[i] ) ) position = i;
        if ( pressed & ( XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_RIGHT |
                         XINPUT_GAMEPAD_DPAD_DOWN ) )
        {
            position = ( position + 1 ) % 2;
            SendMessageW( window, WM_NEXTDLGCTL, ( WPARAM )GetDlgItem( window, ids[position] ), TRUE );
        }
        else if ( pressed & XINPUT_GAMEPAD_A )
        {
            if ( GetFocus() == GetDlgItem( window, ids[position] ) ) { EndDialog( window, ids[position] ); return; }
        }
    }
}

static INT_PTR CALLBACK save_lock_proc( HWND window, UINT message, WPARAM wparam, LPARAM lparam )
{
    auto *state = ( SaveLockDialogState * )GetWindowLongPtrW( window, DWLP_USER );
    if ( message == WM_INITDIALOG )
    {
        state = ( SaveLockDialogState * )lparam;
        SetWindowLongPtrW( window, DWLP_USER, lparam );
        auto px = [&]( int n ) { return state->px( n ); };
        RECT work = {};
        SystemParametersInfoW( SPI_GETWORKAREA, 0, &work, 0 );
        int w = px( 548 ), h = px( 396 );
        SetWindowPos( window, HWND_TOP, ( work.left + work.right - w ) / 2,
                      ( work.top + work.bottom - h ) / 2, w, h, 0 );
        HRGN region = CreateRoundRectRgn( 0, 0, w + 1, h + 1, px( 30 ), px( 30 ) );
        if ( region && !SetWindowRgn( window, region, TRUE ) ) DeleteObject( region );
        auto control = [&]( const WCHAR *kind, int id, const WCHAR *text, DWORD style, HFONT font,
                            int x, int y, int width, int height ) {
            HWND child = CreateWindowExW( 0, kind, text, WS_CHILD | WS_VISIBLE | style, px( x ), px( y ),
                                          px( width ), px( height ), window, ( HMENU )( INT_PTR )id, NULL, NULL );
            SendMessageW( child, WM_SETFONT, ( WPARAM )font, FALSE );
            return child;
        };
        control( L"STATIC", 110, state->heading, SS_CENTER | SS_NOPREFIX, state->heading_font, 16, 117, 516, 38 );
        control( L"STATIC", 111, state->body, SS_CENTER | SS_NOPREFIX, state->body_font, 18, 161, 512, 61 );
        DWORD label = SS_NOPREFIX | SS_ENDELLIPSIS | SS_CENTERIMAGE;
        control( L"STATIC", 112, state->device, label, state->button_font, 85, state->timestamp[0] ? 238 : 250, 418, 24 );
        control( L"STATIC", 113, state->timestamp, label, state->time_font, 85, 263, 418, 22 );
        DWORD style = WS_TABSTOP | BS_OWNERDRAW;
        HWND safe = control( L"BUTTON", SAVE_LOCK_SECONDARY, state->secondary, style, state->button_font, 25, 317, 245, 52 );
        HWND action = control( L"BUTTON", SAVE_LOCK_PRIMARY, state->primary, style, state->button_font, 278, 317, 245, 52 );
        if ( !nc_bind_enter( safe ) || !nc_bind_enter( action ) ) { EndDialog( window, IDCANCEL ); return TRUE; }
        CreateWindowExW( 0, L"BUTTON", L"Cancel", WS_CHILD, 0, 0, 1, 1, window,
                         ( HMENU )( INT_PTR )IDCANCEL, NULL, NULL );
        SendMessageW( window, DM_SETDEFID, SAVE_LOCK_SECONDARY, 0 );
        SetForegroundWindow( window );
        SetFocus( safe );
        SetTimer( window, 1, 80, NULL );
        return FALSE;
    }
    if ( !state ) return FALSE;
    if ( message == WM_TIMER && wparam == 1 )
    {
        if ( !state->confirm )
        {
            state->pulse = ( state->pulse + 1 ) % 20;
            RECT dots = { state->px( 220 ), state->px( 58 ), state->px( 328 ), state->px( 66 ) };
            InvalidateRect( window, &dots, FALSE );
        }
        save_lock_pad( window, state );
        return TRUE;
    }
    if ( message == WM_ERASEBKGND ) return TRUE;
    if ( message == WM_PAINT )
    {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint( window, &paint );
        lock_art( dc, *state );
        EndPaint( window, &paint );
        return TRUE;
    }
    if ( message == WM_CTLCOLORSTATIC )
    {
        HDC dc = ( HDC )wparam;
        int id = GetDlgCtrlID( ( HWND )lparam );
        COLORREF bg = id >= 112 ? lock_card : lock_surface;
        SetDCBrushColor( dc, bg );
        SetBkColor( dc, bg );
        SetTextColor( dc, id == 113 ? lock_muted : id == 111 ? RGB( 217, 220, 225 ) : RGB( 245, 245, 245 ) );
        return ( INT_PTR )GetStockObject( DC_BRUSH );
    }
    if ( message == WM_DRAWITEM )
    {
        auto *item = ( DRAWITEMSTRUCT * )lparam;
        if ( !item || ( item->CtlID != SAVE_LOCK_PRIMARY && item->CtlID != SAVE_LOCK_SECONDARY ) ) return FALSE;
        HDC dc = item->hDC;
        int saved = SaveDC( dc );
        bool primary = item->CtlID == SAVE_LOCK_PRIMARY;
        COLORREF fill = item->itemState & ODS_SELECTED ? RGB( 40, 46, 55 ) :
                        primary && !state->confirm ? RGB( 44, 118, 72 ) : RGB( 48, 54, 64 );
        nc_button_art( item, state->dpi, fill );
        SetBkMode( dc, TRANSPARENT );
        SetTextColor( dc, RGB( 245, 245, 245 ) );
        SelectObject( dc, state->button_font );
        DrawTextW( dc, primary ? state->primary : state->secondary, -1, &item->rcItem,
                   DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX );
        RestoreDC( dc, saved );
        return TRUE;
    }
    if ( message == WM_COMMAND )
    {
        int id = LOWORD( wparam );
        if ( id == SAVE_LOCK_PRIMARY || id == SAVE_LOCK_SECONDARY || id == IDCANCEL )
        {
            EndDialog( window, id );
            return TRUE;
        }
    }
    if ( message == WM_CLOSE ) { EndDialog( window, IDCANCEL ); return TRUE; }
    if ( message == WM_DESTROY ) KillTimer( window, 1 );
    return FALSE;
}

static int show_save_lock_modal( HWND owner, SaveLockDialogState *state )
{
    struct { DLGTEMPLATE dialog; WORD menu, window_class; WCHAR title[32]; } data = {};
    data.dialog.style = WS_POPUP | WS_CLIPCHILDREN;
    data.dialog.cx = 320;
    data.dialog.cy = 200;
    wcscpy( data.title, L"Nexus - Cloud saves" );
    return ( int )DialogBoxIndirectParamW( GetModuleHandleW( NULL ), &data.dialog, owner, save_lock_proc,
                                           ( LPARAM )state );
}

static SaveLockChoice show_save_lock_conflict( const WCHAR *friendly, const WCHAR *locked_at )
{
    WCHAR label[256] = {}, time_text[128] = {}, timestamp[160] = {};
    save_lock_label( friendly, label, 256 );
    save_lock_time_text( locked_at, time_text, 128 );
    if ( time_text[0] ) swprintf( timestamp, 160, L"Sync started %ls", time_text );
    HDC screen = GetDC( NULL );
    int dpi = screen ? GetDeviceCaps( screen, LOGPIXELSY ) : 96;
    if ( screen ) ReleaseDC( NULL, screen );
    RECT work = {};
    if ( SystemParametersInfoW( SPI_GETWORKAREA, 0, &work, 0 ) )
    {
        dpi = std::min( dpi, ( int )( work.right - work.left ) * 96 / 548 );
        dpi = std::min( dpi, ( int )( work.bottom - work.top ) * 96 / 396 );
    }
    if ( dpi <= 0 ) return SaveLockChoice::Cancel;
    SaveLockDialogState base = {};
    base.dpi = dpi;
    base.device = label;
    base.timestamp = timestamp;
    base.heading_font = save_lock_font( dpi, 18, FW_BOLD );
    base.body_font = save_lock_font( dpi, 12, FW_NORMAL );
    base.button_font = save_lock_font( dpi, 11, FW_BOLD );
    base.time_font = save_lock_font( dpi, 10, FW_NORMAL );
    HMODULE xinput = LoadLibraryW( L"xinput1_4.dll" );
    if ( xinput ) base.get_state = ( decltype( base.get_state ) )GetProcAddress( xinput, "XInputGetState" );
    HWND foreground = GetForegroundWindow();
    DWORD owner_pid = 0, owner_thread = 0;
    if ( foreground ) owner_thread = GetWindowThreadProcessId( foreground, &owner_pid );
    /* An owner on another thread can be blocked waiting for this initialization.
     * Owning its window would synchronously disable it and deadlock the worker. */
    HWND owner = owner_pid == GetCurrentProcessId() && owner_thread == GetCurrentThreadId() ? foreground : NULL;
    SaveLockChoice result = SaveLockChoice::Cancel;
    for ( ;; )
    {
        auto first = base;
        first.heading = L"Cloud sync is on hold";
        first.body = L"Your previous session may still be syncing.\nPlay offline to keep new saves on this device only.";
        first.primary = L"Continue here";
        first.secondary = L"Play offline";
        if ( show_save_lock_modal( owner, &first ) != SAVE_LOCK_PRIMARY ) break;

        auto second = base;
        second.confirm = true;
        second.heading = L"Stop the previous sync?";
        second.body = L"Your save will stay on the previous device.\nRecent changes may not be available here.";
        second.primary = L"Stop sync and continue";
        second.secondary = L"Go back";
        int choice = show_save_lock_modal( owner, &second );
        if ( choice == SAVE_LOCK_PRIMARY ) result = SaveLockChoice::Break;
        if ( choice != SAVE_LOCK_SECONDARY && choice != IDCANCEL ) break;
    }
    if ( xinput ) FreeLibrary( xinput );
    DeleteObject( base.heading_font );
    DeleteObject( base.body_font );
    DeleteObject( base.button_font );
    DeleteObject( base.time_font );
    return result;
}
