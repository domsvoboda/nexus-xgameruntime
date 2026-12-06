/*
 * Xbox Game runtime Library
 *  GDK Component: System API -> XUser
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

#include "AuthSession.h"
#include "AccountMetadata.h"
#include "../../HttpClient.h"
#define XODUS_MSA_TOKEN_REQUEST 3
#include "PrivilegeClaims.h"
#include "OfflineIdentity.h"
#include "AuthRejectionMetadata.h"
#include "../../Runtime/TitleIdentityDiagnostics.h"
#include <wincrypt.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <cmath>
#include <new>
#include <type_traits>

ULONG WINAPI AuthSession::AddRef() { return InterlockedIncrement( &ref ); }
ULONG WINAPI AuthSession::Release()
{
    auto remaining = InterlockedDecrement( &ref );
    if ( !remaining ) delete this;
    return remaining;
}
AuthSession::~AuthSession()
{
        ClearTicketSecrets();
        if ( key ) BCryptDestroyKey( key );
        if ( signingAlgorithm ) BCryptCloseAlgorithmProvider( signingAlgorithm, 0 );
        if ( proofKey ) free( proofKey );
        if ( userToken ) free( userToken );
        free( deviceToken );
        free( titleToken );
        free( deviceAuth );
        free( deviceAuthAudience );
        if ( policies ) free( policies );
        if ( endpoints )
        {
            for ( UINT32 i = 0; i < endpointsLen; i++ )
            {
                WindowsDeleteString( endpoints[i].protocol );
                WindowsDeleteString( endpoints[i].host );
                WindowsDeleteString( endpoints[i].path );
                WindowsDeleteString( endpoints[i].relyingParty );
                WindowsDeleteString( endpoints[i].tokenType );
            }
            free( endpoints );
        }
        DeleteCriticalSection( &deviceAuthSection );

}

static const WCHAR *ACCEPT_JSON[] = { L"application/json", NULL };

HRESULT parse_json( const char *json, SIZE_T jsonLen, IJsonObject **object )
{
    static const WCHAR *name = RuntimeClass_Windows_Data_Json_JsonValue;
    IJsonValueStatics *statics;
    HSTRING_HEADER header;
    IJsonValue *value;
    UINT32 wJsonLen;
    HSTRING string;
    WCHAR *wJson;
    HRESULT hr;

    if ( !object ) return E_POINTER;
    *object = nullptr;
    if ( !json || !jsonLen || jsonLen > 4 * 1024 * 1024 ) return E_INVALIDARG;
    if ( !( wJsonLen = MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, json, jsonLen, NULL, 0 ) ) )
        return HRESULT_FROM_WIN32( GetLastError() );
    if ( FAILED( hr = WindowsCreateStringReference( name, wcslen( name ), &header, &string ) ) ) return hr;
    if ( FAILED( hr = RoGetActivationFactory( string, __uuidof( IJsonValueStatics ), ( void ** )&statics ) ) )
        return hr;
    if ( !( wJson =
                static_cast<std::remove_reference_t<decltype( wJson )>>( calloc( wJsonLen + 1, sizeof( WCHAR ) ) ) ) )
    {
        ( statics )->Release();
        return E_OUTOFMEMORY;
    }

    if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, json, jsonLen, wJson, wJsonLen ) ) goto error;
    if ( FAILED( hr = WindowsCreateStringReference( wJson, wJsonLen, &header, &string ) ) ) goto cleanup;
    if ( FAILED( hr = ( statics )->Parse( string, &value ) ) ) goto cleanup;
    hr = ( value )->GetObject( object );
    ( value )->Release();
    goto cleanup;

error:
    hr = HRESULT_FROM_WIN32( GetLastError() );
cleanup:
    ( statics )->Release();
    free( wJson );
    return hr;
}


/* Private opt-in diagnostics: numeric metadata only, never credentials or URLs.
 * The caller must pre-create the private file; bounded to 32 KiB. */
void auth_metadata( const char *phase, AuthSession * user, HRESULT hr, DWORD status, BOOL requested_title,
                           BOOL actual_title )
{
    static SRWLOCK lock = SRWLOCK_INIT;
    DWORD saved_error = GetLastError(), length, written;
    char path[MAX_PATH], line[256];
    LARGE_INTEGER size, end;
    HANDLE file;
    unsigned int i;
    static const char *const phases[] = { "windows-title",
                                          "windows-title-optional",
                                          "sisu",
                                          "resolve-privilege",
                                          "get-token-complete",
                                          "get-token-begin",
                                          "xsts",
                                          "xsts-begin",
                                          "privilege-identity-claim",
                                          "privilege-permissions-claim",
                                          "store-license",
                                          "store-license-begin",
                                          "store-license-size",
                                          "store-license-result",
                                          "store-can-acquire-package-begin",
                                          "store-can-acquire-store-begin",
                                          "store-package-license-begin",
                                          "store-package-current-id-query",
                                          "store-package-current-id-match",
                                          "store-winrt-game-license-result",
                                          "store-winrt-collection-result",
                                          "store-winrt-package-updates-result",
                                          "store-winrt-async-task",
                                          "store-winrt-async-callback",
                                          "store-winrt-async-results",
                                          "store-entitled-result",
                                          "store-addon-license-result",
                                          "store-entitled-receipt",
                                          "store-entitled-inventory",
                                          "store-entitled-metadata",
                                          "init-default-begin",
                                          "init-default-end",
                                          "init-default-parse",
                                          "init-tickets-begin",
                                          "init-tickets-end",
                                          "init-device-begin",
                                          "init-device-end",
                                          "init-sisu-begin",
                                          "init-sisu-end",
                                          "init-current-begin",
                                          "init-current-end",
                                          "init-current-parse",
                                          "init-worker-begin",
                                          "init-attempt-begin",
                                          "init-attempt-end",
                                          "init-retry",
                                          "init-complete",
                                          "user-add-begin",
                                          "user-local-init",
                                          "user-add-complete" };

    length = GetEnvironmentVariableA( "XUSER_AUTH_METADATA_LOG", path, sizeof( path ) );
    if ( !length || length >= sizeof( path ) ) goto done;
    if ( !phase ) goto done;
    for ( i = 0; i < ARRAY_SIZE( phases ); ++i )
        if ( !strcmp( phase, phases[i] ) ) break;
    if ( i == ARRAY_SIZE( phases ) ) goto done;
    length = snprintf( line, sizeof( line ),
                       "AUTH_META phase=%s hr=%08lx http=%lu device=%u user=%u title=%u requested_title=%u "
                       "actual_title=%u tick=%lu thread=%lu\n",
                       phase, ( unsigned long )( UINT32 )hr, ( unsigned long )status, !!( user && user->deviceToken ),
                       !!( user && user->userToken ), !!( user && user->titleToken ), !!requested_title, !!actual_title,
                       ( unsigned long )GetTickCount(), ( unsigned long )GetCurrentThreadId() );
    if ( length >= sizeof( line ) ) goto done;
    AcquireSRWLockExclusive( &lock );
    file = CreateFileA( path, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL );
    if ( file != INVALID_HANDLE_VALUE )
    {
        if ( GetFileType( file ) == FILE_TYPE_DISK && GetFileSizeEx( file, &size ) && size.QuadPart + length <= 32768 )
        {
            end.QuadPart = 0;
            if ( SetFilePointerEx( file, end, NULL, FILE_END ) ) WriteFile( file, line, length, &written, NULL );
        }
        CloseHandle( file );
    }
    ReleaseSRWLockExclusive( &lock );
done:
    SetLastError( saved_error );
}


static UINT64 IssuerExpiry( IJsonObject *object )
{
    HSTRING text = nullptr;
    if ( FAILED( get_json_string( object, L"NotAfter", &text ) ) ) return 0;
    UINT32 length = 0;
    const auto raw = WindowsGetStringRawBuffer( text, &length );
    const auto expiry = nexus::user::AuthorizationExpiry( std::wstring_view( raw, length ) );
    WindowsDeleteString( text );
    return expiry;
}

#include "Tickets.h"

static HRESULT device_auth( AuthSession * user, const char *deviceTicket, char **deviceToken )
{
    static const char requestTemplate[] = "{\"RelyingParty\":\"http://"
                                          "auth.xboxlive.com\",\"TokenType\":\"JWT\",\"Properties\":{\"AuthMethod\":"
                                          "\"RPS\",\"SiteName\":\"user.auth.xboxlive.com\",\"ProofKey\":";
    SIZE_T size = ARRAY_SIZE( requestTemplate ) + strlen( user->proofKey ) + strlen( ",\"RpsTicket\":\"\"}}" ) +
                  strlen( deviceTicket );
    WCHAR header[116] = { 'S', 'i', 'g', 'n', 'a', 't', 'u', 'r', 'e', ':', ' ' };
    IJsonObject *object = NULL;
    const WCHAR *tokenBuffer;
    HSTRING token = NULL;
    BYTE *buffer = NULL;
    char signature[104];
    HRESULT hr;
    char *body;

    if ( !( body = static_cast<std::remove_reference_t<decltype( body )>>( calloc( 1, size ) ) ) ) return E_OUTOFMEMORY;
    strcpy( body, requestTemplate );
    strcat( body, user->proofKey );
    strcat( body, ",\"RpsTicket\":\"" );
    strcat( body, deviceTicket );
    strcat( body, "\"}}" );
    if ( FAILED( hr = ( user )->GetSignature( 1, "POST", "https://device.auth.xboxlive.com/device/authenticate", "",
                                              size - 1, body, signature ) ) )
        goto cleanup;
    if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, signature, 104, header + 11, 104 ) ) goto error;
    if ( FAILED( hr = user->ProtocolRequest( L"POST", L"https://device.auth.xboxlive.com/device/authenticate", body,
                                                       header, ACCEPT_JSON, &buffer, &size, user->cancelled ) ) )
        goto cleanup;
    if ( FAILED( hr = parse_json( ( char * )buffer, size, &object ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_string( object, L"Token", &token ) ) ) goto cleanup;
    user->credentialExpiry = IssuerExpiry( object );
    tokenBuffer = WindowsGetStringRawBuffer( token, NULL );
    if ( !( size = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, tokenBuffer, -1, NULL, 0, NULL, NULL ) ) )
        goto error;
    if ( !( *deviceToken = static_cast<std::remove_reference_t<decltype( *deviceToken )>>( calloc( 1, size ) ) ) )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, tokenBuffer, -1, *deviceToken, size, NULL, NULL ) )
        goto error;
    goto cleanup;

error:
    hr = HRESULT_FROM_WIN32( GetLastError() );
cleanup:
    if ( FAILED( hr ) && *deviceToken ) free( *deviceToken );
    if ( object ) ( object )->Release();
    if ( token ) WindowsDeleteString( token );
    if ( buffer ) free( buffer );
    free( body );
    return hr;
}

/* Account-only authentication uses the already authorized MSA user audience.
 * It neither requests nor supplies a title token. The same session proof key
 * signs device authentication, user authentication and the subsequent XSTS. */
static HRESULT user_only_auth( AuthSession *user, const char *ticket )
{
    std::string body = "{\"RelyingParty\":\"http://auth.xboxlive.com\",\"TokenType\":\"JWT\",\"Properties\":{\"AuthMethod\":\"RPS\",\"SiteName\":\"user.auth.xboxlive.com\",\"RpsTicket\":\"";
    body += ticket;
    body += "\"}}";
    if ( body.size() > 8192 ) return E_INVALIDARG;
    BYTE *buffer = nullptr; SIZE_T size = 0; DWORD status = 0;
    IJsonObject *object = nullptr; HSTRING token = nullptr;
    auto hr = auth_signed_request( user, "POST", "https://user.auth.xboxlive.com/user/authenticate", nullptr,
        "x-xbl-contract-version: 1\r\nContent-Type: application/json\r\n", body.data(), body.size(), &status, &buffer, &size );
    SecureZeroMemory( body.data(), body.size() );
    user->serviceStatus = status;
    if ( SUCCEEDED( hr ) && status != 200 ) hr = E_ACCESSDENIED;
    if ( SUCCEEDED( hr ) ) hr = parse_json( reinterpret_cast<char *>( buffer ), size, &object );
    if ( SUCCEEDED( hr ) ) hr = get_json_string( object, L"Token", &token );
    if ( SUCCEEDED( hr ) )
    {
        auto expiry = IssuerExpiry( object );
        if ( !expiry ) hr = E_UNEXPECTED;
        else if ( !( user->userToken = hstring_to_utf8( token ) ) ) hr = E_OUTOFMEMORY;
        else if ( !*user->userToken ) hr = E_UNEXPECTED;
        else user->credentialExpiry = std::min( user->credentialExpiry, expiry );
    }
    if ( token ) WindowsDeleteString( token );
    if ( object ) object->Release();
    if ( buffer ) SecureZeroMemory( buffer, size );
    free( buffer );
    return hr;
}

HRESULT auth_xsts_authorize( AuthSession * user, const char *relyingParty, BOOL title, char **auth,
                                         XUserPrivilege privilege, BOOLEAN *granted, bool presence, UINT64 *expires, std::string *privileges, const std::atomic<bool> *cancel );
static HRESULT xuser_signed_request_cancellable( AuthSession * user, const char *method, const char *url,
                                                 const char *auth, const char *extraHeaders, const void *body,
                                                 DWORD bodySize, DWORD *status, BYTE **buffer, SIZE_T *bufferSize,
                                                 const std::atomic<bool> *cancel, SIZE_T limit = 0,
                                                 SRWLOCK *signatureLock = nullptr );
char *hstring_to_utf8( HSTRING string );
WCHAR *utf8_to_wide( const char *string );

/* Server title claims carry a decimal title id, either as a JSON number or as
 * a canonical decimal string. Reject hex, signs, leading zeroes, fractions and
 * values outside the runtime's 32-bit title id. */
static bool canonical_title_claim_id( const WCHAR *text, UINT32 length, UINT32 *titleId )
{
    UINT64 value = 0;
    if ( !text || !length || length > 10 || !titleId ) return false;
    for ( UINT32 i = 0; i < length; ++i )
    {
        if ( text[i] < L'0' || text[i] > L'9' ) return false;
        if ( i == 0 && text[i] == L'0' ) return false;
        value = value * 10 + ( text[i] - L'0' );
        if ( value > MAXDWORD ) return false;
    }
    if ( !value ) return false;
    *titleId = static_cast<UINT32>( value );
    return true;
}

/* The title token is opaque; only its documented DisplayClaims.xti.tid field
 * establishes which title the server issued it for. Missing or malformed
 * claims never establish a binding. */
static HRESULT title_token_claim_title( IJsonObject *titleToken, UINT32 *titleId )
{
    IJsonObject *claims = nullptr, *xti = nullptr;
    HSTRING text = nullptr;
    DOUBLE number = 0;
    HRESULT hr;
    if ( !titleToken || !titleId ) return E_INVALIDARG;
    *titleId = 0;
    if ( FAILED( hr = get_json_object( titleToken, L"DisplayClaims", &claims ) ) ) goto done;
    if ( FAILED( hr = get_json_object( claims, L"xti", &xti ) ) ) goto done;
    hr = get_json_string( xti, L"tid", &text );
    if ( SUCCEEDED( hr ) )
    {
        UINT32 length = 0;
        const WCHAR *raw = text ? WindowsGetStringRawBuffer( text, &length ) : nullptr;
        hr = canonical_title_claim_id( raw, length, titleId ) ? S_OK : E_INVALIDARG;
    }
    else if ( SUCCEEDED( hr = get_json_number( xti, L"tid", &number ) ) )
    {
        if ( std::isfinite( number ) && number > 0 && number <= MAXDWORD && std::floor( number ) == number )
            *titleId = static_cast<UINT32>( number );
        else
            hr = E_INVALIDARG;
    }
done:
    if ( xti ) xti->Release();
    if ( claims ) claims->Release();
    if ( text ) WindowsDeleteString( text );
    return hr;
}

static HRESULT sisu_auth( AuthSession * user, const char *userTicket, const char *deviceToken, WCHAR **auth )
{
    static const char requestTemplate[] = "{\"Sandbox\":\"RETAIL\",\"UseModernGamertag\":true,\"DeviceToken\":\"";
    SIZE_T size = ARRAY_SIZE( requestTemplate ) + strlen( deviceToken ) + strlen( "\",\"AccessToken\":\"\"}" ) +
                  strlen( userTicket );
    HSTRING authToken = NULL, gtg = NULL, mgs = NULL, mgt = NULL, umg = NULL, userToken = NULL, xid = NULL,
            titleToken = NULL, age = NULL;
    IJsonObject *authObject = NULL, *claims = NULL, *identity = NULL, *object = NULL, *userObject = NULL,
                *titleObject = NULL;
    WCHAR header[116] = { 'S', 'i', 'g', 'n', 'a', 't', 'u', 'r', 'e', ':', ' ' };
    char *body, signature[104];
    const WCHAR *stringBuffer;
    IJsonArray *xui = NULL;
    BYTE *buffer = NULL;
    const nexus::GameConfiguration *configuration;
    UINT32 claimedTitle = 0;
    HRESULT claimResult = E_FAIL;
    const char *binding = "missing";
    HRESULT hr;

    /* A new SISU exchange replaces the title proof. Never retain a token from
     * an earlier attempt when this response omits, malforms or changes it. */
    free( user->titleToken );
    user->titleToken = NULL;
    user->titleTokenTitleId = 0;

    if ( !( body = static_cast<std::remove_reference_t<decltype( body )>>( calloc( 1, size ) ) ) ) return E_OUTOFMEMORY;
    strcpy( body, requestTemplate );
    strcat( body, deviceToken );
    strcat( body, "\",\"AccessToken\":\"" );
    strcat( body, userTicket );
    strcat( body, "\"}" );
    if ( FAILED( hr = ( user )->GetSignature( 1, "POST", "https://sisu.xboxlive.com/authorize", "", size - 1, body,
                                              signature ) ) )
        goto cleanup;
    if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, signature, 104, header + 11, 104 ) ) goto error;
    if ( FAILED( hr = user->ProtocolRequest( L"POST", L"https://sisu.xboxlive.com/authorize", body, header, ACCEPT_JSON,
                                                       &buffer, &size, user->cancelled ) ) )
        goto cleanup;

    if ( FAILED( hr = parse_json( ( char * )buffer, size, &object ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_object( object, L"UserToken", &userObject ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_string( userObject, L"Token", &userToken ) ) ) goto cleanup;
    user->credentialExpiry = std::min( user->credentialExpiry, IssuerExpiry( userObject ) );
    stringBuffer = WindowsGetStringRawBuffer( userToken, NULL );
    if ( !( size = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, stringBuffer, -1, NULL, 0, NULL, NULL ) ) )
        goto error;
    if ( !( user->userToken = static_cast<std::remove_reference_t<decltype( user->userToken )>>( calloc( 1, size ) ) ) )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, stringBuffer, -1, user->userToken, size, NULL, NULL ) )
        goto error;
    configuration = user->Configuration();
    binding = configuration ? ( configuration->titleId ? "missing" : "no-title" ) : "no-config";
    if ( configuration && configuration->titleId )
    {
        if ( SUCCEEDED( get_json_object( object, L"TitleToken", &titleObject ) ) )
        {
            if ( SUCCEEDED( get_json_string( titleObject, L"Token", &titleToken ) ) )
            {
                claimResult = title_token_claim_title( titleObject, &claimedTitle );
                if ( FAILED( claimResult ) )
                    binding = claimResult == WEB_E_JSON_VALUE_NOT_FOUND ? "missing" : "malformed";
                else if ( claimedTitle != configuration->titleId )
                    binding = "mismatch";
                else
                {
                    user->credentialExpiry = std::min( user->credentialExpiry, IssuerExpiry( titleObject ) );
                    auto bound = hstring_to_utf8( titleToken );
                    if ( bound && *bound )
                    {
                        user->titleToken = bound;
                        user->titleTokenTitleId = claimedTitle;
                        binding = "bound";
                    }
                    else
                    {
                        free( bound );
                        binding = "malformed";
                    }
                }
            }
            else
                binding = "malformed";
        }
    }
    nexus::title_identity::WriteBinding( configuration, claimResult, claimedTitle, binding );
    if ( FAILED( hr = get_json_object( object, L"AuthorizationToken", &authObject ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_object( authObject, L"DisplayClaims", &claims ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_array( claims, L"xui", &xui ) ) ) goto cleanup;
    if ( FAILED( hr = ( xui )->GetObjectAt( 0, &identity ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_string( identity, L"xid", &xid ) ) ) goto cleanup;
    {
        UINT32 length;
        UINT64 parsed = 0;
        stringBuffer = WindowsGetStringRawBuffer( xid, &length );
        if ( !length || length > 20 )
        {
            hr = E_UNEXPECTED;
            goto cleanup;
        }
        for ( UINT32 i = 0; i < length; ++i )
        {
            if ( stringBuffer[i] < '0' || stringBuffer[i] > '9' ||
                 parsed > ( ~UINT64( 0 ) - ( stringBuffer[i] - '0' ) ) / 10 )
            {
                hr = E_UNEXPECTED;
                goto cleanup;
            }
            parsed = parsed * 10 + stringBuffer[i] - '0';
        }
        if ( !parsed )
        {
            hr = E_UNEXPECTED;
            goto cleanup;
        }
        user->xuid = parsed;
    }
    user->age_group = XUserAgeGroup::Unknown;
    if ( SUCCEEDED( get_json_string( identity, L"agg", &age ) ) )
    {
        stringBuffer = WindowsGetStringRawBuffer( age, NULL );
        if ( !wcscmp( stringBuffer, L"Child" ) )
            user->age_group = XUserAgeGroup::Child;
        else if ( !wcscmp( stringBuffer, L"Teen" ) )
            user->age_group = XUserAgeGroup::Teen;
        else if ( !wcscmp( stringBuffer, L"Adult" ) )
            user->age_group = XUserAgeGroup::Adult;
    }
    if ( FAILED( hr = get_json_string( identity, L"gtg", &gtg ) ) ) goto cleanup;
    stringBuffer = WindowsGetStringRawBuffer( gtg, NULL );
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, stringBuffer, -1, user->gamertag, 16, NULL, NULL ) )
        goto error;
    if ( FAILED( hr = get_json_string( identity, L"mgt", &mgt ) ) ) goto cleanup;
    stringBuffer = WindowsGetStringRawBuffer( mgt, NULL );
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, stringBuffer, -1, user->modernGamertag, 97, NULL, NULL ) )
        goto error;
    if ( SUCCEEDED( hr = get_json_string( identity, L"mgs", &mgs ) ) )
    {
        stringBuffer = WindowsGetStringRawBuffer( mgs, NULL );
        if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, stringBuffer, -1, user->modernGamertagSuffix, 15,
                                   NULL, NULL ) )
            goto error;
    }
    else if ( hr != WEB_E_JSON_VALUE_NOT_FOUND )
        goto cleanup;
    if ( FAILED( hr = get_json_string( identity, L"umg", &umg ) ) ) goto cleanup;
    stringBuffer = WindowsGetStringRawBuffer( umg, NULL );
    if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, stringBuffer, -1, user->uniqueModernGamertag, 101, NULL,
                               NULL ) )
        goto error;
    if ( FAILED( hr = get_json_string( authObject, L"Token", &authToken ) ) ) goto cleanup;
    stringBuffer = WindowsGetStringRawBuffer( authToken, NULL );
    if ( !( *auth = static_cast<std::remove_reference_t<decltype( *auth )>>(
                calloc( wcslen( L"Authorization: XBL3.0 x=-;" ) + wcslen( stringBuffer ) + 1, sizeof( WCHAR ) ) ) ) )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    wcscpy( *auth, L"Authorization: XBL3.0 x=-;" );
    wcscat( *auth, stringBuffer );
    goto cleanup;

error:
    hr = HRESULT_FROM_WIN32( GetLastError() );
cleanup:
    auth_metadata( "sisu", user, hr, 0, TRUE, !!user->titleToken );
    if ( authObject ) ( authObject )->Release();
    if ( userObject ) ( userObject )->Release();
    if ( titleObject ) ( titleObject )->Release();
    if ( titleToken ) WindowsDeleteString( titleToken );
    if ( authToken ) WindowsDeleteString( authToken );
    if ( userToken ) WindowsDeleteString( userToken );
    if ( identity ) ( identity )->Release();
    if ( claims ) ( claims )->Release();
    if ( object ) ( object )->Release();
    if ( gtg ) WindowsDeleteString( gtg );
    if ( mgs ) WindowsDeleteString( mgs );
    if ( mgt ) WindowsDeleteString( mgt );
    if ( umg ) WindowsDeleteString( umg );
    if ( xid ) WindowsDeleteString( xid );
    if ( age ) WindowsDeleteString( age );
    if ( xui ) ( xui )->Release();
    if ( buffer ) free( buffer );
    free( body );
    return hr;
}

/* Schema-0 packages can identify their title without a declared MSA client.
 * Explicit and modern clients keep the SISU title flow. */
static bool legacy_title_eligible( const nexus::GameConfiguration *config )
{
    return config && config->titleId && config->msaAppId.empty() &&
           config->game.attribute( "configVersion" ) == "0";
}

/* Legacy Windows packages can identify their title without an MSA client.
 * Request genuine device/proof-bound title authentication, then retain the
 * existing strict server-claim check. No fallback application becomes a title. */
static HRESULT windows_title_auth( AuthSession * user )
{
    const auto *config = nexus::GetGameConfiguration();
    if ( !legacy_title_eligible( config ) ) return E_INVALIDARG;
    if ( user->cancelled ) return E_ABORT;
    if ( !user->deviceToken || !user->proofKey ) return E_GAMEUSER_NO_AUTH_USER;
    char *body = NULL, *bound = NULL;
    BYTE *buffer = NULL;
    SIZE_T responseSize = 0;
    DWORD status = 0;
    IJsonObject *object = NULL;
    HSTRING token = NULL;
    UINT32 claimed = 0;
    HRESULT hr;
    SIZE_T capacity = strlen( user->deviceToken ) + strlen( user->proofKey ) + 256;
    if ( !( body = static_cast<char *>( calloc( 1, capacity ) ) ) ) return E_OUTOFMEMORY;
    int count = snprintf( body, capacity,
        "{\"RelyingParty\":\"http://auth.xboxlive.com\",\"TokenType\":\"JWT\",\"Properties\":{"
        "\"DeviceToken\":\"%s\",\"TitleId\":%lu,\"ProofKey\":%s}}",
        user->deviceToken, static_cast<unsigned long>( config->titleId ), user->proofKey );
    if ( count < 0 || static_cast<SIZE_T>( count ) >= capacity ) { hr = E_INVALIDARG; goto done; }
    hr = xuser_signed_request_cancellable( user, "POST", "https://title.auth.xboxlive.com/title/authenticate", NULL,
        "Content-Type: application/json\r\nx-xbl-contract-version: 1\r\n", body, count,
        &status, &buffer, &responseSize, &user->cancelled );
    if ( FAILED( hr ) ) goto done;
    if ( user->cancelled ) { hr = E_ABORT; goto done; }
    if ( status != 200 ) { hr = HRESULT_FROM_WIN32( ERROR_ACCESS_DENIED ); goto done; }
    if ( FAILED( hr = parse_json( reinterpret_cast<char *>( buffer ), responseSize, &object ) ) ) goto done;
    if ( FAILED( hr = title_token_claim_title( object, &claimed ) ) ) goto done;
    if ( claimed != config->titleId ) { hr = E_ACCESSDENIED; goto done; }
    if ( FAILED( hr = get_json_string( object, L"Token", &token ) ) ) goto done;
    bound = hstring_to_utf8( token );
    if ( !bound || !*bound ) { hr = E_UNEXPECTED; goto done; }
    free( user->titleToken );
    user->titleToken = bound;
    bound = NULL;
    user->titleTokenTitleId = claimed;
    hr = S_OK;
done:
    auth_metadata( "windows-title", user, hr, status, TRUE, SUCCEEDED( hr ) );
    nexus::title_identity::WriteBinding( config, hr, claimed, SUCCEEDED( hr ) ? "bound" : "missing" );
    if ( token ) WindowsDeleteString( token );
    if ( object ) object->Release();
    free( bound );
    free( buffer );
    free( body );
    return hr;
}

/* Signed headers for current-title discovery over the Windows title proof.
 * The title token must carry this title's claim and the title-bearing XSTS
 * assertion must name the signed-in canonical XUID; a missing, malformed or
 * foreign identity never yields authorization. */
static HRESULT legacy_title_headers( AuthSession * user, WCHAR **headers )
{
    char *authorization = NULL, signature[105] = { 0 };
    HRESULT hr;

    if ( !headers ) return E_INVALIDARG;
    *headers = NULL;
    if ( FAILED( hr = windows_title_auth( user ) ) ) return hr;
    if ( FAILED( hr = auth_xsts_authorize( user, "http://xboxlive.com", TRUE, &authorization, static_cast<XUserPrivilege>( 0 ), nullptr, true, nullptr, nullptr, &user->cancelled ) ) )
        goto done;
    if ( user->cancelled )
    {
        hr = E_ABORT;
        goto done;
    }
    if ( FAILED( hr = user->GetSignature( 1, "GET", "https://title.mgt.xboxlive.com/titles/current/endpoints",
                                          authorization, 0, NULL, signature ) ) )
        goto done;
    {
        std::string text = std::string( "Authorization: " ) + authorization + "\r\nSignature: " + signature +
                           "\r\nx-xbl-contract-version: 1\r\n";
        if ( !( *headers = utf8_to_wide( text.c_str() ) ) ) hr = E_OUTOFMEMORY;
    }
done:
    free( authorization );
    return hr;
}

HRESULT AuthSession::LoadEndpoints( const BYTE *buffer, SIZE_T size )
{
    AuthSession *user = this;
    IJsonObject *payload = NULL, *tmpObject = NULL;
    IJsonArray *jsonEndpoints = NULL, *jsonPolicies = NULL;
    IVector_IJsonValue *jsonEndpointsVector = NULL, *jsonPoliciesVector = NULL;
    struct policy *policyCursor = NULL;
    struct endpoint *endpointCursor = NULL;
    DOUBLE jsonNumber;
    UINT32 arraySize;
    HSTRING hostType = NULL;
    const WCHAR *hostTypeRaw = NULL;
    HRESULT hr = S_OK;

    if ( FAILED( hr = parse_json( ( char * )buffer, size, &payload ) ) ) return hr;
    if ( FAILED( hr = get_json_array( payload, L"EndPoints", &jsonEndpoints ) ) ) goto cleanup;
    if ( FAILED( get_json_array( payload, L"SignaturePolicies", &jsonPolicies ) ) ) jsonPolicies = NULL;

    if ( jsonPolicies )
    {
        if ( FAILED( hr = ( jsonPolicies )
                              ->QueryInterface( __uuidof( IVector_IJsonValue ), ( void ** )&jsonPoliciesVector ) ) )
            goto cleanup;
        if ( FAILED( hr = ( jsonPoliciesVector )->get_Size( &arraySize ) ) ) goto cleanup;

        if ( arraySize > 8192 - user->policiesLen )
        {
            hr = E_INVALIDARG;
            goto cleanup;
        }
        if ( !( policyCursor = static_cast<std::remove_reference_t<decltype( policyCursor )>>(
                    realloc( user->policies, sizeof( struct policy ) * ( user->policiesLen + arraySize ) ) ) ) &&
             arraySize )
        {
            hr = E_OUTOFMEMORY;
            goto cleanup;
        }
        user->policies = policyCursor;
        policyCursor = user->policies ? user->policies + user->policiesLen : nullptr;
        user->policiesLen = user->policiesLen + arraySize;

        for ( UINT32 i = 0; i < arraySize; i++ )
        {
            if ( FAILED( hr = ( jsonPolicies )->GetObjectAt( i, &tmpObject ) ) ) goto cleanup;

            if ( FAILED( hr = get_json_number( tmpObject, L"Version", &jsonNumber ) ) ) goto cleanup;
            if ( !std::isfinite( jsonNumber ) || jsonNumber < 0 || jsonNumber > MAXDWORD ||
                 std::floor( jsonNumber ) != jsonNumber )
            {
                hr = E_INVALIDARG;
                goto cleanup;
            }
            ( *( policyCursor + i ) ).version = ( UINT32 )jsonNumber;
            if ( FAILED( hr = get_json_number( tmpObject, L"MaxBodyBytes", &jsonNumber ) ) ) goto cleanup;
            if ( !std::isfinite( jsonNumber ) || jsonNumber < 0 || jsonNumber > MAXDWORD ||
                 std::floor( jsonNumber ) != jsonNumber )
            {
                hr = E_INVALIDARG;
                goto cleanup;
            }
            ( *( policyCursor + i ) ).maxBodyBytes = ( UINT32 )jsonNumber;

            ( policyCursor + i )->authorizationOnly = false;
            if ( selectedAccount )
            {
                // Unknown fields may change signed-header selection or canonicalization.
                // Support the observed ES256/XBL v1 policy, without ignoring unknown fields.
                using PolicyFields = ABI::Windows::Foundation::Collections::IMap<HSTRING, IJsonValue *>;
                PolicyFields *fields = nullptr;
                UINT32 fieldCount = 0;
                hr = tmpObject->QueryInterface( __uuidof( PolicyFields ), reinterpret_cast<void **>( &fields ) );
                if ( FAILED( hr ) ) goto cleanup;
                hr = fields->get_Size( &fieldCount );
                fields->Release();
                if ( FAILED( hr ) ) goto cleanup;
                UINT32 knownFields = 2;
                bool supported = true;
                const WCHAR *names[] = { L"SupportedAlgorithms", L"SupportedSignatureTypes" };
                const WCHAR *expected[] = { L"ES256", L"XBL" };
                for ( unsigned field = 0; field < 2; ++field )
                {
                    IJsonArray *values = nullptr;
                    HSTRING value = nullptr;
                    UINT32 count = 0;
                    hr = get_json_array( tmpObject, names[field], &values );
                    if ( hr == WEB_E_JSON_VALUE_NOT_FOUND ) continue;
                    ++knownFields;
                    if ( FAILED( hr ) ) { supported = false; continue; }
                    IVector_IJsonValue *list = nullptr;
                    hr = values->QueryInterface( __uuidof( IVector_IJsonValue ), reinterpret_cast<void **>( &list ) );
                    if ( SUCCEEDED( hr ) ) { hr = list->get_Size( &count ); list->Release(); }
                    if ( SUCCEEDED( hr ) && count == 1 ) hr = values->GetStringAt( 0, &value );
                    if ( FAILED( hr ) || count != 1 || !value ||
                         wcscmp( WindowsGetStringRawBuffer( value, nullptr ), expected[field] ) ) supported = false;
                    WindowsDeleteString( value ); values->Release();
                }
                ( *( policyCursor + i ) ).authorizationOnly = supported && fieldCount == knownFields;
                hr = S_OK;
            }

            ( tmpObject )->Release();
            tmpObject = NULL;
        }
    }

    if ( FAILED( hr = ( jsonEndpoints )
                          ->QueryInterface( __uuidof( IVector_IJsonValue ), ( void ** )&jsonEndpointsVector ) ) )
        goto cleanup;
    if ( FAILED( hr = ( jsonEndpointsVector )->get_Size( &arraySize ) ) ) goto cleanup;

    if ( arraySize > 8192 - user->endpointsLen )
    {
        hr = E_INVALIDARG;
        goto cleanup;
    }
    if ( !( endpointCursor = static_cast<std::remove_reference_t<decltype( endpointCursor )>>(
                realloc( user->endpoints, sizeof( struct endpoint ) * ( user->endpointsLen + arraySize ) ) ) ) &&
         arraySize )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    user->endpoints = endpointCursor;
    // Reallocation can move endpoint records. Restore only self-owned policy
    // pointers, never dereference a pointer into a previously reallocated array.
    for ( UINT32 i = 0; i < user->endpointsLen; ++i )
        if ( user->endpoints[i].policy ) user->endpoints[i].policy = &user->endpoints[i].policyValue;
    endpointCursor = user->endpoints ? user->endpoints + user->endpointsLen : nullptr;
    user->endpointsLen = user->endpointsLen + arraySize;
    if ( arraySize ) memset( endpointCursor, 0, sizeof( struct endpoint ) * arraySize );

    for ( UINT32 i = 0; i < arraySize; i++ )
    {
        if ( FAILED( hr = ( jsonEndpoints )->GetObjectAt( i, &tmpObject ) ) ) goto cleanup;

        if ( FAILED( hr = get_json_string( tmpObject, L"Protocol", &( endpointCursor + i )->protocol ) ) ) goto cleanup;
        if ( FAILED( hr = get_json_string( tmpObject, L"Host", &( endpointCursor + i )->host ) ) ) goto cleanup;
        if ( FAILED( get_json_string( tmpObject, L"Path", &( endpointCursor + i )->path ) ) )
            ( endpointCursor + i )->path = NULL;

        if ( FAILED( get_json_string( tmpObject, L"RelyingParty", &( endpointCursor + i )->relyingParty ) ) )
            ( endpointCursor + i )->relyingParty = NULL;
        if ( FAILED( get_json_string( tmpObject, L"TokenType", &( endpointCursor + i )->tokenType ) ) )
            ( endpointCursor + i )->tokenType = NULL;
        hr = get_json_number( tmpObject, L"SignaturePolicyIndex", &jsonNumber );
        if ( SUCCEEDED( hr ) )
        {
            if ( !std::isfinite( jsonNumber ) || jsonNumber < 0 || std::floor( jsonNumber ) != jsonNumber ||
                 !policyCursor || jsonNumber >= ( user->policiesLen - ( policyCursor - user->policies ) ) )
            {
                hr = E_INVALIDARG;
                goto cleanup;
            }
            ( endpointCursor + i )->policyValue = policyCursor[( UINT32 )jsonNumber];
            ( endpointCursor + i )->policy = &( endpointCursor + i )->policyValue;
        }
        else if ( hr == WEB_E_JSON_VALUE_NOT_FOUND )
        {
            ( endpointCursor + i )->policy = nullptr;
            hr = S_OK;
        }
        else
            goto cleanup;
        if ( SUCCEEDED( get_json_string( tmpObject, L"HostType", &hostType ) ) )
        {
            hostTypeRaw = WindowsGetStringRawBuffer( hostType, NULL );
            ( endpointCursor + i )->wildcard = wcscmp( hostTypeRaw, L"wildcard" ) == 0;
            WindowsDeleteString( hostType );
            hostType = NULL;
        }
        else
        {
            ( endpointCursor + i )->wildcard = FALSE;
        }

        ( tmpObject )->Release();
        tmpObject = NULL;
    }

cleanup:
    if ( jsonPoliciesVector ) ( jsonPoliciesVector )->Release();
    if ( jsonEndpointsVector ) ( jsonEndpointsVector )->Release();
    if ( jsonEndpoints ) ( jsonEndpoints )->Release();
    if ( tmpObject ) ( tmpObject )->Release();
    if ( jsonPolicies ) ( jsonPolicies )->Release();
    if ( payload ) ( payload )->Release();

    return hr;
}

HRESULT WINAPI AuthSession::Initialize( const XUserAddOptions options )
{
    static char proofKeyTemplate[] = "{\"alg\":\"ES256\",\"crv\":\"P-256\",\"kty\":\"EC\",\"use\":\"sig\",\"x\":\"";
    static const SIZE_T proofKeySize = ARRAY_SIZE( proofKeyTemplate ) + sizeof( "\",\"y\":\"\"}" ) + 85;
    BYTE blob[sizeof( BCRYPT_ECCKEY_BLOB ) + 64];
    char *x, *y;
    auto *impl = this;
    NTSTATUS status;
    ULONG dummy;
    HRESULT hr;

    ( void )options;

    /* generate signing key pair and convert public key to jwk */
    if ( !NT_SUCCESS( status = BCryptOpenAlgorithmProvider( &impl->signingAlgorithm, BCRYPT_ECDSA_P256_ALGORITHM,
                                                            nullptr, 0 ) ) )
        return HRESULT_FROM_NT( status );
    if ( !NT_SUCCESS( status = BCryptGenerateKeyPair( impl->signingAlgorithm, &impl->key, 256, 0 ) ) )
        return HRESULT_FROM_NT( status );
    if ( !NT_SUCCESS( status = BCryptFinalizeKeyPair( impl->key, 0 ) ) ) return HRESULT_FROM_NT( status );
    if ( !NT_SUCCESS( status =
                          BCryptExportKey( impl->key, NULL, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof( blob ), &dummy, 0 ) ) )
        return HRESULT_FROM_NT( status );
    if ( !( impl->proofKey =
                static_cast<std::remove_reference_t<decltype( impl->proofKey )>>( calloc( 1, proofKeySize ) ) ) )
        return E_OUTOFMEMORY;
    x = impl->proofKey + ARRAY_SIZE( proofKeyTemplate ) - 1;
    y = x + 43 + strlen( "\",\"y\":\"" );
    strcpy( impl->proofKey, proofKeyTemplate );
    if ( FAILED( hr = encode_base64_url( 32, blob + sizeof( BCRYPT_ECCKEY_BLOB ), 43, x, FALSE ) ) ) return hr;
    strcat( impl->proofKey, "\",\"y\":\"" );
    if ( FAILED( hr = encode_base64_url( 32, blob + sizeof( BCRYPT_ECCKEY_BLOB ) + 32, 43, y, FALSE ) ) ) return hr;
    strcat( impl->proofKey, "\"}" );

    InitializeConditionVariable( &impl->initCv );
    impl->initDone = 0;
    impl->initResult = E_PENDING;
    return S_OK;
}

/* An optional discovery payload that fails to parse must not publish the
 * records it appended before the failure. Only the tail beyond the marks is
 * owned by that parse; earlier endpoints and their policy copies stay intact. */
static void discard_appended_endpoints( AuthSession *user, UINT32 endpointsMark, UINT32 policiesMark )
{
    if ( user->endpointsLen > endpointsMark )
    {
        for ( UINT32 i = endpointsMark; i < user->endpointsLen; ++i )
        {
            WindowsDeleteString( user->endpoints[i].protocol );
            WindowsDeleteString( user->endpoints[i].host );
            WindowsDeleteString( user->endpoints[i].path );
            WindowsDeleteString( user->endpoints[i].relyingParty );
            WindowsDeleteString( user->endpoints[i].tokenType );
        }
        user->endpointsLen = endpointsMark;
    }
    if ( user->policiesLen > policiesMark ) user->policiesLen = policiesMark;
}

/* The endpoint/device/SISU handshake can take minutes on a cold token cache.
 * Titles time out sign-in while XUserAddAsync sits in DoWork for that long,
 * so it runs on a background thread; consumers wait through user_wait_init. */
HRESULT AuthSession::InitializeNetwork( XUserAddOptions options )
{
    AuthSession *user = this;
    ResetNetworkState();
    BYTE *currentBuffer = NULL, *defaultBuffer = NULL;
    char *deviceTicket = NULL, *deviceToken = NULL, *userTicket = NULL;
    AuthSession *impl = user;
    WCHAR *auth = NULL;
    SIZE_T size, defaultSize = 0;
    HRESULT hr;
    SilentUserTickets silentTickets( user );
    bool overlappingTickets = false, titleDiscoveryAccepted = false;
    const auto *legacyConfig = nexus::GetGameConfiguration();

    /* The launcher already found Microsoft unreachable; fail as the network would. */
    if ( nexus::user::ForcedOffline() ) return HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT );
    if ( !MsaAppId() && FullTrust() && !LegacyFullTrust() ) return E_GAME_MISSING_GAME_CONFIG;
    if ( ( !selectedAccount || ticketRequest.userOnly ) && !( options & XUserAddOptions::AddDefaultUserAllowingUI ) )
        overlappingTickets = silentTickets.Start();
    // The selected-account ticket worker alone owns tickets/ticketGeneration
    // until Take joins it. Public metadata loading does not need those fields;
    // defer the main thread's binding checks until after that join.
    auth_metadata( "init-default-begin", user, E_PENDING, 0, FALSE, FALSE );
    hr = user->ProtocolRequest( L"GET", L"https://title.mgt.xboxlive.com/titles/default/endpoints?type=1", NULL, NULL,
                                          ACCEPT_JSON, &defaultBuffer, &defaultSize, user->cancelled );
    auth_metadata( "init-default-end", user, hr, 0, FALSE, FALSE );
    if ( FAILED( hr ) ) goto cleanup;
    if ( selectedAccount && !overlappingTickets && FAILED( hr = ValidateBinding() ) ) goto cleanup;
    if ( cancelled )
    {
        hr = E_ABORT;
        goto cleanup;
    }
    hr = impl->LoadEndpoints( defaultBuffer, defaultSize );
    auth_metadata( "init-default-parse", user, hr, 0, FALSE, FALSE );
    if ( FAILED( hr ) ) goto cleanup;
    if ( selectedAccount && !overlappingTickets && FAILED( hr = ValidateBinding() ) ) goto cleanup;
    if ( cancelled )
    {
        hr = E_ABORT;
        goto cleanup;
    }
    if ( !overlappingTickets ) auth_metadata( "init-tickets-begin", user, E_PENDING, 0, FALSE, FALSE );
    hr = overlappingTickets ? silentTickets.Take( &userTicket, &deviceTicket, impl->xbox_msa_id, impl->store_msa_id ) :
        get_rps_tickets( user, options & XUserAddOptions::AddDefaultUserAllowingUI, &userTicket, &deviceTicket,
                         impl->xbox_msa_id, impl->store_msa_id );
    if ( !overlappingTickets ) auth_metadata( "init-tickets-end", user, hr, 0, FALSE, FALSE );
    if ( FAILED( hr ) ) goto cleanup;
    if ( selectedAccount && FAILED( hr = ValidateBinding() ) ) goto cleanup;
    if ( cancelled )
    {
        hr = E_ABORT;
        goto cleanup;
    }
    auth_metadata( "init-device-begin", user, E_PENDING, 0, FALSE, FALSE );
    hr = device_auth( impl, deviceTicket, &deviceToken );
    auth_metadata( "init-device-end", user, hr, 0, FALSE, FALSE );
    if ( FAILED( hr ) ) goto cleanup;
    if ( selectedAccount && FAILED( hr = ValidateBinding() ) ) goto cleanup;
    if ( cancelled )
    {
        hr = E_ABORT;
        goto cleanup;
    }
    free( impl->deviceToken );
    if ( !( impl->deviceToken = strdup( deviceToken ) ) )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    if ( ticketRequest.userOnly )
    {
        hr = user_only_auth( this, userTicket );
        if ( SUCCEEDED( hr ) ) hr = ValidateBinding();
        if ( cancelled ) hr = E_ABORT;
        goto cleanup;
    }
    auth_metadata( "init-sisu-begin", user, E_PENDING, 0, TRUE, FALSE );
    hr = sisu_auth( impl, userTicket, deviceToken, &auth );
    auth_metadata( "init-sisu-end", user, hr, 0, TRUE, !!user->titleToken );
    if ( FAILED( hr ) ) goto cleanup;
    if ( selectedAccount && FAILED( hr = ValidateBinding() ) ) goto cleanup;
    if ( cancelled )
    {
        hr = E_ABORT;
        goto cleanup;
    }
    if ( !selectedAccount && legacy_title_eligible( legacyConfig ) )
    {
        WCHAR *titleHeaders = NULL;
        BYTE *titleBuffer = NULL;
        SIZE_T titleSize = 0;
        char *previousTitleToken = impl->titleToken;
        UINT32 previousTitleTokenTitleId = impl->titleTokenTitleId;
        UINT32 endpointsMark = impl->endpointsLen, policiesMark = impl->policiesLen;
        /* The optional Windows title proof replaces, but never precedes, a
         * title token that the platform SISU exchange already bound strictly
         * to this configured title. The validated SISU authorization and that
         * proof stay live until the signed current-title discovery and its
         * payload have both been accepted. */
        impl->titleToken = NULL;
        impl->titleTokenTitleId = 0;
        hr = legacy_title_headers( impl, &titleHeaders );
        if ( SUCCEEDED( hr ) )
            hr = user->ProtocolRequest( L"GET", L"https://title.mgt.xboxlive.com/titles/current/endpoints",
                                                  NULL, titleHeaders, ACCEPT_JSON, &titleBuffer, &titleSize,
                                                  user->cancelled );
        if ( SUCCEEDED( hr ) && !cancelled ) hr = impl->LoadEndpoints( titleBuffer, titleSize );
        if ( SUCCEEDED( hr ) && !cancelled )
        {
            titleDiscoveryAccepted = true;
            free( previousTitleToken );
            free( auth );
            auth = titleHeaders;
            titleHeaders = NULL;
            currentBuffer = titleBuffer;
            size = titleSize;
            titleBuffer = NULL;
        }
        else
        {
            /* Title authentication is optional: an unsupported, denied or
             * unbound title, or a refused or invalid title discovery payload,
             * must not invalidate the authenticated local user. Discard the
             * failed attempt's proof and any partially learned endpoints,
             * restore the validated SISU state, then use platform discovery.
             * Cancellation still ends the whole operation without fallback. */
            auth_metadata( "windows-title-optional", impl, hr, 0, TRUE, FALSE );
            free( titleBuffer );
            free( titleHeaders );
            free( impl->titleToken );
            impl->titleToken = previousTitleToken;
            impl->titleTokenTitleId = previousTitleTokenTitleId;
            discard_appended_endpoints( impl, endpointsMark, policiesMark );
            if ( previousTitleToken )
                nexus::title_identity::WriteBinding( legacyConfig, S_OK, previousTitleTokenTitleId, "bound" );
            else
                nexus::title_identity::WriteBinding( legacyConfig, hr, 0, "missing" );
            if ( impl->cancelled || hr == E_ABORT )
            {
                hr = E_ABORT;
                goto cleanup;
            }
            hr = S_OK;
        }
    }
    if ( !titleDiscoveryAccepted )
    {
        auth_metadata( "init-current-begin", user, E_PENDING, 0, FALSE, FALSE );
        hr = user->ProtocolRequest( L"GET", L"https://title.mgt.xboxlive.com/titles/current/endpoints", NULL,
                                              auth, ACCEPT_JSON, &currentBuffer, &size, user->cancelled );
        auth_metadata( "init-current-end", user, hr, 0, FALSE, FALSE );
        if ( FAILED( hr ) ) goto cleanup;
        if ( selectedAccount && FAILED( hr = ValidateBinding() ) ) goto cleanup;
        if ( cancelled )
        {
            hr = E_ABORT;
            goto cleanup;
        }
        if ( selectedAccount ) ClearEndpoints();
        hr = impl->LoadEndpoints( currentBuffer, size );
        // Current-title entries take priority; retain default Xbox services.
        if ( SUCCEEDED( hr ) && selectedAccount ) hr = impl->LoadEndpoints( defaultBuffer, defaultSize );
        auth_metadata( "init-current-parse", user, hr, 0, FALSE, FALSE );
        if ( FAILED( hr ) ) goto cleanup;
        if ( selectedAccount && FAILED( hr = ValidateBinding() ) ) goto cleanup;
        if ( cancelled )
        {
            hr = E_ABORT;
            goto cleanup;
        }
    }
    if ( selectedAccount && ( ( tickets.bindingVersion == 1 && xuid != tickets.xuid ) || titleTokenTitleId != ticketRequest.title ) )
    { hr = E_ACCESSDENIED; goto cleanup; }
    if ( FAILED( hr = ValidateBinding() ) ) goto cleanup;
    impl->RememberOfflineIdentity( defaultBuffer, defaultSize, currentBuffer, size );

cleanup:
    if ( FAILED( hr ) || cancelled ) silentTickets.Cancel();
    if ( currentBuffer ) free( currentBuffer );
    if ( defaultBuffer ) free( defaultBuffer );
    if ( deviceTicket ) free( deviceTicket );
    if ( deviceToken ) free( deviceToken );
    if ( userTicket ) free( userTicket );
    if ( auth ) free( auth );
    return hr;
}

void AuthSession::ResetNetworkState() noexcept
{
    authorizationCache.Clear();
    free( userToken );
    userToken = nullptr;
    free( deviceToken );
    deviceToken = nullptr;
    free( titleToken );
    titleToken = nullptr;
    titleTokenTitleId = 0;
    credentialExpiry = 0;
    free( deviceAuth );
    deviceAuth = nullptr;
    free( deviceAuthAudience );
    deviceAuthAudience = nullptr;
    deviceAuthTime = 0;
    offline = false;
    privilegesKnown = FALSE;
    privilegesCheckedAt = 0;
    memset( grantedPrivileges, 0, sizeof( grantedPrivileges ) );
    xuid = 0;
    authenticatedUserHash.clear();
    xbox_msa_id[0] = store_msa_id[0] = 0;
    age_group = XUserAgeGroup::Unknown;
    gamertag[0] = modernGamertag[0] = modernGamertagSuffix[0] = uniqueModernGamertag[0] = 0;
    ClearEndpoints();
}


HRESULT user_wait_init( AuthSession * user )
{
    HRESULT hr;

    EnterCriticalSection( &user->deviceAuthSection );
    while ( !user->initDone )
    {
        if ( !SleepConditionVariableCS( &user->initCv, &user->deviceAuthSection, 120000 ) )
        {
            LeaveCriticalSection( &user->deviceAuthSection );
            return HRESULT_FROM_WIN32( GetLastError() );
        }
    }
    hr = user->initResult;
    LeaveCriticalSection( &user->deviceAuthSection );
    return hr;
}

/* Configured wildcard host patterns use '*' for any run of characters and '?'
 * for exactly one character. Host names compare case-insensitively, like the
 * exact-host match below; the scheme and path checks keep their own rules.
 * Only the explicit lengths are read, so a non-terminated slice is safe. */
static BOOLEAN match_wildcard( const WCHAR *pat, UINT32 patLen, const WCHAR *inp, UINT32 inpLen )
{
    UINT32 lastMatch = -1, lastWildcard = -1, patOff = 0, inpOff = 0;

    while ( inpOff < inpLen )
    {
        if ( patOff < patLen && pat[patOff] == '*' )
        {
            lastWildcard = patOff++;
            lastMatch = inpOff;
        }
        else if ( patOff < patLen && ( pat[patOff] == '?' || !wcsnicmp( pat + patOff, inp + inpOff, 1 ) ) )
        {
            patOff++;
            inpOff++;
        }
        else if ( lastWildcard != -1 )
        {
            patOff = lastWildcard + 1;
            inpOff = ++lastMatch;
        }
        else
            return FALSE;
    }

    while ( patOff < patLen && pat[patOff] == '*' ) patOff++;
    return patOff == patLen;
}

HRESULT WINAPI AuthSession::GetEndpointInfo( const char *url, struct endpoint *info )
{
    URL_COMPONENTS uc = { .dwStructSize = sizeof( URL_COMPONENTS ),
                          .dwSchemeLength = MAXDWORD,
                          .dwHostNameLength = MAXDWORD,
                          .dwUrlPathLength = MAXDWORD };
    auto *impl = this;
    struct endpoint *match = NULL;
    INT32 urlWSize;
    WCHAR *urlW;
    HRESULT hr;

    if ( FAILED( hr = user_wait_init( impl ) ) ) return hr;

    if ( !( urlWSize = MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, NULL, 0 ) ) )
        return HRESULT_FROM_WIN32( GetLastError() );
    if ( !( urlW = static_cast<std::remove_reference_t<decltype( urlW )>>( calloc( urlWSize, sizeof( WCHAR ) ) ) ) )
        return E_OUTOFMEMORY;
    if ( !MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, urlW, urlWSize ) ) goto error;
    if ( !WinHttpCrackUrl( urlW, 0, 0, &uc ) ) goto error;

    for ( UINT32 i = 0; i < impl->endpointsLen; i++ )
    {
        UINT32 protocolLen, hostLen, pathLen;
        const WCHAR *protocol = WindowsGetStringRawBuffer( impl->endpoints[i].protocol, &protocolLen );
        const WCHAR *host = WindowsGetStringRawBuffer( impl->endpoints[i].host, &hostLen );
        const WCHAR *path = WindowsGetStringRawBuffer( impl->endpoints[i].path, &pathLen );
        if ( uc.dwSchemeLength != protocolLen || wcsnicmp( uc.lpszScheme, protocol, protocolLen ) ) continue;
        if ( impl->endpoints[i].path )
        {
            const WCHAR *urlPath = uc.lpszUrlPath;
            UINT32 urlPathLen = uc.dwUrlPathLength;
            /* Service metadata accepts paths relative to the URL root ("login")
             * as well as absolute paths ("/login"). WinHTTP includes the root
             * slash in its parsed path. Keep all remaining bytes and the
             * existing case-sensitive prefix semantics unchanged. */
            if ( pathLen && path[0] != '/' && urlPathLen && urlPath[0] == '/' )
            {
                ++urlPath;
                --urlPathLen;
            }
            if ( urlPathLen < pathLen || wcsncmp( urlPath, path, pathLen ) ) continue;
        }
        if ( impl->endpoints[i].wildcard )
        {
            if ( !match_wildcard( host, hostLen, uc.lpszHostName, uc.dwHostNameLength ) ) continue;
            if ( !match ) match = &impl->endpoints[i];
            else if ( selectedAccount )
            {
                // In legacy sessions prefer a specific Xbox service over a
                // title's catch-all unsigned endpoint. GDK keeps first match.
                auto specificity = []( HSTRING pattern ) {
                    UINT32 length = 0, score = 0;
                    const auto text = WindowsGetStringRawBuffer( pattern, &length );
                    for ( UINT32 j = 0; j < length; ++j ) score += text[j] != '*' && text[j] != '?';
                    return score;
                };
                const auto candidate = specificity( impl->endpoints[i].host );
                const auto previous = specificity( match->host );
                if ( candidate > previous || ( candidate == previous && pathLen > WindowsGetStringLen( match->path ) ) )
                    match = &impl->endpoints[i];
            }
            continue;
        }
        if ( uc.dwHostNameLength != hostLen || wcsnicmp( uc.lpszHostName, host, hostLen ) ) continue;
        match = &impl->endpoints[i];
        break;
    }
    free( urlW );
    if ( !match ) return E_FAIL;
    *info = *match;
    if ( match->policy ) info->policy = &info->policyValue;
    return S_OK;

error:
    free( urlW );
    return HRESULT_FROM_WIN32( GetLastError() );
}

HRESULT WINAPI AuthSession::GetAuthorization( const WCHAR *relyingParty, WCHAR **auth, bool forceRefresh )
{
    if ( !auth ) return E_POINTER;
    *auth = nullptr;
    if ( !relyingParty ) return E_INVALIDARG;
    HRESULT hr = user_wait_init( this );
    if ( FAILED( hr ) ) return hr;
    if ( cancelled ) return E_ABORT;
    if ( offline ) return HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT );
    try
    {
        const int size = WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, relyingParty, -1, nullptr, 0, nullptr, nullptr );
        if ( !size ) return HRESULT_FROM_WIN32( GetLastError() );
        if ( size > 65536 ) return E_INVALIDARG;
        std::string audience( size, '\0' ), token;
        if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, relyingParty, -1, audience.data(), size, nullptr, nullptr ) )
            return HRESULT_FROM_WIN32( GetLastError() );
        audience.resize( size - 1 );
        hr = authorizationCache.Get( audience.c_str(), forceRefresh, cancelled,
            [&]( std::string &value, UINT64 &expires ) {
                char *response = nullptr;
                HRESULT result = auth_xsts_authorize( this, audience.c_str(), TRUE, &response,
                    static_cast<XUserPrivilege>( 0 ), nullptr, false, &expires );
                std::unique_ptr<char, decltype( &free )> owned( response, free );
                if ( SUCCEEDED( result ) ) value = response;
                return result;
            }, token );
        if ( SUCCEEDED( hr ) && !( *auth = utf8_to_wide( token.c_str() ) ) ) return E_OUTOFMEMORY;
        return hr;
    }
    catch ( const std::bad_alloc & ) { return E_OUTOFMEMORY; }
    catch ( ... ) { return E_FAIL; }
}

HRESULT WINAPI AuthSession::GetSignature( UINT32 version, const char *method, const char *url, const char *auth,
                                    UINT32 bodySize, const void *body, char signature[104] )
{
    if ( !signature ) return E_POINTER;
    if ( selectedAccount && cancelled ) return E_ABORT;
    if ( !method || !url || !auth || ( bodySize && !body ) ) return E_INVALIDARG;
    if ( !key ) return E_GAMEUSER_NO_AUTH_USER;
    try
    {
        const size_t methodSize = strnlen( method, 65 ), urlSize = strnlen( url, 65537 ),
                     authSize = strnlen( auth, 1024 * 1024 + 1 );
        if ( !methodSize || methodSize > 64 || !urlSize || urlSize > 65536 || authSize > 1024 * 1024 )
            return E_INVALIDARG;
        auto tokenCharacter = []( unsigned char c )
        {
            return ( c >= 'A' && c <= 'Z' ) || ( c >= 'a' && c <= 'z' ) || ( c >= '0' && c <= '9' ) ||
                   strchr( "!#$%&'*+-.^_\x60|~", c );
        };
        if ( !std::all_of( method, method + methodSize, tokenCharacter ) ) return E_INVALIDARG;
        if ( std::any_of( auth, auth + authSize, []( unsigned char c ) { return c < 0x20 || c == 0x7f; } ) )
            return E_INVALIDARG;
        std::string_view uri( url, urlSize );
        auto scheme = uri.find( "://" );
        if ( !scheme || scheme == std::string_view::npos ) return E_INVALIDARG;
        auto authority = uri.substr( scheme + 3 );
        auto separator = authority.find_first_of( "/?#" );
        if ( authority.empty() || separator == 0 ) return E_INVALIDARG;
        std::string path = "/";
        if ( separator != std::string_view::npos && authority[separator] != '#' )
        {
            auto suffix = authority.substr( separator );
            suffix = suffix.substr( 0, suffix.find( '#' ) );
            if ( suffix.front() == '?' )
                path.append( suffix );
            else
                path.assign( suffix );
        }
        const UINT64 required = 18ull + methodSize + path.size() + authSize + bodySize;
        if ( required > MAXDWORD ) return E_INVALIDARG;
        BYTE raw[76]{};
        for ( unsigned i = 0; i < 4; ++i )
            raw[i] = static_cast<BYTE>( version >> ( 24 - i * 8 ) );
        FILETIME now;
        GetSystemTimeAsFileTime( &now );
        const UINT64 timestamp = ( UINT64( now.dwHighDateTime ) << 32 ) | now.dwLowDateTime;
        for ( unsigned i = 0; i < 8; ++i )
            raw[4 + i] = static_cast<BYTE>( timestamp >> ( 56 - i * 8 ) );
        std::vector<BYTE> data;
        data.reserve( static_cast<size_t>( required ) );
        data.insert( data.end(), raw, raw + 4 );
        data.push_back( 0 );
        data.insert( data.end(), raw + 4, raw + 12 );
        data.push_back( 0 );
        for ( size_t i = 0; i < methodSize; ++i )
            data.push_back( static_cast<BYTE>( std::toupper( static_cast<unsigned char>( method[i] ) ) ) );
        data.push_back( 0 );
        data.insert( data.end(), path.begin(), path.end() );
        data.push_back( 0 );
        data.insert( data.end(), auth, auth + authSize );
        data.push_back( 0 );
        if ( bodySize )
        {
            const auto *bytes = static_cast<const BYTE *>( body );
            data.insert( data.end(), bytes, bytes + bodySize );
        }
        data.push_back( 0 );
        BYTE digest[32];
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        NTSTATUS status = BCryptOpenAlgorithmProvider( &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0 );
        if ( NT_SUCCESS( status ) )
        {
            status = BCryptHash( algorithm, nullptr, 0, data.data(), static_cast<ULONG>( data.size() ), digest,
                                 sizeof( digest ) );
            BCryptCloseAlgorithmProvider( algorithm, 0 );
        }
        SecureZeroMemory( data.data(), data.size() );
        if ( !NT_SUCCESS( status ) ) return HRESULT_FROM_NT( status );
        ULONG written = 0;
        status = BCryptSignHash( key, nullptr, digest, sizeof( digest ), raw + 12, 64, &written, 0 );
        if ( !NT_SUCCESS( status ) ) return HRESULT_FROM_NT( status );
        if ( written != 64 ) return E_UNEXPECTED;
        return encode_base64( sizeof( raw ), raw, 104, signature, TRUE );
    }
    catch ( const std::bad_alloc & )
    {
        return E_OUTOFMEMORY;
    }
}


HRESULT AuthSession::CachePrivileges( const WCHAR *identity, UINT32 identitySize, const WCHAR *claims, UINT32 claimsSize )
{
    static constexpr XUserPrivilege known[] = { XUserPrivilege::CrossPlay,
                                                XUserPrivilege::Clubs,
                                                XUserPrivilege::Sessions,
                                                XUserPrivilege::Broadcast,
                                                XUserPrivilege::ManageProfilePrivacy,
                                                XUserPrivilege::GameDvr,
                                                XUserPrivilege::MultiplayerParties,
                                                XUserPrivilege::CloudManageSession,
                                                XUserPrivilege::CloudJoinSession,
                                                XUserPrivilege::CloudSavedGames,
                                                XUserPrivilege::SocialNetworkSharing,
                                                XUserPrivilege::UserGeneratedContent,
                                                XUserPrivilege::Communications,
                                                XUserPrivilege::Multiplayer,
                                                XUserPrivilege::AddFriends };
    BYTE verified[256]{};
    for ( auto privilege : known )
    {
        BOOLEAN granted = FALSE;
        HRESULT hr = privilege_claim( identity, identitySize, xuid, claims, claimsSize, privilege, &granted );
        if ( FAILED( hr ) ) return hr;
        verified[static_cast<UINT32>( privilege )] = granted;
    }
    AcquireSRWLockExclusive( &privilegeLock );
    memcpy( grantedPrivileges, verified, sizeof( verified ) );
    privilegesCheckedAt = GetTickCount64();
    privilegesKnown = TRUE;
    ReleaseSRWLockExclusive( &privilegeLock );
    return S_OK;
}


char *hstring_to_utf8( HSTRING string )
{
    const WCHAR *buffer = WindowsGetStringRawBuffer( string, NULL );
    int size = WideCharToMultiByte( CP_UTF8, 0, buffer, -1, NULL, 0, NULL, NULL );
    char *out;

    if ( !size || !( out = static_cast<std::remove_reference_t<decltype( out )>>( calloc( 1, size ) ) ) ) return NULL;
    WideCharToMultiByte( CP_UTF8, 0, buffer, -1, out, size, NULL, NULL );
    return out;
}

WCHAR *utf8_to_wide( const char *string )
{
    int size = MultiByteToWideChar( CP_UTF8, 0, string, -1, NULL, 0 );
    WCHAR *out;

    if ( !size || !( out = static_cast<std::remove_reference_t<decltype( out )>>( calloc( size, sizeof( WCHAR ) ) ) ) )
        return NULL;
    MultiByteToWideChar( CP_UTF8, 0, string, -1, out, size );
    return out;
}

/* Shared signed request path. A cancellation flag, when supplied, stops the
 * retry loop and suppresses a response that raced with cancellation. Ordinary
 * uncancelled requests keep the existing bounded retry policy. */
static HRESULT xuser_signed_request_cancellable( AuthSession * user, const char *method, const char *url,
                                                 const char *auth, const char *extraHeaders, const void *body,
                                                 DWORD bodySize, DWORD *status, BYTE **buffer, SIZE_T *bufferSize,
                                                 const std::atomic<bool> *cancel, SIZE_T limit, SRWLOCK *signatureLock )
{
    if ( !cancel && user->selectedAccount ) cancel = &user->cancelled;
    WCHAR *methodW = NULL, *urlW = NULL, *headersW = NULL;
    char signature[105] = { 0 }, *headers = NULL;
    SIZE_T headersSize;
    HRESULT hr;

    if ( cancel && cancel->load( std::memory_order_acquire ) ) return E_ABORT;
    if ( signatureLock ) AcquireSRWLockExclusive( signatureLock );
    hr = user->GetSignature( 1, method, url, auth ? auth : "", std::min<SIZE_T>( bodySize, 8192 ), body, signature );
    if ( signatureLock ) ReleaseSRWLockExclusive( signatureLock );
    if ( FAILED( hr ) ) return hr;
    headersSize = strlen( "Authorization: \r\nSignature: \r\n" ) + ( auth ? strlen( auth ) : 0 ) + 104 +
                  ( extraHeaders ? strlen( extraHeaders ) : 0 ) + 1;
    if ( !( headers = static_cast<std::remove_reference_t<decltype( headers )>>( calloc( 1, headersSize ) ) ) )
        return E_OUTOFMEMORY;
    if ( auth )
        snprintf( headers, headersSize, "Authorization: %s\r\nSignature: %s\r\n%s", auth, signature,
                  extraHeaders ? extraHeaders : "" );
    else
        snprintf( headers, headersSize, "Signature: %s\r\n%s", signature, extraHeaders ? extraHeaders : "" );

    if ( !( methodW = utf8_to_wide( method ) ) || !( urlW = utf8_to_wide( url ) ) ||
         !( headersW = utf8_to_wide( headers ) ) )
        hr = E_OUTOFMEMORY;
    else
    {
        for ( int attempt = 0; attempt < 3; attempt++ )
        {
            if ( cancel && cancel->load( std::memory_order_acquire ) )
            {
                hr = E_ABORT;
                break;
            }
            if ( attempt )
            {
                if ( !cancel )
                    Sleep( 500 * attempt );
                else
                {
                    for ( DWORD remaining = 500 * attempt; remaining; )
                    {
                        if ( cancel->load( std::memory_order_acquire ) )
                        {
                            hr = E_ABORT;
                            break;
                        }
                        DWORD slice = remaining > 50 ? 50 : remaining;
                        Sleep( slice );
                        remaining -= slice;
                    }
                    if ( hr == E_ABORT ) break;
                }
            }
            /* The final back-off slice is followed by a wake-up before this
             * point, so the flag is read again before any raw request is
             * admitted: cancellation observed after the last slice check must
             * not start another request. */
            if ( cancel && cancel->load( std::memory_order_acquire ) )
            {
                hr = E_ABORT;
                break;
            }
            hr = limit ? http_get_raw_bounded( urlW, headersW, limit, status, buffer, bufferSize )
                       : user->transport.HttpRaw( methodW, urlW, headersW, body, bodySize, status, buffer, bufferSize );
            if ( SUCCEEDED( hr ) && *status < 500 ) break;
            if ( hr == E_ABORT || hr == E_INVALIDARG || hr == E_OUTOFMEMORY || hr == NEXUS_HTTP_BODY_LIMIT ) break;
            if ( SUCCEEDED( hr ) )
            {
                free( *buffer );
                *buffer = NULL;
                *bufferSize = 0;
            }
        }
        if ( SUCCEEDED( hr ) && cancel && cancel->load( std::memory_order_acquire ) ) hr = E_ABORT;
    }

    free( methodW );
    free( urlW );
    free( headersW );
    free( headers );
    return hr;
}

HRESULT auth_signed_get_bounded( AuthSession *user, const char *url, const char *auth, const char *headers,
                                 SIZE_T limit, SRWLOCK *signatureLock, DWORD *status, BYTE **buffer, SIZE_T *bufferSize )
{
    if ( !limit ) return E_INVALIDARG;
    return xuser_signed_request_cancellable( user, "GET", url, auth, headers, nullptr, 0, status, buffer,
                                             bufferSize, nullptr, limit, signatureLock );
}

HRESULT auth_signed_request( AuthSession *user, const char *method, const char *url, const char *auth,
                             const char *headers, const void *body, DWORD size, DWORD *status,
                             BYTE **buffer, SIZE_T *bufferSize )
{
    return xuser_signed_request_cancellable( user, method, url, auth, headers, body, size, status, buffer, bufferSize, nullptr );
}

HRESULT auth_xsts_authorize( AuthSession * user, const char *relyingParty, BOOL title, char **auth,
                                         XUserPrivilege privilege, BOOLEAN *granted, bool presence, UINT64 *expires, std::string *privileges, const std::atomic<bool> *cancel )
{
    static const char url[] = "https://xsts.auth.xboxlive.com/xsts/authorize";
    IJsonObject *object = NULL, *claims = NULL, *identity = NULL;
    HSTRING token = NULL, uhs = NULL, xid = NULL, prv = NULL, notAfter = NULL;
    char *body = NULL, *tokenA = NULL, *uhsA = NULL;
    IJsonArray *xui = NULL;
    BYTE *buffer = NULL;
    SIZE_T size, bufferSize;
    HRESULT hr, comInit = E_FAIL;
    DWORD status = 0;
    BOOL requested_title = title;
    if ( expires ) *expires = 0;
    if ( privileges ) privileges->clear();
    if ( user->selectedAccount ) user->serviceStatus = 0;

    auth_metadata( "xsts-begin", user, E_PENDING, 0, requested_title, FALSE );
    if ( granted ) *granted = FALSE;
    /* A cached offline identity has no tokens; report what an online attempt
     * would produce. */
    if ( user->offline ) return HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT );
    if ( presence && ( !title || !user->titleToken || !*user->titleToken || !user->xuid ) ) return E_GAMEUSER_NO_AUTH_USER;

    if ( !user->deviceToken || !user->userToken || !user->proofKey )
    {
        auth_metadata( "xsts", user, E_UNEXPECTED, 0, requested_title, FALSE );
        return E_UNEXPECTED;
    }

    if ( !title || !user->titleToken ) title = FALSE;
    size = strlen( relyingParty ) + strlen( user->deviceToken ) + strlen( user->userToken ) + strlen( user->proofKey ) +
           ( title ? strlen( user->titleToken ) : 0 ) + 256;
    if ( !( body = static_cast<std::remove_reference_t<decltype( body )>>( calloc( 1, size ) ) ) )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    snprintf( body, size,
              "{\"RelyingParty\":\"%s\",\"TokenType\":\"JWT\",\"Properties\":{\"SandboxId\":\"RETAIL\",\"DeviceToken\":"
              "\"%s\",%s%s%s\"UserTokens\":[\"%s\"],\"ProofKey\":%s}}",
              relyingParty, user->deviceToken, title ? "\"TitleToken\":\"" : "", title ? user->titleToken : "",
              title ? "\"," : "", user->userToken, user->proofKey );

    if ( FAILED( hr = xuser_signed_request_cancellable( user, "POST", url, NULL,
                                            "x-xbl-contract-version: 1\r\nContent-Type: application/json\r\n", body,
                                            strlen( body ), &status, &buffer, &bufferSize, cancel ) ) )
        goto cleanup;
    if ( user->selectedAccount ) user->serviceStatus = status;
    if ( status != 200 )
    {
        auth_rejection_metadata(relyingParty, status, buffer, bufferSize);
        ERR( "xsts authorization failed, status %lu.\n", status );
        hr = E_FAIL;
        goto cleanup;
    }

    comInit = CoInitializeEx( NULL, COINIT_MULTITHREADED );
    if ( FAILED( hr = parse_json( ( char * )buffer, bufferSize, &object ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_string( object, L"Token", &token ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_object( object, L"DisplayClaims", &claims ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_array( claims, L"xui", &xui ) ) ) goto cleanup;
    if ( FAILED( hr = ( xui )->GetObjectAt( 0, &identity ) ) ) goto cleanup;
    if ( FAILED( hr = get_json_string( identity, L"uhs", &uhs ) ) ) goto cleanup;
    if ( user->ticketRequest.userOnly || user->ticketRequest.client.starts_with("S-1-15-2-") )
    {
        HSTRING xuid = nullptr, gamertag = nullptr, age = nullptr;
        UINT64 actual = 0;
        UINT32 hashLength = 0;
        const auto hash = WindowsGetStringRawBuffer(uhs, &hashLength);
        bool knownProfile = user->xuid && *user->gamertag && user->age_group != XUserAgeGroup::Unknown &&
            !user->authenticatedUserHash.empty();
        if (!hashLength || hashLength > 256) { hr = E_UNEXPECTED; goto cleanup; }
        if (knownProfile && user->authenticatedUserHash != std::wstring_view(hash, hashLength))
        { hr = E_ACCESSDENIED; goto cleanup; }
        hr = get_json_string( identity, L"xid", &xuid );
        if (hr == WEB_E_JSON_VALUE_NOT_FOUND && !knownProfile &&
            strcmp(relyingParty, "http://xboxlive.com") && strcmp(relyingParty, "http://xboxlive.com/"))
        {
            /* A fresh service-token session may not have a profile yet. Obtain
             * it from the canonical Xbox audience using this same user's
             * credentials; the supplemental token cannot supply or guess it. */
            char *profileAuthorization = nullptr;
            const auto profileStatus = auth_xsts_authorize(user, "http://xboxlive.com", FALSE,
                    &profileAuthorization, static_cast<XUserPrivilege>(0), nullptr);
            if (profileAuthorization)
            {
                SecureZeroMemory(profileAuthorization, strlen(profileAuthorization));
                free(profileAuthorization);
            }
            if (FAILED(profileStatus)) { hr = profileStatus; goto cleanup; }
            knownProfile = user->xuid && *user->gamertag && user->age_group != XUserAgeGroup::Unknown &&
                !user->authenticatedUserHash.empty();
            if (knownProfile && user->authenticatedUserHash != std::wstring_view(hash, hashLength))
            { hr = E_ACCESSDENIED; goto cleanup; }
        }
        /* Supplemental audiences may issue only uhs. They cannot establish a
         * profile; reuse one only after matching its authenticated user hash. */
        if (hr == WEB_E_JSON_VALUE_NOT_FOUND && knownProfile) hr = S_OK;
        else
        {
            if ( SUCCEEDED( hr ) ) hr = get_json_string( identity, L"gtg", &gamertag );
            if ( SUCCEEDED( hr ) ) hr = get_json_string( identity, L"agg", &age );
            if ( SUCCEEDED( hr ) )
            {
                UINT32 count = 0;
                const auto text = WindowsGetStringRawBuffer( xuid, &count );
                if ( !count || count > 20 ) hr = E_UNEXPECTED;
                for ( UINT32 i = 0; SUCCEEDED( hr ) && i < count; ++i )
                {
                    if ( text[i] < '0' || text[i] > '9' || actual > ( ~UINT64(0) - (text[i]-'0') ) / 10 ) hr = E_UNEXPECTED;
                    else actual = actual * 10 + text[i] - '0';
                }
                if ( !actual || ( user->xuid && user->xuid != actual ) ) hr = E_ACCESSDENIED;
                auto group = WindowsGetStringRawBuffer( age, nullptr );
                XUserAgeGroup parsed = !wcscmp( group, L"Adult" ) ? XUserAgeGroup::Adult :
                    !wcscmp( group, L"Teen" ) ? XUserAgeGroup::Teen : !wcscmp( group, L"Child" ) ? XUserAgeGroup::Child : XUserAgeGroup::Unknown;
                if ( parsed == XUserAgeGroup::Unknown ) hr = E_UNEXPECTED;
                char name[sizeof(user->gamertag)]{};
                if ( !WideCharToMultiByte( CP_UTF8, WC_ERR_INVALID_CHARS, WindowsGetStringRawBuffer( gamertag, nullptr ),
                    -1, name, sizeof(name), nullptr, nullptr ) || !*name ) hr = E_UNEXPECTED;
                if ( SUCCEEDED( hr ) )
                {
                    user->xuid = actual; user->age_group = parsed; strcpy( user->gamertag, name );
                    user->authenticatedUserHash.assign(hash, hashLength);
                }
            }
        }
        if ( xuid ) WindowsDeleteString( xuid );
        if ( gamertag ) WindowsDeleteString( gamertag );
        if ( age ) WindowsDeleteString( age );
        if ( FAILED( hr ) ) goto cleanup;
    }
    if ( presence )
    {
        UINT32 count = 0; UINT64 actual = 0;
        if ( FAILED( hr = get_json_string( identity, L"xid", &xid ) ) ) goto cleanup;
        const auto text = WindowsGetStringRawBuffer( xid, &count );
        if ( !count || count > 20 ) { hr = E_GAMEUSER_NO_AUTH_USER; goto cleanup; }
        for ( UINT32 i = 0; i < count; ++i )
        {
            if ( text[i] < '0' || text[i] > '9' || actual > ( ~UINT64( 0 ) - ( text[i] - '0' ) ) / 10 )
            { hr = E_GAMEUSER_NO_AUTH_USER; goto cleanup; }
            actual = actual * 10 + text[i] - '0';
        }
        if ( actual != user->xuid ) { hr = E_GAMEUSER_NO_AUTH_USER; goto cleanup; }
    }
    if ( granted )
    {
        const WCHAR *xid_text, *prv_text;
        UINT32 xid_len, prv_len;
        /* Only accept the requested authenticated identity. Missing claims or
         * malformed data must never turn into guessed permission. */
        hr = get_json_string( identity, L"xid", &xid );
        auth_metadata( "privilege-identity-claim", user, hr, status, requested_title, title );
        if ( FAILED( hr ) ) goto cleanup;
        hr = get_json_string( identity, L"prv", &prv );
        auth_metadata( "privilege-permissions-claim", user, hr, status, requested_title, title );
        if ( FAILED( hr ) ) goto cleanup;
        xid_text = WindowsGetStringRawBuffer( xid, &xid_len );
        prv_text = WindowsGetStringRawBuffer( prv, &prv_len );
        if ( FAILED( hr = privilege_claim( xid_text, xid_len, user->xuid, prv_text, prv_len, privilege, granted ) ) )
            goto cleanup;
        if ( FAILED( hr = user->CachePrivileges( xid_text, xid_len, prv_text, prv_len ) ) ) goto cleanup;
    }
    if ( privileges )
    {
        // Only forward an issuer claim after checking its identity and complete
        // numeric grammar. Empty/missing claims remain absent, never guessed.
        using ClaimFields = ABI::Windows::Foundation::Collections::IMap<HSTRING, IJsonValue *>;
        ClaimFields *fields = nullptr;
        boolean present = false;
        HSTRING key = nullptr;
        hr = WindowsCreateString( L"prv", 3, &key );
        if ( SUCCEEDED( hr ) ) hr = identity->QueryInterface( __uuidof(ClaimFields), reinterpret_cast<void **>(&fields) );
        if ( SUCCEEDED( hr ) ) hr = fields->HasKey( key, &present );
        if ( fields ) fields->Release();
        WindowsDeleteString( key );
        if ( FAILED( hr ) ) goto cleanup;
        if ( present )
        {
            if ( !xid && FAILED( hr = get_json_string( identity, L"xid", &xid ) ) ) goto cleanup;
            if ( !prv && FAILED( hr = get_json_string( identity, L"prv", &prv ) ) ) goto cleanup;
            UINT32 xidSize, prvSize;
            const auto xidText = WindowsGetStringRawBuffer( xid, &xidSize );
            const auto prvText = WindowsGetStringRawBuffer( prv, &prvSize );
            BOOLEAN ignored = false;
            hr = privilege_claim( xidText, xidSize, user->xuid, prvText, prvSize, XUserPrivilege::Multiplayer, &ignored );
            if ( FAILED( hr ) ) goto cleanup;
            privileges->reserve( prvSize );
            for ( UINT32 i = 0; i < prvSize; ++i ) privileges->push_back( static_cast<char>( prvText[i] ) );
        }
    }
    if ( !( tokenA = hstring_to_utf8( token ) ) || !( uhsA = hstring_to_utf8( uhs ) ) )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    size = strlen( "XBL3.0 x=;" ) + strlen( uhsA ) + strlen( tokenA ) + 1;
    if ( !( *auth = static_cast<std::remove_reference_t<decltype( *auth )>>( calloc( 1, size ) ) ) )
    {
        hr = E_OUTOFMEMORY;
        goto cleanup;
    }
    snprintf( *auth, size, "XBL3.0 x=%s;%s", uhsA, tokenA );
    if ( expires && SUCCEEDED( get_json_string( object, L"NotAfter", &notAfter ) ) )
    {
        UINT32 length = 0;
        const WCHAR *text = WindowsGetStringRawBuffer( notAfter, &length );
        *expires = nexus::user::AuthorizationExpiry( std::wstring_view( text, length ) );
    }


cleanup:
    if ( identity ) ( identity )->Release();
    if ( claims ) ( claims )->Release();
    if ( object ) ( object )->Release();
    if ( xui ) ( xui )->Release();
    if ( token ) WindowsDeleteString( token );
    if ( uhs ) WindowsDeleteString( uhs );
    if ( xid ) WindowsDeleteString( xid );
    if ( prv ) WindowsDeleteString( prv );
    if ( notAfter ) WindowsDeleteString( notAfter );
    free( tokenA );
    free( uhsA );
    free( buffer );
    free( body );
    if ( SUCCEEDED( comInit ) ) CoUninitialize();
    auth_metadata( "xsts", user, hr, status, requested_title, title );
    return hr;
}

HRESULT AuthSession::GetPresenceAuthorization( const char *url, char **auth, UINT32 *signatureVersion, UINT32 expectedTitle )
{
    if ( !auth || !signatureVersion ) return E_POINTER;
    *auth = nullptr; *signatureVersion = 0;
    if ( !url || !titleToken || !*titleToken || !xuid || cancelled ) return E_GAMEUSER_NO_AUTH_USER;
    /* The token's server claim and the caller's title metadata must identify
     * the same configured title. A bridge field alone never grants presence. */
    if ( !expectedTitle || expectedTitle != titleTokenTitleId ) return E_GAMEUSER_NO_AUTH_USER;
    try
    {
        const auto expected = "https://userpresence.xboxlive.com/users/xuid(" + std::to_string( xuid ) + ")/devices/current/titles/current";
        if ( expected != url ) return E_ACCESSDENIED;
        endpoint info{};
        auto hr = GetEndpointInfo( url, &info );
        if ( FAILED( hr ) ) return hr;
        if ( !info.policy || info.policy->version != 1 || info.policy->maxBodyBytes < 18 ||
             !info.relyingParty || !info.tokenType ||
             wcscmp( WindowsGetStringRawBuffer( info.tokenType, nullptr ), L"JWT" ) ) return E_NOTIMPL;
        char *audience = hstring_to_utf8( info.relyingParty );
        if ( !audience ) return E_OUTOFMEMORY;
        hr = auth_xsts_authorize( this, audience, TRUE, auth, static_cast<XUserPrivilege>( 0 ), nullptr, true );
        free( audience );
        if ( SUCCEEDED( hr ) ) *signatureVersion = info.policy->version;
        return hr;
    }
    catch ( ... ) { return E_OUTOFMEMORY; }
}


HRESULT AuthSession::ValidateBinding()
{
    if ( cancelled ) return E_ABORT;
    if ( !selectedAccount ) return S_OK;
    const auto hr = transport.ValidateSession( ticketRequest, cancelled );
    if ( FAILED( hr ) || cancelled ) { authorizationCache.Clear(); return cancelled ? E_ABORT : hr; }
    return S_OK;
}

void AuthSession::ClearEndpoints() noexcept
{
    for ( UINT32 i = 0; i < endpointsLen; ++i )
    {
        WindowsDeleteString( endpoints[i].protocol );
        WindowsDeleteString( endpoints[i].host );
        WindowsDeleteString( endpoints[i].path );
        WindowsDeleteString( endpoints[i].relyingParty );
        WindowsDeleteString( endpoints[i].tokenType );
    }
    free( endpoints );
    endpoints = nullptr;
    endpointsLen = 0;
    free( policies );
    policies = nullptr;
    policiesLen = 0;
}

HRESULT AuthSession::ProtocolRequest( const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers,
                                      const WCHAR **accept, BYTE **response, SIZE_T *size,
                                      const std::atomic<bool> &cancel )
{
    if ( !selectedAccount ) return transport.HttpCancellable( method, url, body, headers, accept, response, size, cancel );
    serviceStatus = 0;
    if ( cancel ) return E_ABORT;
    DWORD status = 0;
    auto hr = transport.SessionHttp( method, url, body, headers, &status, response, size, cancel );
    if ( cancel ) { free( *response ); *response = nullptr; *size = 0; return E_ABORT; }
    if ( FAILED( hr ) ) return hr;
    serviceStatus = status;
    return status == 200 ? S_OK : E_FAIL;
}
