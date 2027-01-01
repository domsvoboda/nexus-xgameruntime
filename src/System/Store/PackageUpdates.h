/* SPDX-License-Identifier: LGPL-2.1-or-later
 * The existing service verifies one installed version at a time. A successful
 * empty result requires a positive check for every package of this title. */
struct store_update_list
{
    struct item { char store[13]; XVersion version; } items[257];
    UINT count;
    HRESULT error;
};

/* Match the package identifier, not the Store product. Copy the version and
 * Store ID during enumeration; no pointer from the caller escapes Begin. */
struct store_update_selection
{
    const char **ids;
    store_update_list *list;
    XPackageKind kind;
};

static BOOLEAN WINAPI store_updates_match( void *arg, const XPackageDetails *details )
{
    auto &selection = *static_cast<store_update_selection *>( arg );
    auto &list = *selection.list;
    if ( !details || !details->packageIdentifier ) return TRUE;
    for ( UINT i = 0; i < list.count; ++i )
    {
        if ( stricmp( selection.ids[i], details->packageIdentifier ) ) continue;
        auto &item = list.items[i];
        if ( item.store[0] || details->kind != selection.kind || details->installing || !entitled_id( details->storeId ) )
        {
            list.error = HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
            return FALSE;
        }
        memcpy( item.store, details->storeId, sizeof( item.store ) );
        item.version = details->version;
    }
    return TRUE;
}

template<class Package>
static HRESULT store_updates_select( Package *package, store_update_list &list, const char **ids, SIZE_T count )
{
    if ( !ids || count > ARRAY_SIZE( list.items ) ) return E_INVALIDARG;
    if ( !count ) return S_OK; // Explicit empty selection, not a check of the game or its DLC.
    const char *unique[ARRAY_SIZE( list.items )];
    for ( SIZE_T i = 0; i < count; ++i )
    {
        if ( !ids[i] ) return E_INVALIDARG;
        if ( strnlen( ids[i], 33 ) != 32 || strspn( ids[i], "0123456789abcdefABCDEF" ) != 32 )
            return E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER;
        UINT j = 0;
        while ( j < list.count && stricmp( unique[j], ids[i] ) ) ++j;
        if ( j == list.count ) unique[list.count++] = ids[i];
    }
    for ( auto kind : { XPackageKind::Game, XPackageKind::Content } )
    {
        store_update_selection selection{ unique, &list, kind };
        HRESULT hr = package->XPackageEnumeratePackages( kind, XPackageEnumerationScope::ThisAndRelated, &selection,
                                                         store_updates_match );
        if ( FAILED( hr ) ) return hr;
        if ( FAILED( list.error ) ) return list.error;
    }
    for ( UINT i = 0; i < list.count; ++i )
        if ( !list.items[i].store[0] ) return E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER;
    return S_OK;
}

static BOOLEAN WINAPI store_updates_package( void *arg, const XPackageDetails *details )
{
    auto &list = *static_cast<store_update_list *>( arg );
    if ( !details || details->installing || !entitled_id( details->storeId ) ||
         details->kind != ( list.count ? XPackageKind::Content : XPackageKind::Game ) ||
         list.count == ARRAY_SIZE( list.items ) )
    {
        list.error = HRESULT_FROM_WIN32( ERROR_NOT_SUPPORTED );
        return FALSE;
    }
    auto &item = list.items[list.count++];
    memcpy( item.store, details->storeId, sizeof( item.store ) );
    item.version = details->version;
    return TRUE;
}

template<class Package>
static HRESULT store_updates_collect( Package *package, store_update_list &list )
{
    for ( auto kind : { XPackageKind::Game, XPackageKind::Content } )
    {
        HRESULT hr = package->XPackageEnumeratePackages( kind, XPackageEnumerationScope::ThisOnly, &list,
                                                         store_updates_package );
        if ( FAILED( hr ) ) return hr;
        if ( FAILED( list.error ) ) return list.error;
        if ( !list.count ) return HRESULT_FROM_WIN32( ERROR_NOT_SUPPORTED );
    }
    return S_OK;
}

template<class Check>
static HRESULT store_updates_check( const store_update_list &list, Check check )
{
    if ( !list.count || FAILED( list.error ) ) return E_INVALIDARG;
    for ( UINT i = 0; i < list.count; ++i )
    {
        const auto &item = list.items[i];
        const auto &v = item.version;
        char request[256];
        int size = snprintf( request, sizeof( request ),
            "<Request><ProductId>%s</ProductId><InstalledVersion>%u.%u.%u.%u</InstalledVersion></Request>",
            item.store, v.major, v.minor, v.build, v.revision );
        if ( size <= 0 || ( SIZE_T )size >= sizeof( request ) ) return E_INVALIDARG;
        HRESULT hr = check( request, ( SIZE_T )size );
        if ( hr != S_OK ) return FAILED( hr ) ? hr : E_FAIL;
    }
    return S_OK;
}

static const char store_updates_identity[] = "XStorePackageUpdates";

struct store_updates_context
{
    LONG refs;
    LONG canceled, terminal, started;
    bool empty_selection;
    XStoreContextHandle store;
    UINT64 serial;
    store_update_list packages;
    IXThreadingImpl *threading;
    XAsyncBlock *async;
};

static void store_updates_release( struct store_updates_context *context )
{
    if ( !InterlockedDecrement( &context->refs ) )
    {
        ( context->threading )->Release();
        free( context );
    }
}

static xmlNodePtr store_updates_child( xmlNodePtr root, const char *name )
{
    xmlNodePtr child, match = nullptr;
    for ( child = root ? root->children : NULL; child; child = child->next )
        if ( child->type == XML_ELEMENT_NODE && !strcmp( ( char * )child->name, name ) )
        {
            if ( match || child->ns || !child->children || child->children->type != XML_TEXT_NODE || child->children->next )
                return nullptr;
            match = child;
        }
    return match;
}

static HRESULT store_updates_response( const char *response, UINT16 size )
{
    xmlDocPtr document;
    xmlNodePtr root;
    xmlChar *value;
    char *end;
    HRESULT hr = E_FAIL;
    if ( !response || !size || memchr( response, 0, size ) || !( document = xmlReadMemory( response, size, NULL, NULL,
                                      XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING ) ) )
        return E_FAIL;
    root = xmlDocGetRootElement( document );
    if ( !root || root->ns || !xmlStrEqual( root->name, BAD_CAST "Response" ) || document->intSubset || document->extSubset )
        goto done;
    if ( !( value = xmlNodeGetContent( store_updates_child( root, "HResult" ) ) ) ) goto done;
    errno = 0;
    hr = strtoul( ( char * )value, &end, 10 );
    if ( errno || value[0] < '0' || value[0] > '9' || *end || ( SUCCEEDED( hr ) && hr != S_OK ) ) hr = E_FAIL;
    xmlFree( value );
    if ( FAILED( hr ) ) goto done;
    hr = E_FAIL;
    if ( !( value = xmlNodeGetContent( store_updates_child( root, "Checked" ) ) ) ) goto done;
    if ( strcmp( ( char * )value, "true" ) )
    {
        xmlFree( value );
        goto done;
    }
    xmlFree( value );
    if ( !( value = xmlNodeGetContent( store_updates_child( root, "Count" ) ) ) ) goto done;
    if ( !strcmp( ( char * )value, "0" ) ) hr = S_OK;
    xmlFree( value );
done:
    xmlFreeDoc( document );
    return hr;
}

static void store_updates_complete( store_updates_context *context, XAsyncBlock *async, HRESULT hr )
{
    // Cancel can complete synchronously while the worker still owns the IPC.
    // The losing side must not touch the caller's possibly reused async block.
    if ( !InterlockedCompareExchange( &context->terminal, 1, 0 ) )
        context->threading->XAsyncComplete( async, hr, 0 );
}

static DWORD WINAPI XStorePackageUpdatesWorker( void *arg )
{
    store_updates_context *context = static_cast<store_updates_context *>( arg );
    const auto deadline = GetTickCount64() + 60000;
    const auto current = [&]( DWORD &remaining ) -> HRESULT {
        UINT64 xuid, serial;
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) return E_ABORT;
        if ( FAILED( entitled_store_identity( context->store, &xuid, &serial ) ) || serial != context->serial )
            return E_INVALIDARG;
        const auto now = GetTickCount64();
        if ( now >= deadline ) return HRESULT_FROM_WIN32( ERROR_TIMEOUT );
        remaining = static_cast<DWORD>( deadline - now );
        return S_OK;
    };
    DWORD remaining;
    HRESULT hr = context->empty_selection ? S_OK : store_updates_check( context->packages, [&]( const char *request, SIZE_T length ) -> HRESULT {
        HRESULT result = current( remaining );
        if ( FAILED( result ) ) return result;
        char *response = nullptr;
        UINT16 size = 0;
        result = xodus_store_package_updates_xml( request, length, &response, &size, remaining, &context->canceled );
        if ( result == S_OK ) result = response && size ? store_updates_response( response, size ) : E_FAIL;
        free( response );
        return result;
    } );
    // Each successful reply is checked again before the next request. The
    // last reply (including a transport or service error) needs the same check.
    HRESULT status = current( remaining );
    store_updates_complete( context, context->async, FAILED( status ) ? status : hr );
    store_updates_release( context );
    return 0;
}

static HRESULT WINAPI store_updates_provider( XAsyncOp op, const XAsyncProviderData *data )
{
    store_updates_context *context = static_cast<store_updates_context *>( data->context );
    HANDLE worker;
    switch ( op )
    {
    case XAsyncOp::Begin:
        return ( context->threading )->XAsyncSchedule( data->async, 0 );
    case XAsyncOp::DoWork:
        if ( InterlockedCompareExchange( &context->started, 1, 0 ) ) return E_PENDING;
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) return E_ABORT;
        context->async = data->async;
        InterlockedIncrement( &context->refs );
        if ( !( worker = CreateThread( NULL, 0, XStorePackageUpdatesWorker, context, 0, NULL ) ) )
        {
            HRESULT hr = HRESULT_FROM_WIN32( GetLastError() );
            store_updates_release( context );
            return hr;
        }
        CloseHandle( worker );
        return E_PENDING;
    case XAsyncOp::Cancel:
        InterlockedExchange( &context->canceled, 1 );
        store_updates_complete( context, data->async, E_ABORT );
        break;
    case XAsyncOp::Cleanup:
        store_updates_release( context );
        break;
    default:
        break;
    }
    return S_OK;
}
