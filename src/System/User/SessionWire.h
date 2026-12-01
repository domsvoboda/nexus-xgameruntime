// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "Transport.h"
#include "../../Runtime/Xml.h"
#include <charconv>
#include <set>
#include <cstring>
#include <memory>
#include <new>

namespace nexus::auth::wire
{
inline constexpr UINT16 Operation = 11;
inline constexpr HRESULT InteractionRequired = MAKE_HRESULT( SEVERITY_ERROR, FACILITY_ITF, 0x401 );
inline constexpr HRESULT ClaimsUnavailable = MAKE_HRESULT( SEVERITY_ERROR, FACILITY_ITF, 0x402 );
inline constexpr HRESULT Expired = MAKE_HRESULT( SEVERITY_ERROR, FACILITY_ITF, 0x403 );
inline constexpr HRESULT ProviderFailure = MAKE_HRESULT( SEVERITY_ERROR, FACILITY_ITF, 0x404 );
inline const std::string *Field( const XmlNode &root, const char *name )
{
    const auto child = root.child( name );
    return child ? &child->text : nullptr;
}
inline bool Number( const XmlNode &root, const char *name, uint64_t &number )
{
    const auto value = Field( root, name );
    if ( !value || value->empty() ) return false;
    const auto result = std::from_chars( value->data(), value->data() + value->size(), number );
    return result.ec == std::errc{} && result.ptr == value->data() + value->size();
}
inline bool Identity( const std::string *id )
{
    return id && id->size() == 74 && id->starts_with( "nexus-msa:" ) &&
        std::all_of( id->begin() + 10, id->end(), []( char c ) { return ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ); } );
}
inline HRESULT Call( UserTransport &transport, const TicketRequest &request, const char *operation,
                     XmlNode &output, const std::atomic<bool> &cancel )
{
    if ( cancel ) return E_ABORT;
    XmlNode root{ "SessionBrokerRequest" };
    auto add = [&]( const char *name, const std::string &value ) { root.children.push_back( { name, value } ); };
    add( "Version", "1" ); add( "Correlation", std::to_string( request.correlation ) ); add( "Operation", operation );
    if ( strcmp( operation, "capabilities" ) )
    {
        add( "Provider", request.provider ); add( "Account", request.account );
        add( "Generation", std::to_string( request.generation ) );
        add( "TicketGeneration", std::to_string( request.ticketGeneration ) );
        add( "Package", request.package ); add( "Title", std::to_string( request.title ) );
        if ( request.userOnly ) add( "CredentialMode", "user-only" );
        add( "Client", request.client ); add( "Intent", "silent" ); add( "Refresh", request.refresh ? "true" : "false" );
    }
    std::string body;
    auto hr = SerializeXml( root, body );
    if ( FAILED( hr ) ) return hr;
    if ( body.size() > 8192 ) return E_INVALIDARG;
    char *response = nullptr; UINT16 size = 0;
    hr = transport.BackendCancellable( Operation, body.data(), static_cast<UINT16>( body.size() ), &response, &size, cancel );
    std::unique_ptr<char, decltype( &free )> owned( response, free );
    if ( FAILED( hr ) ) return hr;
    if ( cancel ) return E_ABORT;
    if ( !size ) return E_NOTIMPL; // Old backend: never fall back to message 3.
    if ( !response ) return E_UNEXPECTED;
    if ( FAILED( hr = ParseXml( std::string_view( response, size ), output ) ) ) return hr;
    if ( output.name != "SessionBrokerResponse" || !output.attributes.empty() ) return E_UNEXPECTED;
    static const std::set<std::string> allowed = { "Version", "Correlation", "Status", "Error", "Capabilities",
        "Account", "AccountId", "IdentitySource", "Generation", "TicketGeneration", "User", "Device",
        "UserExpires", "DeviceExpires", "Expires", "Client", "CredentialMode" };
    std::set<std::string> seen;
    for ( const auto &child : output.children )
        if ( !allowed.contains( child.name ) || ( child.name == "Client" && strcmp( operation, "resolve-client" ) ) || !seen.insert( child.name ).second ||
             !child.children.empty() || !child.attributes.empty() ) return E_UNEXPECTED;
    uint64_t version = 0, correlation = 0;
    if ( !Number( output, "Version", version ) || version != 1 ||
         !Number( output, "Correlation", correlation ) || correlation != request.correlation ) return E_UNEXPECTED;
    const auto status = Field( output, "Status" ), error = Field( output, "Error" );
    if ( !status ) return E_UNEXPECTED;
    if ( *status == "ok" )
    {
        const auto mode = Field( output, "CredentialMode" );
        if ( request.userOnly && strcmp( operation, "capabilities" ) )
        { if ( !mode || *mode != "user-only" ) return E_UNEXPECTED; }
        else if ( mode ) return E_UNEXPECTED;
        return error ? E_UNEXPECTED : S_OK;
    }
    if ( *status != "error" || !error ) return E_UNEXPECTED;
    if ( *error == "account-changed" || *error == "context-denied" ) return E_ACCESSDENIED;
    if ( *error == "interaction-required" ) return InteractionRequired;
    if ( *error == "metadata-unavailable" ) return ClaimsUnavailable;
    if ( *error == "expired" ) return Expired;
    if ( *error == "cancelled" ) return E_ABORT;
    if ( *error == "unsupported-version" || *error == "unsupported-capability" ) return E_NOTIMPL;
    if ( *error == "invalid-request" ) return E_INVALIDARG;
    if ( *error == "transport-failure" ) return HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT );
    if ( *error == "busy" ) return HRESULT_FROM_WIN32( ERROR_BUSY );
    if ( *error == "credentials-unavailable" ) return HRESULT_FROM_WIN32( ERROR_NOT_READY );
    if ( *error == "provider-failure" ) return ProviderFailure;
    return E_UNEXPECTED;
}
inline HRESULT ResolveClient( UserTransport &transport, const TicketRequest &request, std::string &client,
                              const std::atomic<bool> &cancel )
{
    client.clear();
    if ( request.userOnly ) return E_INVALIDARG;
    XmlNode response;
    auto hr = Call( transport, request, "capabilities", response, cancel );
    if ( FAILED( hr ) ) return hr;
    const auto caps = Field( response, "Capabilities" );
    if ( !caps || ( " " + *caps + " " ).find( " resolve-client-v1 " ) == std::string::npos ) return E_NOTIMPL;
    response = {};
    if ( FAILED( hr = Call( transport, request, "resolve-client", response, cancel ) ) ) return hr;
    const auto value = Field( response, "Client" );
    if ( !value || value->empty() || value->size() > 256 || !std::all_of( value->begin(), value->end(), []( unsigned char c ) {
        return ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ) ||
               c == '.' || c == '_' || c == '-' || c == '{' || c == '}'; } ) ) return E_UNEXPECTED;
    if ( cancel ) return E_ABORT;
    client = *value;
    return S_OK;
}
inline HRESULT Resolve( UserTransport &transport, const TicketRequest &request, Binding &binding, const std::atomic<bool> &cancel ) try
{
    binding = {};
    XmlNode response;
    auto hr = Call( transport, request, "capabilities", response, cancel );
    if ( FAILED( hr ) ) return hr;
    const auto caps = Field( response, "Capabilities" );
    if ( !caps || ( " " + *caps + " " ).find( " msa-binding-v1 " ) == std::string::npos ||
         ( " " + *caps + " " ).find( " ticket-generation-v1 " ) == std::string::npos ) return E_NOTIMPL;
    if ( request.userOnly && ( " " + *caps + " " ).find( " user-only-rps-v1 " ) == std::string::npos ) return E_NOTIMPL;
    response = {};
    if ( FAILED( hr = Call( transport, request, "open", response, cancel ) ) ) return hr;
    auto account = Field( response, "Account" ), id = Field( response, "AccountId" ), source = Field( response, "IdentitySource" );
    Binding value;
    if ( !account || account->size() != 64 || !std::all_of( account->begin(), account->end(), []( char c ) {
        return ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ); } ) || !Identity( id ) ||
        !source || *source != "authenticated-msa-derived-v1" ||
        !Number( response, "Generation", value.generation ) || !value.generation ||
        !Number( response, "Expires", value.expires ) || value.expires <= transport.SessionTime() ) return E_UNEXPECTED;
    value.account = *account; value.accountId = *id;
    if ( cancel ) return E_ABORT;
    binding = std::move( value ); return S_OK;
}
catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
catch ( ... ) { return E_FAIL; }
inline HRESULT TicketsFor( UserTransport &transport, const TicketRequest &request, Tickets &tickets, const std::atomic<bool> &cancel ) try
{
    tickets = {};
    XmlNode response;
    auto hr = Call( transport, request, "tickets", response, cancel );
    if ( FAILED( hr ) ) return hr;
    Tickets value;
    const auto user = Field( response, "User" ), device = Field( response, "Device" ),
        id = Field( response, "AccountId" ), source = Field( response, "IdentitySource" );
    uint64_t userExpiry = 0, deviceExpiry = 0;
    auto safe = []( const std::string *text ) { return text && !text->empty() && text->size() <= 24000 &&
        std::all_of( text->begin(), text->end(), []( unsigned char c ) { return c >= 0x21 && c < 0x7f && c != '"' && c != 0x5c; } ); };
    if ( !safe( user ) || !safe( device ) || !Identity( id ) || !source || *source != "authenticated-msa-derived-v1" ||
        !Number( response, "Generation", value.generation ) || value.generation != request.generation ||
        !Number( response, "TicketGeneration", value.ticketGeneration ) || !value.ticketGeneration ||
        !Number( response, "UserExpires", userExpiry ) || !Number( response, "DeviceExpires", deviceExpiry ) ||
        !Number( response, "Expires", value.expires ) || value.expires > std::min( userExpiry, deviceExpiry ) ) return E_UNEXPECTED;
    if ( value.expires <= transport.SessionTime() + 600000000ull ) return Expired;
    value.user = *user; value.device = *device; value.accountId = *id; value.bindingVersion = 2;
    value.userOnly = request.userOnly;
    if ( cancel ) return E_ABORT;
    tickets = std::move( value ); return S_OK;
}
catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
catch ( ... ) { return E_FAIL; }
inline HRESULT Validate( UserTransport &transport, const TicketRequest &request, const std::atomic<bool> &cancel ) try
{
    XmlNode output; return Call( transport, request, "validate", output, cancel );
}
catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
catch ( ... ) { return E_FAIL; }
}
