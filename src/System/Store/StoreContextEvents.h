/* SPDX-License-Identifier: LGPL-2.1-or-later
 * WinRT notifications for changes observed in successful, proof-backed current
 * title license refreshes. Registration does not grant or fabricate a license;
 * this is not a background Store purchase/revocation feed.
 */
inline constexpr GUID offline_handler_iid = {0xd5a00ac7,0x082d,0x547c,{0xa0,0x4b,0x25,0x40,0xc1,0xcd,0xe9,0x7a}};
struct OfflineLicenseHandler : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE Invoke(IStoreContext_ *, IInspectable *) = 0;
};
template<typename Handler, const GUID &HandlerId>
class LicenseEvents
{
    struct Registration { INT64 token; IAgileReference *handler; };
    SRWLOCK lock = SRWLOCK_INIT;
    std::vector<Registration> registrations;
    INT64 next_token = 0;
    bool seen = false;
    XStoreGameLicense previous = {};
public:
    ~LicenseEvents()
    {
        for (const auto &entry : registrations) entry.handler->Release();
    }
    HRESULT add(IUnknown *handler, INT64 *token)
    {
        if (!token) return E_POINTER;
        *token = 0;
        if (!handler) return E_POINTER;
        IAgileReference *reference = nullptr;
        using GetAgileReference = HRESULT (WINAPI *)(DWORD, REFIID, IUnknown *, IAgileReference **);
        const auto get_reference = reinterpret_cast<GetAgileReference>(
            GetProcAddress(GetModuleHandleW(L"combase.dll"), "RoGetAgileReference"));
        if (!get_reference) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        HRESULT hr = get_reference(0, HandlerId, handler, &reference);
        if (FAILED(hr)) return hr;
        AcquireSRWLockExclusive(&lock);
        if (next_token == INT64_MAX)
        {
            ReleaseSRWLockExclusive(&lock);
            reference->Release();
            return E_OUTOFMEMORY;
        }
        const INT64 value = next_token + 1;
        try { registrations.push_back({value, reference}); }
        catch (const std::bad_alloc &)
        {
            ReleaseSRWLockExclusive(&lock);
            reference->Release();
            return E_OUTOFMEMORY;
        }
        *token = next_token = value;
        ReleaseSRWLockExclusive(&lock);
        return S_OK;
    }
    HRESULT remove(INT64 token)
    {
        IAgileReference *reference = nullptr;
        AcquireSRWLockExclusive(&lock);
        for (auto it = registrations.begin(); it != registrations.end(); ++it)
        {
            if (it->token != token) continue;
            reference = it->handler;
            registrations.erase(it);
            break;
        }
        ReleaseSRWLockExclusive(&lock);
        if (reference) reference->Release();
        return S_OK;
    }
    template<typename... Args>
    void notify(const XStoreGameLicense &license, Args... args)
    {
        std::vector<IAgileReference *> snapshot;
        AcquireSRWLockExclusive(&lock);
        // Receipt proof-window renewal changes the projected expiry without
        // changing ownership. Do not emit a refresh -> event -> refresh loop.
        const bool changed = seen &&
            (strcmp(previous.skuStoreId, license.skuStoreId) || previous.isActive != license.isActive ||
             previous.isTrial != license.isTrial || previous.isDiscLicense != license.isDiscLicense ||
             previous.isTrialOwnedByThisUser != license.isTrialOwnedByThisUser ||
             strcmp(previous.trialUniqueId, license.trialUniqueId));
        if (changed)
        {
            try { snapshot.reserve(registrations.size()); }
            catch (const std::bad_alloc &) { ReleaseSRWLockExclusive(&lock); return; }
            for (const auto &entry : registrations)
            {
                entry.handler->AddRef();
                snapshot.push_back(entry.handler);
            }
        }
        previous = license;
        seen = true;
        ReleaseSRWLockExclusive(&lock);
        if (snapshot.empty()) return;
        const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (auto reference : snapshot)
        {
            Handler *handler = nullptr;
            if ((SUCCEEDED(apartment) || apartment == RPC_E_CHANGED_MODE) &&
                SUCCEEDED(reference->Resolve(HandlerId, reinterpret_cast<void **>(&handler))))
            {
                handler->Invoke(args...);
                handler->Release();
            }
            reference->Release();
        }
        if (SUCCEEDED(apartment)) CoUninitialize();
    }
};
