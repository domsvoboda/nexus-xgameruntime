/* SPDX-License-Identifier: MIT
 * Nexus Cloud. Shared C/C++ UI for XGameSave and the PlayFab runtime adapters.
 * No save access, host subprocess, or implicit winner. Times are UTC seconds. */
#pragma once
#include <windows.h>
#include <xinput.h>
#include <stdio.h>
#include <wchar.h>

enum NexusCloudMode { NC_CONFLICT, NC_CONTENTION, NC_CONFIRM, NC_FAILED, NC_STORAGE };
enum { NC_LOCAL = 100, NC_CLOUD, NC_RETRY, NC_REVIEW, NC_REPLACE, NC_ACK };
typedef struct NexusCloudInfo {
    enum NexusCloudMode mode;
    ULONGLONG time[2], bytes[2];
    const WCHAR *name, *backup;
    HRESULT error;
    ULONGLONG needed;
} NexusCloudInfo;

typedef struct NexusCloudWindow {
    const NexusCloudInfo *info;
    enum NexusCloudMode mode;
    int dpi, height;
    HFONT heading, normal, bold, small;
    DWORD (WINAPI *poll)(DWORD, XINPUT_STATE *);
    DWORD previous[4];
    BOOL connected[4], failed;
    int controls[4], count;
} NexusCloudWindow;

#define NC_PANEL RGB(41,45,51)
#define NC_TILE RGB(32,35,41)
#define NC_GREEN RGB(169,215,146)
#define NC_WHITE RGB(245,245,245)
#define NC_MUTED RGB(180,184,191)
#define NC_AMBER RGB(227,189,105)

static int nc_px(const NexusCloudWindow *s, int n) { return MulDiv(n,s->dpi,96); }

static BOOL nc_date(ULONGLONG seconds, WCHAR out[64])
{
    ULARGE_INTEGER t;
    FILETIME ft;
    SYSTEMTIME st;
    wcscpy(out,L"Unknown date");
    if (!seconds || seconds >= 253402300800ULL) return FALSE;
    t.QuadPart = (seconds + 11644473600ULL) * 10000000ULL;
    ft.dwLowDateTime = t.LowPart;
    ft.dwHighDateTime = t.HighPart;
    if (!FileTimeToSystemTime(&ft,&st)) return FALSE;
    swprintf(out,64,L"%04u-%02u-%02u  %02u:%02u:%02u UTC",st.wYear,st.wMonth,st.wDay,
             st.wHour,st.wMinute,st.wSecond);
    return TRUE;
}

static void nc_size(ULONGLONG bytes, WCHAR out[64])
{
    static const WCHAR *const units[] = { L"bytes", L"KiB", L"MiB", L"GiB", L"TiB", L"PiB", L"EiB" };
    unsigned unit = 0;
    double n = (double)bytes;
    while (n >= 1024 && unit < 6) { n /= 1024; ++unit; }
    if (unit) swprintf(out,64,L"%.1f %ls",n,units[unit]);
    else swprintf(out,64,L"%u bytes",(unsigned)bytes);
}

/* GDI rasterizes curves without coverage. Draw only the damaged background at
 * 4x, then average the samples ourselves: Wine's stretch filters vary by driver.
 * Child controls and text stay at native resolution. */
typedef struct NexusCloudArt {
    HDC target, dc;
    HBITMAP bitmap;
    HGDIOBJ previous;
    DWORD *pixels;
    RECT rect;
    int scale;
} NexusCloudArt;

static HDC nc_begin_art(NexusCloudArt *a, HDC target)
{
    BITMAPINFO info;
    void *bits = NULL;
    memset(a,0,sizeof(*a));
    a->target = target;
    a->scale = 1;
    if (GetClipBox(target,&a->rect) <= NULLREGION) return target;
    int w = a->rect.right-a->rect.left, h = a->rect.bottom-a->rect.top;
    if (w<=0 || h<=0 || w>4096 || h>4096) return target;
    int scale = w*h<=1048576 ? 4 : 2;
    if (w*h*scale*scale > 16777216) return target;
    memset(&info,0,sizeof(info));
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w*scale;
    info.bmiHeader.biHeight = -h*scale;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(target);
    if (!dc) return target;
    a->bitmap = CreateDIBSection(target,&info,DIB_RGB_COLORS,&bits,NULL,0);
    if (!a->bitmap || !(a->previous=SelectObject(dc,a->bitmap)) ||
        !SetViewportOrgEx(dc,-a->rect.left*scale,-a->rect.top*scale,NULL)) {
        DeleteDC(dc);
        if (a->bitmap) DeleteObject(a->bitmap);
        return target;
    }
    a->pixels = (DWORD *)bits;
    a->scale = scale;
    a->dc = dc;
    return dc;
}

static void nc_end_art(NexusCloudArt *a)
{
    if (!a->dc) return;
    int w = a->rect.right-a->rect.left, h = a->rect.bottom-a->rect.top, n = a->scale;
    GdiFlush();
    /* Pack the smaller image into consumed rows of the same top-down DIB. */
    for (int y=0;y<h;y++) for (int x=0;x<w;x++) {
        DWORD rb=0, g=0;
        for (int j=0;j<n;j++) {
            const DWORD *row=a->pixels+((y*n+j)*w+x)*n;
            for (int i=0;i<n;i++) {
                rb+=row[i]&0xff00ff;
                g+=row[i]&0xff00;
            }
        }
        int samples=n*n;
        a->pixels[y*w*n+x]=(((rb+0x10001*(samples/2))/samples)&0xff00ff) |
                             (((g+0x100*(samples/2))/samples)&0xff00);
    }
    SetViewportOrgEx(a->dc,0,0,NULL);
    BitBlt(a->target,a->rect.left,a->rect.top,w,h,a->dc,0,0,SRCCOPY);
    SelectObject(a->dc,a->previous);
    DeleteObject(a->bitmap);
    DeleteDC(a->dc);
}

static void nc_box(HDC dc, int x, int y, int w, int h, int r, COLORREF fill, COLORREF edge, int stroke)
{
    SelectObject(dc,GetStockObject(DC_BRUSH));
    SelectObject(dc,GetStockObject(NULL_PEN));
    SetDCBrushColor(dc,edge);
    RoundRect(dc,x,y,x+w,y+h,r*2,r*2);
    if (fill!=edge) {
        SetDCBrushColor(dc,fill);
        RoundRect(dc,x+stroke,y+stroke,x+w-stroke,y+h-stroke,2*(r-stroke),2*(r-stroke));
    }
}

static void nc_paint(HWND window, NexusCloudWindow *s)
{
    PAINTSTRUCT ps;
    NexusCloudArt art;
    HDC dc = nc_begin_art(&art,BeginPaint(window,&ps));
    int saved = SaveDC(dc);
    #define PX(n) (nc_px(s,(n))*art.scale)
    nc_box(dc,0,0,PX(640),PX(s->height),PX(15),NC_PANEL,RGB(99,105,113),art.scale);
    if (s->mode == NC_CONFLICT || s->mode == NC_CONTENTION) {
        POINT cloud[] = {{349,161},{335,161},{335,145},{348,145},{350,133},{368,134},
                         {368,147},{379,147},{379,161},{367,161},{367,161},{349,161},{349,161}};
        POINT pc[] = {{47,143},{70,143},{70,159},{47,159},{47,143},{58,143}};
        HPEN pen = CreatePen(PS_SOLID,PX(2),NC_GREEN);
        for (int i=0;i<2;++i) nc_box(dc,PX(28+298*i),PX(122),PX(286),PX(154),PX(11),NC_TILE,RGB(72,78,86),art.scale);
        SelectObject(dc,pen);
        for (int i=0;i<13;++i) { cloud[i].x=PX(cloud[i].x); cloud[i].y=PX(cloud[i].y); }
        for (int i=0;i<6;++i) { pc[i].x=PX(pc[i].x); pc[i].y=PX(pc[i].y); }
        PolyBezier(dc,cloud,13);
        Polyline(dc,pc,6);
        MoveToEx(dc,PX(58),PX(159),NULL); LineTo(dc,PX(58),PX(165));
        MoveToEx(dc,PX(51),PX(165),NULL); LineTo(dc,PX(66),PX(165));
        SelectObject(dc,GetStockObject(DC_PEN));
        DeleteObject(pen);
    }
    #undef PX
    RestoreDC(dc,saved);
    nc_end_art(&art);
    EndPaint(window,&ps);
}

static void nc_button_art(const DRAWITEMSTRUCT *item, int dpi, COLORREF fill)
{
    NexusCloudArt art;
    HDC dc=nc_begin_art(&art,item->hDC);
    int n=art.scale, w=item->rcItem.right*n, h=item->rcItem.bottom*n;
    int inset=MulDiv(2,dpi,96)*n, gap=MulDiv(3,dpi,96)*n;
    RECT rect={0,0,w,h};
    SetDCBrushColor(dc,NC_PANEL);
    FillRect(dc,&rect,(HBRUSH)GetStockObject(DC_BRUSH));
    if (item->itemState & ODS_FOCUS)
        nc_box(dc,0,0,w,h,MulDiv(12,dpi,96)*n,NC_PANEL,NC_GREEN,inset);
    nc_box(dc,gap,gap,w-2*gap,h-2*gap,MulDiv(9,dpi,96)*n,fill,fill,n);
    nc_end_art(&art);
}

static void nc_draw_button(NexusCloudWindow *s, const DRAWITEMSTRUCT *item)
{
    HDC dc = item->hDC;
    int saved = SaveDC(dc);
    WCHAR label[128];
    RECT text = item->rcItem;
    COLORREF fill = item->itemState & ODS_SELECTED ? RGB(40,46,55) : RGB(48,54,64);
    nc_button_art(item,s->dpi,fill);
    GetWindowTextW(item->hwndItem,label,128);
    SetBkMode(dc,TRANSPARENT);
    SetTextColor(dc,(item->itemState & ODS_DISABLED) ? NC_MUTED : NC_WHITE);
    SelectObject(dc,s->bold);
    DrawTextW(dc,label,-1,&text,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX);
    RestoreDC(dc,saved);
}

static HWND nc_control(HWND win, NexusCloudWindow *s, const WCHAR *kind, int id, const WCHAR *label,
                       DWORD style, HFONT font, int x, int y, int w, int h)
{
    HWND child = CreateWindowExW(0,kind,label,WS_CHILD|WS_VISIBLE|style,nc_px(s,x),nc_px(s,y),
                                 nc_px(s,w),nc_px(s,h),win,(HMENU)(INT_PTR)id,NULL,NULL);
    if (!child) s->failed=TRUE;
    else SendMessageW(child,WM_SETFONT,(WPARAM)font,FALSE);
    return child;
}

static void nc_label(HWND win, NexusCloudWindow *s, int id, const WCHAR *label, HFONT font,
                     int x, int y, int w, DWORD align)
{
    nc_control(win,s,L"STATIC",id,label,SS_NOPREFIX|SS_CENTERIMAGE|SS_ENDELLIPSIS|align,font,x,y,w,32);
}

/* BS_OWNERDRAW doesn't advertise a default push button. Wine otherwise sends
 * Enter to the original default (Cancel) even after Tab moved the focus. */
static LRESULT CALLBACK nc_button_proc(HWND button, UINT msg, WPARAM wp, LPARAM lp)
{
    WNDPROC original=(WNDPROC)GetPropW(button,L"NexusCloudButtonProc");
    if (msg==WM_GETDLGCODE && lp && ((MSG *)lp)->message==WM_KEYDOWN && ((MSG *)lp)->wParam==VK_RETURN)
        return DLGC_WANTMESSAGE|DLGC_BUTTON;
    if (msg==WM_KEYDOWN && wp==VK_RETURN) {
        if (!(lp & (1L<<30)) && GetFocus()==button && IsWindowEnabled(button))
            SendMessageW(button,BM_CLICK,0,0);
        return 0;
    }
    if (msg==WM_NCDESTROY) RemovePropW(button,L"NexusCloudButtonProc");
    return CallWindowProcW(original,button,msg,wp,lp);
}

static BOOL nc_bind_enter(HWND button)
{
    if (!button || !SetPropW(button,L"NexusCloudButtonProc",(HANDLE)GetWindowLongPtrW(button,GWLP_WNDPROC)))
        return FALSE;
    return SetWindowLongPtrW(button,GWLP_WNDPROC,(LONG_PTR)nc_button_proc)!=0;
}

static void nc_button(HWND win, NexusCloudWindow *s, int id, const WCHAR *label, int x, int w)
{
    s->controls[s->count++]=id;
    HWND button=nc_control(win,s,L"BUTTON",id,label,WS_TABSTOP|BS_OWNERDRAW,s->bold,x,s->height-76,w,52);
    if (!nc_bind_enter(button)) s->failed=TRUE;
}

static void nc_layout(HWND win, NexusCloudWindow *s)
{
    const NexusCloudInfo *info=s->info;
    WCHAR text[512], size[64], date[2][64];
    BOOL conflict=s->mode==NC_CONFLICT;
    if (conflict || s->mode==NC_CONTENTION) {
        BOOL known0=nc_date(info->time[0],date[0]), known1=nc_date(info->time[1],date[1]);
        nc_label(win,s,200,conflict ? L"Which save do you want to keep?" : L"Another device hasn’t finished syncing",
                 s->heading,12,30,616,SS_CENTER);
        nc_label(win,s,201,conflict ? (info->name && *info->name ? info->name : L"Local and cloud progress differ.") :
                 L"Close the game on that device, let it finish uploading, then retry.",s->normal,24,70,592,SS_CENTER);
        for (int i=0;i<2;i++) {
            int x=28+298*i, id=210+i*4;
            /* Even during contention the SDK describes local and remote saves,
             * not the unfinished upload on another device. */
            const WCHAR *title=i ? L"Cloud save" : L"Local save";
            nc_label(win,s,id,title,s->bold,x+55,136,222,SS_LEFT);
            nc_label(win,s,id+1,date[i],s->normal,x+18,179,252,SS_LEFT);
            nc_size(info->bytes[i],size);
            nc_label(win,s,id+2,!info->bytes[i] && !info->backup ? L"Size not supplied" : size,
                     s->small,x+18,222,133,SS_LEFT);
            if (conflict && known0 && known1 && info->time[i]>info->time[1-i])
                nc_label(win,s,id+3,L"More recent",s->bold,x+151,222,116,SS_RIGHT);
        }
        if (conflict) {
            nc_label(win,s,202,L"The selected save will be used for sync. Cancel leaves both unchanged.",s->small,10,290,620,SS_CENTER);
            if (info->backup) {
                nc_label(win,s,203,L"Both versions are backed up in:",s->small,28,318,580,SS_LEFT);
                nc_control(win,s,L"EDIT",204,info->backup,ES_READONLY|ES_AUTOHSCROLL,s->small,28,350,584,25);
            }
            nc_button(win,s,NC_LOCAL,L"Use local save",25,192);
            nc_button(win,s,NC_CLOUD,L"Use cloud save",224,192);
        } else {
            nc_label(win,s,205,L"Using the last completed save may replace local files and stop the other upload.",s->small,8,290,624,SS_CENTER);
            nc_button(win,s,NC_RETRY,L"Retry sync",25,192);
            nc_button(win,s,NC_REVIEW,L"Use last save...",224,192);
        }
        nc_button(win,s,IDCANCEL,L"Cancel",423,192);
    } else if (s->mode==NC_CONFIRM) {
        nc_label(win,s,200,L"Use the last completed cloud save?",s->heading,10,28,620,SS_CENTER);
        nc_label(win,s,205,L"Local files may be replaced. If no completed save exists,",s->normal,10,79,620,SS_CENTER);
        nc_label(win,s,206,L"your profile may be missing.",s->normal,10,104,620,SS_CENTER);
        s->controls[s->count++]=NC_ACK;
        nc_control(win,s,L"BUTTON",NC_ACK,L"I understand the other device can no longer upload its unfinished progress.",
                   BS_AUTOCHECKBOX|WS_TABSTOP|BS_MULTILINE,s->normal,32,151,572,61);
        nc_button(win,s,NC_REPLACE,L"Confirm replacement",25,289);
        EnableWindow(GetDlgItem(win,NC_REPLACE),FALSE);
        nc_button(win,s,IDCANCEL,L"Cancel",326,289);
    } else {
        BOOL failed=s->mode==NC_FAILED;
        nc_label(win,s,200,failed ? L"Cloud sync failed" : L"More disk space needed",s->heading,12,26,616,SS_CENTER);
        if (failed) swprintf(text,512,L"Check your connection and retry. Error 0x%08lx.",(unsigned long)info->error);
        else { nc_size(info->needed,size); swprintf(text,512,L"Free space required: %ls. Free up space and retry.",size); }
        nc_label(win,s,201,text,s->normal,10,79,620,SS_CENTER);
        nc_label(win,s,202,L"Cancelling sync won’t delete your local files.",s->small,10,108,620,SS_CENTER);
        nc_button(win,s,NC_RETRY,L"Retry sync",25,289);
        nc_button(win,s,IDCANCEL,L"Cancel",326,289);
    }
}

static void nc_pad(HWND win, NexusCloudWindow *s)
{
    if (!s->poll) return;
    for (DWORD i=0;i<4;i++) {
        XINPUT_STATE pad;
        if (s->poll(i,&pad)!=ERROR_SUCCESS) { s->connected[i]=FALSE; continue; }
        DWORD down=pad.Gamepad.wButtons;
        if (pad.Gamepad.sThumbLX < -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE || pad.Gamepad.sThumbLY > XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE)
            down|=XINPUT_GAMEPAD_DPAD_LEFT;
        if (pad.Gamepad.sThumbLX > XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE || pad.Gamepad.sThumbLY < -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE)
            down|=XINPUT_GAMEPAD_DPAD_RIGHT;
        DWORD pressed=s->connected[i] && GetForegroundWindow()==win ? down & ~s->previous[i] : 0;
        s->connected[i]=TRUE;
        s->previous[i]=down;
        if (!pressed) continue;
        if (pressed & XINPUT_GAMEPAD_B) { EndDialog(win,IDCANCEL); return; }
        int pos=0;
        while (pos<s->count && GetFocus()!=GetDlgItem(win,s->controls[pos])) ++pos;
        BOOL left=pressed & (XINPUT_GAMEPAD_DPAD_LEFT|XINPUT_GAMEPAD_DPAD_UP);
        if (left || (pressed & (XINPUT_GAMEPAD_DPAD_RIGHT|XINPUT_GAMEPAD_DPAD_DOWN))) {
            if (pos==s->count) pos=s->count-1;
            else do { pos=(pos+(left ? s->count-1 : 1))%s->count; }
                 while (!IsWindowEnabled(GetDlgItem(win,s->controls[pos])));
            SendMessageW(win,WM_NEXTDLGCTL,(WPARAM)GetDlgItem(win,s->controls[pos]),TRUE);
        } else if (pos<s->count && (pressed & XINPUT_GAMEPAD_A)) {
            SendDlgItemMessageW(win,s->controls[pos],BM_CLICK,0,0);
            return;
        }
    }
}

static INT_PTR CALLBACK nc_proc(HWND win, UINT msg, WPARAM wp, LPARAM lp)
{
    NexusCloudWindow *s=(NexusCloudWindow *)GetWindowLongPtrW(win,DWLP_USER);
    if (msg==WM_INITDIALOG) {
        RECT work;
        s=(NexusCloudWindow *)lp;
        SetWindowLongPtrW(win,DWLP_USER,lp);
        if (!SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0)) { EndDialog(win,IDCANCEL); return TRUE; }
        int w=nc_px(s,640), h=nc_px(s,s->height);
        SetWindowPos(win,HWND_TOP,(work.left+work.right-w)/2,(work.top+work.bottom-h)/2,w,h,0);
        HRGN r=CreateRoundRectRgn(0,0,w+1,h+1,nc_px(s,30),nc_px(s,30));
        if (r && !SetWindowRgn(win,r,TRUE)) DeleteObject(r);
        nc_layout(win,s);
        if (s->failed) { EndDialog(win,IDCANCEL); return TRUE; }
        SendMessageW(win,DM_SETDEFID,IDCANCEL,0);
        SetForegroundWindow(win);
        SetFocus(GetDlgItem(win,IDCANCEL));
        SetTimer(win,1,80,NULL);
        return FALSE;
    }
    if (!s) return FALSE;
    switch (msg) {
    case WM_TIMER: if (wp==1) nc_pad(win,s); return TRUE;
    case WM_DESTROY: KillTimer(win,1); return FALSE;
    case WM_ERASEBKGND: return TRUE;
    case WM_PAINT: nc_paint(win,s); return TRUE;
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORSTATIC: {
        int id=GetDlgCtrlID((HWND)lp);
        HDC dc=(HDC)wp;
        COLORREF bg=id>=210 ? NC_TILE : NC_PANEL;
        COLORREF fg=id==213 || id==217 ? NC_GREEN : id==205 || id==206 ? NC_AMBER :
                    id==212 || id==216 || id==203 || id==204 ? NC_MUTED : NC_WHITE;
        SetTextColor(dc,fg);
        SetBkColor(dc,bg);
        SetDCBrushColor(dc,bg);
        return (INT_PTR)GetStockObject(DC_BRUSH);
    }
    case WM_DRAWITEM: nc_draw_button(s,(const DRAWITEMSTRUCT *)lp); return TRUE;
    case WM_CLOSE: EndDialog(win,IDCANCEL); return TRUE;
    case WM_COMMAND: {
        int id=LOWORD(wp);
        if (id==IDCANCEL) { EndDialog(win,IDCANCEL); return TRUE; }
        if (HIWORD(wp)!=BN_CLICKED || !lp || (HWND)lp!=GetDlgItem(win,id)) return FALSE;
        if (id==NC_ACK) {
            EnableWindow(GetDlgItem(win,NC_REPLACE),IsDlgButtonChecked(win,NC_ACK)==BST_CHECKED);
            return TRUE;
        }
        for (int i=0;i<s->count;i++) if (id==s->controls[i] && IsWindowEnabled((HWND)lp)) {
            if (id==NC_REPLACE && IsDlgButtonChecked(win,NC_ACK)!=BST_CHECKED) return TRUE;
            EndDialog(win,id);
            return TRUE;
        }
        return FALSE;
    }
    default: return FALSE;
    }
}

static HFONT nc_font(NexusCloudWindow *s, int size, int weight)
{
    /* Match the lock dialog, including grayscale smoothing for small labels. */
    return CreateFontW(-nc_px(s,size),0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_TT_ONLY_PRECIS,
                       CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH|FF_SWISS,
                       weight >= FW_BOLD ? L"Arial" : L"Microsoft Sans Serif");
}

static inline int nexus_cloud_choice(const NexusCloudInfo *info)
{
    struct { DLGTEMPLATE dialog; WORD menu, cls; WCHAR title[32]; } data;
    NexusCloudWindow state;
    RECT area;
    DWORD pid=0;
    HWND owner=GetForegroundWindow();
    DWORD tid=owner ? GetWindowThreadProcessId(owner,&pid) : 0;
    if (pid!=GetCurrentProcessId() || tid!=GetCurrentThreadId()) owner=NULL;
    if (!SystemParametersInfoW(SPI_GETWORKAREA,0,&area,0)) return IDCANCEL;
    memset(&data,0,sizeof(data));
    memset(&state,0,sizeof(state));
    data.dialog.style=WS_POPUP|WS_CLIPCHILDREN;
    data.dialog.cx=320; data.dialog.cy=200;
    wcscpy(data.title,L"Nexus - Cloud saves");
    state.info=info;
    state.mode=info->mode;
    state.height=state.mode==NC_CONFLICT && info->backup ? 464 :
                 state.mode==NC_FAILED || state.mode==NC_STORAGE ? 240 : 410;
    HDC dc=GetDC(NULL);
    state.dpi=dc ? GetDeviceCaps(dc,LOGPIXELSY) : 96;
    if (dc) ReleaseDC(NULL,dc);
    int fitX=(area.right-area.left)*96/640, fitY=(area.bottom-area.top)*96/state.height;
    if (state.dpi>fitX) state.dpi=fitX;
    if (state.dpi>fitY) state.dpi=fitY;
    if (state.dpi<48) return IDCANCEL;
    state.heading=nc_font(&state,24,FW_BOLD);
    state.normal=nc_font(&state,16,FW_NORMAL);
    state.bold=nc_font(&state,15,FW_BOLD);
    state.small=nc_font(&state,14,FW_NORMAL);
    HMODULE xinput=LoadLibraryW(L"xinput1_4.dll");
    if (xinput) {
        FARPROC get_state=GetProcAddress(xinput,"XInputGetState");
        memcpy(&state.poll,&get_state,sizeof(get_state));
    }
    INT_PTR selected=IDCANCEL;
    if (state.heading && state.normal && state.bold && state.small) {
        selected=DialogBoxIndirectParamW(GetModuleHandleW(NULL),&data.dialog,owner,nc_proc,(LPARAM)&state);
        if (selected==NC_REVIEW && state.mode==NC_CONTENTION) {
            state.mode=NC_CONFIRM;
            state.height=310;
            state.count=0;
            memset(state.connected,0,sizeof(state.connected));
            selected=DialogBoxIndirectParamW(GetModuleHandleW(NULL),&data.dialog,owner,nc_proc,(LPARAM)&state);
        }
    }
    if (xinput) FreeLibrary(xinput);
    DeleteObject(state.heading); DeleteObject(state.normal); DeleteObject(state.bold); DeleteObject(state.small);
    return selected>0 ? (int)selected : IDCANCEL;
}
