// SPDX-License-Identifier: LGPL-2.1-or-later
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <inspectable.h>
#include <activation.h>
#include <roapi.h>
#include <winstring.h>
#include <asyncinfo.h>
#include <cstdio>
#include <atomic>
#include "../../src/System/Ui/Popups.h"
static unsigned checks,failures;
#define CHECK(x) do { ++checks; if(!(x)) { ++failures; std::printf("FAIL %u: %s\n",__LINE__,#x); } } while(0)
static const GUID dialog_factory_iid={0x2d161777,0xa66f,0x4ea5,{0xbb,0x87,0x79,0x3f,0xfa,0x49,0x41,0xf2}};
static const GUID operation_iid={0xb8770535,0x6a4b,0x52b1,{0xb5,0x78,0xf3,0xcd,0xc5,0x00,0x7a,0x1f}};
struct Command;
struct Operation;
struct CompletedHandler : IUnknown { virtual HRESULT STDMETHODCALLTYPE Invoke(Operation*,AsyncStatus)=0; };
struct Operation : IInspectable {
 virtual HRESULT STDMETHODCALLTYPE SetCompleted(CompletedHandler*)=0;
 virtual HRESULT STDMETHODCALLTYPE GetCompleted(CompletedHandler**)=0;
 virtual HRESULT STDMETHODCALLTYPE Results(Command**)=0;
};
struct MessageDialog : IInspectable {
 virtual HRESULT STDMETHODCALLTYPE Title(HSTRING*)=0;
 virtual HRESULT STDMETHODCALLTYPE SetTitle(HSTRING)=0;
 virtual HRESULT STDMETHODCALLTYPE GetCommands(IInspectable**)=0;
 virtual HRESULT STDMETHODCALLTYPE Default(UINT32*)=0;
 virtual HRESULT STDMETHODCALLTYPE SetDefault(UINT32)=0;
 virtual HRESULT STDMETHODCALLTYPE CancelIndex(UINT32*)=0;
 virtual HRESULT STDMETHODCALLTYPE SetCancel(UINT32)=0;
 virtual HRESULT STDMETHODCALLTYPE Content(HSTRING*)=0;
 virtual HRESULT STDMETHODCALLTYPE SetContent(HSTRING)=0;
 virtual HRESULT STDMETHODCALLTYPE Show(Operation**)=0;
 virtual HRESULT STDMETHODCALLTYPE Options(UINT32*)=0;
 virtual HRESULT STDMETHODCALLTYPE SetOptions(UINT32)=0;
};
struct DialogFactory : IInspectable {
 virtual HRESULT STDMETHODCALLTYPE Create(HSTRING,MessageDialog**)=0;
 virtual HRESULT STDMETHODCALLTYPE CreateTitle(HSTRING,HSTRING,MessageDialog**)=0;
};
struct Completion final : CompletedHandler {
 std::atomic<ULONG> refs{1}; unsigned called=0; HWND owner,dialog;
 Completion(HWND p,HWND d):owner(p),dialog(d){}
 HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void **out)override {
  if(!out)return E_POINTER;*out=nullptr;
  if(iid!=IID_IUnknown&&iid!=IID_IAgileObject)return E_NOINTERFACE;
  *out=this;AddRef();return S_OK;
 }
 ULONG STDMETHODCALLTYPE AddRef()override{return ++refs;}
 ULONG STDMETHODCALLTYPE Release()override{auto n=--refs;if(!n)delete this;return n;}
 HRESULT STDMETHODCALLTYPE Invoke(Operation *op,AsyncStatus status)override {
  ++called;CHECK(!IsWindow(dialog));CHECK(IsWindowEnabled(owner));
  CHECK(status==static_cast<AsyncStatus>(1));Command *value=nullptr;
  CHECK(op->Results(&value)==S_OK&&value);if(value)reinterpret_cast<IUnknown*>(value)->Release();
  return S_OK;
 }
};
int main() {
 CHECK(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)));
 HWND owner=CreateWindowW(L"STATIC",L"Synthetic popup owner",WS_OVERLAPPEDWINDOW,0,0,300,200,nullptr,nullptr,nullptr,nullptr);
 CHECK(owner!=nullptr);ShowWindow(owner,SW_SHOW);SetActiveWindow(owner);SetFocus(owner);
 HSTRING name=nullptr,title=nullptr,content=nullptr;
 const WCHAR cls[]=L"Windows.UI.Popups.MessageDialog",caption[]=L"Synthetic popup ordering";
 WindowsCreateString(cls,ARRAYSIZE(cls)-1,&name);WindowsCreateString(caption,ARRAYSIZE(caption)-1,&title);
 WindowsCreateString(L"Choose Close",12,&content);
 IActivationFactory *activation=nullptr;DialogFactory *factory=nullptr;MessageDialog *dialog=nullptr;Operation *op=nullptr;
 CHECK(nexus_popup_get_activation_factory(name,reinterpret_cast<void**>(&activation))==S_OK);
 CHECK(activation&&activation->QueryInterface(dialog_factory_iid,reinterpret_cast<void**>(&factory))==S_OK);
 if(factory)CHECK(factory->CreateTitle(content,title,&dialog)==S_OK);
 if(dialog)CHECK(dialog->Show(&op)==S_OK);
 HWND window=FindWindowW(L"#32770",caption);CHECK(window!=nullptr);CHECK(!IsWindowEnabled(owner));
 IAsyncInfo *info=nullptr;IUnknown *agile=nullptr;AsyncStatus status=static_cast<AsyncStatus>(3);
 if(op){CHECK(op->QueryInterface(IID_IAsyncInfo,reinterpret_cast<void**>(&info))==S_OK);
 CHECK(op->QueryInterface(IID_IAgileObject,reinterpret_cast<void**>(&agile))==S_OK);if(agile)agile->Release();}
 if(info)CHECK(info->get_Status(&status)==S_OK&&status==static_cast<AsyncStatus>(0));
 auto handler=new Completion(owner,window);
 if(op)CHECK(op->SetCompleted(handler)==S_OK);
 CHECK(handler->called==0);
 if(window)PostMessageW(window,WM_COMMAND,100,0);
 for(unsigned i=0;i<500&&!handler->called;++i){MSG msg;while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}Sleep(1);}
 CHECK(handler->called==1);
 if(info){CHECK(info->get_Status(&status)==S_OK&&status==static_cast<AsyncStatus>(1));info->Release();}
 if(op)op->Release();if(dialog)dialog->Release();if(factory)factory->Release();if(activation)activation->Release();
 handler->Release();WindowsDeleteString(name);WindowsDeleteString(title);WindowsDeleteString(content);DestroyWindow(owner);RoUninitialize();
 std::printf("CHECKS %u FAILURES %u\n",checks,failures);return failures?1:0;
}
