/*
 * Xbox Game runtime Library
 *  GDK Component: System API -> XPackage
 *
 * Copyright 2026 Olivia Ryan
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "XPackage.h"
#include "../Runtime/Configuration.h"
#include "../Runtime/DlcDiagnostics.h"
#include <mutex>
#include <string.h>

#include "Package/Content.h"
#include "Package/Chunks.h"
#include "Package/Features.h"
#include "Package/Monitors.h"
#include "Threading/AsyncIdentity.h"
#include "Package/InstalledEvents.h"
#include "Package/Mount.h"

static HRESULT enumerate_current_package( XPackageKind, XPackageEnumerationScope, void *,
                                          XPackageEnumerationCallback * );
/* The package's own identifier, taken from the layout file beside it.
 *
 * Every package ships a layout_<guid>.xml at its root, and that guid without
 * its dashes is the 32 characters a caller asks for here -- titles pass a
 * bufferSize of 33, which is those characters and a terminator.
 *
 * Refusing left the buffer untouched, so titles built monitors for a package
 * identified as "" and died (the engine's GDKPackageChunkInstall raises a
 * LowLevelFatalError on this failure).
 *
 * The root is not always where the executable is -- Unreal ships its binary
 * several directories down -- so walk up until the layout turns up, the same
 * way the game config is found. */
static HRESULT package_identifier( char *buffer, SIZE_T bufferSize )
{
    WCHAR path[MAX_PATH];
    WCHAR *sep;

    if ( !GetModuleFileNameW( NULL, path, ARRAY_SIZE( path ) ) ) return E_FAIL;
    if ( !( sep = wcsrchr( path, '\\' ) ) ) return E_FAIL;
    *sep = 0;

    for ( ;; )
    {
        WCHAR pattern[MAX_PATH];
        WIN32_FIND_DATAW data;
        HANDLE find;

        if ( wcslen( path ) + ARRAY_SIZE( L"\\layout_*.xml" ) > ARRAY_SIZE( pattern ) ) return E_FAIL;
        wcscpy( pattern, path );
        wcscat( pattern, L"\\layout_*.xml" );

        if ( ( find = FindFirstFileW( pattern, &data ) ) != INVALID_HANDLE_VALUE )
        {
            const WCHAR *guid = data.cFileName + ARRAY_SIZE( L"layout_" ) - 1;
            SIZE_T used = 0;

            for ( ; *guid && *guid != '.'; guid++ )
            {
                if ( *guid == '-' ) continue;
                if ( used + 1 >= bufferSize )
                {
                    FindClose( find );
                    return E_NOT_SUFFICIENT_BUFFER;
                }
                buffer[used++] = ( char )*guid;
            }
            buffer[used] = 0;
            FindClose( find );
            return used ? S_OK : E_FAIL;
        }

        if ( !( sep = wcsrchr( path, '\\' ) ) ) return E_FAIL;
        *sep = 0;
    }
}

HRESULT WINAPI XPackageImpl::XPackageGetCurrentProcessPackageIdentifier( SIZE_T bufferSize, char *buffer )
{
    if ( !buffer ) return E_INVALIDARG;
    if ( !bufferSize ) return E_NOT_SUFFICIENT_BUFFER;
    if ( bufferSize >= 33 ) return package_identifier( buffer, bufferSize );
    // Resolve first. A short public buffer must not receive a partial ID or
    // turn a missing layout into a successful query. Internal lookups stay strict.
    char id[33];
    HRESULT hr = package_identifier( id, sizeof( id ) );
    if ( FAILED( hr ) ) return hr;
    const SIZE_T length = strlen( id );
    if ( bufferSize == length ) return E_NOT_SUFFICIENT_BUFFER;
    if ( bufferSize < length ) buffer[0] = 0;
    else memcpy( buffer, id, length + 1 );
    return S_OK;
}

BOOLEAN WINAPI XPackageImpl::XPackageIsPackagedProcess()
{

    /* Everything reaching this runtime came out of an MSIX package and is run
     * beside the appxmanifest and MicrosoftGame.config that describe it.
     * Answering FALSE sends a title down its unpackaged path (Deep Rock
     * Galactic asked twice and then put up its own crash dialog). */
    return TRUE;
}

HRESULT WINAPI XPackageImpl::XPackageCreateInstallationMonitor( const char *packageIdentifier, UINT32 selectorCount,
                                                                XPackageChunkSelector *selectors,
                                                                UINT32 minimumUpdateIntervalMs, XTaskQueueHandle queue,
                                                                XPackageInstallationMonitorHandle *installationMonitor )
{

    return installation_create( packageIdentifier, selectorCount, selectors, minimumUpdateIntervalMs, queue,
                                installationMonitor );
}

void WINAPI
XPackageImpl::XPackageCloseInstallationMonitorHandle( XPackageInstallationMonitorHandle installationMonitor )
{

    installation_close( installationMonitor );
}

void WINAPI XPackageImpl::XPackageGetInstallationProgress( XPackageInstallationMonitorHandle installationMonitor,
                                                           XPackageInstallationProgress *progress )
{
    struct installation_monitor *impl;

    if ( !progress ) return;

    memset( progress, 0, sizeof( *progress ) );
    if ( !( impl = installation_acquire( installationMonitor ) ) ) return;
    AcquireSRWLockShared( &installation_lock );
    *progress = impl->progress;
    ReleaseSRWLockShared( &installation_lock );
    installation_release( impl );
}

BOOLEAN WINAPI XPackageImpl::XPackageUpdateInstallationMonitor( XPackageInstallationMonitorHandle installationMonitor )
{
    struct installation_monitor *impl = installation_acquire( installationMonitor );
    if ( !impl ) return FALSE;
    const BOOLEAN changed = installation_refresh( impl );
    installation_notify( impl );
    installation_schedule( impl );
    installation_release( impl );
    return changed;
}

HRESULT WINAPI XPackageImpl::XPackageRegisterInstallationProgressChanged(
    XPackageInstallationMonitorHandle installationMonitor, void *context,
    XPackageInstallationProgressCallback *callback, XTaskQueueRegistrationToken *token )
{
    return installation_register( installationMonitor, context, callback, token );
}

BOOLEAN WINAPI XPackageImpl::XPackageUnregisterInstallationProgressChanged(
    XPackageInstallationMonitorHandle installationMonitor, XTaskQueueRegistrationToken token, BOOLEAN wait )
{
    return installation_unregister( installationMonitor, token, wait );
}

HRESULT WINAPI XPackageImpl::XPackageGetUserLocale( SIZE_T localeSize, char *locale )
{
    char requested[LOCALE_NAME_MAX_LENGTH];
    WCHAR user_locale[LOCALE_NAME_MAX_LENGTH];
    DWORD length;
    INT converted;

    if ( !locale ) return E_INVALIDARG;
    if ( !localeSize ) return E_NOT_SUFFICIENT_BUFFER;

    /* The launcher selects a locale declared by the installed package. */
    length = GetEnvironmentVariableA( "XODUS_PACKAGE_LOCALE", requested, sizeof( requested ) );
    if ( length >= sizeof( requested ) ) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    if ( !length )
    {
        if ( !GetUserDefaultLocaleName( user_locale, ARRAY_SIZE( user_locale ) ) )
            return HRESULT_FROM_WIN32( GetLastError() );
        converted = WideCharToMultiByte( CP_UTF8, 0, user_locale, -1, requested, sizeof( requested ), NULL, NULL );
        if ( !converted ) return HRESULT_FROM_WIN32( GetLastError() );
        length = converted - 1;
    }
    // Desktop XGR returns an empty string when the text itself cannot fit.
    // A buffer fitting just the text but not the terminator is a different case.
    if ( localeSize < length )
    {
        locale[0] = 0;
        return S_OK;
    }
    if ( localeSize == length ) return E_NOT_SUFFICIENT_BUFFER;
    memcpy( locale, requested, length + 1 );
    return S_OK;
}

/* Host-bound WinGDK projections take precedence. Without a projection, keep
 * legacy results except for a single numeric ID absent from a verified layout. */
HRESULT WINAPI XPackageImpl::XPackageFindChunkAvailability( const char *packageIdentifier, UINT32 selectorCount,
                                                            XPackageChunkSelector *selectors,
                                                            XPackageChunkAvailability *availability )
{
    if ( !availability || !packageIdentifier || selectorCount > CHUNKS_MAX || ( selectorCount && !selectors ) )
        return E_INVALIDARG;
    *availability = XPackageChunkAvailability::Unavailable;
    XPackageChunkSelector single{};
    char identifier[33];
    if ( selectorCount == 1 && selectors && packageIdentifier )
    {
        /* Preserve the legacy probe for titles passing an opaque selector.
         * Do not inspect even its type until the bounded read succeeds. */
        const DWORD saved = GetLastError();
        SIZE_T bytes;
        bool readable = ReadProcessMemory( GetCurrentProcess(), selectors, &single, sizeof( single ), &bytes ) &&
                        bytes == sizeof( single ) &&
                        ReadProcessMemory( GetCurrentProcess(), packageIdentifier, identifier, sizeof( identifier ), &bytes ) &&
                        bytes == sizeof( identifier ) && !identifier[32];
        SetLastError( saved );
        if ( !readable ) return E_INVALIDARG;
        selectors = &single;
        packageIdentifier = identifier;
    }
    if ( selectorCount && selectorCount <= CHUNKS_MAX && selectors &&
         chunk_alias_bound_package( packageIdentifier ) &&
         std::any_of( selectors, selectors + selectorCount,
                      []( const XPackageChunkSelector &s ) { return s.type == XPackageChunkSelectorType::Chunk; } ) )
    {
        struct chunk_snapshot *snapshot;
        /* Disappearing metadata cannot make a previously bound numeric
         * selection ready. Non-numeric selectors retain the legacy behavior. */
        *availability = XPackageChunkAvailability::Unavailable;
        const HRESULT hr = chunks_load( packageIdentifier, FALSE, &snapshot, selectorCount, selectors );
        if ( SUCCEEDED( hr ) )
        {
            if ( snapshot->numeric_projection_bound )
            {
                *availability = snapshot->registration;
                for ( UINT i = 0; i < selectorCount; ++i )
                {
                    if ( selectors[i].type != XPackageChunkSelectorType::Chunk ) continue;
                    const auto *end = snapshot->chunks + snapshot->count;
                    const auto *chunk = std::find_if( snapshot->chunks, snapshot->chunks + snapshot->count,
                        [&]( const installed_chunk &entry ) { return entry.id == selectors[i].chunkId; } );
                    *availability = std::max( *availability, chunk == end ? XPackageChunkAvailability::Unavailable
                                                                        : chunk->availability );
                }
            }
            chunks_free( snapshot );
        }
    }
    else if ( selectorCount != 1 || selectors[0].type != XPackageChunkSelectorType::Chunk )
    {
        installation_monitor *selection;
        HRESULT hr = installation_prepare( packageIdentifier, selectorCount, selectors, 0, &selection );
        if ( FAILED( hr ) ) return hr;
        XPackageInstallationProgress progress{};
        selection->require_payload = !selectorCount;
        hr = installation_snapshot( selection, &progress );
        installation_release( selection );
        if ( FAILED( hr ) ) return hr;
        *availability = progress.completed ? XPackageChunkAvailability::Ready : XPackageChunkAvailability::Unavailable;
    }
    else
    {
        const DWORD last_error = GetLastError();
        struct chunk_snapshot *snapshot = nullptr;
        const HRESULT hr = chunks_load( identifier, FALSE, &snapshot, 1, &single );
        if ( SUCCEEDED( hr ) )
        {
            /* The legacy single-ID probe accepts a placeholder only for the
             * running title, never on a failed load or for a discovered package. */
            char current[33];
            if ( !snapshot->count && !snapshot->numeric_projection_bound &&
                 SUCCEEDED( package_identifier( current, sizeof( current ) ) ) && !stricmp( identifier, current ) )
                *availability = snapshot->registration;
            if ( snapshot->count && !snapshot->numeric_projection_bound )
            {
                const auto *begin = snapshot->chunks;
                const auto *end = begin + snapshot->count;
                const auto *chunk = std::find_if( begin, end, [&]( const installed_chunk &entry ) { return entry.id == single.chunkId; } );
                *availability = chunk == end ? XPackageChunkAvailability::Unavailable :
                                std::max( snapshot->registration, chunk->availability );
            }
            chunks_free( snapshot );
        }
        SetLastError( last_error );
        return hr;
    }
    return S_OK;
}

HRESULT WINAPI XPackageImpl::XPackageEnumerateChunkAvailability( const char *packageIdentifier,
                                                                 XPackageChunkSelectorType type, void *context,
                                                                 XPackageChunkAvailabilityCallback *callback )
{

    return enumerate_installed_chunks( packageIdentifier, type, context, callback );
}

/* Installation evidence only, never an ownership or download assertion. Content
 * lookup validates its layout and declared payload. For the current executable,
 * also require matching on-disk config/Appx identity and a readable layout. */
static HRESULT installed_chunk_package( const char *identifier )
{
    struct content_game current;
    struct content_package *package;
    WCHAR path[MAX_PATH], file[MAX_PATH], *sep;
    char store[13];
    HRESULT hr;
    if ( !chunks_identifier( identifier ) ) return E_INVALIDARG;

    hr = xpackage_query_content_store( identifier, sizeof( store ), store );
    if ( hr != E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER ) return hr;
    if ( !GetModuleFileNameW( NULL, path, ARRAY_SIZE( path ) ) || !( sep = wcsrchr( path, '\\' ) ) )
        return E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER;
    *sep = 0;
    current = GetContentConfiguration();
    if ( !( package = static_cast<std::remove_reference_t<decltype( package )>>( calloc( 1, sizeof( *package ) ) ) ) )
        return E_OUTOFMEMORY;
    for ( ;; )
    {
        if ( !content_join( path, L"MicrosoftGame.config", file ) ) break;
        if ( GetFileAttributesW( file ) != INVALID_FILE_ATTRIBUTES )
        {
            if ( content_load( path, package ) && !package->content && !strcmp( current.identity, package->identity ) &&
                 !strcmp( current.publisher, package->publisher_id ) && !strcmp( current.store, package->store ) &&
                 content_load_layout( package ) && !stricmp( identifier, package->identifier ) )
                hr = S_OK;
            break;
        }
        if ( !( sep = wcsrchr( path, '\\' ) ) || sep <= path + 2 ) break;
        *sep = 0;
    }
    free( package );
    /* Discovery already validated the other game's identity and payload.
     * Do not turn publisher scope into a content or license lookup. */
    return hr == E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER ? chunks_resolve( identifier, path, nullptr, true ) : hr;
}

HRESULT WINAPI XPackageImpl::XPackageChangeChunkInstallOrder( const char *packageIdentifier, UINT32 selectorCount,
                                                              XPackageChunkSelector *selectors )
{
    UINT i;

    if ( selectorCount && !selectors ) return E_INVALIDARG;
    for ( i = 0; i < selectorCount; i++ )
    {
        switch ( selectors[i].type )
        {
        case XPackageChunkSelectorType::Chunk:
            break;
        case XPackageChunkSelectorType::Language:
        case XPackageChunkSelectorType::Tag:
        case XPackageChunkSelectorType::Feature:
            if ( !selectors[i].language || !selectors[i].language[0] ) return E_INVALIDARG;
            break;
        default:
            return E_INVALIDARG;
        }
    }
    /* Extracted packages are installed in full before launch. The SDK ignores
     * chunks already installed or not scheduled by intelligent delivery, so no
     * queue mutation is needed. Unknown installations must still fail. */
    return installed_chunk_package( packageIdentifier );
}

HRESULT WINAPI XPackageImpl::XPackageInstallChunks( const char *packageIdentifier, UINT32 selectorCount,
                                                    XPackageChunkSelector *selectors, UINT32 minimumUpdateIntervalMs,
                                                    BOOLEAN suppressUserConfirmation, XTaskQueueHandle queue,
                                                    XPackageInstallationMonitorHandle *installationMonitor )
{

    return installation_create( packageIdentifier, selectorCount, selectors, minimumUpdateIntervalMs, queue,
                                installationMonitor, true );
}

static const char install_chunks_identity{};
struct install_chunks_async
{
    installation_monitor *selection{};
    XPackageInstallationMonitorHandle monitor{};
    LONG canceled{};
};

static HRESULT WINAPI install_chunks_provider( XAsyncOp op, const XAsyncProviderData *data )
{
    auto context = static_cast<install_chunks_async *>( data->context );
    switch ( op )
    {
    case XAsyncOp::Begin:
        return x_threading_impl->XAsyncSchedule( data->async, 0 );
    case XAsyncOp::DoWork:
    {
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) return E_ABORT;
        HRESULT hr = installation_start( context->selection, data->async->queue, &context->monitor, true );
        context->selection = nullptr;
        if ( InterlockedCompareExchange( &context->canceled, 0, 0 ) ) return E_ABORT;
        if ( FAILED( hr ) ) return hr;
        x_threading_impl->XAsyncComplete( data->async, S_OK, sizeof( context->monitor ) );
        return E_PENDING;
    }
    case XAsyncOp::Cancel:
        InterlockedExchange( &context->canceled, TRUE );
        return S_OK;
    case XAsyncOp::GetResult:
        if ( !context->monitor || !data->buffer || data->bufferSize < sizeof( context->monitor ) ) return E_INVALIDARG;
        memcpy( data->buffer, &context->monitor, sizeof( context->monitor ) );
        context->monitor = nullptr;
        return S_OK;
    case XAsyncOp::Cleanup:
        if ( context->selection ) installation_release( context->selection );
        if ( context->monitor ) installation_close( context->monitor );
        delete context;
        return S_OK;
    default:
        return E_NOTIMPL;
    }
}

HRESULT WINAPI XPackageImpl::XPackageInstallChunksAsync( const char *packageIdentifier, UINT32 selectorCount,
                                                         XPackageChunkSelector *selectors,
                                                         UINT32 minimumUpdateIntervalMs,
                                                         BOOLEAN suppressUserConfirmation, XAsyncBlock *asyncBlock )
{

    if ( !asyncBlock ) return E_INVALIDARG;
    auto context = new ( std::nothrow ) install_chunks_async;
    if ( !context ) return E_OUTOFMEMORY;
    HRESULT hr = installation_prepare( packageIdentifier, selectorCount, selectors, minimumUpdateIntervalMs, &context->selection );
    if ( SUCCEEDED( hr ) )
        hr = x_threading_impl->XAsyncBegin( asyncBlock, context, &install_chunks_identity, "XPackageInstallChunksAsync",
                                           install_chunks_provider );
    if ( FAILED( hr ) )
    {
        if ( context->selection ) installation_release( context->selection );
        delete context;
    }
    return hr;
}

HRESULT WINAPI XPackageImpl::XPackageInstallChunksResult( XAsyncBlock *asyncBlock,
                                                          XPackageInstallationMonitorHandle *installationMonitor )
{

    if ( !installationMonitor ) return E_INVALIDARG;
    *installationMonitor = nullptr;
    HRESULT hr = nexus::GetAsyncStatusForIdentity( asyncBlock, &install_chunks_identity );
    if ( FAILED( hr ) ) return hr;
    return x_threading_impl->XAsyncGetResult( asyncBlock, &install_chunks_identity, sizeof( *installationMonitor ),
                                              installationMonitor, nullptr );
}

HRESULT WINAPI XPackageImpl::XPackageEstimateDownloadSize( const char *packageIdentifier, UINT32 selectorCount,
                                                           XPackageChunkSelector *selectors, UINT64 *downloadSize,
                                                           BOOLEAN *shouldPresentUserConfirmation )
{

    if ( !downloadSize ) return E_INVALIDARG;
    installation_monitor *selection;
    HRESULT hr = installation_prepare( packageIdentifier, selectorCount, selectors, 0, &selection );
    if ( FAILED( hr ) ) return hr;
    selection->require_payload = TRUE;
    XPackageInstallationProgress progress{};
    hr = installation_snapshot( selection, &progress );
    // An unresolved package cannot give meaning to a single numeric chunk.
    // Keep the installed-layout path and named selectors independent.
    if ( hr == E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER && selection->count == 1 &&
         selection->selectors[0].type == XPackageChunkSelectorType::Chunk ) hr = E_INVALIDARG;
    installation_release( selection );
    if ( FAILED( hr ) ) return hr;
    if ( !progress.completed ) return E_NOTIMPL;
    *downloadSize = 0;
    if ( shouldPresentUserConfirmation ) *shouldPresentUserConfirmation = FALSE;
    return S_OK;
}

HRESULT WINAPI XPackageImpl::XPackageUninstallChunks( const char *packageIdentifier, UINT32 selectorCount,
                                                      XPackageChunkSelector *selectors )
{
    /* Integer IDs alone are explicitly invalid for removal. No local file
     * deletion can substitute for the installer's required-chunk policy. */
    if ( !selectorCount ) return E_INVALIDARG;
    installation_monitor *selection;
    HRESULT hr = installation_prepare( packageIdentifier, selectorCount, selectors, 0, &selection );
    if ( FAILED( hr ) ) return hr;
    bool numeric = std::all_of( selection->selectors, selection->selectors + selection->count,
        []( const XPackageChunkSelector &s ) { return s.type == XPackageChunkSelectorType::Chunk; } );
    installation_release( selection );
    if ( numeric ) return E_INVALIDARG;
    return E_NOTIMPL;
}

HRESULT WINAPI XPackageImpl::XPackageEnumeratePackagesLegacy( XPackageKind kind, XPackageEnumerationScope scope,
                                                              void *context, XPackageEnumerationCallback *callback )
{

    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_LEGACY_ENTRY, S_OK, 0 );
    HRESULT hr = enumerate_current_package( kind, scope, context, callback );
    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_LEGACY_RETURN, hr, 0 );
    return hr;
}

HRESULT WINAPI XPackageImpl::XPackageRegisterPackageInstalledLegacy( XTaskQueueHandle queue, void *context,
                                                                     XPackageInstalledCallback *callback,
                                                                     XTaskQueueRegistrationToken *token )
{

    return installed_package_register( queue, context, callback, token );
}

BOOLEAN WINAPI XPackageImpl::XPackageUnregisterPackageInstalled( XTaskQueueRegistrationToken token, BOOLEAN wait )
{

    return installed_package_unregister( token, wait );
}

HRESULT WINAPI XPackageImpl::XPackageMountLegacy( const char *identifier, XPackageMountHandle *mount )
{

    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_MOUNT_LEGACY_ENTRY, S_OK, 0 );
    HRESULT hr = package_mount_legacy( identifier, mount );
    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_MOUNT_LEGACY_RETURN, hr, 0 );
    return hr;
}

HRESULT WINAPI XPackageImpl::XPackageGetMountPathSize( XPackageMountHandle mount, SIZE_T *pathSize )
{

    return package_mount_path_size( mount, pathSize );
}

HRESULT WINAPI XPackageImpl::XPackageGetMountPath( XPackageMountHandle mount, SIZE_T pathSize, char *path )
{

    return package_mount_path( mount, pathSize, path );
}

void WINAPI XPackageImpl::XPackageCloseMountHandle( XPackageMountHandle mount )
{
    package_mount_close( mount );
}

HRESULT WINAPI XPackageImpl::XPackageGetIdentifierLegacy( const char *store, SIZE_T size, char *identifier )
{

    return xpackage_query_identifier( store, size, identifier );
}

/* The one package this process runs from: Xodus extracts a single MSIX
 * package in full, so an enumeration either visits that package (when the
 * caller asks for its kind) or visits nothing. Fields we have no data for
 * are empty rather than invented; installing is FALSE because there is
 * nothing left to install. */

/* Titles read their own record out of XPackageDetails -- Forza prints the
 * package version on its title screen and gates initialization steps on it.
 * The layout file carries no version, but MicrosoftGame.Config -- the GDK
 * standard file shipped beside the executable -- carries Identity/Version,
 * the display metadata and TitleId/StoreId. It is read once, on demand, by
 * walking up from the executable directory the same way the layout file is
 * found; nothing here knows which title is running. */
static struct
{
    XVersion version;
    char displayName[128];
    char description[256];
    char publisher[128];
    char titleID[16];
    char storeId[64];
} package_fields;
static std::once_flag packageFieldsOnce;

static void ReadPackageMetadata()
{
    WCHAR path[MAX_PATH];
    char version[32];
    xmlDocPtr doc = NULL;
    xmlNodePtr root, visuals;
    WCHAR *sep;

    if ( !GetModuleFileNameW( NULL, path, ARRAY_SIZE( path ) ) ) return;
    if ( !( sep = wcsrchr( path, '\\' ) ) ) return;
    *sep = 0;

    for ( ;; )
    {
        WCHAR config_path[MAX_PATH];

        if ( wcslen( path ) + ARRAY_SIZE( L"\\MicrosoftGame.Config" ) > ARRAY_SIZE( config_path ) ) break;
        wcscpy( config_path, path );
        wcscat( config_path, L"\\MicrosoftGame.Config" );

        if ( GetFileAttributesW( config_path ) != INVALID_FILE_ATTRIBUTES )
        {
            doc = content_read_xml( config_path );
            break;
        }
        if ( GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND ) break;
        if ( !( sep = wcsrchr( path, '\\' ) ) ) break;
        *sep = 0;
    }

    if ( !doc ) return;
    root = xmlDocGetRootElement( doc );
    if ( !root || strcmp( ( char * )root->name, "Game" ) )
    {
        xmlFreeDoc( doc );
        return;
    }

    /* Share the bounded, DTD-free XML reader with content packages. Only active
     * direct elements can supply metadata, never commented examples, CDATA
     * markup, similarly named attributes or unrelated nested elements. */
    if ( content_text( content_child( root, "Identity" ), "Version", version, sizeof( version ) ) )
        content_version( version, &package_fields.version );
    visuals = content_child( root, "ShellVisuals" );
    content_text( visuals, "DefaultDisplayName", package_fields.displayName, sizeof( package_fields.displayName ) );
    content_text( visuals, "Description", package_fields.description, sizeof( package_fields.description ) );
    content_text( visuals, "PublisherDisplayName", package_fields.publisher, sizeof( package_fields.publisher ) );
    content_text( content_child( root, "TitleId" ), NULL, package_fields.titleID, sizeof( package_fields.titleID ) );
    content_text( content_child( root, "StoreId" ), NULL, package_fields.storeId, sizeof( package_fields.storeId ) );
    xmlFreeDoc( doc );
}

static void load_package_fields()
{
    std::call_once( packageFieldsOnce, ReadPackageMetadata );
}

static HRESULT enumerate_current_package( XPackageKind kind, XPackageEnumerationScope scope, void *context,
                                          XPackageEnumerationCallback *callback )
{
    char identifier[33]; /* 32 characters and a terminator, as titles ask for. */
    XPackageDetails details;
    HRESULT hr;

    if ( !callback || static_cast<UINT>( kind ) > static_cast<UINT>( XPackageKind::PublisherContent ) ||
         static_cast<UINT>( scope ) > static_cast<UINT>( XPackageEnumerationScope::ThisPublisher ) )
        return E_INVALIDARG;
    if ( kind == XPackageKind::Content ) return enumerate_content_packages( scope, context, callback );
    if ( kind == XPackageKind::PublisherContent ) return E_NOTIMPL;
    if ( FAILED( hr = package_identifier( identifier, sizeof( identifier ) ) ) ) return hr;

    load_package_fields();

    memset( &details, 0, sizeof( details ) );
    details.packageIdentifier = identifier;
    details.kind = XPackageKind::Game;
    details.installing = FALSE;
    details.index = 0;
    details.count = 1;
    details.version = package_fields.version;
    details.displayName = package_fields.displayName[0] ? package_fields.displayName : NULL;
    details.description = package_fields.description[0] ? package_fields.description : NULL;
    details.publisher = package_fields.publisher[0] ? package_fields.publisher : NULL;
    details.storeId = package_fields.storeId[0] ? package_fields.storeId : NULL;
    details.titleID = package_fields.titleID[0] ? package_fields.titleID : NULL;
    if ( scope != XPackageEnumerationScope::ThisOnly )
        return enumerate_content_packages( scope, context, callback, &details, true );
    callback( context, &details );
    return S_OK;
}

HRESULT WINAPI XPackageImpl::XPackageEnumeratePackages( XPackageKind kind, XPackageEnumerationScope scope,
                                                        void *context, XPackageEnumerationCallback *callback )
{

    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_CURRENT_ENTRY, S_OK, 0 );
    HRESULT hr = enumerate_current_package( kind, scope, context, callback );
    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_CURRENT_RETURN, hr, 0 );
    return hr;
}

HRESULT xpackage_query_identifier( const char *requested_store, SIZE_T size, char *identifier, HRESULT missing )
{
    HRESULT hr;
    if ( identifier && size ) identifier[0] = 0;
    if ( !requested_store || !identifier ) return E_INVALIDARG;
    if ( !content_id( requested_store ) ) return missing;
    if ( size < 33 ) return E_NOT_SUFFICIENT_BUFFER;
    const auto config = nexus::GetGameConfiguration();
    if ( config && !config->storeId.empty() && !strcmp( requested_store, config->storeId.c_str() ) )
    {
        hr = package_identifier( identifier, size );
        return hr == E_FAIL ? missing : hr;
    }
    return content_query_identifier( requested_store, size, identifier, missing );
}

HRESULT WINAPI XPackageImpl::XPackageRegisterPackageInstalled( XTaskQueueHandle queue, void *context,
                                                               XPackageInstalledCallback *callback,
                                                               XTaskQueueRegistrationToken *token )
{

    return installed_package_register( queue, context, callback, token );
}

HRESULT WINAPI XPackageImpl::XPackageGetWriteStats( XPackageWriteStats *writeStats )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XPackageImpl::XPackageEnumerateFeaturesLegacy( const char *identifier, void *context,
                                                              XPackageFeatureEnumerationCallback *callback )
{
    return XPackageEnumerateFeatures( identifier, context, callback );
}

HRESULT WINAPI XPackageImpl::XPackageUninstallUWPInstance( const char *packageName )
{

    return E_NOTIMPL;
}

HRESULT WINAPI XPackageImpl::XPackageEnumerateFeatures( const char *packageIdentifier, void *context,
                                                        XPackageFeatureEnumerationCallback *callback )
{

    return enumerate_layout_features( packageIdentifier, context, callback );
}

BOOLEAN WINAPI XPackageImpl::XPackageUninstallPackage( const char *packageIdentifier )
{

    return FALSE;
}

HRESULT WINAPI XPackageImpl::XPackageEnumeratePackages2( XPackageKind kind, XPackageEnumerationScope scope,
                                                         void *context, XPackageEnumerationCallback *callback )
{

    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_2_ENTRY, S_OK, 0 );
    HRESULT hr = enumerate_current_package( kind, scope, context, callback );
    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_2_RETURN, hr, 0 );
    return hr;
}

HRESULT WINAPI XPackageImpl::XPackageRegisterPackageInstalled2( XTaskQueueHandle queue, void *context,
                                                                XPackageInstalledCallback *callback,
                                                                XTaskQueueRegistrationToken *token )
{

    return installed_package_register( queue, context, callback, token );
}

HRESULT WINAPI XPackageImpl::XPackageMountWithUiAsync( const char *packageIdentifier, XAsyncBlock *async )
{

    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_MOUNT_UI_ASYNC_ENTRY, S_OK, 0 );
    HRESULT hr = package_mount_ui_begin( packageIdentifier, async );
    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_MOUNT_UI_ASYNC_RETURN, hr, 0 );
    return hr;
}

HRESULT WINAPI XPackageImpl::XPackageMountWithUiResult( XAsyncBlock *async, XPackageMountHandle *mount )
{

    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_MOUNT_UI_RESULT_ENTRY, S_OK, 0 );
    HRESULT hr = package_mount_ui_result( async, mount );
    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_MOUNT_UI_RESULT_RETURN, hr, 0 );
    return hr;
}

HRESULT WINAPI XPackageImpl::XPackageEnumeratePackages3( XPackageKind kind, XPackageEnumerationScope scope,
                                                         void *context, XPackageEnumerationCallback *callback )
{

    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_3_ENTRY, S_OK, 0 );
    HRESULT hr = enumerate_current_package( kind, scope, context, callback );
    nexus_dlc_diagnostic( NEXUS_DLC_STAGE_ENUM_3_RETURN, hr, 0 );
    return hr;
}

HRESULT WINAPI XPackageImpl::XPackageRegisterPackageInstalled3( XTaskQueueHandle queue, void *context,
                                                                XPackageInstalledCallback *callback,
                                                                XTaskQueueRegistrationToken *token )
{
    return XPackageRegisterPackageInstalledLegacy( queue, context, callback, token );
}

HRESULT WINAPI XPackageImpl::XPackageGetKind( const char *identifier, XPackageKind *kind )
{
    if ( !kind || !identifier ) return E_INVALIDARG;
    if ( !chunks_identifier( identifier ) ) return HRESULT_FROM_WIN32( ERROR_NOT_FOUND );
    WCHAR path[MAX_PATH];
    HRESULT hr = chunks_resolve( identifier, path );
    if ( hr == E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER ) return HRESULT_FROM_WIN32( ERROR_NOT_FOUND );
    if ( FAILED( hr ) ) return hr;
    content_package package{};
    if ( !content_load( path, &package ) ) return E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER;
    *kind = package.content ? XPackageKind::Content : XPackageKind::Game;
    return S_OK;
}

IXPackageImpl *GetPackageInterface() noexcept
{
    static XPackageImpl package;
    return &package;
}
