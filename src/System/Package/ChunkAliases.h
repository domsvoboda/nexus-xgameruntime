/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Optional host-produced projection of publisher-merged WinGDK chunks.
 * It is a numeric lookup hint, not an installed package or content authority. */

static constexpr WCHAR CHUNK_ALIAS_LAYOUT_ENV[] = L"NEXUS_WINGDK_CHUNK_LAYOUT";
static constexpr WCHAR CHUNK_ALIAS_FILE[] = L".nexus-wingdk-chunks.xml";
static constexpr char CHUNK_ALIAS_NS[] = "urn:nexus:wingdk-chunk-aliases:1";
static constexpr UINT CHUNK_ALIAS_LIMIT = 256;
static constexpr UINT CHUNK_ALIAS_REFS = 6;

/* Identify the binding even if the layout itself was removed or corrupted.
 * Do not change availability for unrelated package identifiers. */
static BOOL chunk_alias_bound_package( const char *identifier )
{
    WCHAR layout[MAX_PATH], image[MAX_PATH];
    char id[33];
    const DWORD len = GetEnvironmentVariableW( CHUNK_ALIAS_LAYOUT_ENV, layout, MAX_PATH );
    if ( !len || len >= MAX_PATH || !chunks_identifier( identifier ) ) return FALSE;
    const WCHAR *leaf = wcsrchr( layout, '\\' );
    if ( !leaf || !content_layout_id( leaf + 1, id ) || stricmp( id, identifier ) ) return FALSE;
    const SIZE_T parent = leaf - layout;
    const DWORD image_len = GetModuleFileNameW( NULL, image, MAX_PATH );
    return image_len < MAX_PATH && image_len > parent + 1 && image[parent] == '\\' &&
           !wcsnicmp( image, layout, parent );
}

static BOOL chunk_alias_element( xmlNodePtr node, const char *name )
{
    return node && node->type == XML_ELEMENT_NODE && node->ns && node->ns->href &&
           !strcmp( reinterpret_cast<const char *>( node->ns->href ), CHUNK_ALIAS_NS ) &&
           !strcmp( reinterpret_cast<const char *>( node->name ), name );
}

static BOOL chunk_alias_number( xmlNodePtr node, const char *key, UINT32 *value )
{
    char text[16];
    return content_text( node, key, text, sizeof( text ) ) && chunks_number( text, value );
}

static BOOL chunk_alias_size( xmlNodePtr node, UINT64 *size )
{
    char text[21];
    UINT64 n = 0;
    if ( !content_text( node, "Bytes", text, sizeof( text ) ) || !text[0] ) return FALSE;
    for ( const char *p = text; *p; ++p )
    {
        if ( *p < '0' || *p > '9' || n > ( (~UINT64(0) >> 1) - (*p - '0') ) / 10 ) return FALSE;
        n = n * 10 + (*p - '0');
    }
    *size = n;
    return n > 0;
}

static BOOL chunk_alias_file( const WCHAR *root, xmlNodePtr ref, xmlNodePtr physical,
                              UINT32 ordinal, struct chunk_group *out )
{
    char destination[MAX_PATH], include[MAX_PATH], reference[MAX_PATH], normalized[MAX_PATH];
    WCHAR wide[MAX_PATH];
    xmlNodePtr child;
    for ( child = physical->children; child; child = child->next )
        if ( child->type == XML_ELEMENT_NODE && ordinal-- == 0 ) break;
    if ( !child || child->ns || strcmp( reinterpret_cast<const char *>( child->name ), "FileGroup" ) ||
         child->children || xmlHasProp( child, BAD_CAST "Exclude" ) ||
         !content_text( child, "DestinationPath", destination, sizeof( destination ) ) ||
         !content_text( child, "Include", include, sizeof( include ) ) ||
         !content_text( ref, "Path", reference, sizeof( reference ) ) ||
         !chunk_alias_size( ref, &out->expected_bytes ) ) return FALSE;
    const char *relative = destination;
    if ( *relative == '/' || *relative == '\\' ) ++relative;
    if ( strpbrk( include, "/\\" ) || ( *relative && !content_relative( relative, FALSE ) ) || !content_relative( include, FALSE ) ||
         !content_relative( reference, FALSE ) || strlen( relative ) + strlen( include ) + 2 > sizeof( normalized ) )
        return FALSE;
    strcpy( normalized, relative );
    if ( *relative ) strcat( normalized, "\\" );
    strcat( normalized, include );
    for ( char *p = normalized; *p; ++p ) if ( *p == '/' ) *p = '\\';
    for ( char *p = reference; *p; ++p ) if ( *p == '/' ) *p = '\\';
    if ( stricmp( normalized, reference ) ||
         !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, normalized, -1, wide, MAX_PATH ) ||
         !content_join( root, wide, out->pattern ) ) return FALSE;
    out->optional_launch_xvd = FALSE;
    return TRUE;
}

static HRESULT chunks_attach_aliases( const WCHAR *root, const WCHAR *layout, struct chunk_snapshot *snapshot,
                                      xmlNodePtr *physical_nodes, UINT count, const XPackageChunkSelector *selectors )
{
    WCHAR bound[MAX_PATH], path[MAX_PATH];
    UINT32 known[CHUNK_ALIAS_LIMIT];
    UINT aliases = 0, original_count = snapshot->count, original_groups = snapshot->group_count;
    DWORD len;
    BOOL valid = TRUE;
    HRESULT hr = S_OK;
    xmlDocPtr doc;
    xmlNodePtr aliases_root;
    if ( !std::any_of( selectors, selectors + count,
                       []( const XPackageChunkSelector &s ) { return s.type == XPackageChunkSelectorType::Chunk; } ) ) return S_OK;
    len = GetEnvironmentVariableW( CHUNK_ALIAS_LAYOUT_ENV, bound, MAX_PATH );
    if ( !len || len >= MAX_PATH || wcsicmp( layout, bound ) || !content_join( root, CHUNK_ALIAS_FILE, path ) ) return S_OK;
    snapshot->numeric_projection_bound = TRUE;
    const DWORD attributes = GetFileAttributesW( path );
    if ( attributes == INVALID_FILE_ATTRIBUTES || ( attributes & ( FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT ) ) )
        return S_OK;
    if ( !( doc = content_read_xml( path, 256 * 1024 ) ) ) return S_OK;
    aliases_root = xmlDocGetRootElement( doc );
    if ( !chunk_alias_element( aliases_root, "Aliases" ) ) valid = FALSE;
    for ( xmlNodePtr node = valid ? aliases_root->children : NULL; node && valid; node = node->next )
    {
        if ( node->type != XML_ELEMENT_NODE ) continue;
        UINT32 id;
        if ( aliases == CHUNK_ALIAS_LIMIT || !chunk_alias_element( node, "Alias" ) ||
             !chunk_alias_number( node, "Id", &id ) || id >= 0x40000000 ||
             std::find( known, known + aliases, id ) != known + aliases )
        {
            valid = FALSE;
            break;
        }
        known[aliases++] = id;
        for ( UINT i = 0; i < original_count; ++i )
            if ( snapshot->chunks[i].id == id ) { valid = FALSE; break; }
        if ( !valid ) break;
        struct chunk_group members[CHUNK_ALIAS_REFS] = {};
        UINT refs = 0;
        for ( xmlNodePtr ref = node->children; ref; ref = ref->next )
        {
            if ( ref->type != XML_ELEMENT_NODE ) continue;
            UINT32 physical, index;
            if ( refs == CHUNK_ALIAS_REFS || !chunk_alias_element( ref, "Ref" ) || ref->children ||
                 !chunk_alias_number( ref, "Group", &physical ) || !chunk_alias_number( ref, "Index", &index ) )
            {
                valid = FALSE;
                break;
            }
            UINT i = 0;
            while ( i < original_count && snapshot->chunks[i].id != physical ) ++i;
            if ( i == original_count || !chunk_alias_file( root, ref, physical_nodes[i], index, &members[refs] ) ||
                 std::any_of( members, members + refs, [&]( const chunk_group &group )
                     { return !wcsicmp( group.pattern, members[refs].pattern ); } ) )
            {
                valid = FALSE;
                break;
            }
            ++refs;
        }
        if ( !valid || ( refs != 3 && refs != CHUNK_ALIAS_REFS ) ) { valid = FALSE; break; }
        if ( !std::any_of( selectors, selectors + count, [&]( const XPackageChunkSelector &s )
                           { return s.type == XPackageChunkSelectorType::Chunk && s.chunkId == id; } ) ) continue;
        if ( snapshot->count == CHUNKS_MAX || snapshot->group_count + refs > CHUNKS_FILE_GROUPS_MAX )
        {
            valid = FALSE;
            break;
        }
        if ( snapshot->group_capacity < snapshot->group_count + refs )
        {
            const UINT capacity = std::min<UINT>( CHUNKS_FILE_GROUPS_MAX,
                std::max<UINT>( snapshot->group_capacity * 2, snapshot->group_count + refs ) );
            auto *groups = static_cast<chunk_group *>( realloc( snapshot->file_groups, capacity * sizeof(chunk_group) ) );
            if ( !groups ) { hr = E_OUTOFMEMORY; break; }
            snapshot->group_capacity = capacity;
            snapshot->file_groups = groups;
        }
        const UINT index = snapshot->count++;
        auto &chunk = snapshot->chunks[index];
        chunk.id = id;
        chunk.numeric_alias = TRUE;
        chunk.availability = XPackageChunkAvailability::Ready;
        for ( UINT i = 0; i < refs; ++i )
        {
            members[i].chunk = index;
            snapshot->file_groups[snapshot->group_count++] = members[i];
        }
    }
    if ( !valid || FAILED( hr ) )
    {
        memset( snapshot->chunks + original_count, 0, ( snapshot->count - original_count ) * sizeof(installed_chunk) );
        snapshot->count = original_count;
        snapshot->group_count = original_groups;
    }
    xmlFreeDoc( doc );
    return hr;
}
