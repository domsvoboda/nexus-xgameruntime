/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <memory>
#include <string>
#include <string_view>
#include <vector>

/* Exclude follows the launcher/layout rule: a relative component pattern with
 * wildcards allowed per component, compared against the Include prefix and the
 * matched leaf name. It never names a host path, so no filesystem walk occurs. */
static BOOL content_same_char( WCHAR a, WCHAR b )
{
    return CompareStringOrdinal( &a, 1, &b, 1, TRUE ) == CSTR_EQUAL;
}

static BOOL content_pattern( std::wstring_view pattern, std::wstring_view value )
{
    SIZE_T p = 0, v = 0, star = std::wstring::npos, retry = 0;
    while ( v < value.size() )
    {
        if ( p < pattern.size() &&
             ( pattern[p] == L'?' || content_same_char( pattern[p], value[v] ) ) )
        {
            ++p;
            ++v;
        }
        else if ( p < pattern.size() && pattern[p] == L'*' )
        {
            star = p++;
            retry = v;
        }
        else if ( star != std::wstring::npos )
        {
            p = star + 1;
            v = ++retry;
        }
        else
            return FALSE;
    }
    while ( p < pattern.size() && pattern[p] == L'*' )
        ++p;
    return p == pattern.size();
}

static BOOL content_exclude_parts( const char *text, std::vector<std::wstring> &parts )
{
    WCHAR wide[MAX_PATH];
    const WCHAR *p;
    if ( !text || !*text || strlen( text ) >= MAX_PATH )
        return FALSE;
    if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, MAX_PATH ) )
        return FALSE;
    if ( ( wide[0] == L'\\' || wide[0] == L'/' ) && ( wide[1] == L'\\' || wide[1] == L'/' ) )
        return FALSE;
    for ( p = wide; *p; ++p )
        if ( *p < 32 || *p == L':' )
            return FALSE;
    p = wide;
    while ( *p == L'\\' || *p == L'/' )
        ++p;
    while ( *p )
    {
        const WCHAR *end = p;
        std::wstring part;
        while ( *end && *end != L'\\' && *end != L'/' )
            ++end;
        part.assign( p, end );
        if ( !part.empty() && part != L"." )
        {
            if ( part == L".." )
                return FALSE;
            parts.push_back( std::move( part ) );
        }
        p = *end ? end + 1 : end;
    }
    /* "." or a single root separator normalizes to no components, exactly like
     * the launcher layoutParts result. That means no exclusions, not an error. */
    return TRUE;
}

/* Include has a literal, normalized prefix. Match its components once so
 * discovery, chunk snapshots and projection all filter the same leaves. */
static HRESULT content_exclusion_leaf( xmlNodePtr node, const char *prefix, std::wstring &leaf ) try
{
    leaf.clear();
    if ( !xmlHasProp( node, BAD_CAST "Exclude" ) ) return S_OK;
    std::unique_ptr<xmlChar, xmlFreeFunc> exclude( xmlGetProp( node, BAD_CAST "Exclude" ), xmlFree );
    if ( !exclude ) return E_OUTOFMEMORY;
    if ( !*exclude ) return S_OK;
    std::vector<std::wstring> parts;
    if ( !content_exclude_parts( reinterpret_cast<const char *>( exclude.get() ), parts ) ) return E_INVALIDARG;
    WCHAR wide[MAX_PATH];
    if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, prefix, -1, wide, MAX_PATH ) ) return E_INVALIDARG;
    std::wstring_view path( wide );
    size_t i = 0;
    while ( !path.empty() )
    {
        const auto end = path.find( L'\\' );
        if ( i >= parts.size() || !content_pattern( parts[i++], path.substr( 0, end ) ) ) return S_OK;
        if ( end == path.npos ) break;
        path.remove_prefix( end + 1 );
    }
    if ( parts.size() == i + 1 ) leaf = std::move( parts[i] );
    return S_OK;
}
catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }

/* Only these two shell-resource declarations may be empty. A missing
 * destination denotes the root for this predicate, not the source folder. */
static BOOL content_registration_resource( xmlNodePtr node, const char *include )
{
    char source[MAX_PATH], destination[MAX_PATH] = "", prefix[MAX_PATH], id[32];
    const char *leaf;
    xmlNodePtr chunk = node->parent;
    return chunk && chunk->type == XML_ELEMENT_NODE && xmlStrEqual( chunk->name, BAD_CAST "Chunk" ) &&
           chunk->parent == xmlDocGetRootElement( node->doc ) && xmlStrEqual( chunk->parent->name, BAD_CAST "Package" ) &&
           content_text( chunk, "Id", id, sizeof( id ) ) && !strcmp( id, "Registration" ) &&
           content_include_parts( include, prefix, sizeof( prefix ), &leaf ) && !*prefix &&
           content_layout_location( node, "SourcePath", source, sizeof( source ) ) &&
           ( !xmlHasProp( node, BAD_CAST "DestinationPath" ) ||
             content_layout_location( node, "DestinationPath", destination, sizeof( destination ) ) ) &&
           !stricmp( source, destination ) &&
           ( ( !*source && !stricmp( leaf, "resources.pri" ) ) ||
             ( !stricmp( source, "resources" ) && !strcmp( leaf, "*.*" ) ) );
}

/* Registration coordinates agree and are either root or its single child
 * resources. Filter Win32 wildcard results (including DOS matches and dot
 * entries) before inspecting a matched file. Success with no files is valid;
 * an incomplete enumeration is never evidence of absence. */
template<class Visit>
static HRESULT content_visit_registration( const WCHAR *root, xmlNodePtr node, Visit visit ) try
{
    char source[MAX_PATH];
    WCHAR directory[MAX_PATH], search[MAX_PATH];
    if ( !content_layout_location( node, "SourcePath", source, sizeof( source ) ) ) return E_INVALIDARG;
    const WCHAR *pattern = *source ? L"*.*" : L"resources.pri";
    std::vector<std::wstring> exclusions;
    std::unique_ptr<xmlChar, xmlFreeFunc> exclude( xmlGetProp( node, BAD_CAST "Exclude" ), xmlFree );
    if ( exclude && *exclude && !content_exclude_parts( ( const char * )exclude.get(), exclusions ) ) return E_INVALIDARG;
    DWORD attrs = GetFileAttributesW( root );
    if ( attrs == INVALID_FILE_ATTRIBUTES ) return HRESULT_FROM_WIN32( GetLastError() );
    if ( !( attrs & FILE_ATTRIBUTE_DIRECTORY ) || ( attrs & FILE_ATTRIBUTE_REPARSE_POINT ) ) return E_ACCESSDENIED;
    if ( *source )
    {
        WCHAR relative[MAX_PATH];
        if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, source, -1, relative, MAX_PATH ) ||
             !content_join( root, relative, directory ) ) return E_INVALIDARG;
        attrs = GetFileAttributesW( directory );
        if ( attrs == INVALID_FILE_ATTRIBUTES )
        {
            DWORD error = GetLastError();
            return error == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32( error );
        }
        if ( !( attrs & FILE_ATTRIBUTE_DIRECTORY ) || ( attrs & FILE_ATTRIBUTE_REPARSE_POINT ) ) return E_ACCESSDENIED;
        root = directory;
    }
    if ( !content_join( root, pattern, search ) ) return E_INVALIDARG;
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW( search, &data );
    if ( find == INVALID_HANDLE_VALUE )
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32( error );
    }
    const auto close_find = []( HANDLE value ) { FindClose( value ); };
    std::unique_ptr<void, decltype( close_find )> owner( find, close_find );
    UINT entries = 0;
    do
    {
        const WCHAR *name = data.cFileName;
        if ( !wcscmp( name, L"." ) || !wcscmp( name, L".." ) ) continue;
        if ( ++entries > 4096 ) return HRESULT_FROM_WIN32( ERROR_MORE_DATA ); /* launcher directory bound */
        if ( !content_pattern( pattern, name ) ||
             ( exclusions.size() == 1 && content_pattern( exclusions[0], name ) ) ) continue;
        WCHAR path[MAX_PATH];
        char utf8[MAX_PATH * 4];
        if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, name, -1, utf8, sizeof( utf8 ), NULL, NULL ) ||
             !content_component( utf8, strlen( utf8 ) ) || !content_join( root, name, path ) ||
             ( data.dwFileAttributes & ( FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT ) ) )
            return E_ACCESSDENIED;
        HANDLE file = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL );
        if ( file == INVALID_HANDLE_VALUE ) return HRESULT_FROM_WIN32( GetLastError() );
        BY_HANDLE_FILE_INFORMATION info;
        HRESULT hr = S_OK;
        if ( !GetFileInformationByHandle( file, &info ) ) hr = HRESULT_FROM_WIN32( GetLastError() );
        else if ( GetFileType( file ) != FILE_TYPE_DISK ||
                  ( info.dwFileAttributes & ( FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT ) ) ) hr = E_ACCESSDENIED;
        CloseHandle( file );
        if ( FAILED( hr ) ) return hr;
        hr = visit( name, path, ( ( UINT64 )info.nFileSizeHigh << 32 ) | info.nFileSizeLow );
        if ( FAILED( hr ) ) return hr;
    } while ( FindNextFileW( find, &data ) );
    DWORD error = GetLastError();
    return error == ERROR_NO_MORE_FILES ? S_OK : HRESULT_FROM_WIN32( error );
}
catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
