// SPDX-License-Identifier: LGPL-2.1-or-later
// Production receipt transport, separate from the account-free WinRT ABI tests.
#include "StoreLicenseProjection.h"
namespace nexus_store_context
{
struct ChildLicenseCancellation
{
    IXThreadingImpl *threading;
    XAsyncBlock *block;
    static void CALLBACK notify( PTP_CALLBACK_INSTANCE, void *context, PTP_WAIT, TP_WAIT_RESULT )
    {
        auto *self = static_cast<ChildLicenseCancellation *>( context );
        self->threading->XAsyncCancel( self->block );
    }
};

/* Fence cancellation callbacks before result conversion, then retain native
 * query storage until the detached transport worker has actually drained. */
class NativeStoreQueryLifetime
{
    ChildLicenseCancellation child;
    HANDLE drained;
    PTP_WAIT registration = nullptr;
    HRESULT registration_error = S_OK;

    void fence_callback()
    {
        if (!registration) return;
        SetThreadpoolWait(registration, nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(registration, TRUE);
        CloseThreadpoolWait(registration);
        registration = nullptr;
    }

public:
    NativeStoreQueryLifetime(const NativeStoreQueryLifetime &) = delete;
    NativeStoreQueryLifetime &operator=(const NativeStoreQueryLifetime &) = delete;
    NativeStoreQueryLifetime(IXThreadingImpl *threading, XAsyncBlock *block, HANDLE cancel_event, HANDLE drain_event)
        : child{threading, block}, drained(drain_event)
    {
        if (cancel_event && !(registration = CreateThreadpoolWait(ChildLicenseCancellation::notify, &child, nullptr)))
        {
            registration_error = HRESULT_FROM_WIN32(GetLastError());
            threading->XAsyncCancel(block);
        }
        if (registration) SetThreadpoolWait(registration, cancel_event, nullptr);
    }
    ~NativeStoreQueryLifetime()
    {
        fence_callback();
        WaitForSingleObject(drained, INFINITE);
    }
    HRESULT wait()
    {
        HRESULT hr = child.threading->XAsyncGetStatus(child.block, TRUE);
        fence_callback();
        return hr;
    }
    HRESULT finish(HRESULT hr, const std::atomic<bool> &canceled)
    {
        WaitForSingleObject(drained, INFINITE);
        if (FAILED(registration_error)) hr = registration_error;
        return canceled ? E_ABORT : hr;
    }
};

static HRESULT query_verified_game_license( XStoreGameLicense *out, const std::atomic<bool> &canceled,
                                            HANDLE cancel_event, BOOL legacy )
{
    XStoreContextHandle store = nullptr;
    XTaskQueueHandle queue = nullptr;
    IXThreadingImpl *threading = nullptr;
    XAsyncBlock block = {};
    *out = {};
    for ( int i = 0; !legacy && i < 300 && !canceled && !GetStoreProductId(); ++i ) Sleep( 100 );
    if ( canceled ) return E_ABORT;
    if ( !GetStoreProductId() ) return E_GAME_MISSING_GAME_CONFIG;
    HRESULT hr = entitled_store_create( nullptr, &store );
    if ( FAILED( hr ) ) return hr;
    HANDLE drained = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    if ( !drained )
    {
        hr = HRESULT_FROM_WIN32( GetLastError() );
        entitled_store_close( store );
        return hr;
    }
    if ( SUCCEEDED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, (void **)&threading ) ) &&
         SUCCEEDED( hr = threading->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool,
                                                      XTaskQueueDispatchMode::ThreadPool, &queue ) ) )
    {
        block.queue = queue;
        if ( legacy ) hr = entitled_begin_legacy_license( store, &block, drained );
        else hr = entitled_begin( store, static_cast<UINT32>( XStoreProductKind::Game ), ENTITLED_MAX_PRODUCTS,
                                  &block, TRUE, TRUE, drained );
        if ( SUCCEEDED( hr ) )
        {
            NativeStoreQueryLifetime query(threading, &block, cancel_event, drained);
            hr = query.wait();
            if ( SUCCEEDED( hr ) ) hr = threading->XAsyncGetResult( &block, &entitled_game_identity, sizeof( *out ), out, nullptr );
            hr = query.finish(hr, canceled);
        }
        threading->XTaskQueueCloseHandle( queue );
    }
    CloseHandle( drained );
    if ( threading ) threading->Release();
    entitled_store_close( store );
    if ( SUCCEEDED( hr ) && !legacy && !out->isActive ) hr = E_ACCESSDENIED;
    if ( FAILED( hr ) ) *out = {};
    xodus_store_license_note( "store-winrt-game-license-result", hr );
    return hr;
}
static HRESULT query_game_license( XStoreGameLicense *out, const std::atomic<bool> &canceled, HANDLE cancel_event )
{
    return query_verified_game_license( out, canceled, cancel_event, FALSE );
}

static HRESULT query_collection_products( const ProductQuery &request, const std::atomic<bool> &canceled,
                                          HANDLE cancel_event,
                                          CollectionProductSnapshot *out )
{
    XStoreContextHandle store = nullptr;
    XTaskQueueHandle queue = nullptr;
    IXThreadingImpl *threading = nullptr;
    XAsyncBlock block = {};
    XStoreProductQueryHandle handle = nullptr;
    *out = {};
    out->mode = request.mode;
    const bool owned_only = request.mode == ProductQueryMode::Owned;
    if (!owned_only && (request.ids.empty() || request.ids.size() > store_catalog_max_ids)) return E_INVALIDARG;
    for ( int i = 0; i < 300 && !canceled && !GetStoreProductId(); ++i ) Sleep( 100 );
    if ( canceled ) return E_ABORT;
    if ( !GetStoreProductId() ) return E_GAME_MISSING_GAME_CONFIG;
    HRESULT hr = entitled_store_create( nullptr, &store );
    if ( FAILED( hr ) ) return hr;
    HANDLE drained = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    if ( !drained )
    {
        hr = HRESULT_FROM_WIN32( GetLastError() );
        entitled_store_close( store );
        return hr;
    }
    if ( SUCCEEDED( hr = QueryApiImpl( CLSID_XThreadingImpl, IID_IXThreadingImpl, (void **)&threading ) ) &&
         SUCCEEDED( hr = threading->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool,
                                                      XTaskQueueDispatchMode::ThreadPool, &queue ) ) )
    {
        block.queue = queue;
        const void *identity = &entitled_identity;
        if ( owned_only )
            hr = entitled_begin( store, request.kinds, ENTITLED_MAX_PRODUCTS, &block, FALSE, FALSE, drained, TRUE );
        else
        {
            const char *catalog_ids[store_catalog_max_ids];
            for (size_t i = 0; i < request.ids.size(); ++i) catalog_ids[i] = request.ids[i].c_str();
            identity = &catalog_identity;
            hr = catalog_begin( store, request.kinds, catalog_ids, request.ids.size(), nullptr, 0, &block,
                                identity, drained, app_catalog_fetch );
        }
        if ( SUCCEEDED( hr ) )
        {
            NativeStoreQueryLifetime query(threading, &block, cancel_event, drained);
            hr = query.wait();
            if ( SUCCEEDED( hr ) )
                hr = threading->XAsyncGetResult( &block, identity,
                                                 sizeof(handle), &handle, nullptr );
            if (SUCCEEDED(hr))
            {
                auto *page=entitled_page_acquire(handle);
                if (!page || !entitled_page_valid(page)) hr=E_ACCESSDENIED;
                if (SUCCEEDED(hr))
                {
                    try
                    {
                        out->proof_until=page->snapshot->proof_until;
                        for(UINT32 i=0;i<page->snapshot->count;++i)
                        {
                            const auto &p=page->snapshot->products[i];
                            if ((!p.isInUserCollection && owned_only) || !(request.kinds & static_cast<UINT32>(p.productKind))) continue;
                            UINT64 product_until=0;
                            for(UINT32 j=0;j<p.skusCount;++j)
                                if(p.skus[j].isInUserCollection && p.skus[j].collectionData.endDate>std::time(nullptr))
                                    product_until=std::max<UINT64>(product_until,p.skus[j].collectionData.endDate);
                            if (!product_until && owned_only) continue;
                            if (owned_only) out->proof_until = std::min(out->proof_until, product_until);
                            if(!entitled_id(p.storeId)){hr=E_UNEXPECTED;break;}
                            CollectionProductData v;
                            v.sku=p.storeId;v.offer=p.inAppOfferToken?p.inAppOfferToken:"";
                            v.title=p.title?p.title:"";v.description=p.description?p.description:"";
                            v.language=p.language?p.language:"";v.download=p.hasDigitalDownload;
                            v.owned_until = owned_only ? std::min(product_until, page->snapshot->proof_until) : product_until;
                            switch(static_cast<UINT32>(p.productKind)){
                            case 1:v.kind="Consumable";break;case 2:v.kind="Durable";break;
                            case 4:v.kind="Game";break;case 8:v.kind="Pass";break;case 16:v.kind="UnmanagedConsumable";break;
                            default:hr=E_UNEXPECTED;break;
                            }
                            if(FAILED(hr))break;
                            out->products.push_back(std::move(v));
                        }
                    }
                    catch(const std::bad_alloc &){hr=E_OUTOFMEMORY;}
                }
                if(page)entitled_page_release(page);
                if(SUCCEEDED(hr)){UINT64 xuid;hr=entitled_store_identity(store,&xuid,nullptr);}
            }
            if(handle)entitled_page_close(handle);
            hr = query.finish(hr, canceled);
        }
        threading->XTaskQueueCloseHandle( queue );
    }
    CloseHandle( drained );
    if ( threading ) threading->Release();
    entitled_store_close( store );
    if ( SUCCEEDED( hr ) && owned_only && !out->has_valid_proof() ) hr = E_ACCESSDENIED;
    if ( FAILED( hr ) ) *out = {};
    xodus_store_license_note( "store-winrt-collection-result", hr );
    return hr;
}

/* Use the same account-backed, signed-receipt enumeration as XStore. The
 * result includes both packaged and package-free durables, excludes consumables,
 * and never substitutes an empty success for an unavailable/denied query. */
static HRESULT query_addon_licenses(AddonLicenseSnapshot *out)
{
    *out = {};
    if (!GetStoreProductId()) return E_GAME_MISSING_GAME_CONFIG;
    XStoreContextHandle store = nullptr;
    XTaskQueueHandle queue = nullptr;
    XStoreProductQueryHandle handle = nullptr;
    IXThreadingImpl *threading = nullptr;
    XAsyncBlock block = {};
    HRESULT hr = entitled_store_create(nullptr, &store);
    if (FAILED(hr)) return hr;
    if (SUCCEEDED(hr = QueryApiImpl(CLSID_XThreadingImpl, IID_IXThreadingImpl, (void **)&threading)) &&
        SUCCEEDED(hr = threading->XTaskQueueCreate(XTaskQueueDispatchMode::ThreadPool,
                                                   XTaskQueueDispatchMode::ThreadPool, &queue)))
    {
        block.queue = queue;
        hr = entitled_begin(store, static_cast<UINT32>(XStoreProductKind::Durable), ENTITLED_MAX_PRODUCTS, &block);
        if (SUCCEEDED(hr)) hr = threading->XAsyncGetStatus(&block, TRUE);
        if (SUCCEEDED(hr)) hr = threading->XAsyncGetResult(&block, &entitled_identity, sizeof(handle), &handle, nullptr);
        if (SUCCEEDED(hr))
        {
            auto *page = entitled_page_acquire(handle);
            if (!page || !entitled_page_valid(page)) hr = E_ACCESSDENIED;
            if (SUCCEEDED(hr))
            {
                hr = addon_data_from_verified_snapshot(page->snapshot, out);
            }
            if (page) entitled_page_release(page);
        }
        if (handle) entitled_page_close(handle);
        threading->XTaskQueueCloseHandle(queue);
    }
    if (threading) threading->Release();
    entitled_store_close(store);
    if (FAILED(hr)) *out = {};
    xodus_store_license_note("store-winrt-addon-license-result", hr);
    return hr;
}

}
