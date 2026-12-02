// SPDX-License-Identifier: LGPL-2.1-or-later
// Exact WinRT objects, synthetic receipts only. No real service can be called.
#define INITGUID
#include "../../src/private.h"
#include <xstore.h>
#include <cstdio>
#include <ctime>
#include <atomic>
#include "../../src/System/Store/StoreContext.h"
static std::atomic<int> queries{0};
static std::atomic<bool> gate{false};
static HRESULT verdict = S_OK;
static XStoreGameLicense receipt{};
namespace nexus_store_context
{
static constexpr char fixture_id[] = "9AAAAAAA0001";
static HRESULT query_collection_products(const ProductQuery &query, const std::atomic<bool> &, HANDLE,
                                         CollectionProductSnapshot *out)
{
    *out = {};
    if (query.kinds != 2 || (query.mode == ProductQueryMode::Catalog &&
                            (query.ids.size() != 1 || query.ids.front() != fixture_id)))
        return E_INVALIDARG;
    out->mode = query.mode;
    out->proof_until = static_cast<UINT64>(std::time(nullptr)) + 60;
    CollectionProductData product;
    product.sku = fixture_id;
    product.kind = "Durable";
    product.owned_until = query.mode == ProductQueryMode::Owned ? out->proof_until : 0;
    out->products.push_back(std::move(product));
    return S_OK;
}
static HRESULT query_package_updates(const std::atomic<bool> &) { return S_OK; }
static HRESULT query_addon_licenses(AddonLicenseSnapshot *out) { *out = {}; return E_ACCESSDENIED; }
static HRESULT query_game_license( XStoreGameLicense *out, const std::atomic<bool> &canceled, HANDLE )
{
    ++queries;
    for ( int i=0; gate && !canceled && i<500; ++i ) Sleep(1);
    *out = receipt;
    return canceled ? E_ABORT : verdict;
}
static HRESULT query_verified_game_license( XStoreGameLicense *out, const std::atomic<bool> &, HANDLE, BOOL )
{
    *out = {};
    out->isActive = true;
    out->isTrial = true;
    out->expirationDate = std::time(nullptr) + 60;
    return S_OK;
}
}
#include "../../src/System/Store/LegacyCurrentApp.h"
using namespace nexus_store_context;
static unsigned checks=0,failures=0;
#define CHECK(expr) do { ++checks; if(!(expr)){++failures;printf("FAIL line=%d\n",__LINE__);} } while(0)
class Handler final : public ICompletedHandler_
{
public:
    std::atomic<ULONG> refs{1};
    std::atomic<int> calls{0};
    std::atomic<int> terminal{-1};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID,void **out) override { if(!out)return E_POINTER;*out=this;AddRef();return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override {return ++refs;}
    ULONG STDMETHODCALLTYPE Release() override {return --refs;}
    HRESULT STDMETHODCALLTYPE Invoke(IAsyncOperation_StoreAppLicense *,int status) override {terminal=status;++calls;return S_OK;}
};
static int wait(IAsyncInfo_ *op)
{
    int state=0;
    for(int i=0;i<3000;++i){if(op->get_Status(&state)!=S_OK||state!=STATUS_STARTED)break;Sleep(1);}
    return state;
}
class SingleStoreString final : public IStoreStringIterable, public IStoreStringIterator
{
    const WCHAR *value;
    ULONG refs = 1;
    boolean current = true;
public:
    explicit SingleStoreString(const WCHAR *text) : value(text) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualGUID(id, IID_StoreStringIterable)) return E_NOINTERFACE;
        *out = static_cast<IStoreStringIterable *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    INSPECTABLE_STUBS
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *out) override { return make_hstring("Fixture.Strings", out); }
    HRESULT STDMETHODCALLTYPE First(IStoreStringIterator **out) override
    {
        current = true;
        *out = static_cast<IStoreStringIterator *>(this);
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Current(HSTRING *out) override { return WindowsCreateString(value, wcslen(value), out); }
    HRESULT STDMETHODCALLTYPE HasCurrent(boolean *out) override { *out = current; return S_OK; }
    HRESULT STDMETHODCALLTYPE MoveNext(boolean *out) override { current = false; return HasCurrent(out); }
    HRESULT STDMETHODCALLTYPE GetMany(UINT32, HSTRING *, UINT32 *) override { return E_NOTIMPL; }
};
static void check_collection(IStoreContext_ *context, bool owned)
{
    SingleStoreString kinds(L"Durable"), ids(L"9aaaaaaa0001");
    auto *kind_list = static_cast<IStoreStringIterable *>(&kinds);
    auto *id_list = static_cast<IStoreStringIterable *>(&ids);
    IInspectable *output = nullptr;
    HRESULT hr = owned ? context->GetUserCollectionAsync(kind_list, &output)
                       : context->GetStoreProductsAsync(kind_list, id_list, &output);
    CHECK(hr == S_OK && output);
    if (!output) return;
    auto *query = static_cast<StoreAsyncInterface<ICollectionResult> *>(output);
    IAsyncInfo_ *info = nullptr;
    CHECK(query->QueryInterface(IID_IAsyncInfo_, reinterpret_cast<void **>(&info)) == S_OK && info);
    if (info)
    {
        CHECK(wait(info) == STATUS_COMPLETED);
        info->Release();
    }
    ICollectionResult *result = nullptr;
    CHECK(query->GetResults(&result) == S_OK && result);
    if (result)
    {
        HRESULT error = E_FAIL;
        CHECK(result->ExtendedError(&error) == S_OK && error == S_OK);
        IProductMap *products = nullptr;
        CHECK(result->Products(&products) == S_OK && products);
        if (products)
        {
            HSTRING id = nullptr;
            CHECK(make_hstring(fixture_id, &id) == S_OK);
            ICollectionProduct *product = nullptr;
            CHECK(products->Lookup(id, &product) == S_OK && product);
            if (product)
            {
                boolean in_collection = !owned;
                CHECK(product->Owned(&in_collection) == S_OK && in_collection == owned);
                product->Release();
            }
            WindowsDeleteString(id);
            products->Release();
        }
        result->Release();
    }
    query->Release();
}
static bool activeOperation()
{
    auto *op=new AppLicenseOperation;
    CHECK(op->start()==S_OK);
    CHECK(wait(op)==STATUS_COMPLETED);
    IStoreAppLicense_ *result=nullptr;
    CHECK(op->GetResults(&result)==S_OK && result);
    boolean active=false;
    if(result){CHECK(result->get_IsActive(&active)==S_OK);result->Release();}
    op->Release();
    return active;
}
int main()
{
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CHECK(SUCCEEDED(initialized));
    void *unknown=nullptr;
    CHECK(nexus_store_get_activation_factory(nullptr,nullptr)==E_POINTER);
    HSTRING name=nullptr;
    const WCHAR *className=L"Windows.Services.Store.StoreContext";
    CHECK(WindowsCreateString(className,wcslen(className),&name)==S_OK);
    CHECK(nexus_store_get_activation_factory(name,&unknown)==S_OK && unknown);
    WindowsDeleteString(name);
    if(!unknown)return 1;
    auto *activation=static_cast<IActivationFactory_ *>(unknown);
    IStoreContextStatics_ *statics=nullptr;
    CHECK(activation->QueryInterface(IID_IStoreContextStatics,(void **)&statics)==S_OK);
    CHECK(statics->GetDefault(nullptr)==E_POINTER);
    IStoreContext_ *ctx=nullptr;
    CHECK(statics->GetDefault(&ctx)==S_OK && ctx);
    CHECK(statics->GetForUser(ctx,&ctx)==E_NOTIMPL && !ctx);
    CHECK(statics->GetDefault(&ctx)==S_OK);
    CHECK(ctx->GetAppLicenseAsync(nullptr)==E_POINTER);
    CHECK(ctx->get_User(nullptr)==E_POINTER);
    INT64 event=99;
    CHECK(ctx->add_OfflineLicensesChanged(nullptr,&event)==E_POINTER && event==0);
    CHECK(ctx->remove_OfflineLicensesChanged(99)==S_OK);
    CHECK(ctx->QueryInterface(IID_IUnknown,nullptr)==E_POINTER);
    CHECK(ctx->GetStoreProductsAsync(nullptr,nullptr,nullptr)==E_POINTER);
    CHECK(ctx->GetUserCollectionAsync(nullptr,nullptr)==E_POINTER);
    CHECK(ctx->GetAppAndOptionalStorePackageUpdatesAsync(nullptr)==E_POINTER);
    check_collection(ctx, false);
    check_collection(ctx, true);

    IInspectable *update_view = nullptr;
    CHECK(ctx->GetAppAndOptionalStorePackageUpdatesAsync(&update_view)==S_OK && update_view);
    if (update_view)
    {
        auto *update = static_cast<StoreAsyncInterface<IUpdateView> *>(update_view);
        IAsyncInfo_ *info = nullptr;
        CHECK(update->QueryInterface(IID_IAsyncInfo_, reinterpret_cast<void **>(&info)) == S_OK && info);
        if (info)
        {
            CHECK(wait(info) == STATUS_COMPLETED);
            info->Release();
        }
        IUpdateView *updates = nullptr;
        CHECK(update->GetResults(&updates)==S_OK && updates);
        if (updates)
        {
            UINT32 count = 1;
            CHECK(updates->Size(&count)==S_OK && count==0);
            updates->Release();
        }
        update->Release();
    }

    HSTRING legacy_name = nullptr;
    CHECK(make_hstring("Windows.ApplicationModel.Store.CurrentApp", &legacy_name)==S_OK);
    void *legacy_factory = nullptr;
    CHECK(nexus_store_get_all_activation_factories(legacy_name,&legacy_factory)==S_OK && legacy_factory);
    WindowsDeleteString(legacy_name);
    if (legacy_factory)
    {
        auto *factory = static_cast<IActivationFactory_ *>(legacy_factory);
        ILegacyCurrentApp *app = nullptr;
        CHECK(factory->QueryInterface(current_app_iid, reinterpret_cast<void **>(&app))==S_OK && app);
        if (app)
        {
            ILegacyLicenseInformation *license = nullptr;
            CHECK(app->get_LicenseInformation(&license)==S_OK && license);
            if (license)
            {
                boolean flag = false;
                CHECK(license->get_IsActive(&flag)==S_OK && flag);
                CHECK(license->get_IsTrial(&flag)==S_OK && flag);
                license->Release();
            }
            app->Release();
        }
        factory->Release();
    }

    auto *collection_id_probe = new CollectionOperation(CollectionTask{ProductQuery{ProductQueryMode::Owned, 2, {}}});
    auto *update_id_probe = new UpdateOperation(UpdateTask{});
    UINT32 collection_id = 0, update_id = 0;
    CHECK(collection_id_probe->get_Id(&collection_id) == S_OK &&
          update_id_probe->get_Id(&update_id) == S_OK && collection_id && update_id && collection_id != update_id);
    collection_id_probe->Release();
    update_id_probe->Release();
    AppLicense empty({});
    boolean active=true;
    CHECK(empty.get_IsActive(&active)==S_OK && !active);
    CHECK(empty.get_IsActive(nullptr)==E_POINTER);
    CHECK(empty.get_IsTrial(nullptr)==E_POINTER);
    CHECK(empty.get_ExpirationDate(nullptr)==E_POINTER);
    CHECK(empty.get_SkuStoreId(nullptr)==E_POINTER);
    CHECK(empty.GetRuntimeClassName(nullptr)==E_POINTER);
    receipt.isActive=true;receipt.expirationDate=std::time(nullptr)+60;
    CHECK(activeOperation());
    verdict=E_ACCESSDENIED;
    auto *failed=new AppLicenseOperation;
    auto *other = new AppLicenseOperation;
    UINT32 failed_id = 0, other_id = 0;
    CHECK(failed->get_Id(&failed_id) == S_OK && failed_id &&
          other->get_Id(&other_id) == S_OK && other_id && failed_id != other_id);
    other->Release();
    Handler failedHandler;
    CHECK(failed->put_Completed(&failedHandler)==S_OK);
    CHECK(failed->start()==S_OK);
    CHECK(wait(failed)==STATUS_ERROR);
    HRESULT failure=S_OK;
    CHECK(failed->get_ErrorCode(&failure)==S_OK && failure==E_ACCESSDENIED);
    IStoreAppLicense_ *denied=reinterpret_cast<IStoreAppLicense_ *>(1);
    CHECK(failed->GetResults(&denied)==E_ACCESSDENIED && !denied);
    for(int i=0;i<100 && !failedHandler.calls;++i)Sleep(1);
    CHECK(failedHandler.calls==1 && failedHandler.terminal==STATUS_ERROR);
    failed->Release();
    Sleep(10);
    CHECK(failedHandler.refs==1);
    verdict=S_OK;receipt.isActive=false;
    CHECK(!activeOperation()); // Different account, no rights.
    receipt.isActive=true;receipt.expirationDate=std::time(nullptr)-1;
    CHECK(!activeOperation());
    CHECK(queries==4);
    auto *op=new AppLicenseOperation;
    Handler handler;
    gate=true;
    CHECK(op->start()==S_OK);
    CHECK(op->put_Completed(&handler)==S_OK);
    CHECK(op->put_Completed(&handler)==E_ILLEGAL_DELEGATE_ASSIGNMENT_);
    CHECK(op->Close()==E_ILLEGAL_METHOD_CALL_);
    CHECK(op->Cancel()==S_OK);
    CHECK(wait(op)==STATUS_CANCELED);
    CHECK(handler.calls==1 && handler.terminal==STATUS_CANCELED);
    IStoreAppLicense_ *result=reinterpret_cast<IStoreAppLicense_ *>(1);
    CHECK(op->GetResults(&result)==E_ABORT && !result);
    ICompletedHandler_ *retained=nullptr;
    CHECK(op->get_Completed(&retained)==S_OK && retained==&handler);
    if(retained)retained->Release();
    CHECK(op->Cancel()==S_OK && handler.calls==1);
    gate=false;
    Sleep(30);
    CHECK(handler.calls==1);
    CHECK(op->Close()==S_OK);
    int status;
    CHECK(op->get_Status(&status)==RO_E_CLOSED);
    CHECK(op->GetResults(&result)==RO_E_CLOSED);
    op->Release();
    Sleep(10);
    CHECK(handler.refs==1);
    gate=false;
    auto *done=new AppLicenseOperation;
    CHECK(done->start()==S_OK);
    CHECK(wait(done)==STATUS_COMPLETED);
    Handler late;
    CHECK(done->put_Completed(&late)==S_OK && late.calls==1);
    CHECK(done->get_Completed(&retained)==S_OK && retained==&late);
    if(retained)retained->Release();
    CHECK(done->Cancel()==S_OK && late.calls==1);
    done->Release();Sleep(10);
    CHECK(late.refs==1);
    activation->Release();
    statics->Release();
    ctx->Release();
    if (SUCCEEDED(initialized)) CoUninitialize();
    printf("CHECKS %u FAILURES %u\n",checks,failures);
    return failures?1:0;
}
