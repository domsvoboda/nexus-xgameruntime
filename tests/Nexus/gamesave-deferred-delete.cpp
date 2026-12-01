/* SPDX-License-Identifier: MIT */
#define main transfer_fixture_main
#include "gamesave-transfer.cpp"
#undef main
static HANDLE receive_entered, receive_resume;
static BOOL fail_delete;
static unsigned deletes;
class DeferredDeleteTransport final : public SaveTransport
{
public:
    bool SupportsDeferredDeletes() const override { return true; }
    void CloseUser( XUserHandle u ) override { closedTransport.CloseUser( u ); }
    HRESULT Authorization( XUserHandle u, const char *a, char **out ) override { return closedTransport.Authorization( u, a, out ); }
    HRESULT DirectRequest( const WCHAR *m, const WCHAR *u, const WCHAR *h, const void *b, DWORD n, DWORD *s, BYTE **o, SIZE_T *z ) override
    { return closedTransport.DirectRequest( m, u, h, b, n, s, o, z ); }
    HRESULT SignedRequest( XUserHandle u, const char *method, const char *url, const char *auth, const char *headers,
                           const void *body, DWORD count, DWORD *status, BYTE **out, SIZE_T *size ) override
    {
        if ( !strcmp( method, "DELETE" ) && !strcmp( url, "https://fixture.invalid/Save,savedgame" ) )
        {
            ++deletes;
            if ( fail_delete ) { *status = 503; *size = 2; *out = ( BYTE * )strdup( "{}" ); return S_OK; }
            ++remote.calls; *remote.metadata = 0; *remote.time = 0;
            *status = 204; *size = 2; *out = ( BYTE * )strdup( "{}" ); return *out ? S_OK : E_OUTOFMEMORY;
        }
        HRESULT hr = closedTransport.SignedRequest( u, method, url, auth, headers, body, count, status, out, size );
        return hr;
    }
};
static DeferredDeleteTransport deleteTransport;
static void prepare_queue( XGameSaveProvider *p )
{
    p->transport = &deleteTransport; InitializeCriticalSection( &p->cloud_cs );
    p->upload_event = CreateEventW( NULL, FALSE, FALSE, NULL ); CHECK( "delete-queue-event", p->upload_event != NULL );
}
static void drain_queue( XGameSaveProvider *p )
{
    p->upload_stopping = TRUE; SetEvent( p->upload_event );
    p->upload_thread = CreateThread( NULL, 0, upload_worker, p, 0, NULL ); CHECK( "delete-worker-created", p->upload_thread != NULL );
    CHECK( "delete-worker-drains", WaitForSingleObject( p->upload_thread, 15000 ) == WAIT_OBJECT_0 );
    CloseHandle( p->upload_thread ); p->upload_thread = NULL;
    CloseHandle( p->upload_event ); p->upload_event = NULL; DeleteCriticalSection( &p->cloud_cs );
}
static HRESULT write_progress( XGameSaveProvider *p, const char *value )
{
    XGameSaveContainer container = { p, const_cast<char *>( "Save" ) };
    update_op op = { const_cast<char *>( "progress" ), ( BYTE * )value, strlen( value ), FALSE };
    XGameSaveUpdate update{}; update.container = &container; update.count = 1; update.ops = &op;
    return submit_update( &update );
}

static DWORD WINAPI hold_cloud( void *arg )
{
    auto p = static_cast<XGameSaveProvider *>( arg );
    EnterCriticalSection( &p->cloud_cs ); SetEvent( receive_entered );
    WaitForSingleObject( receive_resume, 5000 ); LeaveCriticalSection( &p->cloud_cs ); return 0;
}
static DWORD WINAPI delete_save( void *arg )
{ return nexus::DeferGameSaveContainerDelete( static_cast<XGameSaveProvider *>( arg ), "Save" ); }
static DWORD WINAPI upload_save( void *arg )
{
    auto p = static_cast<XGameSaveProvider *>( arg );
    container_state state{};
    HRESULT hr = load_state( p, "Save", &state );
    if ( SUCCEEDED( hr ) ) hr = cloud_upload( p, &state );
    free_state( &state );
    return hr;
}
int main()
{
    setvbuf( stdout, NULL, _IONBF, 0 );
    InitializeLogging(); INITIALIZE_OPTIONS options{}; options.isInlineConfig = TRUE;
    options.gameConfig = "<Game><Identity Name='Nexus.DeferredDeleteFixture' Publisher='CN=Fixture'/></Game>";
    CHECK( "config", nexus::InitializeGameConfiguration( &options ) == S_OK );
    char temp[1024]; GetTempPathA( sizeof( temp ), temp );
    snprintf( root, sizeof( root ), "%snexus-deferred-%lu-%I64u", temp, GetCurrentProcessId(), GetTickCount64() );
    create_directories( root );
    auto p = device( FALSE, "deferred-delete" );
    CHECK( "default-transport-rejects-deferred-delete", nexus::DeferGameSaveContainerDelete( p, "Save" ) == E_INVALIDARG );
    prepare_queue( p ); seed( p, "checkpoint", TRUE );
    // Mark a live worker so a synchronous delete would take cloud_cs.
    p->upload_thread = GetCurrentThread();
    receive_entered = CreateEventW( NULL, TRUE, FALSE, NULL );
    receive_resume = CreateEventW( NULL, TRUE, FALSE, NULL );
    HANDLE blocker = CreateThread( NULL, 0, hold_cloud, p, 0, NULL );
    CHECK( "cloud-operation-held", WaitForSingleObject( receive_entered, 2000 ) == WAIT_OBJECT_0 );
    HANDLE deletion = CreateThread( NULL, 0, delete_save, p, 0, NULL );
    CHECK( "local-delete-returns-without-network", WaitForSingleObject( deletion, 300 ) == WAIT_OBJECT_0 );
    SetEvent( receive_resume ); WaitForSingleObject( deletion, 10000 ); WaitForSingleObject( blocker, 10000 );
    DWORD result; GetExitCodeThread( deletion, &result ); CHECK( "local-delete-success", result == S_OK );
    p->upload_thread = NULL;
    CloseHandle( deletion ); CloseHandle( blocker ); CloseHandle( receive_entered ); CloseHandle( receive_resume );
    receive_entered = receive_resume = NULL;
    CHECK( "durable-delete-intent", pending_delete( p, "Save" ) == S_OK );
    container_state missing{};
    CHECK( "deleted-locally", FAILED( load_state( p, "Save", &missing ) ) ); free_state( &missing );
    drain_queue( p ); CHECK( "ack-clears-intent", pending_delete( p, "Save" ) == S_FALSE ); close_provider( p );
    for ( unsigned scenario = 0; scenario < 3; ++scenario )
    {
        memset( &remote, 0, sizeof( remote ) ); deletes = 0;
        p = device( FALSE, "recovery" ); prepare_queue( p ); seed( p, "old", TRUE );
        container_state old{}; CHECK( "load-before-delete", load_state( p, "Save", &old ) == S_OK );
        CHECK( "upload-old-save", cloud_upload( p, &old ) == S_OK ); free_state( &old );
        auto stale = snapshot_upload( p, "Save" );
        CHECK( "defer-delete", nexus::DeferGameSaveContainerDelete( p, "Save" ) == S_OK );
        CHECK( "stale-upload-blocked", FAILED( cloud_upload_data( p, &stale->state, stale->data, stale->sizes ) ) ); free_upload( stale );
        save_version_guard absent( p, "Save" );
        CHECK( "download-blocked", FAILED( absent.status() ) );
        CHECK( "recreate-local", write_progress( p, "new-checkpoint" ) == S_OK );
        read_progress( p, "new-checkpoint", TRUE );
        auto fresh = snapshot_upload( p, "Save" ); unsigned calls = remote.calls;
        CHECK( "new-upload-waits-for-delete", FAILED( cloud_upload_data( p, &fresh->state, fresh->data, fresh->sizes ) ) && remote.calls == calls );
        free_upload( fresh );
        fail_delete = scenario == 0; remote.fail_release = scenario == 1;
        if ( scenario < 2 )
        {
            drain_queue( p );
            CHECK( "failed-delete-retains-intent", pending_delete( p, "Save" ) == S_OK );
            read_progress( p, "new-checkpoint", TRUE );
            // Simulate a new process/provider after loss of the old queue.
            auto restarted = device( FALSE, "restart" ); restarted->transport = &deleteTransport;
            strcpy( restarted->root, p->root );
            CHECK( "failed-replay-prevents-sync", FAILED( cloud_sync( restarted ) ) );
            CHECK( "failed-replay-preserves-new-local-save", pending_delete( restarted, "Save" ) == S_OK );
            fail_delete = FALSE; remote.fail_release = FALSE;
            remote.locked = FALSE; // The previous process's failed-release lease expires.
            CHECK( "restart-replays-delete-before-upload", cloud_sync( restarted ) == S_OK );
            CHECK( "restart-clears-intent", pending_delete( restarted, "Save" ) == S_FALSE );
            read_progress( restarted, "new-checkpoint", FALSE ); close_provider( restarted );
        }
        else
        {
            CHECK( "coalesced-delete", nexus::DeferGameSaveContainerDelete( p, "Save" ) == S_OK );
            CHECK( "recreate-after-repeated-delete", write_progress( p, "newest" ) == S_OK );
            drain_queue( p ); read_progress( p, "newest", FALSE );
            CHECK( "one-remote-delete", deletes == 1 );
            unsigned before = deletes;
            CHECK( "obsolete-delete-noop", flush_deferred_delete( p, "Save" ) == S_OK && deletes == before );
        }
        close_provider( p );
    }
    p = device( FALSE, "absent" ); prepare_queue( p );
    save_version_guard receiving( p, "Save" ); CHECK( "absent-download-starts", receiving.status() == S_OK );
    CHECK( "missing-delete-durable", nexus::DeferGameSaveContainerDelete( p, "Save" ) == S_OK );
    CHECK( "inflight-absent-download-fenced", receiving.check() == E_GS_CONTAINER_NOT_IN_SYNC );
    CHECK( "invalid-delete-rejected", nexus::DeferGameSaveContainerDelete( p, "" ) == E_INVALIDARG );
    drain_queue( p ); CHECK( "missing-delete-acked", pending_delete( p, "Save" ) == S_FALSE ); close_provider( p );
    memset( &remote, 0, sizeof( remote ) );
    p = device( FALSE, "inflight-upload" ); p->transport = &deleteTransport; seed( p, "old", TRUE );
    remote.entered = CreateEventW( NULL, TRUE, FALSE, NULL ); remote.resume = CreateEventW( NULL, TRUE, FALSE, NULL );
    prepare_queue( p );
    HANDLE uploading = CreateThread( NULL, 0, upload_save, p, 0, NULL );
    CHECK( "upload-thread-created", uploading != NULL );
    CHECK( "actual-upload-held", WaitForSingleObject( remote.entered, 2000 ) == WAIT_OBJECT_0 );
    deletion = CreateThread( NULL, 0, delete_save, p, 0, NULL );
    CHECK( "delete-during-http-returns-promptly", WaitForSingleObject( deletion, 300 ) == WAIT_OBJECT_0 );
    SetEvent( remote.resume ); WaitForSingleObject( deletion, 10000 );
    GetExitCodeThread( deletion, &result ); CHECK( "delete-during-http-success", result == S_OK ); CloseHandle( deletion );
    CHECK( "upload-completes", WaitForSingleObject( uploading, 10000 ) == WAIT_OBJECT_0 );
    GetExitCodeThread( uploading, &result );
    CHECK( "acknowledgment-succeeds-after-local-delete", result == S_OK );
    CloseHandle( uploading );
    drain_queue( p );
    CHECK( "inflight-delete-acknowledged", pending_delete( p, "Save" ) == S_FALSE );
    CHECK( "old-upload-does-not-resurrect", !*remote.metadata );
    close_provider( p );
    CloseHandle( remote.entered ); CloseHandle( remote.resume ); remote.entered = remote.resume = NULL;
    p = device( FALSE, "offline-delete" ); p->transport = &deleteTransport;
    p->cloud = FALSE;
    seed( p, "offline-checkpoint", TRUE );
    unsigned before_replay = deletes;
    CHECK( "offline-delete-commits-locally", nexus::DeferGameSaveContainerDelete( p, "Save" ) == S_OK );
    CHECK( "offline-delete-awaits-remote-ack", pending_delete( p, "Save" ) == S_OK && deletes == before_replay );
    p->cloud = TRUE;
    CHECK( "online-sync-replays-offline-delete", cloud_sync( p ) == S_OK );
    CHECK( "online-replay-clears-marker", pending_delete( p, "Save" ) == S_FALSE && deletes == before_replay + 1 );
    close_provider( p );
    memset( &remote, 0, sizeof( remote ) );
    p = device( FALSE, "legacy-remote-conflict" ); p->transport = &deleteTransport;
    strcpy( p->package_family, "Nexus.DeferredDeleteFixture" );
    seed( p, "last-seen", TRUE );
    container_state last_seen{};
    CHECK( "legacy-load-before-delete", load_state( p, "Save", &last_seen ) == S_OK );
    CHECK( "legacy-upload-before-delete", cloud_upload( p, &last_seen ) == S_OK );
    free_state( &last_seen );
    CHECK( "legacy-defer-known-baseline", nexus::DeferGameSaveContainerDelete( p, "Save" ) == S_OK );
    strcpy( remote.time, "2026-10-24T12:00:00Z" );
    const unsigned before_conflict = deletes;
    CHECK( "legacy-newer-remote-protected", flush_deferred_delete( p, "Save" ) == E_GS_CONTAINER_NOT_IN_SYNC );
    CHECK( "legacy-conflict-retains-intent", pending_delete( p, "Save" ) == S_OK );
    CHECK( "legacy-conflict-no-cloud-delete", deletes == before_conflict && *remote.metadata );
    CHECK( "legacy-cold-reconcile-restores-archive", flush_deferred_deletes( p, true ) == S_OK );
    CHECK( "legacy-cold-reconcile-clears-intent", pending_delete( p, "Save" ) == S_FALSE );
    read_progress( p, "last-seen", FALSE );
    CHECK( "legacy-cold-reconcile-preserves-remote", deletes == before_conflict && *remote.metadata );
    CHECK( "legacy-second-defer", nexus::DeferGameSaveContainerDelete( p, "Save" ) == S_OK );
    CHECK( "legacy-recreated-save", write_progress( p, "new-local" ) == S_OK );
    CHECK( "legacy-cold-reconcile-preserves-recreated-save", flush_deferred_deletes( p, true ) == S_OK );
    CHECK( "legacy-archive-no-longer-blocks-new-save", pending_delete( p, "Save" ) == S_FALSE );
    read_progress( p, "new-local", TRUE );
    char backup[2048];
    WIN32_FIND_DATAA backup_data;
    snprintf( backup, sizeof( backup ), "%s\\.conflict-*", p->root );
    HANDLE backup_entry = FindFirstFileA( backup, &backup_data );
    CHECK( "legacy-retired-archive-kept", backup_entry != INVALID_HANDLE_VALUE );
    if ( backup_entry != INVALID_HANDLE_VALUE ) FindClose( backup_entry );
    CHECK( "legacy-recreated-save-keeps-remote", deletes == before_conflict && *remote.metadata );
    close_provider( p );
    p = device( FALSE, "malformed-intent" ); p->transport = &deleteTransport;
    char invalid[2048]; snprintf( invalid, sizeof( invalid ), "%s\\.deleted-00", p->root ); create_directories( invalid );
    unsigned calls = remote.calls;
    CHECK( "invalid-marker-fails-closed", FAILED( flush_deferred_deletes( p ) ) && remote.calls == calls );
    CHECK( "invalid-marker-retained", GetFileAttributesA( invalid ) != INVALID_FILE_ATTRIBUTES );
    delete_directory( invalid ); close_provider( p );
    printf( "CHECKS %u FAILURES %u\n", checks, failures ); return failures ? 1 : 0;
}
