// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "Configuration.h"

namespace nexus
{
// Lexical discovery only. Never pass an untrusted game folder to files_export:
// it replaces a whole provider-owned tree. The host must bind the result
// beneath FOLDERID_SavedGames, checking ownership and links at point of use.
struct NoCodeSave
{
    std::string relative, scid;
};

inline bool NoCodeComponent( std::string_view part ) noexcept
{
    if ( part.empty() || part.back() == '.' || part.back() == ' ' || part.find_first_of( ":<>\"|?*" ) != part.npos )
        return false;
    for ( unsigned char c : part ) if ( c < 32 ) return false;
    auto stem = part.substr( 0, part.find( '.' ) );
    while ( !stem.empty() && stem.back() == ' ' ) stem.remove_suffix( 1 );
    const auto is = [&]( std::string_view value ) {
        return stem.size() == value.size() && !_strnicmp( stem.data(), value.data(), value.size() );
    };
    if ( is( "CON" ) || is( "PRN" ) || is( "AUX" ) || is( "NUL" ) || is( "CONIN$" ) || is( "CONOUT$" ) ) return false;
    if ( stem.size() > 3 && ( !_strnicmp( stem.data(), "COM", 3 ) || !_strnicmp( stem.data(), "LPT", 3 ) ) )
    {
        auto suffix = stem.substr( 3 );
        if ( ( suffix.size() == 1 && suffix[0] >= '1' && suffix[0] <= '9' ) || suffix == "\xc2\xb9" ||
             suffix == "\xc2\xb2" || suffix == "\xc2\xb3" ) return false;
    }
    return true;
}

// S_FALSE means absent. Only the SavedGames base is supported here. This
// does not grant service access or assert the active user's identity.
inline HRESULT GetNoCodeSave( const GameConfiguration &config, NoCodeSave &out ) noexcept
{
    out = {};
    const auto &game = config.game;
    const auto *storage = game.child( "SaveGameStorage" );
    const auto *node = storage ? storage->child( "NoCodePCRoot" ) : nullptr;
    const auto unique = []( const XmlNode &parent, std::string_view name ) {
        unsigned count = 0;
        for ( const auto &child : parent.children ) if ( child.name == name ) ++count;
        return count == 1;
    };
    if ( game.name != "Game" || ( storage && !unique( game, "SaveGameStorage" ) ) ) return E_INVALIDARG;
    if ( !node ) return S_FALSE;
    if ( !unique( *storage, "NoCodePCRoot" ) || !unique( *storage, "SCID" ) || !node->children.empty() ||
         !storage->child( "SCID" )->children.empty() ) return E_INVALIDARG;
    if ( node->attribute( "RelativeTo" ) != "SavedGames" ) return E_NOTIMPL;
    std::string_view path = node->text;
    for ( auto rest = path;; )
    {
        const auto sep = rest.find_first_of( "\\/" );
        if ( !NoCodeComponent( rest.substr( 0, sep ) ) ) return E_INVALIDARG;
        if ( sep == rest.npos ) break;
        rest.remove_prefix( sep + 1 );
    }
    NoCodeSave candidate;
    const auto hr = GetGameScid( config, candidate.scid );
    if ( hr != S_OK ) return hr;
    try { candidate.relative.assign( path ); }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    for ( auto &c : candidate.relative ) if ( c == '/' ) c = '\\';
    out = std::move( candidate );
    return S_OK;
}
}
