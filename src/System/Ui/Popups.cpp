// SPDX-License-Identifier: LGPL-2.1-or-later
#define WIN32_LEAN_AND_MEAN
#include "Popups.h"
#include <activation.h>
#include <asyncinfo.h>
#include <atomic>
#include <cstdio>
#include <initguid.h>
#include <inspectable.h>
#include <mutex>
#include <roapi.h>
#include <string>
#include <vector>
#include <windows.h>
#include <winstring.h>
#define E_BOUNDS ((HRESULT)0x8000000b)
#define E_ILLEGAL_METHOD_CALL ((HRESULT)0x8000000e)
#define E_ILLEGAL_DELEGATE_ASSIGNMENT ((HRESULT)0x80000018)
namespace nexus_popups {
static const GUID dialog_iid = {
    0x33f59b01,
    0x5325,
    0x43ab,
    {0x9a, 0xb3, 0xbd, 0xae, 0x44, 0x0e, 0x41, 0x21}};
static const GUID dialog_factory_iid = {
    0x2d161777,
    0xa66f,
    0x4ea5,
    {0xbb, 0x87, 0x79, 0x3f, 0xfa, 0x49, 0x41, 0xf2}};
static const GUID command_iid = {
    0x4ff93a75,
    0x4145,
    0x47ff,
    {0xac, 0x7f, 0xdf, 0xf1, 0xc1, 0xfa, 0x5b, 0x0f}};
static const GUID command_factory_iid = {
    0xa21a8189,
    0x26b0,
    0x4676,
    {0xae, 0x94, 0x54, 0x04, 0x1b, 0xc1, 0x25, 0xe8}};
static const GUID vector_iid = {
    0x105139a1,
    0xdcb8,
    0x5f65,
    {0x97, 0xef, 0xcb, 0x1b, 0xf0, 0xb7, 0x5f, 0x9d}};
static const GUID operation_iid = {
    0xb8770535,
    0x6a4b,
    0x52b1,
    {0xb5, 0x78, 0xf3, 0xcd, 0xc5, 0x00, 0x7a, 0x1f}};

static HRESULT runtime_name(const WCHAR *name, HSTRING *out) {
  if (!out)
    return E_POINTER;
  return WindowsCreateString(name, wcslen(name), out);
}
static HRESULT list_iids(const GUID &id, ULONG *count, IID **out) {
  if (!count || !out)
    return E_POINTER;
  *count = 0;
  *out = (IID *)CoTaskMemAlloc(sizeof(IID));
  if (!*out)
    return E_OUTOFMEMORY;
  **out = id;
  *count = 1;
  return S_OK;
}
static HRESULT replace_string(HSTRING *target, HSTRING value) {
  HSTRING copy = nullptr;
  HRESULT hr = WindowsDuplicateString(value, &copy);
  if (FAILED(hr))
    return hr;
  WindowsDeleteString(*target);
  *target = copy;
  return S_OK;
}
struct Command;
struct Invoked : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE Invoke(Command *) = 0;
};
struct Command : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Label(HSTRING *) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetLabel(HSTRING) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetInvoked(Invoked **) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetInvoked(Invoked *) = 0;
  virtual HRESULT STDMETHODCALLTYPE Id(IInspectable **) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetId(IInspectable *) = 0;
};
struct CommandImpl final : Command {
  std::atomic<ULONG> refs{1};
  HSTRING label = nullptr;
  Invoked *handler = nullptr;
  IInspectable *id = nullptr;
  ~CommandImpl() {
    WindowsDeleteString(label);
    if (handler)
      handler->Release();
    if (id)
      id->Release();
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == IID_IInspectable || iid == command_iid)
      *out = (Command *)this;
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetIids(ULONG *c, IID **v) override {
    return list_iids(command_iid, c, v);
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *v) override {
    return runtime_name(L"Windows.UI.Popups.UICommand", v);
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel *v) override {
    if (!v)
      return E_POINTER;
    *v = BaseTrust;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Label(HSTRING *v) override {
    if (!v)
      return E_POINTER;
    return WindowsDuplicateString(label, v);
  }
  HRESULT STDMETHODCALLTYPE SetLabel(HSTRING v) override {
    return replace_string(&label, v);
  }
  HRESULT STDMETHODCALLTYPE GetInvoked(Invoked **v) override {
    if (!v)
      return E_POINTER;
    *v = handler;
    if (*v)
      (*v)->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetInvoked(Invoked *v) override {
    if (v)
      v->AddRef();
    if (handler)
      handler->Release();
    handler = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Id(IInspectable **v) override {
    if (!v)
      return E_POINTER;
    *v = id;
    if (*v)
      (*v)->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetId(IInspectable *v) override {
    if (v)
      v->AddRef();
    if (id)
      id->Release();
    id = v;
    return S_OK;
  }
};
struct Commands : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE At(UINT32, Command **) = 0;
  virtual HRESULT STDMETHODCALLTYPE Size(UINT32 *) = 0;
  virtual HRESULT STDMETHODCALLTYPE View(Commands **) = 0;
  virtual HRESULT STDMETHODCALLTYPE Index(Command *, UINT32 *, boolean *) = 0;
  virtual HRESULT STDMETHODCALLTYPE Set(UINT32, Command *) = 0;
  virtual HRESULT STDMETHODCALLTYPE Insert(UINT32, Command *) = 0;
  virtual HRESULT STDMETHODCALLTYPE Remove(UINT32) = 0;
  virtual HRESULT STDMETHODCALLTYPE Append(Command *) = 0;
  virtual HRESULT STDMETHODCALLTYPE RemoveLast() = 0;
  virtual HRESULT STDMETHODCALLTYPE Clear() = 0;
  virtual HRESULT STDMETHODCALLTYPE Many(UINT32, UINT32, Command **,
                                         UINT32 *) = 0;
  virtual HRESULT STDMETHODCALLTYPE Replace(UINT32, Command **) = 0;
};
struct CommandsImpl final : Commands {
  std::atomic<ULONG> refs{1};
  std::vector<Command *> items;
  ~CommandsImpl() { Clear(); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == IID_IInspectable || iid == vector_iid)
      *out = (Commands *)this;
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetIids(ULONG *c, IID **v) override {
    return list_iids(vector_iid, c, v);
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *v) override {
    if (!v)
      return E_POINTER;
    *v = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel *v) override {
    if (!v)
      return E_POINTER;
    *v = BaseTrust;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE At(UINT32 i, Command **v) override {
    if (!v)
      return E_POINTER;
    *v = nullptr;
    if (i >= items.size())
      return E_BOUNDS;
    *v = items[i];
    (*v)->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Size(UINT32 *v) override {
    if (!v)
      return E_POINTER;
    *v = items.size();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE View(Commands **v) override {
    if (!v)
      return E_POINTER;
    *v = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE Index(Command *v, UINT32 *i,
                                  boolean *found) override {
    if (!i || !found)
      return E_POINTER;
    *i = 0;
    *found = false;
    for (UINT32 n = 0; n < items.size(); n++)
      if (items[n] == v) {
        *i = n;
        *found = true;
        break;
      }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Set(UINT32 i, Command *v) override {
    if (!v)
      return E_INVALIDARG;
    if (i >= items.size())
      return E_BOUNDS;
    v->AddRef();
    items[i]->Release();
    items[i] = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Insert(UINT32 i, Command *v) override {
    if (!v)
      return E_INVALIDARG;
    if (i > items.size())
      return E_BOUNDS;
    if (items.size() >= 3)
      return E_BOUNDS;
    v->AddRef();
    items.insert(items.begin() + i, v);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Remove(UINT32 i) override {
    if (i >= items.size())
      return E_BOUNDS;
    items[i]->Release();
    items.erase(items.begin() + i);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Append(Command *v) override {
    return Insert(items.size(), v);
  }
  HRESULT STDMETHODCALLTYPE RemoveLast() override {
    if (items.empty())
      return E_BOUNDS;
    return Remove(items.size() - 1);
  }
  HRESULT STDMETHODCALLTYPE Clear() override {
    for (auto v : items)
      v->Release();
    items.clear();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Many(UINT32 start, UINT32 cap, Command **v,
                                 UINT32 *count) override {
    if (!count || (!v && cap))
      return E_POINTER;
    *count = 0;
    if (start > items.size())
      return E_BOUNDS;
    for (UINT32 i = start; i < items.size() && *count < cap; i++) {
      v[*count] = items[i];
      v[*count]->AddRef();
      ++*count;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Replace(UINT32 n, Command **v) override {
    if (n > 3 || (!v && n))
      return E_INVALIDARG;
    for (UINT32 i = 0; i < n; i++)
      if (!v[i])
        return E_INVALIDARG;
    std::vector<Command *> copy;
    for (UINT32 i = 0; i < n; i++) {
      v[i]->AddRef();
      copy.push_back(v[i]);
    }
    Clear();
    items.swap(copy);
    return S_OK;
  }
};
struct Operation;
struct CompletedHandler : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE Invoke(Operation *, AsyncStatus) = 0;
};
struct Operation : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE SetCompleted(CompletedHandler *) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetCompleted(CompletedHandler **) = 0;
  virtual HRESULT STDMETHODCALLTYPE Results(Command **) = 0;
};
struct OperationImpl final : Operation, IAsyncInfo {
  std::atomic<ULONG> refs{1};
  Command *result = nullptr;
  CompletedHandler *handler = nullptr;
  bool assigned = false, closed = false;
  AsyncStatus status = static_cast<AsyncStatus>(0);
  HRESULT error = S_OK;
  HWND window = nullptr;
  std::mutex mutex;
  ~OperationImpl() {
    if (result)
      result->Release();
    if (handler)
      handler->Release();
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == IID_IInspectable || iid == IID_IAgileObject || iid == operation_iid)
      *out = (Operation *)this;
    else if (iid == IID_IAsyncInfo)
      *out = (IAsyncInfo *)this;
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetIids(ULONG *c, IID **v) override {
    return list_iids(operation_iid, c, v);
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *v) override {
    if (!v)
      return E_POINTER;
    *v = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel *v) override {
    if (!v)
      return E_POINTER;
    *v = BaseTrust;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetCompleted(CompletedHandler *v) override {
    AsyncStatus current;
    {
      std::lock_guard<std::mutex> guard(mutex);
      if (closed)
        return E_ILLEGAL_METHOD_CALL;
      if (assigned)
        return E_ILLEGAL_DELEGATE_ASSIGNMENT;
      assigned = true;
      handler = v;
      if (v)
        v->AddRef();
      current = status;
      if (v && current != static_cast<AsyncStatus>(0)) {
        v->AddRef();
        AddRef();
      }
    }
    if (v && current != static_cast<AsyncStatus>(0)) {
      v->Invoke(this, current);
      v->Release();
      Release();
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetCompleted(CompletedHandler **v) override {
    if (!v)
      return E_POINTER;
    *v = nullptr;
    std::lock_guard<std::mutex> guard(mutex);
    if (closed)
      return E_ILLEGAL_METHOD_CALL;
    *v = handler;
    if (*v)
      (*v)->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Results(Command **v) override {
    if (!v)
      return E_POINTER;
    *v = nullptr;
    std::lock_guard<std::mutex> guard(mutex);
    if (closed || status == static_cast<AsyncStatus>(0))
      return E_ILLEGAL_METHOD_CALL;
    if (FAILED(error))
      return error;
    *v = result;
    if (*v)
      (*v)->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Id(UINT32 *v) override {
    if (!v)
      return E_POINTER;
    *v = 1;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Status(AsyncStatus *v) override {
    if (!v)
      return E_POINTER;
    std::lock_guard<std::mutex> guard(mutex);
    *v = status;
    return closed ? E_ILLEGAL_METHOD_CALL : S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT *v) override {
    if (!v)
      return E_POINTER;
    std::lock_guard<std::mutex> guard(mutex);
    *v = error;
    return closed ? E_ILLEGAL_METHOD_CALL : S_OK;
  }
  HRESULT STDMETHODCALLTYPE Cancel() override {
    std::lock_guard<std::mutex> guard(mutex);
    if (closed)
      return E_ILLEGAL_METHOD_CALL;
    if (window && status == static_cast<AsyncStatus>(0))
      PostMessageW(window, WM_APP + 45, 0, 0);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Close() override {
    std::lock_guard<std::mutex> guard(mutex);
    if (status == static_cast<AsyncStatus>(0))
      return E_ILLEGAL_METHOD_CALL;
    closed = true;
    return S_OK;
  }
  void Complete(Command *value, HRESULT hr, AsyncStatus final_status) {
    CompletedHandler *callback = nullptr;
    {
      std::lock_guard<std::mutex> guard(mutex);
      if (status != static_cast<AsyncStatus>(0))
        return;
      result = value;
      if (result)
        result->AddRef();
      error = hr;
      status = final_status;
      window = nullptr;
      callback = handler;
      if (callback) {
        callback->AddRef();
        AddRef();
      }
    }
    if (callback) {
      callback->Invoke(this, final_status);
      callback->Release();
      Release();
    }
  }
};
struct MessageDialog : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Title(HSTRING *) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetTitle(HSTRING) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetCommands(Commands **) = 0;
  virtual HRESULT STDMETHODCALLTYPE Default(UINT32 *) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetDefault(UINT32) = 0;
  virtual HRESULT STDMETHODCALLTYPE CancelIndex(UINT32 *) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetCancel(UINT32) = 0;
  virtual HRESULT STDMETHODCALLTYPE Content(HSTRING *) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetContent(HSTRING) = 0;
  virtual HRESULT STDMETHODCALLTYPE Show(Operation **) = 0;
  virtual HRESULT STDMETHODCALLTYPE Options(UINT32 *) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetOptions(UINT32) = 0;
};
struct DialogImpl final : MessageDialog {
  std::atomic<ULONG> refs{1};
  HSTRING title = nullptr, content = nullptr;
  CommandsImpl *commands = new CommandsImpl;
  UINT32 def = 0, cancel = 0, options = 0;
  bool showing = false;
  OperationImpl *operation = nullptr;
  HWND owner = nullptr;
  ~DialogImpl() {
    WindowsDeleteString(title);
    WindowsDeleteString(content);
    commands->Release();
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == IID_IInspectable || iid == dialog_iid)
      *out = (MessageDialog *)this;
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetIids(ULONG *c, IID **v) override {
    return list_iids(dialog_iid, c, v);
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *v) override {
    return runtime_name(L"Windows.UI.Popups.MessageDialog", v);
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel *v) override {
    if (!v)
      return E_POINTER;
    *v = BaseTrust;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Title(HSTRING *v) override {
    if (!v)
      return E_POINTER;
    return WindowsDuplicateString(title, v);
  }
  HRESULT STDMETHODCALLTYPE SetTitle(HSTRING v) override {
    return replace_string(&title, v);
  }
  HRESULT STDMETHODCALLTYPE GetCommands(Commands **v) override {
    if (!v)
      return E_POINTER;
    *v = commands;
    commands->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Default(UINT32 *v) override {
    if (!v)
      return E_POINTER;
    *v = def;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetDefault(UINT32 v) override {
    def = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CancelIndex(UINT32 *v) override {
    if (!v)
      return E_POINTER;
    *v = cancel;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetCancel(UINT32 v) override {
    cancel = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Content(HSTRING *v) override {
    if (!v)
      return E_POINTER;
    return WindowsDuplicateString(content, v);
  }
  HRESULT STDMETHODCALLTYPE SetContent(HSTRING v) override {
    return replace_string(&content, v);
  }
  HRESULT STDMETHODCALLTYPE Options(UINT32 *v) override {
    if (!v)
      return E_POINTER;
    *v = options;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetOptions(UINT32 v) override {
    if (v & ~1)
      return E_INVALIDARG;
    options = v;
    return S_OK;
  }
  static INT_PTR CALLBACK proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    DialogImpl *d = (DialogImpl *)GetWindowLongPtrW(hwnd, DWLP_USER);
    if (msg == WM_INITDIALOG) {
      d = (DialogImpl *)l;
      SetWindowLongPtrW(hwnd, DWLP_USER, (LONG_PTR)d);
      SetWindowTextW(hwnd, WindowsGetStringRawBuffer(d->title, nullptr));
      HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
      RECT rc;
      GetClientRect(hwnd, &rc);
      int width = rc.right;
      HWND text = CreateWindowW(
          L"STATIC", WindowsGetStringRawBuffer(d->content, nullptr),
          WS_CHILD | WS_VISIBLE | SS_LEFT, 20, 20, width - 40, 245, hwnd,
          nullptr, nullptr, nullptr);
      SendMessageW(text, WM_SETFONT, (WPARAM)font, TRUE);
      unsigned count = d->commands->items.size();
      if (!count)
        count = 1;
      for (unsigned i = 0; i < count; i++) {
        HSTRING label = nullptr;
        if (!d->commands->items.empty())
          d->commands->items[i]->Label(&label);
        HWND b = CreateWindowW(
            L"BUTTON",
            label ? WindowsGetStringRawBuffer(label, nullptr) : L"Close",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                (i == d->def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
            20 + i * (width - 40) / count, 280, (width - 50) / count, 34, hwnd,
            (HMENU)(INT_PTR)(100 + i), nullptr, nullptr);
        SendMessageW(b, WM_SETFONT, (WPARAM)font, TRUE);
        WindowsDeleteString(label);
        if (d->options & 1)
          EnableWindow(b, FALSE);
      }
      if (d->options & 1)
        SetTimer(hwnd, 1, 1000, nullptr);
      SetForegroundWindow(hwnd);
      return TRUE;
    }
    if (msg == WM_TIMER && d) {
      for (unsigned i = 0; i < 3; i++)
        EnableWindow(GetDlgItem(hwnd, 100 + i), TRUE);
      KillTimer(hwnd, 1);
      return TRUE;
    }
    if (msg == WM_COMMAND && d && LOWORD(w) >= 100 && LOWORD(w) < 103) {
      d->Finish(hwnd, LOWORD(w) - 100, false);
      return TRUE;
    }
    if (msg == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL) &&
        d) {
      d->Finish(hwnd, LOWORD(w) == IDOK ? d->def : d->cancel, false);
      return TRUE;
    }
    if (msg == WM_CLOSE && d) {
      d->Finish(hwnd, d->cancel, false);
      return TRUE;
    }
    if (msg == WM_APP + 45 && d) {
      d->Finish(hwnd, 0, true);
      return TRUE;
    }
    if (msg == WM_NCDESTROY && d) {
      SetWindowLongPtrW(hwnd, DWLP_USER, 0);
      d->operation->Release();
      d->operation = nullptr;
      d->showing = false;
      if (d->owner)
        EnableWindow(d->owner, TRUE);
      d->Release();
      return TRUE;
    }
    return FALSE;
  }
  void Finish(HWND window, UINT32 selected, bool canceled) {
    OperationImpl *op = operation;
    op->AddRef();
    Command *value = nullptr;
    if (!canceled) {
      if (commands->items.empty()) {
        auto implicit = new (std::nothrow) CommandImpl;
        if (implicit) {
          HSTRING label = nullptr;
          WindowsCreateString(L"Close", 5, &label);
          implicit->SetLabel(label);
          WindowsDeleteString(label);
          value = implicit;
        }
      } else if (selected < commands->items.size()) {
        value = commands->items[selected];
        value->AddRef();
      }
    }
    const HWND restore = owner;
    if (restore) {
      EnableWindow(restore, TRUE);
      SetActiveWindow(restore);
      SetFocus(restore);
    }
    DestroyWindow(window);
    if (value) {
      Invoked *callback = nullptr;
      value->GetInvoked(&callback);
      if (callback) {
        callback->Invoke(value);
        callback->Release();
      }
    }
    op->Complete(value, canceled ? E_ABORT : S_OK, static_cast<AsyncStatus>(canceled ? 2 : 1));
    if (value) value->Release();
    op->Release();
  }
  HRESULT STDMETHODCALLTYPE Show(Operation **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (showing)
      return E_ILLEGAL_METHOD_CALL;
    unsigned count = commands->items.size();
    if (count && (def >= count || cancel >= count))
      return E_INVALIDARG;
    auto op = new (std::nothrow) OperationImpl;
    if (!op)
      return E_OUTOFMEMORY;
    struct {
      DLGTEMPLATE header;
      WORD menu, cls, title;
    } layout = {};
    layout.header.style =
        WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER;
    layout.header.cx = 340;
    layout.header.cy = 205;
    showing = true;
    operation = op;
    owner = GetActiveWindow();
    if (owner && !IsWindowEnabled(owner))
      owner = nullptr;
    op->AddRef();
    AddRef();
    HWND window = CreateDialogIndirectParamW(
        GetModuleHandleW(nullptr), &layout.header, owner, proc, (LPARAM)this);
    if (!window) {
      HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
      if (operation) {
        operation->Release();
        operation = nullptr;
        showing = false;
        Release();
      }
      op->Release();
      return hr;
    }
    op->window = window;
    if (owner)
      EnableWindow(owner, FALSE);
    ShowWindow(window, SW_SHOW);
    *out = op;
    return S_OK;
  }
};
struct DialogFactory : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Create(HSTRING, MessageDialog **) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateTitle(HSTRING, HSTRING,
                                                MessageDialog **) = 0;
};
struct CommandFactory : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Create(HSTRING, Command **) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateHandler(HSTRING, Invoked *,
                                                  Command **) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateHandlerId(HSTRING, Invoked *,
                                                    IInspectable *,
                                                    Command **) = 0;
};
struct Factory final : IActivationFactory, DialogFactory, CommandFactory {
  bool dialog;
  std::atomic<ULONG> refs{1};
  Factory(bool v) : dialog(v) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == IID_IInspectable ||
        iid == IID_IActivationFactory || iid == IID_IAgileObject)
      *out = (IActivationFactory *)this;
    else if (dialog && iid == dialog_factory_iid)
      *out = (DialogFactory *)this;
    else if (!dialog && iid == command_factory_iid)
      *out = (CommandFactory *)this;
    else
      return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE GetIids(ULONG *c, IID **v) override {
    return list_iids(dialog ? dialog_factory_iid : command_factory_iid, c, v);
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *v) override {
    return runtime_name(dialog ? L"Windows.UI.Popups.MessageDialog"
                               : L"Windows.UI.Popups.UICommand",
                        v);
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel *v) override {
    if (!v)
      return E_POINTER;
    *v = BaseTrust;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ActivateInstance(IInspectable **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (dialog)
      return E_NOTIMPL;
    Command *c = nullptr;
    HRESULT hr = Create(nullptr, &c);
    *out = c;
    return hr;
  }
  HRESULT STDMETHODCALLTYPE Create(HSTRING text, MessageDialog **out) override {
    return CreateTitle(text, nullptr, out);
  }
  HRESULT STDMETHODCALLTYPE CreateTitle(HSTRING text, HSTRING title,
                                        MessageDialog **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    auto d = new (std::nothrow) DialogImpl;
    if (!d)
      return E_OUTOFMEMORY;
    HRESULT hr = d->SetContent(text);
    if (SUCCEEDED(hr))
      hr = d->SetTitle(title);
    if (FAILED(hr)) {
      d->Release();
      return hr;
    }
    *out = d;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Create(HSTRING text, Command **out) override {
    return CreateHandlerId(text, nullptr, nullptr, out);
  }
  HRESULT STDMETHODCALLTYPE CreateHandler(HSTRING text, Invoked *handler,
                                          Command **out) override {
    return CreateHandlerId(text, handler, nullptr, out);
  }
  HRESULT STDMETHODCALLTYPE CreateHandlerId(HSTRING text, Invoked *handler,
                                            IInspectable *id,
                                            Command **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    auto c = new (std::nothrow) CommandImpl;
    if (!c)
      return E_OUTOFMEMORY;
    HRESULT hr = c->SetLabel(text);
    if (FAILED(hr)) {
      c->Release();
      return hr;
    }
    c->SetInvoked(handler);
    c->SetId(id);
    *out = c;
    return S_OK;
  }
};
static Factory dialog_factory(true), command_factory(false);
}

HRESULT nexus_popup_get_activation_factory(HSTRING cls, void **out) {
  using namespace nexus_popups;
  if (!out)
    return E_POINTER;
  *out = nullptr;
  UINT32 length;
  const WCHAR *name = WindowsGetStringRawBuffer(cls, &length);
  if (!name || length != wcslen(name))
    return CLASS_E_CLASSNOTAVAILABLE;
  Factory *f = nullptr;
  if (!wcscmp(name, L"Windows.UI.Popups.MessageDialog"))
    f = &dialog_factory;
  if (!wcscmp(name, L"Windows.UI.Popups.UICommand"))
    f = &command_factory;
  if (!f)
    return CLASS_E_CLASSNOTAVAILABLE;
  return f->QueryInterface(IID_IActivationFactory, out);
}
