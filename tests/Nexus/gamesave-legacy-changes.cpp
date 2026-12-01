/* SPDX-License-Identifier: MIT
 * Reuse the closed save/filesystem fixture for legacy snapshots and submission. */
#define main unused_full_sync_fixture_main
#include "gamesave-sync.cpp"
#undef main

class LegacyLeaseTransport final : public UserTransport
{
public:
    HRESULT validation = S_OK;
    unsigned resolutions = 0;
    HRESULT ResolveSession(const nexus::auth::TicketRequest &request, nexus::auth::Binding &binding,
                           const std::atomic<bool> &) override
    {
        ++resolutions;
        CHECK("renewal-preserves-package-and-mode", request.userOnly && request.package == "Nexus.ClosedFixture" &&
              request.title == 4660 && request.account.empty() && !request.generation);
        binding = {std::string(64, 'b'), "fixture-different-account", 2, SessionTime() + 1200000000ull};
        return S_OK;
    }
    HRESULT Backend(UINT16,const char *,UINT16,char **,UINT16 *) override {return E_NOTIMPL;}
    HRESULT Http(const WCHAR *,const WCHAR *,char *,const WCHAR *,const WCHAR **,BYTE **,SIZE_T *) override {return E_NOTIMPL;}
    HRESULT HttpRaw(const WCHAR *,const WCHAR *,const WCHAR *,const void *,DWORD,DWORD *,BYTE **,SIZE_T *) override {return E_NOTIMPL;}
    HRESULT ValidateSession(const nexus::auth::TicketRequest &,const std::atomic<bool> &) override {return validation;}
};

static void check_submit(XGameSaveProvider &provider)
{
    LegacyLeaseTransport lease;
    XUser user(lease);
    user.selectedAccount=true;user.ticketRequest.userOnly=true;user.xuid=1;
    provider.user=&user;provider.owns_transport=TRUE;provider.cloud=TRUE;
    strcpy(provider.package_family,"Nexus.ClosedFixture");
    strcpy(provider.base,"https://fixture.invalid");provider.quota=SAVE_QUOTA;
    InitializeCriticalSection(&provider.cloud_cs);
    // Keep the worker parked so any queued duplicate remains observable.
    provider.upload_thread=GetCurrentThread();
    provider.upload_event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    CHECK("submit-event",provider.upload_event!=nullptr);
    resolve_enabled=true;save_puts=atom_puts=0;
    seed(&provider,FALSE);
    XGameSaveContainer container{};container.provider=&provider;container.name=const_cast<char*>("Save");
    XGameSaveUpdateHandle update=nullptr;
    CHECK("submit-update",GetGameSaveInterface()->XGameSaveCreateUpdate(&container,"Save",&update)==S_OK);
    CHECK("submit-write",legacy_save_write(update,"one","new-data",8)==S_OK);
    CHECK("submit-local-result",legacy_save_submit(update)==S_OK);
    CHECK("submit-does-not-wait-for-cloud",save_puts==0 && atom_puts==0);
    CHECK("submit-queued",provider.uploads!=nullptr);
    CHECK("submit-worker-wakeup",WaitForSingleObject(provider.upload_event,0)==WAIT_OBJECT_0);
    container_state state{};
    CHECK("submit-load-durable-local",load_state(&provider,"Save",&state)==S_OK);
    CHECK("submit-not-falsely-cloud-acknowledged",state.dirty);free_state(&state);
    char local_path[2048]; BYTE *local_bytes=nullptr; SIZE_T local_size=0;
    CHECK("submit-local-path",blob_path(&provider,"Save","one",local_path,sizeof(local_path)));
    CHECK("submit-local-read",read_file(local_path,&local_bytes,&local_size)==S_OK);
    CHECK("submit-local-bytes",local_size==8 && local_bytes && !memcmp(local_bytes,"new-data",8));free(local_bytes);
    auto pending=provider.uploads;provider.uploads=nullptr;
    if(pending)
    {
        fail_upload_atom=true;
        CHECK("background-cloud-failure",FAILED(cloud_upload_data(&provider,&pending->state,pending->data,pending->sizes)));
        CHECK("background-failure-load",load_state(&provider,"Save",&state)==S_OK);
        CHECK("background-failure-stays-dirty",state.dirty);free_state(&state);
        fail_upload_atom=false;
        CHECK("background-retry",cloud_upload_data(&provider,&pending->state,pending->data,pending->sizes)==S_OK);
        CHECK("background-retry-real-cloud-commit",save_puts==1 && atom_puts>=1);
        CHECK("background-retry-load",load_state(&provider,"Save",&state)==S_OK);
        CHECK("background-retry-acknowledged",!state.dirty);free_state(&state);
        free_upload(pending);
    }
    CHECK("submit-again-local",legacy_save_submit(update)==S_OK);
    CHECK("submit-again-queued",provider.uploads!=nullptr);
    CHECK("submit-latest-local",legacy_save_submit(update)==S_OK);
    CHECK("submit-pending-coalesced",provider.uploads && !provider.uploads->next);
    cancel_pending_upload(&provider,"Save");ResetEvent(provider.upload_event);

    CHECK("gdk-submit",GetGameSaveInterface()->XGameSaveSubmitUpdate(update)==S_OK);
    CHECK("gdk-keeps-background-upload",provider.uploads!=nullptr && WaitForSingleObject(provider.upload_event,0)==WAIT_OBJECT_0);
    cancel_pending_upload(&provider,"Save");legacy_save_close_update(update);

    // The exported legacy delete must enable the shared durable queue.
    LegacySaveTransport legacy_transport;
    SaveTransport *previous_transport = provider.transport;
    provider.transport = &legacy_transport;
    ResetEvent(provider.upload_event);
    CHECK("legacy-delete-returns-after-local-commit",legacy_save_delete_container(&provider,"Save")==S_OK);
    char container_path[2048];
    DWORD attributes;
    CHECK("legacy-delete-hides-container",container_dir(&provider,"Save",container_path,sizeof(container_path)) &&
          save_path_attributes(container_path,&attributes)==S_FALSE);
    CHECK("legacy-delete-retains-intent",pending_delete(&provider,"Save")==S_OK);
    CHECK("legacy-delete-queued",provider.uploads && provider.uploads->deleting && !provider.uploads->next);
    CHECK("legacy-delete-worker-wakeup",WaitForSingleObject(provider.upload_event,0)==WAIT_OBJECT_0);
    free_upload(provider.uploads);provider.uploads=nullptr;
    provider.transport = previous_transport;

    user.ticketRequest = {"https://xsts.auth.xboxlive.com", "fixture-lease", "Nexus.ClosedFixture", "", 1, 4660};
    user.ticketRequest.userOnly = true;
    user.tickets.accountId = "fixture-original-account";
    user.credentialExpiry = lease.SessionTime();
    lease.validation = nexus::auth::wire::Expired;
    CHECK("renewal-rejects-account-switch", legacy_transport.ValidateAccount(&user) == E_ACCESSDENIED);
    CHECK("renewal-attempted-on-expired-binding", lease.resolutions == 1);
    CHECK("renewal-keeps-original-user", user.ticketRequest.generation == 1 && user.tickets.accountId == "fixture-original-account");
    CloseHandle(provider.upload_event);provider.upload_event=nullptr;provider.upload_thread=nullptr;
    DeleteCriticalSection(&provider.cloud_cs);
    provider.user=nullptr;provider.owns_transport=FALSE;provider.cloud=FALSE;
}

static void clear_changes(XGameSaveProvider &provider)
{
    for(UINT32 i=0;i<provider.legacy_changed_count;++i) free(provider.legacy_changed[i]);
    free(provider.legacy_changed);provider.legacy_changed=nullptr;provider.legacy_changed_count=0;
}
int main()
{
    InitializeLogging();
    WCHAR temp[MAX_PATH];char path[2048],folder[2048];
    XGameSaveProvider provider{};
    InitializeCriticalSection(&provider.cs);provider.transport=&closedTransport;
    CHECK("temp",GetTempPathW(ARRAY_SIZE(temp),temp)>0);
    CHECK("utf8",WideCharToMultiByte(CP_UTF8,0,temp,-1,path,sizeof(path),nullptr,nullptr)>0);
    snprintf(provider.root,sizeof(provider.root),"%snexus-legacy-changes-%lu-%llu",path,GetCurrentProcessId(),GetTickCount64());
    create_directories(provider.root);seed(&provider,FALSE);
    legacy_save_snapshot before;
    CHECK("initial-snapshot",legacy_snapshot_take(&provider,&before)==S_OK);
    CHECK("unchanged",legacy_snapshot_changes(&provider,before)==S_OK && !provider.legacy_changed_count);
    container_state state{};
    CHECK("load-real-cache",load_state(&provider,"Save",&state)==S_OK);
    ++state.revision;strcpy(state.blobs[0].atom,"new-atom");
    CHECK("update-real-cache",save_state(&provider,&state)==S_OK);free_state(&state);
    CHECK("changed",legacy_snapshot_changes(&provider,before)==S_OK && provider.legacy_changed_count==1);
    CHECK("changed-name",provider.legacy_changed_count==1 && !strcmp(provider.legacy_changed[0],"Save"));clear_changes(provider);
    before.states.clear();CHECK("resnapshot",legacy_snapshot_take(&provider,&before)==S_OK);
    container_dir(&provider,"Save",folder,sizeof(folder));delete_directory(folder);
    state={};state.name=strdup("New");state.display=strdup("New");
    container_dir(&provider,"New",folder,sizeof(folder));create_directories(folder);
    CHECK("new-cache",save_state(&provider,&state)==S_OK);free_state(&state);
    CHECK("added-and-removed",legacy_snapshot_changes(&provider,before)==S_OK && provider.legacy_changed_count==2);
    bool oldFound=false,newFound=false;
    for(UINT32 i=0;i<provider.legacy_changed_count;++i)
    {oldFound|=!strcmp(provider.legacy_changed[i],"Save");newFound|=!strcmp(provider.legacy_changed[i],"New");}
    CHECK("added-and-removed-names",oldFound && newFound);clear_changes(provider);
    check_submit(provider);
    delete_directory(provider.root);DeleteCriticalSection(&provider.cs);
    printf("CHECKS %u FAILURES %u\n",checks,failures);return failures ? 1 : 0;
}
