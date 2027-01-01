/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Read the declaration, not entitlement or the shell's list of active recipes.
 * Hidden features are still visible to title code. */
#include <map>
#include <set>
#include <string>
#include <vector>

static HRESULT enumerate_layout_features( const char *identifier, void *arg, XPackageFeatureEnumerationCallback *callback )
{
    if ( !callback ) return E_INVALIDARG;
    WCHAR path[MAX_PATH], file[MAX_PATH];
    xmlDocPtr raw;
    HRESULT hr = chunks_layout( identifier, path, file, nullptr, &raw );
    if ( FAILED( hr ) ) return hr;
    std::unique_ptr<xmlDoc, decltype( &xmlFreeDoc )> doc( raw, xmlFreeDoc );
    const auto invalid = HRESULT_FROM_WIN32( ERROR_INVALID_DATA );
    auto root = xmlDocGetRootElement( raw );
    xmlNodePtr features = nullptr, recipes = nullptr;
    for ( auto node = root->children; node; node = node->next )
    {
        if ( node->type != XML_ELEMENT_NODE ) continue;
        if ( xmlStrEqual( node->name, BAD_CAST "Features" ) )
        {
            if ( features ) return invalid;
            features = node;
        }
        if ( xmlStrEqual( node->name, BAD_CAST "Recipes" ) )
        {
            if ( recipes ) return invalid;
            recipes = node;
        }
    }
    struct feature
    {
        std::string id, name, tags;
        BOOLEAN hidden;
        std::set<std::string> seen;
        std::vector<const char *> stores;
    };
    std::vector<feature> list;
    std::map<std::string, size_t> by_id;
    try
    {
        for ( auto node = features ? features->children : nullptr; node; node = node->next )
        {
            if ( node->type != XML_ELEMENT_NODE ) continue;
            char id[256], name[CHUNKS_TEXT_MAX + 1]{}, hidden[6] = "false";
            if ( !xmlStrEqual( node->name, BAD_CAST "Feature" ) || !content_text( node, "Id", id, sizeof( id ) ) ||
                 strchr( id, ';' ) || !by_id.emplace( id, list.size() ).second ||
                 ( xmlHasProp( node, BAD_CAST "DisplayName" ) && !content_text( node, "DisplayName", name, sizeof( name ) ) ) ||
                 ( xmlHasProp( node, BAD_CAST "Hidden" ) && !content_text( node, "Hidden", hidden, sizeof( hidden ) ) ) )
                return invalid;
            if ( strcmp( hidden, "true" ) && strcmp( hidden, "false" ) && strcmp( hidden, "0" ) && strcmp( hidden, "1" ) )
                return invalid;
            char *text;
            if ( FAILED( hr = chunks_attribute( node, "Tags", &text ) ) ) return hr;
            std::unique_ptr<char, decltype( &free )> tags( text, free );
            if ( !text ) return invalid;
            list.push_back( { id, name, text, static_cast<BOOLEAN>( !strcmp( hidden, "true" ) || !strcmp( hidden, "1" ) ), {}, {} } );
        }
        size_t links = 0;
        for ( auto node = recipes ? recipes->children : nullptr; node; node = node->next )
        {
            if ( node->type != XML_ELEMENT_NODE ) continue;
            if ( !xmlStrEqual( node->name, BAD_CAST "Recipe" ) ) return invalid;
            char *text;
            if ( FAILED( hr = chunks_attribute( node, "IncludedFeatures", &text ) ) ) return hr;
            std::unique_ptr<char, decltype( &free )> included( text, free );
            if ( !text ) return invalid;
            const char *cursor = text;
            char id[CHUNKS_TEXT_MAX + 1];
            while ( chunks_token( &cursor, id ) )
            {
                const auto found = by_id.find( id );
                if ( found == by_id.end() ) return invalid;
                auto &entry = list[found->second];
                for ( auto item = node->children; item; item = item->next )
                {
                    if ( item->type != XML_ELEMENT_NODE ) continue;
                    char store[13];
                    if ( !xmlStrEqual( item->name, BAD_CAST "StoreId" ) || !content_text( item, nullptr, store, sizeof( store ) ) ||
                         !content_id( store ) || xmlFirstElementChild( item ) ) return invalid;
                    if ( ++links > CHUNKS_FILES_MAX ) return HRESULT_FROM_WIN32( ERROR_MORE_DATA );
                    auto [it, fresh] = entry.seen.emplace( store );
                    if ( fresh ) entry.stores.push_back( it->c_str() );
                }
            }
        }
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    for ( auto &entry : list )
    {
        XPackageFeature value{ entry.id.c_str(), entry.name.c_str(), entry.tags.c_str(), entry.hidden,
                               static_cast<UINT32>( entry.stores.size() ), entry.stores.empty() ? nullptr : entry.stores.data() };
        if ( !callback( arg, &value ) ) break;
    }
    return S_OK;
}
