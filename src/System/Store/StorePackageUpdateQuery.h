// SPDX-License-Identifier: LGPL-2.1-or-later
// Production UWP/GDK update transport, separate from receipt projection fixtures.
namespace nexus_store_context
{
static HRESULT query_package_updates(const std::atomic<bool> &canceled)
{
    if(canceled)return E_ABORT;
    // UWP has no MicrosoftGame.config or GDK package layout. Obtain the
    // installed version from the process package identity and keep its Store
    // lookup hint subject to the host's installation/entitlement validation.
    if (const char *product = legacy_store_product_id())
    {
        UINT32 size = 0;
        LONG error = GetCurrentPackageId(&size, nullptr);
        if (error != ERROR_INSUFFICIENT_BUFFER || size > 65536) return E_UNEXPECTED;
        std::vector<BYTE> identity(size);
        error = GetCurrentPackageId(&size, identity.data());
        if (error) return HRESULT_FROM_WIN32(error);
        const auto *package = reinterpret_cast<const PACKAGE_ID *>(identity.data());
        char request[256], *response = nullptr;
        UINT16 response_size = 0;
        snprintf(request, sizeof(request),
                 "<Request><ProductId>%s</ProductId><InstalledVersion>%u.%u.%u.%u</InstalledVersion></Request>",
                 product, package->version.Major, package->version.Minor,
                 package->version.Build, package->version.Revision);
        constexpr DWORD timeout_ms = 255000;
        HRESULT hr = xodus_store_package_updates_xml(request, strlen(request), &response, &response_size, timeout_ms);
        if (SUCCEEDED(hr)) hr = response && response_size ? store_updates_response(response, response_size) : E_FAIL;
        free(response);
        if(canceled)hr=E_ABORT;
        xodus_store_license_note("store-winrt-package-updates-result", hr);
        return hr;
    }
    XStoreContextHandle store=nullptr;
    XTaskQueueHandle queue=nullptr;
    IXStoreImpl *api=nullptr;
    IXThreadingImpl *threading=nullptr;
    XAsyncBlock block={};
    HRESULT hr=entitled_store_create(nullptr,&store);
    if(FAILED(hr))return hr;
    if(SUCCEEDED(hr=QueryApiImpl(CLSID_XStoreImpl,IID_IXStoreImpl,(void **)&api)) &&
       SUCCEEDED(hr=QueryApiImpl(CLSID_XThreadingImpl,IID_IXThreadingImpl,(void **)&threading)) &&
       SUCCEEDED(hr=threading->XTaskQueueCreate(XTaskQueueDispatchMode::ThreadPool,XTaskQueueDispatchMode::ThreadPool,&queue)))
    {
        block.queue=queue;
        hr=api->XStoreQueryGameAndDlcPackageUpdatesAsync(store,&block);
        if(SUCCEEDED(hr))hr=threading->XAsyncGetStatus(&block,TRUE);
        if(SUCCEEDED(hr)){
            UINT32 count=0;hr=api->XStoreQueryGameAndDlcPackageUpdatesResultCount(&block,&count);
            if(SUCCEEDED(hr))hr=count?E_NOTIMPL:api->XStoreQueryGameAndDlcPackageUpdatesResult(&block,0,nullptr);
        }
        // The GDK update worker does not expose a cancellation fence. Keep its
        // block alive until it finishes, then honor the WinRT cancellation.
        if(canceled)hr=E_ABORT;
        threading->XTaskQueueCloseHandle(queue);
    }
    if(threading)threading->Release();
    if(api)api->Release();
    entitled_store_close(store);
    return hr;
}

}
