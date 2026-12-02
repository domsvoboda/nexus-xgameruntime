/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Project the existing checked package-update query into WinRT. An empty view
 * is returned only after the backend confirms the installed version is current.
 * Available updates and backend errors are never represented as empty success. */
static const GUID IID_UpdateView={0x971c3ea6,0x4388,0x5a38,{0xae,0x13,0x49,0x29,0xb6,0xd6,0xd7,0x80}};
static const GUID IID_UpdateIterable={0x6b076c51,0x849e,0x5ec5,{0xae,0xd5,0x9b,0x05,0x85,0x59,0x19,0x02}};
static const GUID IID_UpdateIterator={0xb75dd77b,0x87ca,0x5956,{0x89,0x02,0x84,0xe9,0xff,0xc9,0x7d,0x83}};
static const GUID IID_UpdateOperation={0x0ac66c33,0x45b8,0x546b,{0xaa,0xaf,0xd5,0x8d,0x62,0xa4,0xc5,0xc5}};

static HRESULT query_package_updates(const std::atomic<bool> &);
struct IUpdateView : IInspectable {
 virtual HRESULT STDMETHODCALLTYPE At(UINT32,IInspectable **)=0;
 virtual HRESULT STDMETHODCALLTYPE Size(UINT32 *)=0;
 virtual HRESULT STDMETHODCALLTYPE IndexOf(IInspectable *,UINT32 *,boolean *)=0;
 virtual HRESULT STDMETHODCALLTYPE Many(UINT32,UINT32,IInspectable **,UINT32 *)=0;
};
struct IUpdateIterator : IInspectable {
 virtual HRESULT STDMETHODCALLTYPE Current(IInspectable **)=0;
 virtual HRESULT STDMETHODCALLTYPE HasCurrent(boolean *)=0;
 virtual HRESULT STDMETHODCALLTYPE MoveNext(boolean *)=0;
 virtual HRESULT STDMETHODCALLTYPE Many(UINT32,IInspectable **,UINT32 *)=0;
};
struct IUpdateIterable : IInspectable {virtual HRESULT STDMETHODCALLTYPE First(IUpdateIterator **)=0;};
class EmptyUpdateIterator final : public IUpdateIterator {
 std::atomic<ULONG> refs{1};
public:
 HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void **out) override {
  if(!out)return E_POINTER;*out=nullptr;
  if(!IsEqualGUID(id,IID_IUnknown)&&!IsEqualGUID(id,IID_IInspectable)&&!IsEqualGUID(id,IID_IAgileObject_)&&!IsEqualGUID(id,IID_UpdateIterator))return E_NOINTERFACE;
  *out=static_cast<IUpdateIterator *>(this);AddRef();return S_OK;
 }
 ULONG STDMETHODCALLTYPE AddRef() override{return ++refs;}
 ULONG STDMETHODCALLTYPE Release() override{ULONG n=--refs;if(!n)delete this;return n;}
 INSPECTABLE_STUBS
 HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *v) override{return make_hstring("Windows.Foundation.Collections.IIterator`1",v);}
 HRESULT STDMETHODCALLTYPE Current(IInspectable **v) override{if(!v)return E_POINTER;*v=nullptr;return LICENSE_E_BOUNDS;}
 HRESULT STDMETHODCALLTYPE HasCurrent(boolean *v) override{if(!v)return E_POINTER;*v=false;return S_OK;}
 HRESULT STDMETHODCALLTYPE MoveNext(boolean *v) override{return HasCurrent(v);}
 HRESULT STDMETHODCALLTYPE Many(UINT32 n,IInspectable **v,UINT32 *actual) override{if(!actual||(n&&!v))return E_POINTER;*actual=0;return S_OK;}
};
class EmptyUpdateView final : public IUpdateView,public IUpdateIterable {
 std::atomic<ULONG> refs{1};
public:
 HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void **out) override {
  if(!out)return E_POINTER;*out=nullptr;
  if(IsEqualGUID(id,IID_UpdateIterable))*out=static_cast<IUpdateIterable *>(this);
  else if(IsEqualGUID(id,IID_IUnknown)||IsEqualGUID(id,IID_IInspectable)||IsEqualGUID(id,IID_IAgileObject_)||IsEqualGUID(id,IID_UpdateView))*out=static_cast<IUpdateView *>(this);
  else return E_NOINTERFACE;AddRef();return S_OK;
 }
 ULONG STDMETHODCALLTYPE AddRef() override{return ++refs;}
 ULONG STDMETHODCALLTYPE Release() override{ULONG n=--refs;if(!n)delete this;return n;}
 INSPECTABLE_STUBS
 HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *v) override{return make_hstring("Windows.Foundation.Collections.IVectorView`1",v);}
 HRESULT STDMETHODCALLTYPE At(UINT32,IInspectable **v) override{if(!v)return E_POINTER;*v=nullptr;return LICENSE_E_BOUNDS;}
 HRESULT STDMETHODCALLTYPE Size(UINT32 *v) override{if(!v)return E_POINTER;*v=0;return S_OK;}
 HRESULT STDMETHODCALLTYPE IndexOf(IInspectable *,UINT32 *index,boolean *found) override{if(!index||!found)return E_POINTER;*index=0;*found=false;return S_OK;}
 HRESULT STDMETHODCALLTYPE Many(UINT32 start,UINT32 n,IInspectable **v,UINT32 *actual) override{if(!actual||(n&&!v))return E_POINTER;*actual=0;return start?LICENSE_E_BOUNDS:S_OK;}
 HRESULT STDMETHODCALLTYPE First(IUpdateIterator **v) override{if(!v)return E_POINTER;*v=new(std::nothrow) EmptyUpdateIterator();return *v?S_OK:E_OUTOFMEMORY;}
};
struct UpdateTask {
 HRESULT operator()(const std::atomic<bool> &canceled,HANDLE,IUpdateView **out) const {
  *out=nullptr;HRESULT hr=query_package_updates(canceled);if(FAILED(hr))return hr;
  *out=new(std::nothrow) EmptyUpdateView();return *out?S_OK:E_OUTOFMEMORY;
 }
};
using UpdateOperation=StoreAsyncOperation<IUpdateView,&IID_UpdateOperation,UpdateTask>;
static HRESULT start_package_updates(IInspectable **out){
 if(!out)return E_POINTER;*out=nullptr;auto *op=new(std::nothrow) UpdateOperation(UpdateTask{});if(!op)return E_OUTOFMEMORY;
 HRESULT hr=op->start();if(FAILED(hr)){op->Release();return hr;}*out=static_cast<StoreAsyncInterface<IUpdateView> *>(op);return S_OK;
}
