/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Installation snapshots and queue-bound notifications. File presence is not
 * a license, download service or integrity check. Included after chunks.h. */
struct installation_monitor
{
    LONG refs;
    struct installation_monitor *next;
    BOOL closed, refresh_pending, notifying, require_payload;
    SRWLOCK refresh_lock;
    char identifier[33];
    UINT32 count, interval, unchanged;
    XPackageChunkSelector *selectors;
    XPackageInstallationProgress progress;
    UINT64 revision;
    XTaskQueueHandle queue, poll_queue;
};
struct installation_registration
{
    LONG refs;
    struct installation_registration *next;
    struct installation_monitor *monitor;
    XPackageInstallationProgressCallback *callback;
    void *context;
    UINT64 token, seen;
    BOOL removed, queued, running;
    DWORD thread;
};
static SRWLOCK installation_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE installation_changed = CONDITION_VARIABLE_INIT;
static struct installation_monitor *installation_monitors;
static struct installation_registration *installation_registrations;
static UINT64 installation_next_token;

static void installation_release( struct installation_monitor *monitor )
{
    UINT i;
    if ( InterlockedDecrement( &monitor->refs ) ) return;
    for ( i = 0; i < monitor->count; i++ )
        if ( monitor->selectors[i].type != XPackageChunkSelectorType::Chunk )
            free( ( void * )monitor->selectors[i].language );
    free( monitor->selectors );
    if ( monitor->poll_queue ) ( x_threading_impl )->XTaskQueueCloseHandle( monitor->poll_queue );
    if ( monitor->queue ) ( x_threading_impl )->XTaskQueueCloseHandle( monitor->queue );
    free( monitor );
}

/* Registry lookups never dereference an unrecognised or closed public handle. */
static struct installation_monitor *installation_acquire( XPackageInstallationMonitorHandle handle )
{
    struct installation_monitor *monitor;
    AcquireSRWLockShared( &installation_lock );
    for ( monitor = installation_monitors; monitor && ( void * )monitor != handle; monitor = monitor->next )
        ;
    if ( monitor ) InterlockedIncrement( &monitor->refs );
    ReleaseSRWLockShared( &installation_lock );
    return monitor;
}

static void installation_registration_release( struct installation_registration *registration )
{
    if ( InterlockedDecrement( &registration->refs ) ) return;
    installation_release( registration->monitor );
    free( registration );
}

/* Called under installation_lock. Running removed registrations remain visible
 * so repeated nonblocking unregisters can observe when title code has drained. */
static BOOL installation_retire( struct installation_registration *registration )
{
    struct installation_registration **link;
    for ( link = &installation_registrations; *link && *link != registration; link = &( *link )->next )
        ;
    if ( !*link ) return FALSE;
    *link = registration->next;
    return TRUE;
}

static int __cdecl installation_file_compare( const void *a, const void *b )
{
    const auto left = static_cast<const chunk_file *>( a );
    const auto right = static_cast<const chunk_file *>( b );
    return wcsicmp( left->path, right->path );
}

static HRESULT installation_snapshot( struct installation_monitor *monitor, XPackageInstallationProgress *progress )
{
    struct chunk_snapshot *snapshot;
    UINT i, j;
    BOOL ready;
    BOOL selected[CHUNKS_MAX] = { 0 };
    const WCHAR *last = NULL;
    UINT64 total = 0;
    HRESULT hr;
    memset( progress, 0, sizeof( *progress ) );
    /* The SDK uses UINT64_MAX, not zero, while an install total is unknown. */
    progress->totalBytes = ~( UINT64 )0;
    if ( FAILED( hr = chunks_load( monitor->identifier, TRUE, &snapshot, monitor->count, monitor->selectors ) ) )
        return hr;
    ready = snapshot->registration == XPackageChunkAvailability::Ready;
    unsigned required = 0, matched = 0;
    for ( j = 0; j < snapshot->count; ++j )
    {
        if ( !chunks_selected( &snapshot->chunks[j], monitor->count, monitor->selectors, &matched ) ) continue;
        selected[j] = TRUE;
    }
    if ( snapshot->feature_status && FAILED( hr = chunks_feature_language( snapshot, selected, &ready ) ) )
    {
        chunks_free( snapshot );
        return hr;
    }
    for ( j = 0; j < snapshot->count; ++j )
        if ( selected[j] ) ready &= snapshot->chunks[j].availability == XPackageChunkAvailability::Ready;
    for ( i = 0; i < monitor->count; i++ )
    {
        const XPackageChunkSelector *selector = &monitor->selectors[i];
        if ( selector->type == XPackageChunkSelectorType::Chunk )
        {
            for ( j = 0; j < snapshot->count; ++j )
                if ( selected[j] && snapshot->chunks[j].id == selector->chunkId ) break;
            if ( j == snapshot->count ) ready = FALSE;
        }
        else required |= selector->type == XPackageChunkSelectorType::Language ? 1u :
                         selector->type == XPackageChunkSelectorType::Tag ? 2u : 4u;
    }
    /* Common files alone cannot prove that a requested language, tag or
     * feature exists. An explicit numeric list identifies the chunks itself. */
    if ( !( matched & 8 ) && ( matched & required ) != required ) ready = FALSE;
    if ( ready )
    {
        /* A complete extracted selection has a real installed byte total.
         * Count only its declared readable files (plus registration), once per
         * case-insensitive destination path even with overlapping selectors or
         * FileGroups. Never scan unrelated files or invent a nonzero divisor.
         * Incomplete layouts have no known size for missing files: leave the
         * documented unknown state instead of reporting partial bytes as 100%. */
        if ( snapshot->file_count > 1 )
            qsort( snapshot->files, snapshot->file_count, sizeof( *snapshot->files ), installation_file_compare );
        for ( j = 0; j < snapshot->file_count; j++ )
        {
            const struct chunk_file *file = &snapshot->files[j];
            if ( file->chunk != CHUNKS_MAX && !selected[file->chunk] ) continue;
            if ( last && !wcsicmp( last, file->path ) ) continue;
            if ( file->bytes >= ~( UINT64 )0 - total )
            {
                chunks_free( snapshot );
                return HRESULT_FROM_WIN32( ERROR_ARITHMETIC_OVERFLOW );
            }
            total += file->bytes;
            last = file->path;
        }
        /* Registration files alone or an empty declaration cannot satisfy an
         * installation request. Each selected chunk needs a real file. */
        if ( monitor->require_payload )
        {
            BOOL present[CHUNKS_MAX]{};
            for ( j = 0; j < snapshot->file_count; ++j )
                if ( snapshot->files[j].chunk < CHUNKS_MAX ) present[snapshot->files[j].chunk] = TRUE;
            bool any = false;
            for ( j = 0; j < snapshot->count; ++j )
                if ( selected[j] )
                {
                    any = true;
                    if ( !present[j] ) { chunks_free( snapshot ); return S_OK; }
                }
            if ( !any ) { chunks_free( snapshot ); return S_OK; }
        }
        progress->totalBytes = progress->installedBytes = progress->launchBytes = total;
        progress->completed = progress->launchable = TRUE;
    }
    chunks_free( snapshot );
    return S_OK;
}

static BOOLEAN installation_refresh( struct installation_monitor *monitor )
{
    XPackageInstallationProgress progress;
    BOOLEAN changed = FALSE;
    AcquireSRWLockExclusive( &monitor->refresh_lock );
    installation_snapshot( monitor, &progress );
    AcquireSRWLockExclusive( &installation_lock );
    /* Invalid/disappearing metadata must never retain a stale complete result. */
    if ( !monitor->closed &&
         ( monitor->progress.completed != progress.completed || monitor->progress.launchable != progress.launchable ||
           monitor->progress.totalBytes != progress.totalBytes ||
           monitor->progress.installedBytes != progress.installedBytes ||
           monitor->progress.launchBytes != progress.launchBytes ) )
    {
        monitor->progress = progress;
        changed = TRUE;
        monitor->unchanged = 0;
        ++monitor->revision;
    }
    else if ( !monitor->closed && monitor->unchanged < 12 )
        ++monitor->unchanged;
    ReleaseSRWLockExclusive( &installation_lock );
    ReleaseSRWLockExclusive( &monitor->refresh_lock );
    return changed;
}

static void installation_notify( struct installation_monitor *monitor );
static void CALLBACK installation_callback( void *arg, BOOLEAN canceled )
{
    auto registration = static_cast<installation_registration *>( arg );
    struct installation_monitor *monitor = registration->monitor;
    BOOL deliver, retired = FALSE;
    AcquireSRWLockExclusive( &installation_lock );
    registration->queued = FALSE;
    deliver = !canceled && !registration->removed && !monitor->closed;
    if ( deliver )
    {
        registration->running = TRUE;
        registration->thread = GetCurrentThreadId();
        registration->seen = monitor->revision;
    }
    else if ( registration->removed )
        retired = installation_retire( registration );
    ReleaseSRWLockExclusive( &installation_lock );
    if ( deliver )
    {
        registration->callback( registration->context, ( XPackageInstallationMonitorHandle )monitor );
        AcquireSRWLockExclusive( &installation_lock );
        registration->running = FALSE;
        if ( registration->removed ) retired = installation_retire( registration );
        WakeAllConditionVariable( &installation_changed );
        ReleaseSRWLockExclusive( &installation_lock );
        installation_notify( monitor );
    }
    if ( retired ) installation_registration_release( registration ); /* registry */
    installation_registration_release( registration );                /* queue */
}

/* Submission may execute inline on an Immediate port. Never hold our locks
 * across submission/title code, and retain both registration and monitor. */
static HRESULT installation_submit( struct installation_registration *registration )
{
    struct installation_monitor *monitor = registration->monitor;
    BOOL retired = FALSE;
    HRESULT hr = ( x_threading_impl )
                     ->XTaskQueueSubmitCallback( monitor->queue, XTaskQueuePort::Completion, registration,
                                                 installation_callback );
    if ( FAILED( hr ) )
    {
        AcquireSRWLockExclusive( &installation_lock );
        registration->queued = FALSE;
        registration->removed = TRUE;
        retired = installation_retire( registration );
        ReleaseSRWLockExclusive( &installation_lock );
        if ( retired ) installation_registration_release( registration );
        installation_registration_release( registration ); /* failed queue ref */
    }
    return hr;
}

static void installation_notify( struct installation_monitor *monitor )
{
    struct installation_registration *registration;
    AcquireSRWLockExclusive( &installation_lock );
    if ( monitor->notifying )
    {
        ReleaseSRWLockExclusive( &installation_lock );
        return;
    }
    monitor->notifying = TRUE;
    ReleaseSRWLockExclusive( &installation_lock );
    for ( ;; )
    {
        AcquireSRWLockExclusive( &installation_lock );
        for ( registration = installation_registrations; registration; registration = registration->next )
            if ( registration->monitor == monitor && !monitor->closed && monitor->interval && !registration->removed &&
                 !registration->queued && !registration->running && registration->seen != monitor->revision )
                break;
        if ( registration )
        {
            registration->queued = TRUE;
            registration->seen = monitor->revision;
            InterlockedIncrement( &registration->refs );
        }
        if ( !registration ) monitor->notifying = FALSE;
        ReleaseSRWLockExclusive( &installation_lock );
        if ( !registration ) break;
        installation_submit( registration );
    }
}

static void installation_schedule( struct installation_monitor *monitor );
static void CALLBACK installation_poll( void *arg, BOOLEAN canceled )
{
    auto monitor = static_cast<installation_monitor *>( arg );
    BOOL refresh;
    AcquireSRWLockExclusive( &installation_lock );
    refresh = !canceled && !monitor->closed;
    ReleaseSRWLockExclusive( &installation_lock );
    if ( refresh )
    {
        installation_refresh( monitor );
    }
    AcquireSRWLockExclusive( &installation_lock );
    monitor->refresh_pending = FALSE;
    ReleaseSRWLockExclusive( &installation_lock );
    if ( refresh )
    {
        installation_notify( monitor );
        installation_schedule( monitor );
    }
    installation_release( monitor );
}

static void installation_schedule( struct installation_monitor *monitor )
{
    BOOL schedule;
    HRESULT hr;
    UINT64 delay;
    AcquireSRWLockExclusive( &installation_lock );
    /* No progress may be polled more slowly than the requested minimum, but
     * never stop watching a complete snapshot. Explicit Update remains immediate.
     * Bound the extra delay to five seconds and preserve larger caller minima. */
    delay = monitor->interval;
    if ( delay < 5000 )
    {
        delay <<= monitor->unchanged;
        if ( delay > 5000 ) delay = 5000;
    }
    schedule = !monitor->closed && monitor->interval && !monitor->refresh_pending;
    if ( schedule )
    {
        monitor->refresh_pending = TRUE;
        InterlockedIncrement( &monitor->refs );
    }
    ReleaseSRWLockExclusive( &installation_lock );
    if ( !schedule ) return;
    hr = ( x_threading_impl )
             ->XTaskQueueSubmitDelayedCallback( monitor->poll_queue, XTaskQueuePort::Work, ( UINT32 )delay, monitor,
                                                installation_poll );
    if ( FAILED( hr ) )
    {
        AcquireSRWLockExclusive( &installation_lock );
        monitor->refresh_pending = FALSE;
        ReleaseSRWLockExclusive( &installation_lock );
        installation_release( monitor );
    }
}

static HRESULT installation_prepare( const char *identifier, UINT32 count, XPackageChunkSelector *selectors,
                                     UINT32 interval, installation_monitor **out )
{
    struct installation_monitor *monitor;
    UINT i;
    HRESULT hr;
    if ( !out ) return E_INVALIDARG;
    *out = NULL;
    if ( !chunks_identifier( identifier ) || count > CHUNKS_MAX || ( count && !selectors ) ) return E_INVALIDARG;
    if ( !( monitor = static_cast<std::remove_reference_t<decltype( monitor )>>( calloc( 1, sizeof( *monitor ) ) ) ) )
        return E_OUTOFMEMORY;
    monitor->refs = 1;
    monitor->interval = interval;
    monitor->revision = 1;
    strcpy( monitor->identifier, identifier );
    if ( count && !( monitor->selectors = static_cast<std::remove_reference_t<decltype( monitor->selectors )>>(
                         calloc( count, sizeof( *selectors ) ) ) ) )
    {
        installation_release( monitor );
        return E_OUTOFMEMORY;
    }
    hr = S_OK;
    for ( i = 0; i < count; i++ )
    {
        XPackageChunkSelector *copy = &monitor->selectors[i];
        copy->type = selectors[i].type;
        if ( copy->type == XPackageChunkSelectorType::Chunk )
            copy->chunkId = selectors[i].chunkId;
        else if ( copy->type == XPackageChunkSelectorType::Language || copy->type == XPackageChunkSelectorType::Tag ||
                  copy->type == XPackageChunkSelectorType::Feature )
        {
            if ( !selectors[i].language || !*selectors[i].language ||
                 strnlen( selectors[i].language, CHUNKS_TEXT_MAX + 1 ) > CHUNKS_TEXT_MAX )
            {
                hr = E_INVALIDARG;
                break;
            }
            const char *cursor = selectors[i].language;
            char token[CHUNKS_TEXT_MAX + 1];
            if ( cursor[strlen( cursor ) - 1] == ';' ) hr = E_INVALIDARG;
            while ( chunks_token( &cursor, token ) ) if ( !token[0] ) hr = E_INVALIDARG;
            if ( FAILED( hr ) ) break;
            if ( !( copy->language = strdup( selectors[i].language ) ) )
            {
                hr = E_OUTOFMEMORY;
                break;
            }
        }
        else
        {
            hr = E_INVALIDARG;
            break;
        }
        monitor->count++;
    }
    if ( FAILED( hr ) ) installation_release( monitor );
    else *out = monitor;
    return hr;
}

/* Takes ownership of the prepared selectors, including on failure. Only an
 * already complete installation can satisfy a request without a host transfer. */
static HRESULT installation_start( installation_monitor *monitor, XTaskQueueHandle queue,
                                   XPackageInstallationMonitorHandle *out, bool require_complete )
{
    XTaskQueuePortHandle work, completion;
    monitor->require_payload = require_complete;
    HRESULT hr = installation_snapshot( monitor, &monitor->progress );
    if ( SUCCEEDED( hr ) && require_complete && !monitor->progress.completed ) hr = E_NOTIMPL;
    if ( SUCCEEDED( hr ) && monitor->interval )
    {
        hr = nexus::CopyPrivateQueue( x_threading_impl, queue, &monitor->queue );
        /* A private composite shares dispatch ports, not cancellation state.
         * Close can wake/cancel a long delayed poll without terminating any
         * title-owned work or requiring its minimum interval to expire. */
        if ( SUCCEEDED( hr ) )
            hr = ( x_threading_impl )->XTaskQueueGetPort( monitor->queue, XTaskQueuePort::Work, &work );
        if ( SUCCEEDED( hr ) )
            hr = ( x_threading_impl )->XTaskQueueGetPort( monitor->queue, XTaskQueuePort::Completion, &completion );
        if ( SUCCEEDED( hr ) )
        {
            nexus::PrivateQueueAllocation scope;
            hr = ( x_threading_impl )->XTaskQueueCreateComposite( work, completion, &monitor->poll_queue );
        }
    }
    if ( FAILED( hr ) )
    {
        installation_release( monitor );
        return hr;
    }
    AcquireSRWLockExclusive( &installation_lock );
    monitor->next = installation_monitors;
    installation_monitors = monitor;
    ReleaseSRWLockExclusive( &installation_lock );
    *out = ( XPackageInstallationMonitorHandle )monitor;
    installation_schedule( monitor );
    return S_OK;
}

static HRESULT installation_create( const char *identifier, UINT32 count, XPackageChunkSelector *selectors,
                                    UINT32 interval, XTaskQueueHandle queue, XPackageInstallationMonitorHandle *out,
                                    bool require_complete = false )
{
    if ( !out ) return E_INVALIDARG;
    *out = nullptr;
    installation_monitor *monitor;
    HRESULT hr = installation_prepare( identifier, count, selectors, interval, &monitor );
    if ( FAILED( hr ) ) return hr;
    return installation_start( monitor, queue, out, require_complete );
}

static void installation_close( XPackageInstallationMonitorHandle handle )
{
    struct installation_monitor **link, *monitor;
    struct installation_registration *registration;
    AcquireSRWLockExclusive( &installation_lock );
    for ( link = &installation_monitors; *link && ( void * )*link != handle; link = &( *link )->next )
        ;
    if ( !( monitor = *link ) )
    {
        ReleaseSRWLockExclusive( &installation_lock );
        return;
    }
    *link = monitor->next;
    monitor->closed = TRUE;
    for ( ;; )
    {
        for ( registration = installation_registrations; registration; registration = registration->next )
            if ( registration->monitor == monitor )
            {
                registration->removed = TRUE;
                if ( !registration->running || registration->thread != GetCurrentThreadId() ) break;
            }
        if ( !registration ) break;
        /* A running callback owns its registry entry until it returns. Keep
         * the token visible to concurrent Unregister and re-scan after wake. */
        if ( registration->running )
        {
            SleepConditionVariableSRW( &installation_changed, &installation_lock, INFINITE, 0 );
            continue;
        }
        installation_retire( registration ); /* registry reference becomes local */
        ReleaseSRWLockExclusive( &installation_lock );
        installation_registration_release( registration );
        AcquireSRWLockExclusive( &installation_lock );
    }
    ReleaseSRWLockExclusive( &installation_lock );
    if ( monitor->poll_queue ) ( x_threading_impl )->XTaskQueueTerminate( monitor->poll_queue, FALSE, NULL, NULL );
    installation_release( monitor ); /* public handle */
}

static HRESULT installation_register( XPackageInstallationMonitorHandle handle, void *context,
                                      XPackageInstallationProgressCallback *callback,
                                      XTaskQueueRegistrationToken *token )
{
    struct installation_monitor *monitor;
    struct installation_registration *registration;
    BOOL submit;
    HRESULT hr = S_OK;
    if ( !token ) return E_INVALIDARG;
    token->token = 0;
    if ( !callback ) return E_INVALIDARG;
    if ( !( monitor = installation_acquire( handle ) ) ) return E_INVALIDARG;
    if ( !( registration = static_cast<std::remove_reference_t<decltype( registration )>>(
                calloc( 1, sizeof( *registration ) ) ) ) )
    {
        installation_release( monitor );
        return E_OUTOFMEMORY;
    }
    registration->refs = 1; /* local; monitor reference transferred */
    registration->monitor = monitor;
    registration->callback = callback;
    registration->context = context;
    AcquireSRWLockExclusive( &installation_lock );
    if ( monitor->closed )
        hr = E_INVALIDARG;
    else
    {
        if ( !++installation_next_token ) ++installation_next_token;
        registration->token = token->token = installation_next_token;
        registration->next = installation_registrations;
        installation_registrations = registration;
        InterlockedIncrement( &registration->refs ); /* registry */
    }
    submit = SUCCEEDED( hr ) && monitor->interval;
    if ( submit )
    {
        registration->queued = TRUE;
        registration->seen = monitor->revision;
        InterlockedIncrement( &registration->refs ); /* queue */
    }
    ReleaseSRWLockExclusive( &installation_lock );
    /* A new subscriber receives the current snapshot once, even if the files
     * were already present. Further events require a genuine state change.
     * A zero-interval monitor remains a one-time, query-only snapshot. */
    if ( submit && FAILED( hr = installation_submit( registration ) ) ) token->token = 0;
    installation_registration_release( registration );
    return hr;
}

static BOOLEAN installation_unregister( XPackageInstallationMonitorHandle handle, XTaskQueueRegistrationToken token,
                                        BOOLEAN wait )
{
    struct installation_registration *registration;
    BOOL pending, retired = FALSE;
    AcquireSRWLockExclusive( &installation_lock );
    for ( registration = installation_registrations; registration; registration = registration->next )
        if ( ( void * )registration->monitor == handle && registration->token == token.token ) break;
    if ( !registration )
    {
        ReleaseSRWLockExclusive( &installation_lock );
        return TRUE;
    }
    InterlockedIncrement( &registration->refs );
    registration->removed = TRUE;
    /* Queued but not started callbacks are suppressed. Waiting must not need
     * the caller to dispatch its own Manual queue, or wait for itself. */
    while ( wait && registration->running && registration->thread != GetCurrentThreadId() )
        SleepConditionVariableSRW( &installation_changed, &installation_lock, INFINITE, 0 );
    pending = registration->running;
    if ( !pending ) retired = installation_retire( registration );
    ReleaseSRWLockExclusive( &installation_lock );
    if ( retired ) installation_registration_release( registration );
    installation_registration_release( registration );
    return !pending;
}
