/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Legacy connected storage commits deletions locally. A hidden directory is
 * the durable intent, retained until cloud deletion and lock release succeed.
 * Callers hold cs/root for local operations; HTTP never holds either lock. */
static HRESULT cloud_delete( XGameSaveProvider *, const char *, const container_state *, BOOL );

static HRESULT deferred_delete_path( XGameSaveProvider *p, const char *name, char path[2048] )
{
    char *hex = hex_encode( name );
    if ( !hex ) return E_OUTOFMEMORY;
    int length = snprintf( path, 2048, "%s\\.deleted-%s", p->root, hex );
    free( hex );
    return length >= 0 && length < 2048 ? S_OK : E_INVALIDARG;
}
static bool deferred_deletes_enabled( XGameSaveProvider *p )
{
    return !p->files && !p->managed_auto && GetSaveTransport( p ).SupportsDeferredDeletes();
}

static HRESULT pending_delete( XGameSaveProvider *p, const char *name )
{
    if ( !deferred_deletes_enabled( p ) ) return S_FALSE;
    char path[2048]; DWORD attrs;
    HRESULT hr = deferred_delete_path( p, name, path );
    if ( FAILED( hr ) ) return hr;
    hr = save_path_attributes( path, &attrs );
    if ( hr == S_OK && !( attrs & FILE_ATTRIBUTE_DIRECTORY ) ) return E_ACCESSDENIED;
    return hr;
}
static HRESULT check_no_pending_delete( XGameSaveProvider *p, const char *name )
{
    HRESULT hr = pending_delete( p, name );
    return hr == S_FALSE ? S_OK : FAILED( hr ) ? hr : E_GS_CONTAINER_NOT_IN_SYNC;
}
static HRESULT commit_deferred_delete( XGameSaveProvider *p, const char *name )
{
    char target[2048], tombstone[2048], stage[2048]; DWORD attrs;
    HRESULT hr = deferred_delete_path( p, name, tombstone );
    if ( FAILED( hr ) || !container_dir( p, name, target, sizeof( target ) ) ) return FAILED( hr ) ? hr : E_INVALIDARG;
    HRESULT active = save_path_attributes( target, &attrs );
    if ( FAILED( active ) ) return active;
    if ( active == S_OK && !( attrs & FILE_ATTRIBUTE_DIRECTORY ) ) return E_ACCESSDENIED;
    hr = pending_delete( p, name );
    if ( FAILED( hr ) ) return hr;
    BOOL pending = hr == S_OK;
    if ( pending && active == S_FALSE ) return S_OK;
    container_state identity{};
    if ( FAILED( hr = ensure_incarnation( &identity ) ) ) return hr;
    // A second local delete coalesces with the outstanding remote delete.
    // New writes cannot upload while the tombstone is present.
    if ( pending )
    {
        if ( snprintf( stage, sizeof( stage ), "%s\\discard-%s", tombstone, identity.incarnation ) >= sizeof( stage ) ) return E_INVALIDARG;
        return save_move_directory( target, stage );
    }
    if ( active == S_OK ) return save_move_directory( target, tombstone );
    // Missing local containers still need a cloud delete. Publish the empty
    // intent by renaming a flushed staging directory, never by observing it.
    if ( snprintf( stage, sizeof( stage ), "%s\\.delete-stage-%s", p->root, identity.incarnation ) >= sizeof( stage ) ) return E_INVALIDARG;
    WCHAR wide[4096];
    if ( !save_wide_path( stage, wide ) ) return E_INVALIDARG;
    if ( !CreateDirectoryW( wide, NULL ) ) return HRESULT_FROM_WIN32( GetLastError() );
    char file[2048];
    if ( snprintf( file, sizeof( file ), "%s\\name", stage ) >= sizeof( file ) ) return E_INVALIDARG;
    hr = write_file( file, name, strlen( name ) );
    if ( SUCCEEDED( hr ) ) hr = save_move_directory( stage, tombstone );
    if ( FAILED( hr ) ) save_remove_journal( stage );
    return hr;
}
static HRESULT flush_deferred_delete( XGameSaveProvider *p, const char *name, bool reconcile = false )
{
    // Caller owns cloud_cs/shared remote gate. Read the archived baseline while
    // holding the local lock; new writes may create a separate active save.
    char tombstone[2048];
    HRESULT hr = deferred_delete_path( p, name, tombstone );
    if ( FAILED( hr ) ) return hr;
    container_state baseline{};
    bool archived = false;
    {
        save_cs_lock local( &p->cs ); save_root_lock root( p );
        if ( FAILED( root.status ) ) return root.status;
        hr = pending_delete( p, name );
        if ( hr != S_OK ) return hr == S_FALSE ? S_OK : hr;
        if ( *p->package_family )
        {
            char path[2048];
            if ( snprintf( path, sizeof( path ), "%s\\index", tombstone ) >= sizeof( path ) ) return E_INVALIDARG;
            BYTE *index = nullptr;
            SIZE_T size = 0;
            hr = read_file( path, &index, &size );
            if ( SUCCEEDED( hr ) )
            {
                archived = true;
                hr = parse_local_index( reinterpret_cast<char *>( index ), size, FALSE, name, &baseline );
                free( index );
            }
            else if ( hr == HRESULT_FROM_WIN32( ERROR_FILE_NOT_FOUND ) ) hr = S_OK;
            if ( FAILED( hr ) ) { free_state( &baseline ); return hr; }
        }
    }
    if ( !p->cloud ) { free_state( &baseline ); return S_OK; }
    baseline.name = const_cast<char *>( name );
    hr = cloud_delete( p, name, &baseline, archived );
    baseline.name = nullptr;
    free_state( &baseline );
    const bool remote_changed = hr == E_GS_CONTAINER_NOT_IN_SYNC && *p->package_family;
    if ( FAILED( hr ) && !( remote_changed && reconcile ) ) return hr;
    save_cs_lock local( &p->cs ); save_root_lock root( p );
    if ( FAILED( root.status ) ) return root.status;
    if ( remote_changed && archived )
    {
        // Reconcile against the old local save when it still owns the
        // container. A recreated save keeps its active path and the retired
        // bytes become a conflict backup outside the upload queue.
        char active[2048]; DWORD attributes;
        if ( !container_dir( p, name, active, sizeof( active ) ) ) return E_INVALIDARG;
        hr = save_path_attributes( active, &attributes );
        if ( FAILED( hr ) ) return hr;
        if ( hr == S_OK )
        {
            container_state identity{};
            if ( FAILED( hr = ensure_incarnation( &identity ) ) ) return hr;
            const char *leaf = strrchr( tombstone, '\\' ) + 1;
            if ( snprintf( active, sizeof( active ), "%s\\.conflict-%s-%s", p->root, identity.incarnation, leaf )
                 >= sizeof( active ) ) return E_INVALIDARG;
        }
        return save_move_directory( tombstone, active );
    }
    return save_remove_journal( tombstone );
}
static HRESULT flush_deferred_deletes( XGameSaveProvider *p, bool reconcile = false )
{
    if ( !p->cloud || !deferred_deletes_enabled( p ) ) return S_OK;
    save_remote_lock gate( p );
    if ( FAILED( gate.status ) ) return gate.status;
    char pattern[2048]; WCHAR wide[4096]; WIN32_FIND_DATAW data;
    if ( snprintf( pattern, sizeof( pattern ), "%s\\.deleted-*", p->root ) >= sizeof( pattern ) ||
         !save_wide_path( pattern, wide ) ) return E_INVALIDARG;
    HANDLE find = FindFirstFileW( wide, &data );
    if ( find == INVALID_HANDLE_VALUE )
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32( error );
    }
    HRESULT hr = S_OK;
    do
    {
        char hex[1024];
        if ( ( data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) || !( data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) ||
             !WideCharToMultiByte( CP_UTF8, 0, data.cFileName + 9, -1, hex, sizeof( hex ), NULL, NULL ) ) { hr = E_ACCESSDENIED; break; }
        SIZE_T length = strlen( hex );
        if ( !length || length % 2 ) { hr = E_INVALIDARG; break; }
        for ( SIZE_T i = 0; i < length; i++ )
            if ( !strchr( "0123456789abcdef", hex[i] ) ) { hr = E_INVALIDARG; break; }
        if ( FAILED( hr ) ) break;
        char *name = hex_decode( hex );
        if ( !name ) { hr = E_OUTOFMEMORY; break; }
        if ( strlen( name ) * 2 != length ) hr = E_INVALIDARG;
        else hr = flush_deferred_delete( p, name, reconcile );
        free( name ); if ( FAILED( hr ) ) break;
    } while ( FindNextFileW( find, &data ) );
    if ( SUCCEEDED( hr ) && GetLastError() != ERROR_NO_MORE_FILES ) hr = HRESULT_FROM_WIN32( GetLastError() );
    FindClose( find ); return hr;
}
