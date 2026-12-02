/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Legacy Windows Store app licensing for packaged applications.
 * LicenseInformation uses the same signed game license as StoreContext.
 * Legacy XML receipt retrieval has no supported transport. Its asynchronous
 * operation reports that error without synthesizing a purchase receipt.
 */
namespace nexus_store_context
{
static const GUID current_app_iid = {0xd52dc065, 0xda3f, 0x4685, {0x99,0x5e,0x9b,0x48,0x2e,0xb5,0xe6,0x03}};
static const GUID license_info_iid = {0x8eb7dc30, 0xf170, 0x4ed5, {0x8e,0x21,0x15,0x16,0xda,0x3f,0xd3,0x67}};

inline constexpr GUID legacy_license_changed_iid = {0xd4a50255,0x1369,0x4c36,{0x83,0x2f,0x6f,0x2d,0x88,0xe3,0x65,0x9b}};
struct LegacyLicenseChangedHandler : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE Invoke() = 0;
};

static LicenseEvents<LegacyLicenseChangedHandler, legacy_license_changed_iid> legacy_license_events;

struct ILegacyLicenseInformation : IInspectable
{
    virtual HRESULT STDMETHODCALLTYPE get_ProductLicenses(IInspectable **) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsActive(boolean *) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsTrial(boolean *) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ExpirationDate(INT64 *) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_LicenseChanged(IUnknown *, INT64 *) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_LicenseChanged(INT64) = 0;
};

struct ILegacyCurrentApp : IInspectable
{
    virtual HRESULT STDMETHODCALLTYPE get_LicenseInformation(ILegacyLicenseInformation **) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_LinkUri(IInspectable **) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AppId(GUID *) = 0;
    virtual HRESULT STDMETHODCALLTYPE RequestAppPurchaseAsync(boolean, IInspectable **) = 0;
    virtual HRESULT STDMETHODCALLTYPE RequestProductPurchaseAsync(HSTRING, boolean, IInspectable **) = 0;
    virtual HRESULT STDMETHODCALLTYPE LoadListingInformationAsync(IInspectable **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAppReceiptAsync(IInspectable **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProductReceiptAsync(HSTRING, IInspectable **) = 0;
};

static const GUID IID_IAsyncOperation_HString = {0x3e1fe603,0xf897,0x5263,{0xb3,0x28,0x08,0x06,0x42,0x6b,0x8a,0x79}};
struct IReceiptCompleted;

struct IReceiptOperation : IInspectable
{
    virtual HRESULT STDMETHODCALLTYPE put_Completed(IReceiptCompleted *) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Completed(IReceiptCompleted **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetResults(HSTRING *) = 0;
};
struct IReceiptCompleted : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE Invoke(IReceiptOperation *, int) = 0;
};
class UnavailableReceiptOperation final : public IReceiptOperation, public IAsyncInfo_
{
    inline static std::atomic<UINT32> next_id{0};
    const UINT32 id = ++next_id;
    std::atomic<ULONG> refs{1};
    SRWLOCK lock = SRWLOCK_INIT;
    IReceiptCompleted *handler = nullptr;
    bool assigned = false, closed = false;

    HRESULT check_open()
    {
        AcquireSRWLockShared(&lock);
        HRESULT hr = closed ? RO_E_CLOSED : S_OK;
        ReleaseSRWLockShared(&lock);
        return hr;
    }
public:
    ~UnavailableReceiptOperation() { if (handler) handler->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsEqualGUID(id,IID_IAsyncInfo_)) *out = static_cast<IAsyncInfo_ *>(this);
        else if (IsEqualGUID(id,IID_IUnknown) || IsEqualGUID(id,IID_IInspectable) ||
                 IsEqualGUID(id,IID_IAsyncOperation_HString) || IsEqualGUID(id,IID_IAgileObject_))
            *out = static_cast<IReceiptOperation *>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG left = --refs;
        if (!left) delete this;
        return left;
    }
    INSPECTABLE_STUBS
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Id(UINT32 *out) override
    {
        if (!out) return E_POINTER;
        *out = id;
        return check_open();
    }
    HRESULT STDMETHODCALLTYPE get_Status(int *out) override
    {
        if (!out) return E_POINTER;
        *out = STATUS_ERROR;
        return check_open();
    }
    HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT *out) override
    {
        if (!out) return E_POINTER;
        *out = E_NOTIMPL;
        return check_open();
    }
    HRESULT STDMETHODCALLTYPE Cancel() override { return check_open(); }
    HRESULT STDMETHODCALLTYPE Close() override
    {
        AcquireSRWLockExclusive(&lock);
        IReceiptCompleted *old = handler;
        handler = nullptr;
        closed = true;
        ReleaseSRWLockExclusive(&lock);
        if (old) old->Release();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Completed(IReceiptCompleted *cb) override
    {
        HRESULT hr = S_OK;
        AcquireSRWLockExclusive(&lock);
        if (closed) hr = RO_E_CLOSED;
        else if (assigned) hr = E_ILLEGAL_DELEGATE_ASSIGNMENT_;
        else
        {
            assigned = true;
            if (cb)
            {
                cb->AddRef();
                cb->AddRef();
                AddRef();
            }
            handler = cb;
        }
        ReleaseSRWLockExclusive(&lock);
        if (SUCCEEDED(hr) && cb)
        {
            cb->Invoke(this, STATUS_ERROR);
            cb->Release();
            Release();
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE get_Completed(IReceiptCompleted **out) override
    {
        if (!out) return E_POINTER;
        AcquireSRWLockShared(&lock);
        HRESULT hr = closed ? RO_E_CLOSED : S_OK;
        *out = closed ? nullptr : handler;
        if (*out) (*out)->AddRef();
        ReleaseSRWLockShared(&lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetResults(HSTRING *out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        HRESULT hr = check_open();
        return FAILED(hr) ? hr : E_NOTIMPL;
    }
};

static HRESULT unavailable(IInspectable **out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    return E_NOTIMPL;
}

class LegacyLicenseInformation final : public ILegacyLicenseInformation
{
    std::atomic<ULONG> refs{1};
    SRWLOCK lock = SRWLOCK_INIT;
    HANDLE ready = nullptr;
    XStoreGameLicense verified{};
    HRESULT result = E_PENDING;
    ULONGLONG retry_after = 0;
    bool refreshing = false;

    static DWORD WINAPI refresh_worker(void *arg)
    {
        auto *info = static_cast<LegacyLicenseInformation *>(arg);
        XStoreGameLicense license;
        const std::atomic<bool> canceled{false};
        const HRESULT hr = query_verified_game_license(&license, canceled, nullptr, TRUE);

        AcquireSRWLockExclusive(&info->lock);
        info->verified = license;
        info->result = hr;
        info->retry_after = GetTickCount64() + 5000;
        info->refreshing = false;
        SetEvent(info->ready);
        ReleaseSRWLockExclusive(&info->lock);
        if (SUCCEEDED(hr)) legacy_license_events.notify(license);
        info->Release();
        return 0;
    }

    bool has_live_proof() const
    {
        return verified.isActive && verified.expirationDate > std::time(nullptr);
    }

    void start_refresh()
    {
        ResetEvent(ready);
        refreshing = true;
        AddRef();
        HANDLE worker = CreateThread(nullptr, 0, refresh_worker, this, 0, nullptr);
        if (worker)
        {
            CloseHandle(worker);
            return;
        }
        result = HRESULT_FROM_WIN32(GetLastError());
        retry_after = GetTickCount64() + 5000;
        refreshing = false;
        SetEvent(ready);
        Release();
    }

    HRESULT read_license(XStoreGameLicense *out)
    {
        *out = {};
        AcquireSRWLockExclusive(&lock);
        if (!has_live_proof() && !refreshing && GetTickCount64() >= retry_after)
            start_refresh();
        const bool wait = refreshing;
        ReleaseSRWLockExclusive(&lock);

        if (wait)
        {
            DWORD index;
            /* A cold read can wait briefly for account proof while the
             * transport runs on a worker. An unavailable result grants nothing. */
            const HRESULT hr = CoWaitForMultipleHandles(COWAIT_DEFAULT, 5000, 1, &ready, &index);
            if (FAILED(hr)) return hr;
        }

        AcquireSRWLockShared(&lock);
        HRESULT hr = result;
        if (has_live_proof()) *out = verified;
        else if (SUCCEEDED(hr) && verified.isActive) hr = E_ACCESSDENIED;
        ReleaseSRWLockShared(&lock);
        return hr;
    }
public:
    HRESULT initialize()
    {
        ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ready) return HRESULT_FROM_WIN32(GetLastError());
        AcquireSRWLockExclusive(&lock);
        start_refresh();
        ReleaseSRWLockExclusive(&lock);
        return S_OK;
    }
    ~LegacyLicenseInformation() { if (ready) CloseHandle(ready); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualGUID(iid, IID_IUnknown) && !IsEqualGUID(iid, IID_IInspectable) &&
            !IsEqualGUID(iid, IID_IAgileObject_) && !IsEqualGUID(iid, license_info_iid)) return E_NOINTERFACE;
        *out = static_cast<ILegacyLicenseInformation *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG left = --refs;
        if (!left) delete this;
        return left;
    }
    INSPECTABLE_STUBS
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *out) override
    {
        return make_hstring("Windows.ApplicationModel.Store.LicenseInformation", out);
    }
    HRESULT STDMETHODCALLTYPE get_ProductLicenses(IInspectable **out) override
    {
        return unavailable(out);
    }
    HRESULT STDMETHODCALLTYPE get_IsActive(boolean *out) override
    {
        XStoreGameLicense license;
        if (!out) return E_POINTER;
        *out = 0;
        HRESULT hr = read_license(&license);
        return FAILED(hr) ? hr : AppLicense(license).get_IsActive(out);
    }
    HRESULT STDMETHODCALLTYPE get_IsTrial(boolean *out) override
    {
        XStoreGameLicense license;
        if (!out) return E_POINTER;
        *out = 0;
        HRESULT hr = read_license(&license);
        return FAILED(hr) ? hr : AppLicense(license).get_IsTrial(out);
    }
    HRESULT STDMETHODCALLTYPE get_ExpirationDate(INT64 *out) override
    {
        XStoreGameLicense license;
        if (!out) return E_POINTER;
        *out = 0;
        HRESULT hr = read_license(&license);
        return FAILED(hr) ? hr : AppLicense(license).get_ExpirationDate(out);
    }
    HRESULT STDMETHODCALLTYPE add_LicenseChanged(IUnknown *handler, INT64 *out) override
    {
        return legacy_license_events.add(handler, out);
    }
    HRESULT STDMETHODCALLTYPE remove_LicenseChanged(INT64 token) override
    {
        return legacy_license_events.remove(token);
    }
};

class LegacyCurrentApp final : public IActivationFactory_, public ILegacyCurrentApp
{
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IInspectable) ||
            IsEqualGUID(iid, IID_IAgileObject_) || IsEqualGUID(iid, IID_IActivationFactory_))
            *out = static_cast<IActivationFactory_ *>(this);
        else if (IsEqualGUID(iid, current_app_iid))
            *out = static_cast<ILegacyCurrentApp *>(this);
        else return E_NOINTERFACE;
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    INSPECTABLE_STUBS
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *out) override
    {
        return make_hstring("Windows.ApplicationModel.Store.CurrentApp", out);
    }
    HRESULT STDMETHODCALLTYPE ActivateInstance(IInspectable **out) override
    {
        return unavailable(out);
    }
    HRESULT STDMETHODCALLTYPE get_LicenseInformation(ILegacyLicenseInformation **out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        auto *license = new (std::nothrow) LegacyLicenseInformation;
        if (!license) return E_OUTOFMEMORY;
        HRESULT hr = license->initialize();
        if (FAILED(hr)) license->Release();
        else *out = license;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE get_LinkUri(IInspectable **out) override { return unavailable(out); }
    HRESULT STDMETHODCALLTYPE get_AppId(GUID *out) override
    {
        if (!out) return E_POINTER;
        *out = {};
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE RequestAppPurchaseAsync(boolean, IInspectable **out) override
    {
        return unavailable(out);
    }
    HRESULT STDMETHODCALLTYPE RequestProductPurchaseAsync(HSTRING, boolean, IInspectable **out) override
    {
        return unavailable(out);
    }
    HRESULT STDMETHODCALLTYPE LoadListingInformationAsync(IInspectable **out) override
    {
        return unavailable(out);
    }
    HRESULT STDMETHODCALLTYPE GetAppReceiptAsync(IInspectable **out) override
    {
        if (!out) return E_POINTER;
        *out = static_cast<IReceiptOperation *>(new (std::nothrow) UnavailableReceiptOperation);
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE GetProductReceiptAsync(HSTRING, IInspectable **out) override
    {
        return GetAppReceiptAsync(out);
    }
};
}

HRESULT nexus_store_get_all_activation_factories(HSTRING name, void **out)
{
    static nexus_store_context::LegacyCurrentApp legacy_factory;

    if (!out) return E_POINTER;
    if (!store_runtime_class_matches(name, L"Windows.ApplicationModel.Store.CurrentApp"))
        return nexus_store_get_activation_factory(name, out);
    *out = static_cast<nexus_store_context::IActivationFactory_ *>(&legacy_factory);
    return S_OK;
}
