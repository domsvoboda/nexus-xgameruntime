/* SPDX-License-Identifier: MIT
 * Actual modal UI with synthetic controller states; no account, network or saves. */
#include <algorithm>
#include <windows.h>
#include <xinput.h>
#include <stdio.h>
#include <wchar.h>
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
enum class SaveConflictChoice { Cancel, Local, Cloud };
static volatile LONG buttons;
static unsigned checks, failures;
#define CHECK(label,expr) do {++checks;if(!(expr)){++failures;printf("FAIL %s\n",label);fflush(stdout);}}while(0)
static DWORD WINAPI fake_state(DWORD index,XINPUT_STATE*out){if(index)return ERROR_DEVICE_NOT_CONNECTED;*out={};out->Gamepad.wButtons=(WORD)InterlockedCompareExchange(&buttons,0,0);return ERROR_SUCCESS;}
static FARPROC proc(HMODULE module,LPCSTR name){return !strcmp(name,"XInputGetState")?(FARPROC)fake_state:GetProcAddress(module,name);}
#define GetProcAddress proc
#include "../../src/System/GameSave/ConflictDialog.h"
#undef GetProcAddress
static HWND parent;
static unsigned scenario;
static void press(WORD button){InterlockedExchange(&buttons,button);Sleep(180);InterlockedExchange(&buttons,0);Sleep(180);}
static DWORD WINAPI exercise(void*){
 HWND dialog=NULL;for(int i=0;i<100&&!dialog;i++){Sleep(100);dialog=FindWindowW(NULL,L"Nexus - Cloud saves");}
 CHECK("dialog-visible",dialog!=NULL);if(!dialog)return 1;Sleep(300);
 CHECK("modal-owned-by-game",GetWindow(dialog,GW_OWNER)==parent);
 CHECK("dialog-has-foreground",GetForegroundWindow()==dialog);
 GUITHREADINFO gui={sizeof(gui)};GetGUIThreadInfo(GetWindowThreadProcessId(dialog,NULL),&gui);
 CHECK("default-cancel",gui.hwndFocus==GetDlgItem(dialog,IDCANCEL));
 RECT work,rect;SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);GetWindowRect(dialog,&rect);
 CHECK("fits-screen",rect.left>=work.left&&rect.top>=work.top&&rect.right<=work.right&&rect.bottom<=work.bottom);
 for(int id:{100,101,IDCANCEL}){RECT child;GetWindowRect(GetDlgItem(dialog,id),&child);CHECK("button-visible",IsWindowVisible(GetDlgItem(dialog,id))&&child.left>=rect.left&&child.right<=rect.right&&child.top>=rect.top&&child.bottom<=rect.bottom);}
 WCHAR label[128];
 GetDlgItemTextW(dialog,NC_LOCAL,label,128);CHECK("local-action",!wcscmp(label,L"Use local save"));
 GetDlgItemTextW(dialog,NC_CLOUD,label,128);CHECK("cloud-action",!wcscmp(label,L"Use cloud save"));
 GetDlgItemTextW(dialog,204,label,128);CHECK("backup-visible",wcsstr(label,L"Backups")!=NULL);
 CHECK("newer-local",GetDlgItem(dialog,213)&&!GetDlgItem(dialog,217));
 if(scenario==3){CHECK("held-A-does-not-dismiss",IsWindow(dialog));InterlockedExchange(&buttons,0);Sleep(200);}
 if(scenario==0){press(XINPUT_GAMEPAD_DPAD_RIGHT);press(XINPUT_GAMEPAD_A);}
 else if(scenario==1){press(XINPUT_GAMEPAD_DPAD_LEFT);press(XINPUT_GAMEPAD_A);}
 else if(scenario==4){PostMessageW(dialog,WM_KEYDOWN,VK_ESCAPE,0);PostMessageW(dialog,WM_KEYUP,VK_ESCAPE,0);}
 else if(scenario>=5){
  for(unsigned n=0;n<=scenario-5;n++){PostMessageW(dialog,WM_KEYDOWN,VK_TAB,0);Sleep(120);}
  GetGUIThreadInfo(GetWindowThreadProcessId(dialog,NULL),&gui);
  CHECK("tab-focus",gui.hwndFocus==GetDlgItem(dialog,scenario==5?NC_LOCAL:NC_CLOUD));
  PostMessageW(gui.hwndFocus,WM_KEYDOWN,VK_RETURN,0);
 }
 else press(XINPUT_GAMEPAD_B);
 for(int i=0;i<20&&IsWindow(dialog);i++)Sleep(100);
 CHECK("input-dismissed-dialog",!IsWindow(dialog));if(IsWindow(dialog))PostMessageW(dialog,WM_CLOSE,0,0);
 return 0;
}
int main(){
 WNDCLASSW cls={};cls.lpfnWndProc=DefWindowProcW;cls.hInstance=GetModuleHandleW(NULL);cls.lpszClassName=L"SaveConflictFixture";RegisterClassW(&cls);
 parent=CreateWindowExW(0,cls.lpszClassName,L"Synthetic game window",WS_OVERLAPPEDWINDOW|WS_VISIBLE,10,10,500,350,NULL,NULL,cls.hInstance,NULL);
 for(scenario=0;scenario<7;scenario++){
  SetForegroundWindow(parent);buttons=scenario==3?XINPUT_GAMEPAD_A:0;
  HANDLE worker=CreateThread(NULL,0,exercise,NULL,0,NULL);
  NexusCloudInfo info={};info.mode=NC_CONFLICT;info.name=L"Campaign";info.backup=L"C:\\Example\\Backups\\Campaign";
  info.time[0]=1796593320;info.time[1]=1796494560;info.bytes[0]=4362076;info.bytes[1]=3997696;
  auto result=show_save_conflict(info);
  WaitForSingleObject(worker,6000);CloseHandle(worker);
  CHECK("selected-expected-choice",result==((scenario==0||scenario==5)?SaveConflictChoice::Local:(scenario==1||scenario==6)?SaveConflictChoice::Cloud:SaveConflictChoice::Cancel));
 }
 DestroyWindow(parent);printf("CHECKS %u FAILURES %u\n",checks,failures);return failures?1:0;
}
