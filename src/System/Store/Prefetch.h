/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Bounded verified-entitlement prefetch for the Store APIs a title queries
 * during startup. This is a short-lived cache of an already signed receipt,
 * never an ownership shortcut: every entry still comes from entitled_fetch
 * and is only reused while both the signed proof and its page validity hold.
 * It also keeps a per-process record of which product IDs the prefetch asked
 * about so an unrelated query can fall back to a live receipt fetch. */
#include <winstring.h>

struct xstore_prefetch_state
{
    SRWLOCK lock;
    LONG started, finished;
    struct entitled_snapshot *snapshot;
    char covered[ENTITLED_MAX_PRODUCTS][13];
    UINT32 covered_count;
    BOOL discovery_complete;
    UINT64 bound_xuid, bound_generation;
    char bound_store[17], bound_xbox[17];
    char bound_session[257];
};

static struct xstore_prefetch_state xstore_prefetch_state = { SRWLOCK_INIT };

static BOOL xstore_prefetch_binding_matches( UINT64 xuid, const char *store, const char *xbox, UINT64 generation,
                                             const char *session )
{
    UINT64 current_xuid = 0, current_generation;
    char current_store[17] = { 0 }, current_xbox[17] = { 0 };
    char *current_session = NULL;
    BOOL matches;
    if ( !xuser_current_account_binding( &current_xuid, current_store, current_xbox ) ) return FALSE;
    current_generation = xuser_identity_generation();
    if ( current_xuid != xuid || current_generation != generation || !generation ||
         strcmp( current_store, store ) || strcmp( current_xbox, xbox ) )
        return FALSE;
    if ( FAILED( xodus_store_license_session_binding( &current_session ) ) || !current_session ) return FALSE;
    matches = !strcmp( current_session, session );
    free( current_session );
    return matches;
}

static BOOL xstore_prefetch_env_configured( void )
{
    char value[2];
    return GetEnvironmentVariableA( "XODUS_BRIDGE_PORT", value, sizeof( value ) ) ||
           GetEnvironmentVariableA( "XODUS_BRIDGE_KEY", value, sizeof( value ) ) ||
           GetEnvironmentVariableA( "XODUS_SOCKET", value, sizeof( value ) );
}

static BOOL xstore_prefetch_id_at( IJsonArray *array, UINT32 index, char out[13] )
{
    HSTRING value = NULL;
    const WCHAR *text;
    UINT32 length, i;
    BOOL valid;
    if ( FAILED( array->GetStringAt( index, &value ) ) ) return FALSE;
    text = WindowsGetStringRawBuffer( value, &length );
    valid = length == 12;
    for ( i = 0; valid && i < 12; i++ )
        valid = ( text[i] >= L'A' && text[i] <= L'Z' ) || ( text[i] >= L'0' && text[i] <= L'9' );
    if ( valid )
    {
        for ( i = 0; i < 12; i++ ) out[i] = ( char )text[i];
        out[12] = 0;
    }
    WindowsDeleteString( value );
    return valid;
}

static HRESULT xstore_prefetch_bool( IJsonObject *object, const WCHAR *name, bool *out )
{
    HSTRING key = NULL;
    IJsonValue *value = NULL;
    JsonValueType type;
    HRESULT hr = WindowsCreateString( name, wcslen( name ), &key );
    *out = false;
    if ( FAILED( hr ) ) return hr;
    hr = object->GetNamedValue( key, &value );
    WindowsDeleteString( key );
    if ( FAILED( hr ) || !value ) return E_UNEXPECTED;
    hr = value->get_ValueType( &type );
    if ( SUCCEEDED( hr ) && type == JsonValueType_Boolean ) hr = value->GetBoolean( out );
    else hr = E_UNEXPECTED;
    value->Release();
    return hr;
}

/* The public Store lookup used by XStoreQueryAssociatedProducts. It only
 * supplies candidate product IDs; entitled_fetch still has to verify any
 * resulting ownership against the signed current-title receipt. */
static BOOL xstore_prefetch_related( char covered[ENTITLED_MAX_PRODUCTS][13], UINT32 *covered_count,
                                     const char *parent, const char *market, const char *language )
{
    UINT64 skip = 0;
    constexpr unsigned page_size = 25;
    UINT32 pages = 0;
    for ( ;; )
    {
        WCHAR path[2048];
        BYTE *bytes = NULL;
        SIZE_T length = 0;
        IJsonObject *document = NULL;
        IJsonArray *big_ids = NULL;
        UINT32 count = 0, i;
        bool has_more = false;
        HRESULT hr = E_UNEXPECTED;
        if ( pages++ >= 64 || *covered_count >= ENTITLED_MAX_PRODUCTS ) return FALSE;
        if ( swprintf( path, ARRAY_SIZE( path ),
                       L"/v7/products/lookup?value=%hs&market=%hs&languages=%hs&$top=%u&$skip=%llu"
                       L"&fieldsTemplate=StoreSDK&actionFilter=Purchase&alternateId=SellableBy",
                       parent, market, language, page_size, ( unsigned long long )skip ) < 0 )
            return FALSE;
        if ( FAILED( receipt_public_get( L"displaycatalog.mp.microsoft.com", path, 2 * 1024 * 1024, &bytes,
                                         &length ) ) )
            goto next;
        if ( FAILED( hr = receipt_json( bytes, length, &document ) ) ||
             FAILED( receipt_get_array( document, L"BigIds", &big_ids ) ) || !big_ids ||
             FAILED( receipt_array_size( big_ids, &count ) ) || count > page_size ||
             FAILED( xstore_prefetch_bool( document, L"HasMorePages", &has_more ) ) )
            goto next;
        for ( i = 0; i < count; i++ )
        {
            char id[13];
            UINT32 j;
            if ( !xstore_prefetch_id_at( big_ids, i, id ) ) goto next;
            for ( j = 0; j < *covered_count; j++ )
                if ( !strcmp( covered[j], id ) ) break;
            if ( j == *covered_count )
            {
                if ( *covered_count == ENTITLED_MAX_PRODUCTS ) goto next;
                memcpy( covered[( *covered_count )++], id, 13 );
            }
        }
        if ( big_ids ) big_ids->Release();
        if ( document ) document->Release();
        big_ids = NULL;
        document = NULL;
        free( bytes );
        if ( !has_more ) return TRUE;
        /* BigIds is filtered; even an empty SKU window consumes a full page. */
        skip += page_size;
        continue;
    next:
        if ( big_ids ) big_ids->Release();
        if ( document ) document->Release();
        free( bytes );
        return FALSE;
    }
}

static HRESULT xstore_prefetch_build_request( char **out, char covered[ENTITLED_MAX_PRODUCTS][13],
                                              UINT32 *covered_count, BOOL *discovery_complete )
{
    const char *parent = GetStoreProductId();
    char language[128] = "en-US", market[16] = "US", kind[16];
    WCHAR locale[85], country[16];
    xmlDocPtr doc = NULL;
    xmlNodePtr root;
    xmlChar *bytes = NULL;
    int size;
    UINT32 i;
    HRESULT hr = E_UNEXPECTED;
    *out = NULL;
    *covered_count = 0;
    *discovery_complete = FALSE;
    if ( !entitled_id( parent ) ) return E_GAME_MISSING_GAME_CONFIG;
    if ( GetUserDefaultLocaleName( locale, ARRAY_SIZE( locale ) ) )
        WideCharToMultiByte( CP_UTF8, 0, locale, -1, language, sizeof( language ), NULL, NULL );
    if ( GetLocaleInfoEx( LOCALE_NAME_USER_DEFAULT, LOCALE_SISO3166CTRYNAME, country, ARRAY_SIZE( country ) ) )
        WideCharToMultiByte( CP_UTF8, 0, country, -1, market, sizeof( market ), NULL, NULL );
    if ( strlen( parent ) != 12 ) return E_UNEXPECTED;
    memcpy( covered[( *covered_count )++], parent, 13 );
    for ( i = 0; i < entitled_related_count; i++ )
    {
        UINT32 j;
        if ( !entitled_id( entitled_related[i] ) || !strcmp( entitled_related[i], parent ) ) continue;
        for ( j = 0; j < *covered_count; j++ )
            if ( !strcmp( covered[j], entitled_related[i] ) ) break;
        if ( j == *covered_count && *covered_count < ENTITLED_MAX_PRODUCTS )
            memcpy( covered[( *covered_count )++], entitled_related[i], 13 );
    }
    *discovery_complete = xstore_prefetch_related( covered, covered_count, parent, market, language );
    if ( !( doc = xmlNewDoc( BAD_CAST "1.0" ) ) ) return E_OUTOFMEMORY;
    if ( !( root = xmlNewNode( NULL, BAD_CAST "Request" ) ) )
    {
        xmlFreeDoc( doc );
        return E_OUTOFMEMORY;
    }
    xmlDocSetRootElement( doc, root );
    snprintf( kind, sizeof( kind ), "%u", 31u );
    if ( !xmlNewTextChild( root, NULL, BAD_CAST "ParentProductId", BAD_CAST parent ) )
        goto done;
    for ( i = 0; i < *covered_count; i++ )
        if ( strcmp( covered[i], parent ) &&
             !xmlNewTextChild( root, NULL, BAD_CAST "ProductId", BAD_CAST covered[i] ) )
            goto done;
    if ( !xmlNewTextChild( root, NULL, BAD_CAST "ProductKinds", BAD_CAST kind ) ||
         !xmlNewTextChild( root, NULL, BAD_CAST "Market", BAD_CAST market ) ||
         !xmlNewTextChild( root, NULL, BAD_CAST "Language", BAD_CAST language ) )
        goto done;
    xmlDocDumpMemory( doc, &bytes, &size );
    if ( !bytes || size <= 0 || size > 60000 )
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    *out = strdup( ( char * )bytes );
    hr = *out ? S_OK : E_OUTOFMEMORY;
done:
    if ( bytes ) xmlFree( bytes );
    xmlFreeDoc( doc );
    return hr;
}

static DWORD WINAPI xstore_prefetch_worker( void *arg )
{
    HMODULE module = static_cast<HMODULE>( arg );
    struct entitled_snapshot *snapshot = NULL;
    char *request = NULL;
    char covered[ENTITLED_MAX_PRODUCTS][13]{};
    UINT32 covered_count = 0;
    BOOL discovery_complete = FALSE;
    LONG canceled = 0;
    HRESULT hr, com = CoInitializeEx( NULL, COINIT_MULTITHREADED );
    hr = xstore_prefetch_build_request( &request, covered, &covered_count, &discovery_complete );
    if ( SUCCEEDED( hr ) ) hr = entitled_fetch( request, &canceled, &snapshot, TRUE );
    free( request );
    if ( SUCCEEDED( hr ) && ( !snapshot || !snapshot->session_binding[0] ) ) hr = E_ACCESSDENIED;
    if ( SUCCEEDED( hr ) &&
         !xstore_prefetch_binding_matches( xstore_prefetch_state.bound_xuid, xstore_prefetch_state.bound_store,
                                           xstore_prefetch_state.bound_xbox, xstore_prefetch_state.bound_generation,
                                           snapshot->session_binding ) )
        hr = E_ACCESSDENIED;
    AcquireSRWLockExclusive( &xstore_prefetch_state.lock );
    if ( SUCCEEDED( hr ) )
    {
        xstore_prefetch_state.snapshot = snapshot;
        memcpy( xstore_prefetch_state.covered, covered, covered_count * 13 );
        xstore_prefetch_state.covered_count = covered_count;
        xstore_prefetch_state.discovery_complete = discovery_complete;
        memcpy( xstore_prefetch_state.bound_session, snapshot->session_binding,
                sizeof( xstore_prefetch_state.bound_session ) );
    }
    else if ( snapshot )
        entitled_snapshot_release( snapshot );
    xstore_prefetch_state.finished = 1;
    ReleaseSRWLockExclusive( &xstore_prefetch_state.lock );
    xodus_store_license_note( "store-prefetch-owned", hr );
    if ( SUCCEEDED( com ) ) CoUninitialize();
    FreeLibraryAndExitThread( module, 0 );
    return 0;
}

static void xstore_prefetch_begin( void )
{
    HANDLE thread;
    HMODULE module = NULL;
    UINT64 xuid = 0, generation;
    char store[17] = { 0 }, xbox[17] = { 0 };
    if ( InterlockedCompareExchange( &xstore_prefetch_state.started, 0, 0 ) ) return;
    if ( !xstore_prefetch_env_configured() || !entitled_id( GetStoreProductId() ) ) return;
    if ( !xuser_current_account_binding( &xuid, store, xbox ) ) return;
    generation = xuser_identity_generation();
    if ( !xuid || !generation ) return;
    if ( InterlockedCompareExchange( &xstore_prefetch_state.started, 1, 0 ) ) return;
    AcquireSRWLockExclusive( &xstore_prefetch_state.lock );
    xstore_prefetch_state.bound_xuid = xuid;
    xstore_prefetch_state.bound_generation = generation;
    memcpy( xstore_prefetch_state.bound_store, store, 17 );
    memcpy( xstore_prefetch_state.bound_xbox, xbox, 17 );
    ReleaseSRWLockExclusive( &xstore_prefetch_state.lock );
    if ( !GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                              reinterpret_cast<const WCHAR *>( &xstore_prefetch_worker ), &module ) )
        module = NULL;
    if ( !module || !( thread = CreateThread( NULL, 0, xstore_prefetch_worker, module, 0, NULL ) ) )
    {
        if ( module ) FreeLibrary( module );
        AcquireSRWLockExclusive( &xstore_prefetch_state.lock );
        xstore_prefetch_state.finished = 1;
        ReleaseSRWLockExclusive( &xstore_prefetch_state.lock );
        return;
    }
    CloseHandle( thread );
}

static struct entitled_snapshot *xstore_prefetch_take( const char *const ids[], UINT32 count,
                                                       BOOL check_coverage )
{
    struct entitled_snapshot *snapshot = NULL;
    UINT64 xuid = 0, generation = 0;
    char store[17] = { 0 }, xbox[17] = { 0 }, session[257] = { 0 };
    xstore_prefetch_begin();
    if ( !InterlockedCompareExchange( &xstore_prefetch_state.started, 0, 0 ) ) return NULL;
    AcquireSRWLockExclusive( &xstore_prefetch_state.lock );
    if ( xstore_prefetch_state.finished && xstore_prefetch_state.snapshot &&
         xstore_prefetch_state.snapshot->proof_until > ( UINT64 )time( NULL ) &&
         xstore_prefetch_state.snapshot->valid_until > ( UINT64 )time( NULL ) )
    {
        BOOL covered = TRUE;
        UINT32 i, j;
        if ( check_coverage )
        {
            for ( i = 0; covered && i < count; i++ )
            {
                BOOL found = FALSE;
                for ( j = 0; !found && j < xstore_prefetch_state.covered_count; j++ )
                    found = !strcmp( ids[i], xstore_prefetch_state.covered[j] );
                covered = found;
            }
        }
        if ( covered )
        {
            snapshot = xstore_prefetch_state.snapshot;
            InterlockedIncrement( &snapshot->refs );
            xuid = xstore_prefetch_state.bound_xuid;
            generation = xstore_prefetch_state.bound_generation;
            memcpy( store, xstore_prefetch_state.bound_store, 17 );
            memcpy( xbox, xstore_prefetch_state.bound_xbox, 17 );
            memcpy( session, xstore_prefetch_state.bound_session, sizeof( session ) );
        }
    }
    ReleaseSRWLockExclusive( &xstore_prefetch_state.lock );
    if ( snapshot &&
         !xstore_prefetch_binding_matches( xuid, store, xbox, generation, session ) )
    {
        entitled_snapshot_release( snapshot );
        snapshot = NULL;
    }
    return snapshot;
}

/* Returns a referenced prefetched snapshot only if it is already ready and
 * still holds a signed proof, a live result window, the same game account
 * generation, and the current backend license-session binding. Caller must
 * release it. A running prefetch never delays the caller. */
static struct entitled_snapshot *xstore_prefetch_acquire( void )
{
    return xstore_prefetch_take( NULL, 0, FALSE );
}

/* Uses the shared snapshot for XStoreQueryProducts only if it is already
 * finished and every requested product was covered by the prefetch request.
 * An unfinished or partial prefetch immediately yields to the live path. */
static struct entitled_snapshot *xstore_prefetch_query_snapshot( const char *const ids[], UINT32 count )
{
    return xstore_prefetch_take( ids, count, TRUE );
}
