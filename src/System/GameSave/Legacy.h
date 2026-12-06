/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Legacy UWP projection seam. No global GDK configuration is installed and no
 * title credential, entitlement, cloud listing or local-success fallback is
 * synthesized. Included after the connected-storage implementation. */
#include "../../../include/nexus/legacy-gamesave.h"
#include "../../../include/nexus/auth-session.h"
#include "../User/PrivateAuth.h"
#include "../User/SessionWire.h"
#include "../../Runtime/LegacyServiceConfig.h"
#include <appmodel.h>
#include <memory>
#include <vector>
#include <map>
#include <mutex>

static HRESULT legacy_save_context(const char *scid, std::string &family, UINT32 &title)
{
    UINT32 length=0;
    LONG error;
    if(!scid || strlen(scid)!=36) return E_INVALIDARG;
    for(unsigned i=0;i<36;++i)
        if((i==8 || i==13 || i==18 || i==23) ? scid[i]!='-' : !isxdigit(static_cast<unsigned char>(scid[i])))
            return E_INVALIDARG;
    error=GetCurrentPackageFamilyName(&length,nullptr);
    if(error!=ERROR_INSUFFICIENT_BUFFER || !length || length>257) return HRESULT_FROM_WIN32(error ? error : ERROR_INVALID_DATA);
    std::vector<WCHAR> name(length);
    if((error=GetCurrentPackageFamilyName(&length,name.data()))) return HRESULT_FROM_WIN32(error);
    const auto count=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,name.data(),-1,nullptr,0,nullptr,nullptr);
    if(count<2 || count>257) return E_INVALIDARG;
    family.resize(count);
    if(!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,name.data(),-1,family.data(),count,nullptr,nullptr)) return E_INVALIDARG;
    family.resize(count-1);
    length=0; error=GetCurrentPackagePath(&length,nullptr);
    if(error!=ERROR_INSUFFICIENT_BUFFER || !length || length>32768) return HRESULT_FROM_WIN32(error ? error : ERROR_INVALID_DATA);
    std::vector<WCHAR> root(length);
    if((error=GetCurrentPackagePath(&length,root.data()))) return HRESULT_FROM_WIN32(error);
    std::wstring path=root.data(); path+=L"\\xboxservices.config";
    HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    std::unique_ptr<void,decltype(&CloseHandle)> owned(file,CloseHandle);
    LARGE_INTEGER size;
    if(GetFileType(file)!=FILE_TYPE_DISK || !GetFileSizeEx(file,&size) || size.QuadPart<=0 || size.QuadPart>65536) return E_INVALIDARG;
    std::vector<char> bytes(static_cast<size_t>(size.QuadPart));
    DWORD offset=0,got;
    while(offset<bytes.size())
    {
        if(!ReadFile(file,bytes.data()+offset,bytes.size()-offset,&got,nullptr) || !got) return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
        offset+=got;
    }
    IJsonObject *object=nullptr;
    const auto json_bytes=nexus::LegacyServiceConfigJson({bytes.data(),bytes.size()});
    auto hr=parse_json(json_bytes.data(),json_bytes.size(),&object);
    if(FAILED(hr)) return hr;
    auto release=[](IJsonObject *value){value->Release();};
    std::unique_ptr<IJsonObject,decltype(release)> json(object,release);
    IJsonValue *clientValue=nullptr;
    hr=get_json_value(object,L"ClientId",&clientValue);
    if(hr!=WEB_E_JSON_VALUE_NOT_FOUND)
    {
        if(FAILED(hr)) return hr;
        HSTRING client=nullptr;
        hr=clientValue->GetString(&client); clientValue->Release();
        if(FAILED(hr)) return hr;
        const bool empty=WindowsIsStringEmpty(client); WindowsDeleteString(client);
        if(!empty) return E_NOTIMPL;
    }
    IJsonValue *title_value=nullptr;
    if(FAILED(hr=get_json_value(object,L"TitleId",&title_value))) return hr;
    hr=nexus::ParseLegacyTitleId(title_value,title);
    title_value->Release();
    if(FAILED(hr)) return hr;
    HSTRING configured=nullptr;
    hr=get_json_string(object,L"PrimaryServiceConfigId",&configured);
    if(FAILED(hr)) return hr;
    auto configuredA=hstring_to_utf8(configured); WindowsDeleteString(configured);
    if(!configuredA) return E_OUTOFMEMORY;
    const bool same=!_stricmp(configuredA,scid); free(configuredA);
    if(!same) return E_ACCESSDENIED;
    return S_OK;
}

static void release_legacy_save_user(XUser *user) { if (user) user->Release(); }
using legacy_save_user = std::unique_ptr<XUser, decltype(&release_legacy_save_user)>;

struct legacy_save_user_cache
{
    std::mutex mutex;
    legacy_save_user idle{nullptr, release_legacy_save_user};
};

static legacy_save_user_cache &get_legacy_save_user_cache()
{
    static legacy_save_user_cache cache;
    return cache;
}

static bool legacy_save_credentials_fresh(const XUser &user)
{
    constexpr UINT64 minimum_remaining_filetime = 600000000; /* One minute. */
    return user.credentialExpiry > user.transport.SessionTime() + minimum_remaining_filetime;
}

static HRESULT legacy_save_authorization(XUser &user, const char *audience, bool refresh, char **out)
{
    *out = nullptr;
    WCHAR *wide = nullptr;
    auto audienceW = utf8_to_wide(audience);
    if (!audienceW) return E_OUTOFMEMORY;
    auto hr = user.GetAuthorization(audienceW, &wide, refresh);
    free(audienceW);
    if (SUCCEEDED(hr))
    {
        const auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, nullptr, 0, nullptr, nullptr);
        if (!size) hr = HRESULT_FROM_WIN32(GetLastError());
        else if (!(*out = static_cast<char *>(calloc(size, 1)))) hr = E_OUTOFMEMORY;
        else if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, *out, size, nullptr, nullptr))
        {
            hr = HRESULT_FROM_WIN32(GetLastError());
            SecureZeroMemory(*out, size);
            free(*out);
            *out = nullptr;
        }
    }
    if (wide) { SecureZeroMemory(wide, wcslen(wide) * sizeof(WCHAR)); free(wide); }
    return hr;
}

static legacy_save_user open_legacy_save_user(UserTransport &, const nexus::auth::TicketRequest &,
    HRESULT &, std::string_view expected_account = {});

class LegacySaveTransport final : public SaveTransport
{
    DefaultSaveTransport defaults;
    std::mutex session_lock;
    legacy_save_user user{nullptr, release_legacy_save_user};
    bool authorization_rejected = false;

    // Select and retain the session under session_lock so each request keeps
    // the proof key that was used to obtain its token.
    HRESULT ensure_session(XUserHandle original, bool need_credentials) try
    {
        auto &active = user ? *user : *original;
        auto hr = active.ValidateBinding();
        const bool fresh = legacy_save_credentials_fresh(active);
        if (SUCCEEDED(hr) && (!need_credentials || fresh)) return S_OK;
        if (hr != nexus::auth::wire::Expired && (fresh || (FAILED(hr) && hr != E_ACCESSDENIED))) return hr;
        if (active.tickets.accountId.empty()) return E_ACCESSDENIED;
        auto replacement = open_legacy_save_user(active.transport, active.ticketRequest, hr, active.tickets.accountId);
        if (!replacement) return hr;
        if (replacement->xuid != active.xuid) return E_ACCESSDENIED;
        user = std::move(replacement);
        authorization_rejected = false;
        return S_OK;
    }
    catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }

    HRESULT authorization_locked(XUserHandle original, const char *audience, char **out)
    {
        *out = nullptr;
        auto hr = ensure_session(original, true);
        if (FAILED(hr)) return hr;
        hr = legacy_save_authorization(user ? *user : *original, audience, authorization_rejected, out);
        if (SUCCEEDED(hr)) authorization_rejected = false;
        return hr;
    }

public:
    explicit LegacySaveTransport(legacy_save_user session = {nullptr, release_legacy_save_user})
        : user(std::move(session)) {}

    bool SupportsDeferredDeletes() const override { return true; }

    ~LegacySaveTransport() override
    {
        if (!user || authorization_rejected) return;
        /* The provider has joined its worker and released its user handle. */
        auto &cache = get_legacy_save_user_cache();
        std::lock_guard lock(cache.mutex);
        cache.idle.swap(user);
    }

    HRESULT DirectRequest(const WCHAR *method,const WCHAR *url,const WCHAR *headers,const void *body,
                          DWORD size,DWORD *status,BYTE **out,SIZE_T *count) override
    {return defaults.DirectRequest(method,url,headers,body,size,status,out,count);}
    void CloseUser(XUserHandle user) override {defaults.CloseUser(user);}
    bool CanResolveConflicts() const override {return defaults.CanResolveConflicts();}
    SaveConflictChoice ResolveConflict(const WCHAR *details) override {return defaults.ResolveConflict(details);}

    HRESULT ValidateAccount(XUserHandle original) override
    {
        std::lock_guard lock(session_lock);
        return ensure_session(original, false);
    }

    HRESULT Authorization(XUserHandle original,const char *audience,char **out) override
    {
        if (!out) return E_POINTER;
        std::lock_guard lock(session_lock);
        auto hr = authorization_locked(original, audience, out);
        if (SUCCEEDED(hr)) hr = (user ? *user : *original).ValidateBinding();
        if (FAILED(hr) && *out) { SecureZeroMemory(*out, strlen(*out)); free(*out); *out = nullptr; }
        return hr;
    }

    HRESULT SignedRequest(XUserHandle original,const char *method,const char *url,const char *,
                          const char *headers,const void *body,DWORD bodySize,DWORD *status,BYTE **out,SIZE_T *size) override
    {
        *out = nullptr; *size = 0; *status = 0;
        char *authorization = nullptr;
        legacy_save_user active{nullptr, release_legacy_save_user};
        HRESULT hr;
        {
            std::lock_guard lock(session_lock);
            hr = authorization_locked(original, "http://xboxlive.com", &authorization);
            if (FAILED(hr)) return hr;
            active.reset(user ? user.get() : original);
            active->AddRef();
        }
        hr = auth_signed_request(active.get(), method, url, authorization, headers, body, bodySize, status, out, size);
        SecureZeroMemory(authorization, strlen(authorization));
        free(authorization);
        if (*status == 401)
        {
            std::lock_guard lock(session_lock);
            if (active.get() == (user ? user.get() : original)) authorization_rejected = true;
        }
        if (SUCCEEDED(hr)) hr = active->ValidateBinding();
        if (FAILED(hr) && *out) { SecureZeroMemory(*out, *size); free(*out); *out = nullptr; *size = 0; }
        return hr;
    }
};

static HRESULT legacy_save_check(XGameSaveProvider *provider)
{
    if(!provider || !provider->owns_transport || !provider->user || !*provider->package_family ||
       !provider->user->selectedAccount || !provider->user->ticketRequest.userOnly || !provider->user->xuid) return E_INVALIDARG;
    const HRESULT hr=provider->user->ValidateBinding();
    if(FAILED(hr)) SaveStatus("nexus-uwp-saves: account hr=%08lx\n",hr);
    return hr;
}
struct legacy_save_snapshot
{
    std::map<std::string,std::string> states;
    HRESULT error=S_OK;
};
static BOOL legacy_snapshot_visit(XGameSaveProvider *provider,const char *name,void *arg)
{
    auto snapshot=static_cast<legacy_save_snapshot*>(arg);
    container_state state{};
    auto hr=load_state(provider,name,&state);
    if(SUCCEEDED(hr))
    {
        try
        {
            std::string value=std::to_string(state.time)+";"+std::to_string(state.revision)+";";
            auto append=[&](const char *text){value+=std::to_string(strlen(text))+":"+text;};
            append(state.incarnation);append(state.remote);append(state.display ? state.display : "");
            for(UINT32 i=0;i<state.count;++i)
            {
                append(state.blobs[i].name);value+=std::to_string(state.blobs[i].size)+";";append(state.blobs[i].atom);
            }
            snapshot->states.emplace(name,std::move(value));
        }
        catch(const std::bad_alloc &) {hr=E_OUTOFMEMORY;}
        catch(...) {hr=E_FAIL;}
    }
    free_state(&state);snapshot->error=hr;return SUCCEEDED(hr);
}
static HRESULT legacy_snapshot_take(XGameSaveProvider *provider,void *arg)
{
    auto snapshot=static_cast<legacy_save_snapshot*>(arg);
    save_cs_lock local(&provider->cs);save_root_lock root(provider);
    if(FAILED(root.status)) return root.status;
    auto hr=enumerate_local(provider,legacy_snapshot_visit,snapshot);
    return FAILED(hr) ? hr : snapshot->error;
}
static HRESULT legacy_snapshot_changes(XGameSaveProvider *provider,const legacy_save_snapshot &before)
{
    legacy_save_snapshot after;
    auto hr=legacy_snapshot_take(provider,&after);if(FAILED(hr)) return hr;
    std::vector<std::string> names;
    for(const auto &[name,state] : before.states)
    {
        const auto at=after.states.find(name);
        if(at==after.states.end() || at->second!=state) names.push_back(name);
    }
    for(const auto &[name,state] : after.states)
        if(before.states.find(name)==before.states.end()) names.push_back(name);
    if(names.empty()) return S_OK;
    provider->legacy_changed=static_cast<char**>(calloc(names.size(),sizeof(char*)));
    if(!provider->legacy_changed) return E_OUTOFMEMORY;
    for(const auto &name : names)
    {
        auto copy=strdup(name.c_str());if(!copy) return E_OUTOFMEMORY;
        provider->legacy_changed[provider->legacy_changed_count++]=copy;
    }
    return S_OK;
}

static legacy_save_user open_legacy_save_user(UserTransport &transport, const nexus::auth::TicketRequest &context,
    HRESULT &hr, std::string_view expected_account)
{
    nexus::auth::TicketRequest request{context.provider, "", context.package, "", 0, context.title};
    request.userOnly = true;
    request.correlation = GetTickCount64();
    const std::atomic<bool> cancel{false};
    nexus::auth::Binding binding;
    hr = transport.ResolveSession(request, binding, cancel);
    if (FAILED(hr)) return {nullptr, release_legacy_save_user};
    if (binding.account.size() != 64 || binding.accountId.empty() || !binding.generation ||
        binding.expires <= transport.SessionTime())
        hr = E_UNEXPECTED;
    else if (!expected_account.empty() && binding.accountId != expected_account)
        hr = E_ACCESSDENIED;
    if (FAILED(hr)) return {nullptr, release_legacy_save_user};

    legacy_save_user user(new XUser(transport), release_legacy_save_user);
    user->AddRef();
    user->selectedAccount = true;
    request.account = binding.account;
    request.generation = binding.generation;
    user->ticketRequest = std::move(request);
    nexus::GameConfiguration config;
    config.packageFamilyName = context.package;
    user->SetConfiguration(config);
    if (FAILED(hr = user->Initialize(XUserAddOptions::AddDefaultUserSilently))) return {nullptr, release_legacy_save_user};
    hr = RestoreUserOnlySession(*user, binding.accountId);
    if (hr == S_FALSE) hr = user->InitializeNetwork(XUserAddOptions::AddDefaultUserSilently);
    user->initResult = hr;
    user->initDone = 1;
    if (FAILED(hr)) return {nullptr, release_legacy_save_user};
    if (user->tickets.accountId != binding.accountId || !legacy_save_credentials_fresh(*user))
    {
        hr = E_ACCESSDENIED;
        return {nullptr, release_legacy_save_user};
    }

    char *authorization = nullptr;
    hr = legacy_save_authorization(*user, "http://xboxlive.com", false, &authorization);
    if (authorization) { SecureZeroMemory(authorization, strlen(authorization)); free(authorization); }
    if (SUCCEEDED(hr)) hr = user->ValidateBinding();
    if (FAILED(hr) || !user->xuid)
    {
        if (SUCCEEDED(hr)) hr = E_ACCESSDENIED;
        return {nullptr, release_legacy_save_user};
    }
    return user;
}

static legacy_save_user get_legacy_save_user(const nexus::auth::TicketRequest &context, HRESULT &hr)
{
    /* Check out the idle session exclusively. Validate outside the cache lock. */
    legacy_save_user user(nullptr, release_legacy_save_user);
    {
        auto &cache = get_legacy_save_user_cache();
        std::lock_guard lock(cache.mutex);
        const auto &idle = cache.idle;
        if (idle && idle->ticketRequest.provider == context.provider && idle->ticketRequest.package == context.package &&
            idle->ticketRequest.title == context.title)
            user = std::move(cache.idle);
    }
    if (user && legacy_save_credentials_fresh(*user) && SUCCEEDED(user->ValidateBinding()))
    {
        hr = S_OK;
        return user;
    }
    return open_legacy_save_user(GetUserTransport(), context, hr);
}

static int32_t legacy_save_open_impl(const char *scid,void **out)
{
    if(!out) return E_POINTER;
    *out=nullptr;
    try
    {
        std::string family; UINT32 title=0;
        auto hr=legacy_save_context(scid,family,title);
        if(FAILED(hr)) return hr;
        nexus::auth::TicketRequest context{"https://xsts.auth.xboxlive.com", "", family, "", 0, title};
        auto user = get_legacy_save_user(context, hr);
        if (!user) return hr;
        auto *session = user.get();
        auto transport = std::make_unique<LegacySaveTransport>(std::move(user));
        XGameSaveProviderHandle provider=nullptr;
        legacy_save_snapshot before;
        hr=initialize_provider(session,scid,&provider,family.c_str(),transport.get(),legacy_snapshot_take,&before);
        if(FAILED(hr)) return hr;
        std::unique_ptr<XGameSaveProvider,decltype(&close_provider)> ownedProvider(provider,close_provider);
        provider->owns_transport=TRUE; transport.release();
        if(FAILED(hr=legacy_snapshot_changes(provider,before))) return hr;
        if(FAILED(hr=legacy_save_check(provider))) return hr;
        *out=ownedProvider.release(); return S_OK;
    }
    catch(const std::bad_alloc &) {return E_OUTOFMEMORY;}
    catch(...) {return E_FAIL;}
}
static int32_t NEXUS_SAVE_CALL legacy_save_open(const char *scid,void **out)
{
    const HRESULT hr=legacy_save_open_impl(scid,out);
    if(FAILED(hr)) SaveStatus("nexus-uwp-saves: initialize hr=%08lx\n",hr);
    return hr;
}
static void NEXUS_SAVE_CALL legacy_save_close(void *handle) {close_provider(static_cast<XGameSaveProvider*>(handle));}
static int32_t NEXUS_SAVE_CALL legacy_save_quota(void *handle,int64_t *out)
{
    if(!out) return E_POINTER; *out=0;
    auto provider=static_cast<XGameSaveProvider*>(handle); auto hr=legacy_save_check(provider);
    if(SUCCEEDED(hr)) hr=GetGameSaveInterface()->XGameSaveGetRemainingQuota(provider,out);
    if(SUCCEEDED(hr)) hr=legacy_save_check(provider);
    if(FAILED(hr)) *out=0;
    return hr;
}
struct legacy_container_visit {NexusSaveContainerVisitor callback;void *context;};
static BOOLEAN WINAPI legacy_visit_container(const XGameSaveContainerInfo *info,void *arg)
{
    auto visit=static_cast<legacy_container_visit*>(arg);
    return !!visit->callback(info->name,info->displayName,info->totalSize,info->lastModifiedTime,info->needsSync,visit->context);
}
static int32_t NEXUS_SAVE_CALL legacy_save_containers(void *handle,const char *prefix,NexusSaveContainerVisitor visitor,void *context)
{
    if(!visitor) return E_INVALIDARG;
    auto provider=static_cast<XGameSaveProvider*>(handle); auto hr=legacy_save_check(provider);
    legacy_container_visit visit{visitor,context};
    if(SUCCEEDED(hr)) hr=GetGameSaveInterface()->XGameSaveEnumerateContainerInfoByName(provider,prefix,&visit,legacy_visit_container);
    return SUCCEEDED(hr) ? legacy_save_check(provider) : hr;
}
static int32_t NEXUS_SAVE_CALL legacy_save_delete_container(void *handle,const char *name)
{
    auto provider=static_cast<XGameSaveProvider*>(handle); auto hr=legacy_save_check(provider);
    if(SUCCEEDED(hr)) hr=nexus::DeferGameSaveContainerDelete(provider,name);
    return SUCCEEDED(hr) ? legacy_save_check(provider) : hr;
}
static int32_t NEXUS_SAVE_CALL legacy_save_container(void *handle,const char *name,void **out)
{
    if(!out) return E_POINTER; *out=nullptr;
    auto provider=static_cast<XGameSaveProvider*>(handle); auto hr=legacy_save_check(provider);
    XGameSaveContainerHandle container=nullptr;
    if(SUCCEEDED(hr)) hr=GetGameSaveInterface()->XGameSaveCreateContainer(provider,name,&container);
    if(SUCCEEDED(hr)) hr=legacy_save_check(provider);
    if(FAILED(hr)) {if(container) GetGameSaveInterface()->XGameSaveCloseContainer(container);return hr;}
    *out=container; return S_OK;
}
static void NEXUS_SAVE_CALL legacy_save_close_container(void *handle)
{GetGameSaveInterface()->XGameSaveCloseContainer(static_cast<XGameSaveContainer*>(handle));}
struct legacy_blob_visit {NexusSaveBlobVisitor callback;void *context;};
static BOOLEAN WINAPI legacy_visit_blob(const XGameSaveBlobInfo *info,void *arg)
{auto visit=static_cast<legacy_blob_visit*>(arg);return !!visit->callback(info->name,info->size,visit->context);}
static int32_t NEXUS_SAVE_CALL legacy_save_blobs(void *handle,const char *prefix,NexusSaveBlobVisitor visitor,void *context)
{
    auto container=static_cast<XGameSaveContainer*>(handle);
    if(!container || !visitor) return E_INVALIDARG;
    auto hr=legacy_save_check(container->provider); legacy_blob_visit visit{visitor,context};
    if(SUCCEEDED(hr)) hr=GetGameSaveInterface()->XGameSaveEnumerateBlobInfoByName(container,prefix,&visit,legacy_visit_blob);
    return SUCCEEDED(hr) ? legacy_save_check(container->provider) : hr;
}
static int32_t NEXUS_SAVE_CALL legacy_save_read(void *handle,const char *name,void **out,uint32_t *size)
{
    if(!out || !size) return E_POINTER; *out=nullptr; *size=0;
    auto container=static_cast<XGameSaveContainer*>(handle);
    if(!container || !name) return E_INVALIDARG;
    auto hr=legacy_save_check(container->provider); if(FAILED(hr)) return hr;
    auto request=create_read_request(container,&name,1); if(!request) return E_OUTOFMEMORY;
    hr=prepare_read(request);
    if(SUCCEEDED(hr) && request->preparedCount!=1) hr=E_UNEXPECTED;
    if(SUCCEEDED(hr))
    {
        auto blob=reinterpret_cast<XGameSaveBlob*>(request->prepared);
        *size=blob->info.size;
        if(!(*out=malloc(std::max<UINT32>(1,*size)))) hr=E_OUTOFMEMORY;
        else memcpy(*out,request->prepared+reinterpret_cast<ULONG_PTR>(blob->data),*size);
    }
    free_read_request(request);
    if(SUCCEEDED(hr)) hr=legacy_save_check(container->provider);
    if(FAILED(hr)) {if(*out) {SecureZeroMemory(*out,*size);free(*out);} *out=nullptr;*size=0;}
    return hr;
}
static int32_t NEXUS_SAVE_CALL legacy_save_update(void *handle,const char *display,void **out)
{
    if(!out) return E_POINTER; *out=nullptr;
    auto container=static_cast<XGameSaveContainer*>(handle); if(!container) return E_INVALIDARG;
    auto hr=legacy_save_check(container->provider); if(FAILED(hr)) return hr;
    XGameSaveUpdateHandle update=nullptr;
    if(SUCCEEDED(hr=GetGameSaveInterface()->XGameSaveCreateUpdate(container,display,&update))) *out=update;
    return hr;
}
static int32_t NEXUS_SAVE_CALL legacy_save_write(void *handle,const char *name,const void *bytes,uint32_t size)
{
    auto update=static_cast<XGameSaveUpdate*>(handle); if(!update || (size && !bytes)) return E_INVALIDARG;
    auto hr=legacy_save_check(update->container->provider);
    return FAILED(hr) ? hr : GetGameSaveInterface()->XGameSaveSubmitBlobWrite(update,name,const_cast<BYTE*>(static_cast<const BYTE*>(bytes)),size);
}
static int32_t NEXUS_SAVE_CALL legacy_save_remove(void *handle,const char *name)
{
    auto update=static_cast<XGameSaveUpdate*>(handle); if(!update) return E_INVALIDARG;
    auto hr=legacy_save_check(update->container->provider);
    return FAILED(hr) ? hr : GetGameSaveInterface()->XGameSaveSubmitBlobDelete(update,name);
}
static int32_t NEXUS_SAVE_CALL legacy_save_submit(void *handle)
{
    auto update=static_cast<XGameSaveUpdate*>(handle); if(!update) return E_INVALIDARG;
    auto provider=update->container->provider;
    auto hr=legacy_save_check(provider); if(FAILED(hr)) return hr;
    // Completion acknowledges the durable local transaction. The shared upload
    // worker owns its snapshot and clears dirty state only after real cloud
    // acknowledgment; failures remain durable for close/relaunch retry.
    hr=submit_update(update);
    return SUCCEEDED(hr) ? legacy_save_check(provider) : hr;
}
static void NEXUS_SAVE_CALL legacy_save_close_update(void *handle)
{GetGameSaveInterface()->XGameSaveCloseUpdate(static_cast<XGameSaveUpdate*>(handle));}
static void NEXUS_SAVE_CALL legacy_save_free(void *buffer) {free(buffer);}
static int32_t NEXUS_SAVE_CALL legacy_save_changed(void *handle,NexusSaveStringVisitor visitor,void *context)
{
    if(!visitor) return E_INVALIDARG;
    auto provider=static_cast<XGameSaveProvider*>(handle);
    auto hr=legacy_save_check(provider);if(FAILED(hr)) return hr;
    for(UINT32 i=0;i<provider->legacy_changed_count;++i)
        if(!visitor(provider->legacy_changed[i],context)) break;
    return legacy_save_check(provider);
}
static int32_t NEXUS_SAVE_CALL legacy_save_read_many(void *handle,const char *const *names,uint32_t count,
                                                     NexusSaveDataVisitor visitor,void *context)
{
    auto container=static_cast<XGameSaveContainer*>(handle);
    if(!container || !visitor || (count && !names)) return E_INVALIDARG;
    auto hr=legacy_save_check(container->provider);if(FAILED(hr) || !count) return hr;
    for(UINT32 i=0;i<count;++i) if(!names[i] || !*names[i]) return E_INVALIDARG;
    auto request=create_read_request(container,const_cast<const char**>(names),count);
    if(!request) return E_OUTOFMEMORY;
    hr=prepare_read(request);
    if(SUCCEEDED(hr)) hr=legacy_save_check(container->provider);
    if(SUCCEEDED(hr))
    {
        auto blobs=reinterpret_cast<XGameSaveBlob*>(request->prepared);
        for(UINT32 i=0;i<request->preparedCount;++i)
            if(!visitor(reinterpret_cast<const char*>(request->prepared)+reinterpret_cast<ULONG_PTR>(blobs[i].info.name),
                        request->prepared+reinterpret_cast<ULONG_PTR>(blobs[i].data),blobs[i].info.size,context)) break;
    }
    free_read_request(request);
    return SUCCEEDED(hr) ? legacy_save_check(container->provider) : hr;
}
template<auto Function> struct LegacySaveGuard;
template<typename... Args,int32_t (NEXUS_SAVE_CALL *Function)(Args...)>
struct LegacySaveGuard<Function>
{
    static int32_t NEXUS_SAVE_CALL Call(Args... args) noexcept
    {
        try {return Function(args...);}
        catch(const std::bad_alloc &) {return E_OUTOFMEMORY;}
        catch(...) {return E_FAIL;}
    }
};
extern "C" int32_t NEXUS_SAVE_CALL NexusGetLegacyGameSaveApi(uint32_t version,NexusLegacyGameSaveApiV1 *out)
{
    if(!out) return E_POINTER;
    if(version!=1 || out->size!=sizeof(*out) || out->version!=1) return E_INVALIDARG;
    *out={sizeof(*out),1,LegacySaveGuard<legacy_save_open>::Call,legacy_save_close,LegacySaveGuard<legacy_save_quota>::Call,LegacySaveGuard<legacy_save_containers>::Call,
        LegacySaveGuard<legacy_save_delete_container>::Call,LegacySaveGuard<legacy_save_container>::Call,legacy_save_close_container,LegacySaveGuard<legacy_save_blobs>::Call,
        LegacySaveGuard<legacy_save_read>::Call,LegacySaveGuard<legacy_save_update>::Call,LegacySaveGuard<legacy_save_write>::Call,LegacySaveGuard<legacy_save_remove>::Call,LegacySaveGuard<legacy_save_submit>::Call,
        legacy_save_close_update,legacy_save_free,LegacySaveGuard<legacy_save_changed>::Call,LegacySaveGuard<legacy_save_read_many>::Call};
    return S_OK;
}
