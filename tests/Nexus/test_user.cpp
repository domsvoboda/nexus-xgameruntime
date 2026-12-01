// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include "../../src/System/User/XUserImpl.h"
#include "../../src/System/User/PrivateAuth.h"
#include "../../src/System/User/Presence.h"
#include "../../src/System/User/OfflineIdentity.h"
#include "../../src/Runtime/Configuration.h"
#include "../../src/Runtime/TitleIdentityDiagnostics.h"
#include <wincrypt.h>
#include <string>
#include <vector>
#include <memory>
#include <cstring>
#include <thread>
#include <future>
#include <fstream>
#include <iterator>

namespace
{
constexpr UINT32 PresenceTitle = 0x1234;
class RuntimeEnvironment final : public testing::Environment
{
public:
    void SetUp() override
    {
        InitializeLogging();
        constexpr char gameConfig[] = "<Game><Identity Name='Nexus.Init.Inline' Publisher='CN=NexusProbe'/>"
                                      "<TitleId>1234</TitleId></Game>";
        INITIALIZE_OPTIONS options{ 1, TRUE, gameConfig };
        ASSERT_EQ( nexus::InitializeGameConfiguration( &options ), S_OK );
    }
};
const auto environment = testing::AddGlobalTestEnvironment( new RuntimeEnvironment );
NTSTATUS HashForVerification( BYTE *bytes, ULONG size, BYTE output[32] )
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    auto status = BCryptOpenAlgorithmProvider( &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0 );
    if ( status < 0 ) return status;
    status = BCryptHash( algorithm, nullptr, 0, bytes, size, output, 32 );
    BCryptCloseAlgorithmProvider( algorithm, 0 );
    return status;
}
class Apartment
{
    HRESULT status = CoInitializeEx( nullptr, COINIT_MULTITHREADED );

public:
    ~Apartment()
    {
        if ( SUCCEEDED( status ) ) CoUninitialize();
    }
};
class SyntheticTransport : public UserTransport
{
public:
    unsigned backendCalls = 0, httpCalls = 0, unexpected = 0;
    std::atomic<unsigned> rawCalls{0};
    bool signedRetryFixture = false;
    HRESULT signedRetryResult = S_OK;
    DWORD signedRetryStatus = 200;
    unsigned signedRetryRecoverAfter = 0;
    std::mutex rawMutex;
    std::string notAfter;
    unsigned defaultFailures = 0, retryMilliseconds = 0, retryCalls = 0;
    bool unreachable = false;
    DWORD phaseDelayMs = 0, retrySliceDelayMs = 0;
    HRESULT measuredSisuFailure = S_OK, backendFailure = S_OK;
    bool allowUiObserved = false, failSilentTicketThread = false;
    std::atomic<bool> *cancelOnTicketThreadStart = nullptr;
    HANDLE StartSilentTicketThread( LPTHREAD_START_ROUTINE work, void *context ) override
    {
        if ( cancelOnTicketThreadStart ) *cancelOnTicketThreadStart = true;
        if ( failSilentTicketThread ) { SetLastError( ERROR_NOT_ENOUGH_MEMORY ); return nullptr; }
        return UserTransport::StartSilentTicketThread( work, context );
    }
    void WaitForSignInRetry( DWORD milliseconds ) noexcept override
    {
        retryMilliseconds += milliseconds;
        ++retryCalls;
        if ( retrySliceDelayMs ) Sleep( retrySliceDelayMs );
    }
    bool currentFails = false, titleToken = true;
    std::string titleTokenValue = "synthetic-title-token";
    std::string titleTokenClaim = R"(,"DisplayClaims":{"xti":{"tid":4660}})";
    std::string currentEndpoints = Endpoints();
    unsigned blockedHttpStage = 0;
    HANDLE httpEntered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    HANDLE httpContinue = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    bool blockBackend = false, cooperativeBackend = false;
    bool blockAuthorization = false, refuseAuthorization = false;
    DWORD authorizationThread = 0;
    HANDLE authorizationEntered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    HANDLE authorizationContinue = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    HANDLE backendEntered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    HANDLE backendContinue = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    ~SyntheticTransport()
    {
        CloseHandle( authorizationEntered );
        CloseHandle( authorizationContinue );
        CloseHandle( backendEntered );
        CloseHandle( backendContinue );
        CloseHandle( httpEntered ); CloseHandle( httpContinue );
    }
    std::string xml = "<MSATokenResponse><Token>synthetic-rps</Token><DeviceRps>synthetic-device-rps</DeviceRps>"
                      "<XboxMsaAccountId>0123456789ABCDEF</XboxMsaAccountId><StoreMsaAccountId>fedcba9876543210</"
                      "StoreMsaAccountId></MSATokenResponse>";
    std::string xid = "1234567890123456";
    std::string claimXid = "1234567890123456", privilegeText = "209 254";
    DWORD xstsStatus = 200;
    std::vector<std::string> signedBodies;
    static std::string Endpoints()
    {
        return R"({"SignaturePolicies":[{"Version":1,"MaxBodyBytes":1024}],"EndPoints":[{"Protocol":"https","Host":"service.example.invalid","Path":"/api","RelyingParty":"https://service.example.invalid/","TokenType":"JWT","SignaturePolicyIndex":0}]})";
    }
    static HRESULT Reply( std::string_view text, BYTE **output, SIZE_T *length )
    {
        *output = static_cast<BYTE *>( malloc( text.size() + 1 ) );
        if ( !*output ) return E_OUTOFMEMORY;
        memcpy( *output, text.data(), text.size() );
        ( *output )[text.size()] = 0;
        *length = text.size();
        return S_OK;
    }
    HRESULT Backend( UINT16 type, const char *body, UINT16 size, char **response, UINT16 *length ) override
    {
        ++backendCalls;
        if ( phaseDelayMs ) Sleep( phaseDelayMs );
        if ( blockBackend )
        {
            SetEvent( backendEntered );
            if ( WaitForSingleObject( backendContinue, 5000 ) != WAIT_OBJECT_0 ) return E_ABORT;
        }
        return BackendReply( type, body, size, response, length );
    }
    HRESULT BackendCancellable( UINT16 type, const char *body, UINT16 size, char **response, UINT16 *length,
                                const std::atomic<bool> &cancel ) override
    {
        if ( !cooperativeBackend ) return UserTransport::BackendCancellable( type, body, size, response, length, cancel );
        *response = nullptr; *length = 0;
        if ( cancel.load() ) return E_ABORT;
        ++backendCalls;
        if ( blockBackend )
        {
            SetEvent( backendEntered );
            for ( ;; )
            {
                if ( cancel.load() ) return E_ABORT;
                DWORD wait = WaitForSingleObject( backendContinue, 50 );
                if ( wait == WAIT_OBJECT_0 ) break;
                if ( wait != WAIT_TIMEOUT ) return E_FAIL;
            }
        }
        if ( cancel.load() ) return E_ABORT;
        return BackendReply( type, body, size, response, length );
    }
    HRESULT BackendReply( UINT16 type, const char *body, UINT16 size, char **response, UINT16 *length )
    {
        allowUiObserved = body && strstr( body, "<AllowUi>true</AllowUi>" );
        if ( FAILED( backendFailure ) ) return backendFailure;
        if ( type != 3 || !body || !size || !strstr( body, "<MSATokenRequest>" ) )
        {
            ++unexpected;
            return E_FAIL;
        }
        SIZE_T count = 0;
        HRESULT hr = Reply( xml, reinterpret_cast<BYTE **>( response ), &count );
        *length = static_cast<UINT16>( count );
        return hr;
    }
    HRESULT Http( const WCHAR *method, const WCHAR *url, char *, const WCHAR *, const WCHAR **, BYTE **output,
                  SIZE_T *length ) override
    {
        ++httpCalls;
        if ( phaseDelayMs ) Sleep( phaseDelayMs );
        *output = nullptr;
        *length = 0;
        if ( blockedHttpStage && httpCalls == blockedHttpStage )
        {
            SetEvent( httpEntered );
            if ( WaitForSingleObject( httpContinue, 5000 ) != WAIT_OBJECT_0 ) return E_ABORT;
        }
        if ( unreachable ) return HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT );
        if ( !wcscmp( url, L"https://title.mgt.xboxlive.com/titles/default/endpoints?type=1" ) )
        {
            if ( defaultFailures )
            {
                --defaultFailures;
                return E_ACCESSDENIED;
            }
            return Reply( Endpoints(), output, length );
        }
        if ( !wcscmp( url, L"https://device.auth.xboxlive.com/device/authenticate" ) && !wcscmp( method, L"POST" ) )
            return Reply( R"({"Token":"synthetic-device-token","NotAfter":"2099-01-01T00:00:00Z"})", output, length );
        if ( !wcscmp( url, L"https://sisu.xboxlive.com/authorize" ) && !wcscmp( method, L"POST" ) )
        {
            if ( FAILED( measuredSisuFailure ) ) return measuredSisuFailure;
            std::string response = R"({"UserToken":{"Token":"synthetic-user-token","NotAfter":"2099-01-01T00:00:00Z"},)";
            if ( titleToken ) response += R"("TitleToken":{"NotAfter":"2099-01-01T00:00:00Z","Token":")" + titleTokenValue + R"(")" + titleTokenClaim + "},";
            response += R"("AuthorizationToken":{"Token":"synthetic-authorization","DisplayClaims":{"xui":[{"xid":")" +
                        xid + R"(","gtg":"Synthetic","mgt":"Synthetic","mgs":"","umg":"Synthetic","agg":"Adult"}]}}})";
            return Reply( response, output, length );
        }
        if ( !wcscmp( url, L"https://title.mgt.xboxlive.com/titles/current/endpoints" ) )
        {
            if ( currentFails ) return E_FAIL;
            return Reply( currentEndpoints, output, length );
        }
        ++unexpected;
        return E_FAIL; // There is deliberately no network fallback.
    }
    HRESULT HttpRaw( const WCHAR *method, const WCHAR *url, const WCHAR *, const void *body, DWORD size, DWORD *status,
                     BYTE **output, SIZE_T *length ) override
    {
        ++rawCalls;
        *output = nullptr;
        *length = 0;
        *status = 0;
        if ( signedRetryFixture )
        {
            if ( FAILED( signedRetryResult ) ) return signedRetryResult;
            *status = signedRetryRecoverAfter && rawCalls > signedRetryRecoverAfter ? 200 : signedRetryStatus;
            return Reply( "synthetic-response", output, length );
        }
        if ( wcscmp( method, L"POST" ) || wcscmp( url, L"https://xsts.auth.xboxlive.com/xsts/authorize" ) )
        {
            ++unexpected;
            return E_FAIL;
        }
        if ( blockAuthorization )
        {
            authorizationThread = GetCurrentThreadId();
            SetEvent( authorizationEntered );
            if ( WaitForSingleObject( authorizationContinue, 5000 ) != WAIT_OBJECT_0 ) return E_ABORT;
        }
        if ( refuseAuthorization ) return E_FAIL;
        { std::lock_guard<std::mutex> lock( rawMutex );
          signedBodies.emplace_back( static_cast<const char *>( body ), size ); }
        *status = xstsStatus;
        std::string response = R"({"Token":"synthetic-xsts","DisplayClaims":{"xui":[{"xid":")" + claimXid +
                               R"(","uhs":"synthetic-user-hash","prv":")" + privilegeText + R"("}]}})";
        if ( !notAfter.empty() ) response.insert( 1, "\"NotAfter\":\"" + notAfter + "\"," );
        return Reply( response, output, length );
    }
};
struct ReleaseUser
{
    void operator()( XUser *user ) const
    {
        user->Release();
    }
};
using User = std::unique_ptr<XUser, ReleaseUser>;
User CreateUser( UserTransport &transport )
{
    User user( new XUser( transport ) );
    user->ref = 1;
    EXPECT_EQ( user->Initialize( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    return user;
}
}

static std::string PresenceEndpoints()
{
    return R"({"SignaturePolicies":[{"Version":1,"MaxBodyBytes":8192}],"EndPoints":[{"Protocol":"https","Host":"userpresence.xboxlive.com","RelyingParty":"http://xboxlive.com","TokenType":"JWT","SignaturePolicyIndex":0}]})";
}
TEST( NexusPresence, UsesGenuineTitleDeviceAndMatchingUserAndSignsOnlyCurrentTitle )
{
    Apartment apartment; SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints();
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1; user->initResult = S_OK;
    std::vector<std::string> fields;
    ASSERT_EQ( nexus::presence::Prepare( user.get(), PresenceTitle, fields ), S_OK );
    ASSERT_EQ( fields.size(), 6u );
    EXPECT_EQ( fields[0], "presence" ); EXPECT_EQ( fields[1], transport.xid ); EXPECT_EQ( fields[2], "4660" );
    EXPECT_EQ( fields[3], "XBL3.0 x=synthetic-user-hash;synthetic-xsts" );
    ASSERT_EQ( transport.signedBodies.size(), 1u );
    for ( const auto field : { "\"TitleToken\":\"synthetic-title-token\"", "\"DeviceToken\":\"synthetic-device-token\"", "\"UserTokens\":[\"synthetic-user-token\"]", "\"RelyingParty\":\"http://xboxlive.com\"", "\"SandboxId\":\"RETAIL\"" } )
        EXPECT_NE( transport.signedBodies[0].find( field ), std::string::npos );
    for ( unsigned index : { 4u, 5u } )
    {
        const char *method = index == 4 ? "POST" : "DELETE", *body = index == 4 ? "{\"state\":\"active\"}" : "";
        BYTE decoded[76]; DWORD size = sizeof( decoded );
        ASSERT_TRUE( CryptStringToBinaryA( fields[index].data(), fields[index].size(), CRYPT_STRING_BASE64, decoded, &size, nullptr, nullptr ) );
        ASSERT_EQ( size, 76u );
        std::vector<BYTE> payload( decoded, decoded + 4 ); payload.push_back( 0 );
        payload.insert( payload.end(), decoded + 4, decoded + 12 ); payload.push_back( 0 );
        const auto route = "/users/xuid(" + transport.xid + ")/devices/current/titles/current";
        for ( const auto &text : { std::string( method ), route, fields[3], std::string( body ) } )
        { payload.insert( payload.end(), text.begin(), text.end() ); payload.push_back( 0 ); }
        BYTE digest[32]; ASSERT_EQ( HashForVerification( payload.data(), payload.size(), digest ), 0 );
        EXPECT_EQ( BCryptVerifySignature( user->key, nullptr, digest, sizeof( digest ), decoded + 12, 64, 0 ), 0 );
        payload.back() = 'x'; ASSERT_EQ( HashForVerification( payload.data(), payload.size(), digest ), 0 );
        EXPECT_NE( BCryptVerifySignature( user->key, nullptr, digest, sizeof( digest ), decoded + 12, 64, 0 ), 0 );
    }
    EXPECT_EQ( transport.unexpected, 0u );
}
TEST( NexusPresence, MissingTitleTokenNeverFallsBackToOrdinaryUserAuthorization )
{
    Apartment apartment; SyntheticTransport transport; transport.titleToken = false; transport.currentEndpoints = PresenceEndpoints();
    auto user = CreateUser( transport ); ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1; user->initResult = S_OK;
    std::vector<std::string> fields{ "must-clear" };
    EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) );
    EXPECT_TRUE( fields.empty() ); EXPECT_EQ( transport.rawCalls, 0u );
    EXPECT_STREQ( user->userToken, "synthetic-user-token" ); EXPECT_EQ( user->initResult, S_OK );
}
TEST( NexusPresence, PlatformFallbackKeepsLocalUserButForeignTitleClaimNeverPublishesOrSignsAsTitle )
{
    Apartment apartment; SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints();
    const auto *config = nexus::GetGameConfiguration();
    ASSERT_NE( config, nullptr ); ASSERT_TRUE( config->msaAppId.empty() );
    transport.titleTokenClaim = R"(,"DisplayClaims":{"xti":{"tid":896928775}})";
    auto user = CreateUser( transport ); ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1; user->initResult = S_OK;
    EXPECT_EQ( user->xuid, 1234567890123456ull );
    EXPECT_EQ( user->titleToken, nullptr );
    EXPECT_EQ( user->titleTokenTitleId, 0u );
    EXPECT_STREQ( user->userToken, "synthetic-user-token" );
    std::vector<std::string> fields{ "must-clear" };
    EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) );
    EXPECT_TRUE( fields.empty() ); EXPECT_EQ( transport.rawCalls, 0u );
    WCHAR *auth = nullptr; ASSERT_EQ( user->GetAuthorization( L"https://service.example.invalid/", &auth ), S_OK );
    free( auth );
    ASSERT_EQ( transport.signedBodies.size(), 1u );
    EXPECT_EQ( transport.signedBodies[0].find( "TitleToken" ), std::string::npos );
    EXPECT_EQ( user->initResult, S_OK ); EXPECT_EQ( transport.unexpected, 0u );
}
TEST( NexusPresence, MissingOrMalformedTitleClaimsFailClosedWithoutBreakingSignIn )
{
    Apartment apartment;
    for ( const std::string claim : {
              "",
              R"(,"DisplayClaims":{})",
              R"(,"DisplayClaims":{"xti":{}})",
              R"(,"DisplayClaims":{"xti":{"tid":0}})",
              R"(,"DisplayClaims":{"xti":{"tid":4661}})",
              R"(,"DisplayClaims":{"xti":{"tid":"04660"}})",
              R"(,"DisplayClaims":{"xti":{"tid":"0x1234"}})",
              R"(,"DisplayClaims":{"xti":{"tid":4660.5}})",
              R"(,"DisplayClaims":{"xti":{"tid":4294967296}})",
              R"(,"DisplayClaims":{"xti":{"tid":true}})",
              R"(,"DisplayClaims":{"xti":[{"tid":4660}]})" } )
    {
        SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints();
        transport.titleTokenClaim = claim;
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK ) << claim;
        EXPECT_EQ( user->titleToken, nullptr ) << claim;
        EXPECT_EQ( user->titleTokenTitleId, 0u ) << claim;
        user->initDone = 1; user->initResult = S_OK;
        std::vector<std::string> fields{ "must-clear" };
        EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) ) << claim;
        EXPECT_TRUE( fields.empty() ) << claim;
        EXPECT_EQ( user->initResult, S_OK ) << claim;
        EXPECT_STREQ( user->userToken, "synthetic-user-token" ) << claim;
        EXPECT_EQ( transport.rawCalls, 0u ) << claim;
    }
}
TEST( NexusPresence, BoundTitleTokenRequiresTheConfiguredTitleNotCallerMetadata )
{
    Apartment apartment;
    for ( const std::string claim : { R"(,"DisplayClaims":{"xti":{"tid":4660}})",
                                      R"(,"DisplayClaims":{"xti":{"tid":"4660"}})" } )
    {
        SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints();
        transport.titleTokenClaim = claim;
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        ASSERT_NE( user->titleToken, nullptr );
        EXPECT_EQ( user->titleTokenTitleId, PresenceTitle );
        user->initDone = 1; user->initResult = S_OK;
        std::vector<std::string> fields;
        ASSERT_EQ( nexus::presence::Prepare( user.get(), PresenceTitle, fields ), S_OK );
        EXPECT_EQ( fields.size(), 6u );
        ASSERT_EQ( transport.signedBodies.size(), 1u );
        EXPECT_NE( transport.signedBodies[0].find( "\"TitleToken\":\"synthetic-title-token\"" ), std::string::npos );
        const auto raw = transport.rawCalls.load();
        std::vector<std::string> refused{ "must-clear" };
        EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle + 1, refused ) ) );
        EXPECT_TRUE( refused.empty() );
        EXPECT_EQ( transport.rawCalls.load(), raw );
        EXPECT_EQ( user->initResult, S_OK );
    }
}
TEST( NexusPresence, EmptyTitleTokenNeverBindsPresence )
{
    Apartment apartment; SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints();
    transport.titleTokenValue.clear();
    auto user = CreateUser( transport ); ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    EXPECT_EQ( user->titleToken, nullptr );
    EXPECT_EQ( user->titleTokenTitleId, 0u );
    user->initDone = 1; user->initResult = S_OK;
    std::vector<std::string> fields{ "must-clear" };
    EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) );
    EXPECT_TRUE( fields.empty() ); EXPECT_EQ( transport.rawCalls, 0u );
    EXPECT_STREQ( user->userToken, "synthetic-user-token" );
}
TEST( NexusPresence, TitleIdentityDiagnosticRecordsSanitizedConfigAndBinding )
{
    Apartment apartment;
    WCHAR temp[MAX_PATH], path[MAX_PATH];
    ASSERT_GT( GetTempPathW( MAX_PATH, temp ), 0u );
    ASSERT_GT( GetTempFileNameW( temp, L"tid", 0, path ), 0u );
    std::string logPath;
    ASSERT_EQ( nexus::ToUtf8( path, logPath ), S_OK );
    ASSERT_TRUE( SetEnvironmentVariableA( "NEXUS_TITLE_IDENTITY_LOG", logPath.c_str() ) );
    SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints();
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    const auto *config = nexus::GetGameConfiguration();
    ASSERT_NE( config, nullptr );
    nexus::title_identity::WriteConfig( *config );
    {
        SyntheticTransport foreign; foreign.currentEndpoints = PresenceEndpoints();
        foreign.titleTokenClaim = R"(,"DisplayClaims":{"xti":{"tid":896928775}})";
        auto rejected = CreateUser( foreign );
        ASSERT_EQ( rejected->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    }
    std::ifstream file( path, std::ios::binary );
    ASSERT_TRUE( file.good() );
    std::string log( ( std::istreambuf_iterator<char>( file ) ), std::istreambuf_iterator<char>() );
    EXPECT_LE( log.size(), 32768u );
    EXPECT_NE( log.find( "TITLE_IDENTITY_CONFIG source=inline version=none title=00001234 msa=none client=fallback "
                         "legacy_root=none legacy_exe=missing" ),
               std::string::npos );
    EXPECT_NE( log.find( "TITLE_IDENTITY_BINDING source=inline client=fallback claim_hr=00000000 claimed=4660 "
                         "binding=bound" ),
               std::string::npos );
    EXPECT_NE( log.find( "TITLE_IDENTITY_BINDING source=inline client=fallback claim_hr=00000000 claimed=896928775 "
                         "binding=mismatch" ),
               std::string::npos );
    EXPECT_EQ( log.find( "synthetic-title-token" ), std::string::npos );
    EXPECT_EQ( log.find( "synthetic-user-token" ), std::string::npos );
    EXPECT_EQ( log.find( "1234567890123456" ), std::string::npos );
    SetEnvironmentVariableA( "NEXUS_TITLE_IDENTITY_LOG", nullptr );
    DeleteFileW( path );
}
TEST( NexusPresence, ReauthenticationClearsAnUnboundOrForeignTitleToken )
{
    Apartment apartment; SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints();
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    ASSERT_NE( user->titleToken, nullptr );
    EXPECT_EQ( user->titleTokenTitleId, PresenceTitle );
    transport.titleTokenClaim = R"(,"DisplayClaims":{"xti":{"tid":896928775}})";
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    EXPECT_EQ( user->titleToken, nullptr );
    EXPECT_EQ( user->titleTokenTitleId, 0u );
    transport.titleTokenClaim = R"(,"DisplayClaims":{"xti":{"tid":4660}})";
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    ASSERT_NE( user->titleToken, nullptr );
    EXPECT_EQ( user->titleTokenTitleId, PresenceTitle );
}
TEST( NexusPresence, WrongMalformedOrMissingAuthenticatedIdentityNeverPublishes )
{
    Apartment apartment;
    for ( const auto identity : { "", "0", "43", "-1", "18446744073709551616", "1234567890123456\\u0000" } )
    {
        SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints(); transport.claimXid = identity;
        auto user = CreateUser( transport ); ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1; user->initResult = S_OK;
        std::vector<std::string> fields{ "must-clear" };
        EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) ); EXPECT_TRUE( fields.empty() );
        EXPECT_EQ( user->initResult, S_OK ); EXPECT_STREQ( user->userToken, "synthetic-user-token" );
    }
}
TEST( NexusPresence, MissingEndpointOrUnsupportedPolicyFailsClosedWithoutBreakingLogin )
{
    Apartment apartment;
    for ( const auto metadata : { SyntheticTransport::Endpoints(), std::string( R"({"EndPoints":[{"Protocol":"https","Host":"userpresence.xboxlive.com","RelyingParty":"http://xboxlive.com","TokenType":"JWT"}]})" ) } )
    {
        SyntheticTransport transport; transport.currentEndpoints = metadata;
        auto user = CreateUser( transport ); ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1; user->initResult = S_OK;
        std::vector<std::string> fields; EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) );
        EXPECT_TRUE( fields.empty() ); EXPECT_EQ( transport.rawCalls, 0u ); EXPECT_EQ( user->initResult, S_OK );
    }
}
TEST( NexusPresence, DenialCancelledAndInvalidInputsHaveNoPresenceSideEffects )
{
    Apartment apartment; SyntheticTransport transport; transport.currentEndpoints = PresenceEndpoints(); transport.xstsStatus = 403;
    auto user = CreateUser( transport ); ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1; user->initResult = S_OK;
    std::vector<std::string> fields;
    EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) ); EXPECT_TRUE( fields.empty() );
    EXPECT_EQ( transport.rawCalls, 1u );
    user->cancelled = true; EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), PresenceTitle, fields ) ) );
    EXPECT_TRUE( FAILED( nexus::presence::Prepare( nullptr, PresenceTitle, fields ) ) );
    EXPECT_TRUE( FAILED( nexus::presence::Prepare( user.get(), 0, fields ) ) ); EXPECT_EQ( transport.rawCalls, 1u );
}
TEST( NexusAuthentication, CompleteHandshakeKeepsActualXboxAndDistinctMsaIdentities )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    EXPECT_EQ( user->xuid, 1234567890123456ull );
    EXPECT_STREQ( user->xbox_msa_id, "0123456789abcdef" );
    EXPECT_STREQ( user->store_msa_id, "fedcba9876543210" );
    EXPECT_STREQ( user->gamertag, "Synthetic" );
    EXPECT_EQ( user->age_group, XUserAgeGroup::Adult );
    EXPECT_EQ( transport.backendCalls, 1u );
    EXPECT_EQ( transport.httpCalls, 4u );
    EXPECT_EQ( transport.unexpected, 0u );
    user->initDone = 1;
    user->initResult = S_OK;
    endpoint info{};
    ASSERT_EQ( user->GetEndpointInfo( "https://service.example.invalid/api/test", &info ), S_OK );
    ASSERT_NE( info.policy, nullptr );
    EXPECT_EQ( info.policy->version, 1u );
    EXPECT_EQ( info.policy->maxBodyBytes, 1024u );
}
TEST( NexusAuthentication, MissingOptionalMsaMetadataDoesNotPreventAuthentication )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.xml =
        "<MSATokenResponse><Token>synthetic-rps</Token><DeviceRps>synthetic-device</DeviceRps></MSATokenResponse>";
    transport.titleToken = false;
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    EXPECT_EQ( user->xuid, 1234567890123456ull );
    EXPECT_STREQ( user->xbox_msa_id, "" );
    EXPECT_STREQ( user->store_msa_id, "" );
    EXPECT_EQ( user->titleToken, nullptr );
    user->initDone = 1;
    user->initResult = S_OK;
    WCHAR *auth = nullptr;
    ASSERT_EQ( user->GetAuthorization( L"https://service.example.invalid/", &auth ), S_OK );
    ASSERT_NE( auth, nullptr );
    free( auth );
    ASSERT_EQ( transport.signedBodies.size(), 1u );
    EXPECT_EQ( transport.signedBodies[0].find( "TitleToken" ), std::string::npos );
    EXPECT_EQ( transport.unexpected, 0u );
}
TEST( NexusAuthentication, DeviceAuthorizationCacheIsBoundToItsAudience )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1;
    user->initResult = S_OK;
    for ( auto audience :
          { "https://one.example.invalid/", "https://one.example.invalid/", "https://two.example.invalid/" } )
    {
        char *auth = nullptr;
        ASSERT_EQ( xuser_device_authorization( user.get(), audience, &auth ), S_OK );
        ASSERT_NE( auth, nullptr );
        free( auth );
    }
    ASSERT_EQ( transport.signedBodies.size(), 2u );
    EXPECT_NE( transport.signedBodies[0].find( "https://one.example.invalid/" ), std::string::npos );
    EXPECT_NE( transport.signedBodies[1].find( "https://two.example.invalid/" ), std::string::npos );
}
TEST( NexusAuthentication, RetryingAnIncompleteHandshakeDoesNotAccumulateOldState )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    transport.currentFails = true;
    EXPECT_TRUE( FAILED( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ) ) );
    transport.currentFails = false;
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    EXPECT_EQ( user->endpointsLen, 2u );
    EXPECT_EQ( user->policiesLen, 2u );
    EXPECT_EQ( transport.backendCalls, 2u );
    EXPECT_EQ( transport.unexpected, 0u );
}
TEST( NexusAuthentication, PolicyReallocationDoesNotInvalidatePreviouslyMatchedEndpoints )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    std::string first = SyntheticTransport::Endpoints();
    ASSERT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( first.data() ), first.size() ), S_OK );
    std::string next = R"({"SignaturePolicies":[)";
    for ( unsigned i = 0; i < 4096; ++i )
    {
        if ( i ) next += ',';
        next += R"({"Version":2,"MaxBodyBytes":2048})";
    }
    next += R"(],"EndPoints":[{"Protocol":"https","Host":"second.example.invalid","SignaturePolicyIndex":4095}]})";
    ASSERT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( next.data() ), next.size() ), S_OK );
    user->initDone = 1;
    user->initResult = S_OK;
    endpoint info{};
    ASSERT_EQ( user->GetEndpointInfo( "https://service.example.invalid/api/test", &info ), S_OK );
    ASSERT_NE( info.policy, nullptr );
    EXPECT_EQ( info.policy, &info.policyValue );
    EXPECT_EQ( info.policy->version, 1u );
    EXPECT_EQ( info.policy->maxBodyBytes, 1024u );
}
TEST( NexusAuthentication, MsaResponseMustHaveExpectedRootAndUniqueTickets )
{
    Apartment apartment;
    for ( auto xml : { "<Wrong><Token>synthetic</Token><DeviceRps>synthetic</DeviceRps></Wrong>",
                       "<MSATokenResponse><Token>first</Token><Token>second</Token><DeviceRps>synthetic</DeviceRps></"
                       "MSATokenResponse>" } )
    {
        SyntheticTransport transport;
        transport.xml = xml;
        auto user = CreateUser( transport );
        EXPECT_TRUE( FAILED( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ) ) );
        EXPECT_EQ( transport.backendCalls, 1u );
        EXPECT_EQ( transport.httpCalls, 1u );
        EXPECT_EQ( transport.unexpected, 0u );
    }
}
TEST( NexusAuthentication, SigningUsesTheActualGeneratedKeyAndCanonicalPayload )
{
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    char signature[104];
    ASSERT_EQ(
        user->GetSignature( 1, "post", "https://example.invalid/api?q=1", "synthetic-auth", 4, "body", signature ),
        S_OK );
    BYTE decoded[76];
    DWORD size = sizeof( decoded );
    ASSERT_TRUE(
        CryptStringToBinaryA( signature, sizeof( signature ), CRYPT_STRING_BASE64, decoded, &size, nullptr, nullptr ) );
    ASSERT_EQ( size, 76u );
    EXPECT_EQ( decoded[3], 1u );
    std::vector<BYTE> payload( decoded, decoded + 4 );
    payload.push_back( 0 );
    payload.insert( payload.end(), decoded + 4, decoded + 12 );
    payload.push_back( 0 );
    for ( auto text : { "POST", "/api?q=1", "synthetic-auth", "body" } )
    {
        payload.insert( payload.end(), text, text + strlen( text ) );
        payload.push_back( 0 );
    }
    BYTE digest[32];
    ASSERT_EQ( HashForVerification( payload.data(), static_cast<ULONG>( payload.size() ), digest ), 0 );
    EXPECT_EQ( BCryptVerifySignature( user->key, nullptr, digest, sizeof( digest ), decoded + 12, 64, 0 ), 0 );
    payload.back() = 'x';
    ASSERT_EQ( HashForVerification( payload.data(), static_cast<ULONG>( payload.size() ), digest ), 0 );
    EXPECT_NE( BCryptVerifySignature( user->key, nullptr, digest, sizeof( digest ), decoded + 12, 64, 0 ), 0 );
    EXPECT_EQ( transport.backendCalls + transport.httpCalls + transport.rawCalls, 0u );
}

TEST( NexusAuthentication, MalformedSignaturePoliciesAreRejectedWithoutIndexing )
{
    Apartment apartment;
    SyntheticTransport transport;
    for ( auto index : { "-1", "0.5", "99" } )
    {
        auto user = CreateUser( transport );
        std::string value = SyntheticTransport::Endpoints();
        auto offset = value.find( "SignaturePolicyIndex\":0" );
        ASSERT_NE( offset, std::string::npos );
        value.replace( offset, strlen( "SignaturePolicyIndex\":0" ), std::string( "SignaturePolicyIndex\":" ) + index );
        EXPECT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( value.data() ), value.size() ), E_INVALIDARG );
    }
}
TEST( NexusAuthentication, EmptyEndpointMetadataIsNotAnAllocationFailure )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    const std::string empty = R"({"SignaturePolicies":[],"EndPoints":[]})";
    EXPECT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( empty.data() ), empty.size() ), S_OK );
    EXPECT_EQ( user->endpointsLen, 0u );
    EXPECT_EQ( user->policiesLen, 0u );
}
TEST( NexusAuthentication, MissingOptionalSignaturePolicyDoesNotFailEndpointMetadata )
{
    Apartment apartment;
    SyntheticTransport transport;
    for ( const std::string value : {
              R"({"EndPoints":[{"Protocol":"https","Host":"unsigned.example.invalid"}]})",
              R"({"SignaturePolicies":[],"EndPoints":[{"Protocol":"https","Host":"unsigned.example.invalid"}]})",
              R"({"SignaturePolicies":[{"Version":1,"MaxBodyBytes":1024}],"EndPoints":[{"Protocol":"https","Host":"unsigned.example.invalid"}]})" } )
    {
        auto user = CreateUser( transport );
        EXPECT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( value.data() ), value.size() ), S_OK );
        ASSERT_EQ( user->endpointsLen, 1u );
        EXPECT_EQ( user->endpoints[0].policy, nullptr );
    }
    EXPECT_EQ( transport.backendCalls + transport.httpCalls + transport.rawCalls, 0u );
}
TEST( NexusAuthentication, SignedAndUnsignedEndpointOrderDoesNotChangeSuccess )
{
    Apartment apartment;
    SyntheticTransport transport;
    const std::string signedEndpoint =
        R"({"Protocol":"https","Host":"signed.example.invalid","SignaturePolicyIndex":0})";
    const std::string unsignedEndpoint = R"({"Protocol":"https","Host":"unsigned.example.invalid"})";
    for ( bool unsignedFirst : { false, true } )
    {
        auto user = CreateUser( transport );
        const std::string value = R"({"SignaturePolicies":[{"Version":1,"MaxBodyBytes":1024}],"EndPoints":[)" +
                                  ( unsignedFirst ? unsignedEndpoint : signedEndpoint ) + "," +
                                  ( unsignedFirst ? signedEndpoint : unsignedEndpoint ) + "]}";
        EXPECT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( value.data() ), value.size() ), S_OK );
        ASSERT_EQ( user->endpointsLen, 2u );
        EXPECT_EQ( user->endpoints[unsignedFirst ? 0 : 1].policy, nullptr );
        const auto *policy = user->endpoints[unsignedFirst ? 1 : 0].policy;
        ASSERT_NE( policy, nullptr );
        EXPECT_EQ( policy->version, 1u );
        EXPECT_EQ( policy->maxBodyBytes, 1024u );
    }
    EXPECT_EQ( transport.backendCalls + transport.httpCalls + transport.rawCalls, 0u );
}
TEST( NexusAuthentication, PresentInvalidSignaturePolicyIsNotTreatedAsMissing )
{
    Apartment apartment;
    SyntheticTransport transport;
    for ( auto index : { "null", "false", "\"0\"", "{}", "[]" } )
    {
        auto user = CreateUser( transport );
        std::string value = SyntheticTransport::Endpoints();
        const auto offset = value.find( "SignaturePolicyIndex\":0" );
        ASSERT_NE( offset, std::string::npos );
        value.replace( offset, strlen( "SignaturePolicyIndex\":0" ), std::string( "SignaturePolicyIndex\":" ) + index );
        EXPECT_TRUE( FAILED( user->LoadEndpoints( reinterpret_cast<const BYTE *>( value.data() ), value.size() ) ) );
    }
    EXPECT_EQ( transport.backendCalls + transport.httpCalls + transport.rawCalls, 0u );
}
TEST( NexusAuthentication, HandshakeAcceptsUnsignedTitleEndpointWithoutLosingIdentity )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.currentEndpoints = R"({"EndPoints":[{"Protocol":"https","Host":"unsigned.example.invalid"}]})";
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    EXPECT_EQ( user->xuid, 1234567890123456ull );
    EXPECT_STREQ( user->xbox_msa_id, "0123456789abcdef" );
    EXPECT_STREQ( user->store_msa_id, "fedcba9876543210" );
    EXPECT_STREQ( user->gamertag, "Synthetic" );
    ASSERT_EQ( user->endpointsLen, 2u );
    EXPECT_EQ( user->endpoints[1].policy, nullptr );
    EXPECT_EQ( transport.backendCalls, 1u );
    EXPECT_EQ( transport.httpCalls, 4u );
    EXPECT_EQ( transport.unexpected, 0u );
}
TEST( NexusAuthentication, PartialZeroOrOverflowXboxIdsAreNotAuthenticated )
{
    Apartment apartment;
    for ( auto xid : { "0", "12x", "+123", "18446744073709551616", "-1" } )
    {
        SyntheticTransport transport;
        transport.xid = xid;
        auto user = CreateUser( transport );
        EXPECT_TRUE( FAILED( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ) ) );
        EXPECT_EQ( user->xuid, 0u );
    }
}

TEST( NexusAuthentication, PrivilegesComeFromMatchingServerClaimsNotOptimisticConstants )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1;
    user->initResult = S_OK;
    BOOLEAN granted = FALSE;
    XUserPrivilegeDenyReason reason = XUserPrivilegeDenyReason::Unknown;
    EXPECT_EQ( user->CheckPrivilege( XUserPrivilege::Multiplayer, &granted, &reason ), S_OK );
    EXPECT_TRUE( granted );
    EXPECT_EQ( reason, XUserPrivilegeDenyReason::None );
    granted = TRUE;
    EXPECT_EQ( user->CheckPrivilege( XUserPrivilege::CrossPlay, &granted, &reason ), S_OK );
    EXPECT_FALSE( granted );
    EXPECT_EQ( reason, XUserPrivilegeDenyReason::Unknown );
    EXPECT_EQ( transport.rawCalls, 1u );
}
TEST( NexusAuthentication, WrongIdentityOrServerDenialNeverGrantsAPrivilege )
{
    Apartment apartment;
    for ( bool mismatch : { true, false } )
    {
        SyntheticTransport transport;
        if ( mismatch )
            transport.claimXid = "9999999999999999";
        else
            transport.xstsStatus = 403;
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1;
        user->initResult = S_OK;
        BOOLEAN granted = TRUE;
        XUserPrivilegeDenyReason reason = XUserPrivilegeDenyReason::None;
        EXPECT_TRUE( FAILED( user->CheckPrivilege( XUserPrivilege::Multiplayer, &granted, &reason ) ) );
        EXPECT_FALSE( granted );
        EXPECT_EQ( reason, XUserPrivilegeDenyReason::Unknown );
        EXPECT_FALSE( user->privilegesKnown );
    }
}
TEST( NexusAuthentication, StoreUserRequiresActualMatchingMsaMetadata )
{
    Apartment apartment;
    for ( bool matching : { true, false } )
    {
        SyntheticTransport transport;
        if ( matching )
        {
            auto offset = transport.xml.find( "fedcba9876543210" );
            ASSERT_NE( offset, std::string::npos );
            transport.xml.replace( offset, 16, "0123456789abcdef" );
        }
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1;
        user->initResult = S_OK;
        EXPECT_EQ( !!user->IsStoreUser(), matching );
    }
}

TEST( NexusAuthentication, SigningRejectsInvalidPointersAndSizeOverflowBeforeReading )
{
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    char signature[104];
    memset( signature, 0x5a, sizeof( signature ) );
    EXPECT_EQ( user->GetSignature( 1, nullptr, "https://example.invalid/", "", 0, nullptr, signature ), E_INVALIDARG );
    EXPECT_EQ( user->GetSignature( 1, "GET", nullptr, "", 0, nullptr, signature ), E_INVALIDARG );
    EXPECT_EQ( user->GetSignature( 1, "GET", "https://example.invalid/", nullptr, 0, nullptr, signature ),
               E_INVALIDARG );
    EXPECT_EQ( user->GetSignature( 1, "GET", "https://example.invalid/", "", 1, nullptr, signature ), E_INVALIDARG );
    EXPECT_EQ( user->GetSignature( 1, "GET", "https://example.invalid/", "", 0, nullptr, nullptr ), E_POINTER );
    EXPECT_EQ(
        user->GetSignature( 1, "GET", "https://example.invalid/", "", MAXDWORD, "not-a-large-buffer", signature ),
        E_INVALIDARG );
    EXPECT_EQ( user->GetSignature( 1, "GET\r\ninjected", "https://example.invalid/", "", 0, nullptr, signature ),
               E_INVALIDARG );
    EXPECT_EQ( user->GetSignature( 1, "GET", "https:///missing-host", "", 0, nullptr, signature ), E_INVALIDARG );
    for ( auto byte : signature )
        EXPECT_EQ( byte, 0x5a );
}
TEST( NexusAuthentication, SigningIncludesRootQueryButNotAFragment )
{
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    char signature[104];
    ASSERT_EQ( user->GetSignature( 1, "get", "https://example.invalid?query=1#not-sent", "", 0, nullptr, signature ),
               S_OK );
    BYTE decoded[76];
    DWORD size = sizeof( decoded );
    ASSERT_TRUE(
        CryptStringToBinaryA( signature, sizeof( signature ), CRYPT_STRING_BASE64, decoded, &size, nullptr, nullptr ) );
    std::vector<BYTE> payload( decoded, decoded + 4 );
    payload.push_back( 0 );
    payload.insert( payload.end(), decoded + 4, decoded + 12 );
    payload.push_back( 0 );
    for ( auto text : { "GET", "/?query=1", "", "" } )
    {
        payload.insert( payload.end(), text, text + strlen( text ) );
        payload.push_back( 0 );
    }
    BYTE digest[32];
    ASSERT_EQ( HashForVerification( payload.data(), static_cast<ULONG>( payload.size() ), digest ), 0 );
    EXPECT_EQ( BCryptVerifySignature( user->key, nullptr, digest, sizeof( digest ), decoded + 12, 64, 0 ), 0 );
}

TEST( NexusAuthentication, CancelSignInCompletesBeforeBlockedTransportReturns )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.blockBackend = true;
    XUserImpl users( transport );
    IXThreadingImpl *threading = nullptr;
    ASSERT_EQ(
        QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) ),
        S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ(
        threading->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ),
        S_OK );
    unsigned callbacks = 0;
    XAsyncBlock async{};
    async.queue = queue;
    async.context = &callbacks;
    async.callback = []( XAsyncBlock *block ) WINAPI { ++*static_cast<unsigned *>( block->context ); };
    ASSERT_EQ( users.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &async ), S_OK );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 5000 ), WAIT_OBJECT_0 );
    threading->XAsyncCancel( &async );
    const auto cancelled = threading->XAsyncGetStatus( &async, FALSE );
    EXPECT_EQ( cancelled, E_ABORT );
    SetEvent( transport.backendContinue );
    EXPECT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
    EXPECT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    EXPECT_EQ( callbacks, 1u );
    if ( cancelled == E_PENDING )
        EXPECT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );
    else
        EXPECT_EQ( threading->XAsyncGetStatus( &async, TRUE ), E_ABORT );
    XUserHandle result = nullptr;
    if ( cancelled == E_PENDING && SUCCEEDED( users.XUserAddResult( &async, &result ) ) )
        users.XUserCloseHandle( result );
    threading->XTaskQueueCloseHandle( queue );
    threading->Release();
}

TEST( NexusAuthentication, CooperativeTicketCancellationStopsWorkerBeforePeerRelease )
{
    Apartment apartment; SyntheticTransport transport;
    transport.blockBackend = transport.cooperativeBackend = true;
    XUserImpl users( transport ); IXThreadingImpl *threads = nullptr;
    ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
    unsigned callbacks = 0; XAsyncBlock block{}; block.queue = queue; block.context = &callbacks;
    block.callback = []( XAsyncBlock *done ) WINAPI { ++*static_cast<unsigned *>( done->context ); };
    ASSERT_EQ( users.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &block ), S_OK );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 3000 ), WAIT_OBJECT_0 );
    threads->XAsyncCancel( &block );
    EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), E_ABORT );
    EXPECT_EQ( WaitForUserSignInWorkers( 1500 ), S_OK );
    EXPECT_EQ( WaitForSingleObject( transport.backendContinue, 0 ), WAIT_TIMEOUT );
    EXPECT_EQ( callbacks, 0u ); // Manual dispatch remains the caller's decision.
    EXPECT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 2000 ) );
    EXPECT_EQ( callbacks, 1u ); EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), E_ABORT );
    EXPECT_EQ( transport.backendCalls, 1u ); EXPECT_EQ( transport.httpCalls, 1u ); EXPECT_EQ( transport.rawCalls, 0u );
    SetEvent( transport.backendContinue ); EXPECT_EQ( WaitForUserSignInWorkers( 3000 ), S_OK );
    threads->XTaskQueueCloseHandle( queue ); threads->Release();
}
TEST( NexusAuthentication, LegacyBackendFallbackWaitsForOwnerThenDiscardsCanceledResponse )
{
    SyntheticTransport transport; transport.blockBackend = true;
    std::atomic<bool> cancel{ false }; char *response = nullptr; UINT16 length = 0;
    auto pending = std::async( std::launch::async, [&] {
        return transport.BackendCancellable( 3, "<MSATokenRequest>", 17, &response, &length, cancel );
    } );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 2000 ), WAIT_OBJECT_0 ); cancel = true;
    EXPECT_EQ( pending.wait_for( std::chrono::milliseconds( 100 ) ), std::future_status::timeout );
    SetEvent( transport.backendContinue );
    ASSERT_EQ( pending.wait_for( std::chrono::milliseconds( 2000 ) ), std::future_status::ready );
    EXPECT_EQ( pending.get(), E_ABORT ); EXPECT_EQ( response, nullptr ); EXPECT_EQ( length, 0u );
    SyntheticTransport independent; std::atomic<bool> active{ false };
    EXPECT_EQ( independent.BackendCancellable( 3, "<MSATokenRequest>", 17, &response, &length, active ), S_OK );
    EXPECT_NE( response, nullptr ); EXPECT_GT( length, 0u ); free( response );
    response = nullptr; length = 0; auto before = independent.backendCalls;
    EXPECT_EQ( independent.BackendCancellable( 3, "<MSATokenRequest>", 17, &response, &length, cancel ), E_ABORT );
    EXPECT_EQ( independent.backendCalls, before ); EXPECT_EQ( response, nullptr ); EXPECT_EQ( length, 0u );
}

TEST( NexusAuthentication, SignInHttpCancellationRetainsHeldCallAndStopsEveryLaterPhase )
{
    Apartment apartment;
    for ( unsigned stage = 1; stage <= 4; ++stage )
    {
        SCOPED_TRACE( stage ); SyntheticTransport transport; transport.blockedHttpStage = stage;
        XUserImpl users( transport ); IXThreadingImpl *threads = nullptr;
        ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
        XTaskQueueHandle queue = nullptr;
        ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
        struct State { IXThreadingImpl *threads; XTaskQueueHandle queue; unsigned callbacks = 0; } state{ threads, queue };
        auto block = new XAsyncBlock{}; block->queue = queue; block->context = &state;
        block->callback = []( XAsyncBlock *done ) WINAPI
        {
            auto state = static_cast<State *>( done->context ); ++state->callbacks;
            EXPECT_EQ( state->threads->XAsyncGetStatus( done, FALSE ), E_ABORT );
            *done = {}; done->queue = state->queue; done->context = state;
            done->callback = []( XAsyncBlock *reused ) WINAPI { ++static_cast<State *>( reused->context )->callbacks; delete reused; };
            EXPECT_EQ( state->threads->XAsyncRun( done, []( XAsyncBlock * ) WINAPI -> HRESULT { return S_OK; } ), S_OK );
        };
        ASSERT_EQ( users.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, block ), S_OK );
        EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 3000 ), WAIT_OBJECT_0 );
        threads->XAsyncCancel( block ); EXPECT_EQ( threads->XAsyncGetStatus( block, FALSE ), E_ABORT );
        EXPECT_EQ( WaitForUserSignInWorkers( 0 ), HRESULT_FROM_WIN32( ERROR_TIMEOUT ) );
        EXPECT_EQ( state.callbacks, 0u );
        EXPECT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 3000 ) );
        EXPECT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 3000 ) );
        EXPECT_EQ( state.callbacks, 2u ); // one abort, one new operation on the reused block
        EXPECT_EQ( WaitForUserSignInWorkers( 0 ), HRESULT_FROM_WIN32( ERROR_TIMEOUT ) );
        SetEvent( transport.httpContinue ); EXPECT_EQ( WaitForUserSignInWorkers( 3000 ), S_OK );
        EXPECT_EQ( transport.httpCalls, stage );
        // Silent tickets may already have started alongside the first GET.
        if ( stage == 1 ) EXPECT_LE( transport.backendCalls, 1u );
        else EXPECT_EQ( transport.backendCalls, 1u );
        EXPECT_EQ( transport.rawCalls, 0u ); EXPECT_EQ( transport.unexpected, 0u );
        threads->XTaskQueueCloseHandle( queue ); threads->Release();
    }
}

TEST( NexusAuthentication, AsyncResultTransfersRealIdentityAndChecksOperationIdentity )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.xml = "<MSATokenResponse><Token>synthetic</Token><DeviceRps>synthetic-device</"
                    "DeviceRps><XboxMsaAccountId>1234567890abcdef</"
                    "XboxMsaAccountId><StoreMsaAccountId>1234567890abcdef</StoreMsaAccountId></MSATokenResponse>";
    XUserImpl users( transport );
    IXThreadingImpl *threading = nullptr;
    ASSERT_EQ(
        QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) ),
        S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ(
        threading->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ),
        S_OK );
    unsigned callbacks = 0;
    XAsyncBlock async{};
    async.queue = queue;
    async.context = &callbacks;
    async.callback = []( XAsyncBlock *block ) WINAPI { ++*static_cast<unsigned *>( block->context ); };
    ASSERT_EQ( users.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &async ), S_OK );
    EXPECT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    EXPECT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
    EXPECT_EQ( callbacks, 1u );
    EXPECT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );
    XUserHandle result = nullptr;
    ASSERT_EQ( users.XUserAddResult( &async, &result ), S_OK );
    ASSERT_NE( result, nullptr );
    UINT64 id = 0;
    EXPECT_EQ( users.XUserGetId( result, &id ), S_OK );
    EXPECT_EQ( id, 1234567890123456ull );
    EXPECT_TRUE( users.XUserIsStoreUser( result ) );
    char gamertag[32]{};
    SIZE_T used = 0;
    EXPECT_EQ( users.XUserGetGamertag( result, XUserGamertagComponent::Classic, sizeof( gamertag ), gamertag, &used ),
               S_OK );
    EXPECT_STREQ( gamertag, "Synthetic" );
    HKEY key = nullptr;
    ASSERT_EQ(
        RegOpenKeyExA( HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Store", 0, KEY_READ, &key ),
        ERROR_SUCCESS );
    char msa[32]{};
    DWORD size = sizeof( msa );
    EXPECT_EQ( RegGetValueA( key, nullptr, "PrimaryWebAccountId", RRF_RT_REG_SZ, nullptr, msa, &size ), ERROR_SUCCESS );
    EXPECT_STREQ( msa, "1234567890abcdef" );
    RegCloseKey( key );
    users.XUserCloseHandle( result );
    XAsyncBlock wrong{};
    wrong.queue = queue;
    ASSERT_EQ( threading->XAsyncRun( &wrong, []( XAsyncBlock * ) WINAPI -> HRESULT { return S_OK; } ), S_OK );
    EXPECT_EQ( threading->XAsyncGetStatus( &wrong, TRUE ), S_OK );
    result = reinterpret_cast<XUserHandle>( 1 );
    EXPECT_TRUE( FAILED( users.XUserAddResult( &wrong, &result ) ) );
    EXPECT_EQ( result, nullptr );
    threading->XTaskQueueCloseHandle( queue );
    threading->Release();
}
TEST( NexusAuthentication, CancelBeforeManualWorkDoesNotReadCredentials )
{
    Apartment apartment;
    SyntheticTransport transport;
    XUserImpl users( transport );
    IXThreadingImpl *threading = nullptr;
    ASSERT_EQ(
        QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) ),
        S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ( threading->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ),
               S_OK );
    unsigned callbacks = 0;
    XAsyncBlock async{};
    async.queue = queue;
    async.context = &callbacks;
    async.callback = []( XAsyncBlock *block ) WINAPI { ++*static_cast<unsigned *>( block->context ); };
    ASSERT_EQ( users.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &async ), S_OK );
    threading->XAsyncCancel( &async );
    EXPECT_EQ( threading->XAsyncGetStatus( &async, FALSE ), E_ABORT );
    EXPECT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 0 );
    EXPECT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
    EXPECT_EQ( callbacks, 1u );
    EXPECT_EQ( transport.backendCalls, 0u );
    EXPECT_EQ( transport.httpCalls, 0u );
    XUserHandle result = reinterpret_cast<XUserHandle>( 1 );
    EXPECT_EQ( users.XUserAddResult( &async, &result ), E_ABORT );
    EXPECT_EQ( result, nullptr );
    threading->XTaskQueueCloseHandle( queue );
    threading->Release();
}
TEST( NexusAuthentication, CancelledBlockCanBeReusedWhileTransportIsStillBlocked )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.blockBackend = true;
    XUserImpl users( transport );
    IXThreadingImpl *threading = nullptr;
    ASSERT_EQ(
        QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) ),
        S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ(
        threading->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ),
        S_OK );
    struct Reuse
    {
        IXThreadingImpl *threading;
        XTaskQueueHandle queue;
        unsigned callbacks = 0;
    } state{ threading, queue };
    auto async = new XAsyncBlock{};
    async->queue = queue;
    async->context = &state;
    async->callback = []( XAsyncBlock *block ) WINAPI
    {
        auto state = static_cast<Reuse *>( block->context );
        ++state->callbacks;
        EXPECT_EQ( state->threading->XAsyncGetStatus( block, FALSE ), E_ABORT );
        *block = {};
        block->queue = state->queue;
        block->context = state;
        block->callback = []( XAsyncBlock *reused ) WINAPI
        {
            ++static_cast<Reuse *>( reused->context )->callbacks;
            delete reused;
        };
        EXPECT_EQ( state->threading->XAsyncRun( block, []( XAsyncBlock * ) WINAPI -> HRESULT { return S_OK; } ), S_OK );
    };
    ASSERT_EQ( users.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, async ), S_OK );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 5000 ), WAIT_OBJECT_0 );
    threading->XAsyncCancel( async );
    EXPECT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    EXPECT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    EXPECT_EQ( state.callbacks, 2u );
    SetEvent( transport.backendContinue );
    EXPECT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
    EXPECT_EQ( transport.httpCalls, 1u );
    EXPECT_EQ( transport.rawCalls, 0u );
    EXPECT_FALSE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) );
    threading->XTaskQueueCloseHandle( queue );
    threading->Release();
}

TEST( NexusAuthentication, PublicTokenProvidersRejectMissingArgumentsBeforeReading )
{
    SyntheticTransport transport;
    XUserImpl api( transport );
    auto user = CreateUser( transport );
    XAsyncBlock block{};
    const auto options = XUserGetTokenAndSignatureOptions::None;
    EXPECT_EQ( api.XUserGetTokenAndSignatureAsync( nullptr, options, "GET", "https://service.example.invalid/api", 0,
                                                   nullptr, 0, nullptr, &block ),
               E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureAsync( user.get(), options, nullptr, "https://service.example.invalid/api",
                                                   0, nullptr, 0, nullptr, &block ),
               E_INVALIDARG );
    EXPECT_EQ(
        api.XUserGetTokenAndSignatureAsync( user.get(), options, "GET", nullptr, 0, nullptr, 0, nullptr, &block ),
        E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureAsync( user.get(), options, "GET", "https://service.example.invalid/api", 0,
                                                   nullptr, 0, nullptr, nullptr ),
               E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureAsync( user.get(), options, "GET", "https://service.example.invalid/api", 1,
                                                   nullptr, 0, nullptr, &block ),
               E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureAsync( user.get(), options, "GET", "https://service.example.invalid/api", 0,
                                                   nullptr, 1, nullptr, &block ),
               E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureAsync( user.get(), options, "GET", "https://service.example.invalid/api", 0,
                                                   nullptr, SIZE_MAX, "body", &block ),
               E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Async(
                   nullptr, options, L"GET", L"https://service.example.invalid/api", 0, nullptr, 0, nullptr, &block ),
               E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Async( user.get(), options, nullptr,
                                                        L"https://service.example.invalid/api", 0, nullptr, 0, nullptr,
                                                        &block ),
               E_INVALIDARG );
    EXPECT_EQ(
        api.XUserGetTokenAndSignatureUtf16Async( user.get(), options, L"GET", nullptr, 0, nullptr, 0, nullptr, &block ),
        E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Async( user.get(), options, L"GET",
                                                        L"https://service.example.invalid/api", 1, nullptr, 0, nullptr,
                                                        &block ),
               E_INVALIDARG );
    EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Async( user.get(), options, L"GET",
                                                        L"https://service.example.invalid/api", 0, nullptr, SIZE_MAX,
                                                        "body", &block ),
               E_INVALIDARG );
    EXPECT_EQ( transport.backendCalls + transport.httpCalls + transport.rawCalls, 0u );
    EXPECT_EQ( user->ref, 1 );
}

TEST( NexusAuthentication, PublicTokenResultsAreTerminatedRetryableAndEncodingBound )
{
    Apartment apartment;
    for ( bool wide : { false, true } )
        for ( bool signedRequest : { false, true } )
        {
            SyntheticTransport transport;
            XUserImpl api( transport );
            auto user = CreateUser( transport );
            ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
            user->initDone = 1;
            user->initResult = S_OK;
            if ( !signedRequest )
                for ( UINT i = 0; i < user->endpointsLen; ++i )
                    user->endpoints[i].policy = nullptr;
            IXThreadingImpl *threads = nullptr;
            ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ),
                                     reinterpret_cast<void **>( &threads ) ),
                       S_OK );
            XTaskQueueHandle queue = nullptr;
            ASSERT_EQ(
                threads->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ),
                S_OK );
            XAsyncBlock block{};
            block.queue = queue;
            auto hr = wide
                          ? api.XUserGetTokenAndSignatureUtf16Async( user.get(), XUserGetTokenAndSignatureOptions::None,
                                                                     L"GET", L"https://service.example.invalid/api", 0,
                                                                     nullptr, 0, nullptr, &block )
                          : api.XUserGetTokenAndSignatureAsync( user.get(), XUserGetTokenAndSignatureOptions::None,
                                                                "GET", "https://service.example.invalid/api", 0,
                                                                nullptr, 0, nullptr, &block );
            ASSERT_EQ( hr, S_OK );
            auto start = GetTickCount64();
            ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 0 ) );
            EXPECT_LT( GetTickCount64() - start, 200u );
            ASSERT_EQ( threads->XAsyncGetStatus( &block, TRUE ), S_OK );
            SIZE_T size = 0, used = 99;
            ASSERT_EQ( threads->XAsyncGetResultSize( &block, &size ), S_OK );
            std::vector<BYTE> bytes( size + 16, 0x7f );
            if ( wide )
            {
                XUserGetTokenAndSignatureData *wrong = reinterpret_cast<XUserGetTokenAndSignatureData *>( 1 );
                EXPECT_EQ( api.XUserGetTokenAndSignatureResult( &block, size, bytes.data(), &wrong, &used ),
                           E_INVALIDARG );
                EXPECT_EQ( wrong, nullptr );
                EXPECT_EQ( used, 0u );
                XUserGetTokenAndSignatureUtf16Data *result =
                    reinterpret_cast<XUserGetTokenAndSignatureUtf16Data *>( 1 );
                EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Result( &block, size - 1, bytes.data(), &result, &used ),
                           HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER ) );
                EXPECT_EQ( result, nullptr );
                EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Result( &block, size, bytes.data(), nullptr, &used ),
                           E_POINTER );
                ASSERT_EQ( api.XUserGetTokenAndSignatureUtf16Result( &block, size, bytes.data(), &result, &used ),
                           S_OK );
                ASSERT_NE( result, nullptr );
                EXPECT_EQ( used, size );
                EXPECT_EQ( result->signatureCount, signedRequest ? 105u : 1u );
                ASSERT_NE( result->signature, nullptr );
                EXPECT_EQ( result->signature[result->signatureCount - 1], 0 );
                EXPECT_EQ( wcslen( result->signature ), signedRequest ? 104u : 0u );
                ASSERT_NE( result->token, nullptr );
                EXPECT_EQ( result->token[result->tokenCount - 1], 0 );
                EXPECT_GE( reinterpret_cast<const BYTE *>( result->signature ), bytes.data() );
                EXPECT_LE( reinterpret_cast<const BYTE *>( result->signature + result->signatureCount ),
                           bytes.data() + size );
            }
            else
            {
                XUserGetTokenAndSignatureUtf16Data *wrong = reinterpret_cast<XUserGetTokenAndSignatureUtf16Data *>( 1 );
                EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Result( &block, size, bytes.data(), &wrong, &used ),
                           E_INVALIDARG );
                EXPECT_EQ( wrong, nullptr );
                EXPECT_EQ( used, 0u );
                XUserGetTokenAndSignatureData *result = reinterpret_cast<XUserGetTokenAndSignatureData *>( 1 );
                EXPECT_EQ( api.XUserGetTokenAndSignatureResult( &block, size - 1, bytes.data(), &result, &used ),
                           HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER ) );
                EXPECT_EQ( result, nullptr );
                EXPECT_EQ( api.XUserGetTokenAndSignatureResult( &block, size, bytes.data(), nullptr, &used ),
                           E_POINTER );
                ASSERT_EQ( api.XUserGetTokenAndSignatureResult( &block, size, bytes.data(), &result, &used ), S_OK );
                ASSERT_NE( result, nullptr );
                EXPECT_EQ( used, size );
                EXPECT_EQ( result->signatureSize, signedRequest ? 105u : 1u );
                ASSERT_NE( result->signature, nullptr );
                EXPECT_EQ( result->signature[result->signatureSize - 1], 0 );
                EXPECT_EQ( strlen( result->signature ), signedRequest ? 104u : 0u );
                ASSERT_NE( result->token, nullptr );
                EXPECT_EQ( result->token[result->tokenSize - 1], 0 );
                EXPECT_GE( reinterpret_cast<const BYTE *>( result->signature ), bytes.data() );
                EXPECT_LE( reinterpret_cast<const BYTE *>( result->signature + result->signatureSize ),
                           bytes.data() + size );
            }
            for ( SIZE_T i = size; i < bytes.size(); ++i )
                EXPECT_EQ( bytes[i], 0x7f );
            while ( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) )
            {
            }
            threads->XTaskQueueCloseHandle( queue );
            threads->Release();
            // Publication can precede the retained worker returning. Require
            // its original final reference balance after a bounded drain.
            const auto deadline = GetTickCount64() + 5000;
            while ( InterlockedCompareExchange( &user->ref, 0, 0 ) != 1 && GetTickCount64() < deadline )
                Sleep( 1 );
            EXPECT_EQ( InterlockedCompareExchange( &user->ref, 0, 0 ), 1 );
            EXPECT_EQ( transport.unexpected, 0u );
        }
}

static void WINAPI CountTokenCompletion( XAsyncBlock *async )
{
    InterlockedIncrement( static_cast<LONG *>( async->context ) );
}

TEST( NexusAuthentication, TokenAndPictureWorkersPreserveManualDispatchAndCancelledOwnership )
{
    Apartment apartment;
    for ( unsigned mode = 0; mode < 6; ++mode )
    {
        SyntheticTransport transport;
        XUserImpl api( transport );
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1;
        user->initResult = S_OK;
        transport.blockAuthorization = true;
        transport.refuseAuthorization = true;
        IXThreadingImpl *threads = nullptr;
        ASSERT_EQ(
            QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ),
            S_OK );
        XTaskQueueHandle queue = nullptr;
        ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ),
                   S_OK );
        LONG completions = 0;
        XAsyncBlock block{};
        block.queue = queue;
        block.context = &completions;
        block.callback = CountTokenCompletion;
        auto result = mode >= 4 ? api.XUserGetGamerPictureAsync( user.get(), XUserGamerPictureSize::Medium, &block )
                      : mode & 1
                          ? api.XUserGetTokenAndSignatureUtf16Async( user.get(), XUserGetTokenAndSignatureOptions::None,
                                                                     L"GET", L"https://service.example.invalid/api", 0,
                                                                     nullptr, 0, nullptr, &block )
                          : api.XUserGetTokenAndSignatureAsync( user.get(), XUserGetTokenAndSignatureOptions::None,
                                                                "GET", "https://service.example.invalid/api", 0,
                                                                nullptr, 0, nullptr, &block );
        ASSERT_EQ( result, S_OK );
        auto start = GetTickCount64();
        EXPECT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 0 ) );
        EXPECT_LT( GetTickCount64() - start, 200u );
        EXPECT_EQ( WaitForSingleObject( transport.authorizationEntered, 2000 ), WAIT_OBJECT_0 );
        EXPECT_NE( transport.authorizationThread, GetCurrentThreadId() );
        EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), E_PENDING );
        const bool cancel = mode == 2 || mode == 3 || mode == 5;
        if ( cancel )
        {
            threads->XAsyncCancel( &block );
            // Match the original forced-terminal cleanup contract. Do not
            // claim that ordinary cancellation aborts a network transport.
            threads->XAsyncComplete( &block, E_ABORT, 0 );
            while ( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) )
            {
            }
            EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), E_ABORT );
            EXPECT_EQ( InterlockedCompareExchange( &user->ref, 0, 0 ), 2 );
        }
        SetEvent( transport.authorizationContinue );
        start = GetTickCount64();
        while ( ( InterlockedCompareExchange( &user->ref, 0, 0 ) != 1 ||
                  !InterlockedCompareExchange( &completions, 0, 0 ) ) &&
                GetTickCount64() - start < 5000 )
        {
            threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 );
            Sleep( 1 );
        }
        EXPECT_EQ( completions, 1 );
        EXPECT_EQ( InterlockedCompareExchange( &user->ref, 0, 0 ), 1 );
        EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), cancel ? E_ABORT : E_FAIL );
        threads->XTaskQueueCloseHandle( queue );
        threads->Release();
        EXPECT_EQ( transport.unexpected, 0u );
    }
}

TEST( NexusAuthentication, SignInRetryKeepsFiveAttemptBoundAndNumericDiagnostics )
{
    for ( bool diagnostics : { false, true } )
        for ( unsigned failures : { 2u, 10u } )
        {
            SyntheticTransport transport;
            transport.defaultFailures = failures;
            XUserImpl api( transport );
            IXThreadingImpl *threads = nullptr;
            ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ),
                                     reinterpret_cast<void **>( &threads ) ),
                       S_OK );
            XTaskQueueHandle queue = nullptr;
            ASSERT_EQ(
                threads->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ),
                S_OK );
            char directory[MAX_PATH], log[MAX_PATH];
            ASSERT_TRUE( GetTempPathA( sizeof( directory ), directory ) );
            ASSERT_TRUE( GetTempFileNameA( directory, "nau", 0, log ) );
            ASSERT_TRUE( SetEnvironmentVariableA( "XUSER_AUTH_METADATA_LOG", diagnostics ? log : nullptr ) );
            XAsyncBlock block{};
            block.queue = queue;
            ASSERT_EQ( api.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &block ), S_OK );
            ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 0 ) );
            const auto expected = failures == 2 ? S_OK : E_ACCESSDENIED;
            EXPECT_EQ( threads->XAsyncGetStatus( &block, TRUE ), expected );
            XUser *user = nullptr;
            EXPECT_EQ( api.XUserAddResult( &block, &user ), expected );
            if ( user )
            {
                EXPECT_EQ( user->xuid, 1234567890123456ull );
                user->Release();
            }
            EXPECT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
            EXPECT_EQ( transport.retryMilliseconds, failures == 2 ? 6000u : 12000u );
            EXPECT_EQ( transport.retryCalls, failures == 2 ? 60u : 120u );
            // A canceled child may finish a silent refresh on an otherwise
            // failed attempt; never more than one ticket request per attempt.
            EXPECT_LE( transport.backendCalls, failures == 2 ? 3u : 5u );
            if ( failures == 2 ) EXPECT_GE( transport.backendCalls, 1u );
            EXPECT_EQ( transport.unexpected, 0u );
            auto file = CreateFileA( log, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr );
            ASSERT_NE( file, INVALID_HANDLE_VALUE );
            char bytes[32769]{};
            DWORD count = 0;
            EXPECT_TRUE( ReadFile( file, bytes, sizeof( bytes ) - 1, &count, nullptr ) );
            CloseHandle( file );
            if ( diagnostics )
            {
                EXPECT_NE( strstr( bytes, "phase=init-worker-begin" ), nullptr );
                EXPECT_NE( strstr( bytes, "phase=init-attempt-end" ), nullptr );
                EXPECT_NE( strstr( bytes, "phase=init-retry" ), nullptr );
                EXPECT_NE( strstr( bytes, "phase=init-complete" ), nullptr );
                EXPECT_EQ( strstr( bytes, "synthetic" ), nullptr );
                EXPECT_EQ( strstr( bytes, "https:" ), nullptr );
                EXPECT_LE( count, 32768u );
            }
            else
                EXPECT_EQ( count, 0u );
            SetEnvironmentVariableA( "XUSER_AUTH_METADATA_LOG", nullptr );
            DeleteFileA( log );
            threads->XTaskQueueCloseHandle( queue );
            threads->Release();
        }
}

namespace
{
// A private LOCALAPPDATA and account key, and the backend's decision for this launch.
class OfflineLaunch
{
public:
    explicit OfflineLaunch( const WCHAR *mode, const WCHAR *account = L"0123456789abcdef" )
    {
        WCHAR base[MAX_PATH], name[MAX_PATH];
        GetTempPathW( MAX_PATH, base );
        GetTempFileNameW( base, L"oid", 0, name );
        DeleteFileW( name );
        CreateDirectoryW( name, nullptr );
        root = name;
        SetEnvironmentVariableW( L"LOCALAPPDATA", root.c_str() );
        Account( account );
        Mode( mode );
    }
    ~OfflineLaunch()
    {
        for ( auto account : { L"0123456789abcdef", L"fedcba9876543210" } )
            nexus::user::OfflineIdentityStore( root + L"\\Xodus Nexus\\offline-identity\\" + account ).Remove();
        RemoveDirectoryW( ( root + L"\\Xodus Nexus\\offline-identity" ).c_str() );
        RemoveDirectoryW( ( root + L"\\Xodus Nexus" ).c_str() );
        RemoveDirectoryW( root.c_str() );
        for ( auto name : { L"LOCALAPPDATA", L"XODUS_ACCOUNT_HASH", L"XODUS_OFFLINE_IDENTITY", L"XODUS_FORCE_OFFLINE" } )
            SetEnvironmentVariableW( name, nullptr );
        nexus::user::offlineIdentityInUse = false;
    }
    void Mode( const WCHAR *mode )
    {
        SetEnvironmentVariableW( L"XODUS_OFFLINE_IDENTITY", mode );
    }
    void Account( const WCHAR *account )
    {
        SetEnvironmentVariableW( L"XODUS_ACCOUNT_HASH", account );
    }
    bool Cached( const WCHAR *account = L"0123456789abcdef" ) const
    {
        auto file = root + L"\\Xodus Nexus\\offline-identity\\" + account + L"\\identity.txt";
        return GetFileAttributesW( file.c_str() ) != INVALID_FILE_ATTRIBUTES;
    }
    std::wstring root;
};
const HRESULT Unreachable = HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT );
}

TEST( NexusOfflineIdentity, KeptOnlyWhenTheBackendReportsAFreshOfflineLease )
{
    Apartment apartment;
    SyntheticTransport transport;
    OfflineLaunch launch( L"store" );
    {
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        EXPECT_TRUE( launch.Cached() );
    }
    // Offline play turned off, or the designation moved to another device: the
    // next online launch carries no offline lease and the identity goes.
    launch.Mode( nullptr );
    {
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        EXPECT_FALSE( launch.Cached() );
    }
    EXPECT_EQ( transport.unexpected, 0u );
}

TEST( NexusOfflineIdentity, SignsInOnlyOnALaunchRunningOnAValidatedOfflineLicense )
{
    Apartment apartment;
    SyntheticTransport transport;
    OfflineLaunch launch( L"store" );
    {
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    }
    ASSERT_TRUE( launch.Cached() );
    transport.unreachable = true;

    // Without the backend's verdict the cache is never read.
    for ( auto mode : { static_cast<const WCHAR *>( nullptr ), L"store", L"1" } )
    {
        launch.Mode( mode );
        auto user = CreateUser( transport );
        EXPECT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), Unreachable );
        EXPECT_EQ( user->SignInOffline( Unreachable ), Unreachable );
        EXPECT_EQ( user->xuid, 0u );
        EXPECT_FALSE( user->offline );
    }
    EXPECT_TRUE( launch.Cached() );

    launch.Mode( L"use" );
    auto user = CreateUser( transport );
    // Refusals and other failures are never replaced by the cache.
    EXPECT_EQ( user->SignInOffline( E_ACCESSDENIED ), E_ACCESSDENIED );
    EXPECT_EQ( user->xuid, 0u );
    ASSERT_EQ( user->SignInOffline( Unreachable ), S_OK );
    EXPECT_TRUE( user->offline );
    // A prepared but unpublished user (including a cancelled sign-in) must
    // not change connectivity for the current signed-in user.
    EXPECT_FALSE( nexus::user::offlineIdentityInUse );
    EXPECT_EQ( user->xuid, 1234567890123456ull );
    EXPECT_STREQ( user->gamertag, "Synthetic" );
    EXPECT_EQ( user->age_group, XUserAgeGroup::Adult );
    EXPECT_EQ( user->userToken, nullptr );
    // No tokens exist: token requests report Microsoft as unreachable.
    user->initDone = 1;
    user->initResult = S_OK;
    WCHAR *auth = nullptr;
    EXPECT_EQ( user->GetAuthorization( L"https://service.example.invalid/", &auth ), Unreachable );
    EXPECT_EQ( auth, nullptr );
    EXPECT_TRUE( transport.signedBodies.empty() );
    EXPECT_EQ( transport.unexpected, 0u );
}

TEST( NexusOfflineIdentity, AnotherAccountNeverReceivesTheCachedIdentity )
{
    Apartment apartment;
    SyntheticTransport transport;
    OfflineLaunch launch( L"store" );
    {
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    }
    transport.unreachable = true;
    launch.Mode( L"use" );
    for ( auto account : { L"fedcba9876543210", L"", L"not-a-key" } )
    {
        launch.Account( account );
        auto user = CreateUser( transport );
        EXPECT_EQ( user->SignInOffline( Unreachable ), Unreachable ) << account;
        EXPECT_EQ( user->xuid, 0u );
    }
}

TEST( NexusOfflineIdentity, ConnectivityFollowsOnlyThePublishedUserAndReturnsOnline )
{
    Apartment apartment;
    SyntheticTransport transport;
    OfflineLaunch launch( L"store" );
    {
        auto seed = CreateUser( transport );
        ASSERT_EQ( seed->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    }
    ASSERT_TRUE( launch.Cached() );
    XUserImpl users( transport );
    IXThreadingImpl *threading = nullptr;
    ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ),
                            reinterpret_cast<void **>( &threading ) ), S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ( threading->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool,
                                          XTaskQueueDispatchMode::Manual, &queue ), S_OK );
    for ( bool offline : { true, false } )
    {
        launch.Mode( offline ? L"use" : L"store" );
        SetEnvironmentVariableW( L"XODUS_FORCE_OFFLINE", offline ? L"1" : nullptr );
        XAsyncBlock async{};
        async.queue = queue;
        ASSERT_EQ( users.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &async ), S_OK );
        EXPECT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );
        XUserHandle user = nullptr;
        ASSERT_EQ( users.XUserAddResult( &async, &user ), S_OK );
        ASSERT_NE( user, nullptr );
        EXPECT_EQ( user->offline, offline );
        EXPECT_EQ( nexus::user::offlineIdentityInUse.load(), offline );
        users.XUserCloseHandle( user );
        EXPECT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
    }
    threading->XTaskQueueCloseHandle( queue );
    threading->Release();
}

TEST( NexusOfflineIdentity, AnOfflineLaunchNeverContactsMicrosoft )
{
    Apartment apartment;
    SyntheticTransport transport;
    OfflineLaunch launch( L"use" );
    SetEnvironmentVariableW( L"XODUS_FORCE_OFFLINE", L"1" );
    auto user = CreateUser( transport );
    EXPECT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), Unreachable );
    EXPECT_EQ( transport.httpCalls, 0u );
    EXPECT_EQ( transport.backendCalls, 0u );
    // Nothing was ever cached for this account, so the sign-in fails closed.
    EXPECT_EQ( user->SignInOffline( Unreachable ), Unreachable );
}

TEST( NexusOfflineIdentity, AStaleIdentityIsNotUsed )
{
    Apartment apartment;
    SyntheticTransport transport;
    OfflineLaunch launch( L"use" );
    auto store = nexus::user::OfflineIdentityStore::ForAccount();
    ASSERT_TRUE( store );
    nexus::user::OfflineIdentity identity{ 1234567890123456ull, static_cast<unsigned>( XUserAgeGroup::Adult ),
                                           nexus::user::FileTimeNow() - nexus::user::OfflineIdentityMaxAge - 1,
                                           "Synthetic", "Synthetic", "", "Synthetic" };
    ASSERT_TRUE( store->Save( identity, SyntheticTransport::Endpoints(), SyntheticTransport::Endpoints() ) );
    auto user = CreateUser( transport );
    EXPECT_EQ( user->SignInOffline( Unreachable ), Unreachable );
    EXPECT_EQ( user->xuid, 0u );
}

TEST( NexusAuthentication, EndpointPathsAcceptRelativeAndAbsoluteServiceMetadata )
{
    Apartment apartment;
    for ( const auto path : { "login", "/login", "login/platform", "/login/platform" } )
    {
        SyntheticTransport transport;
        transport.currentEndpoints = std::string( R"({"EndPoints":[{"Protocol":"https","Host":"*.service.example.invalid","HostType":"wildcard","Path":")" ) + path +
            R"(","RelyingParty":"rp://synthetic-service/","TokenType":"JWT"}]})";
        auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1; user->initResult = S_OK;
        endpoint info{};
        ASSERT_EQ( user->GetEndpointInfo( "https://auth.service.example.invalid/login/platform/xbox", &info ), S_OK ) << path;
        EXPECT_STREQ( WindowsGetStringRawBuffer( info.relyingParty, nullptr ), L"rp://synthetic-service/" );
        EXPECT_STREQ( WindowsGetStringRawBuffer( info.tokenType, nullptr ), L"JWT" );
        EXPECT_EQ( info.policy, nullptr );
        EXPECT_TRUE( FAILED( user->GetEndpointInfo( "https://auth.service.example.invalid/other/login/platform", &info ) ) );
        EXPECT_TRUE( FAILED( user->GetEndpointInfo( "http://auth.service.example.invalid/login/platform", &info ) ) );
        EXPECT_TRUE( FAILED( user->GetEndpointInfo( "https://auth.foreign.invalid/login/platform", &info ) ) );
    }
}


namespace
{
std::string FutureAuthorizationExpiry()
{
    UINT64 raw = nexus::user::AuthorizationClock{}().wall + 3600ull * 10000000;
    FILETIME file{ DWORD( raw ), DWORD( raw >> 32 ) };
    SYSTEMTIME time{};
    FileTimeToSystemTime( &file, &time );
    char text[32];
    snprintf( text, sizeof( text ), "%04u-%02u-%02uT%02u:%02u:%02u.0000000Z", time.wYear, time.wMonth,
              time.wDay, time.wHour, time.wMinute, time.wSecond );
    return text;
}
}
TEST( NexusAuthorizationCache, ReusesOnlyTheSameUserAndAudienceAndResetsWithCredentials )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.notAfter = FutureAuthorizationExpiry();
    auto first = CreateUser( transport ), second = CreateUser( transport );
    for ( auto user : { first.get(), second.get() } )
    {
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1; user->initResult = S_OK;
    }
    auto request = [&]( XUser *user, const WCHAR *audience, bool force = false ) {
        WCHAR *auth = nullptr;
        auto hr = user->GetAuthorization( audience, &auth, force );
        if ( SUCCEEDED( hr ) ) EXPECT_STREQ( auth, L"XBL3.0 x=synthetic-user-hash;synthetic-xsts" );
        free( auth ); return hr;
    };
    for ( unsigned i = 0; i < 20; ++i ) EXPECT_EQ( request( first.get(), L"https://one.invalid/" ), S_OK );
    EXPECT_EQ( transport.rawCalls.load(), 1u );
    EXPECT_EQ( request( first.get(), L"https://two.invalid/" ), S_OK );
    EXPECT_EQ( request( second.get(), L"https://one.invalid/" ), S_OK );
    EXPECT_EQ( transport.rawCalls.load(), 3u );
    EXPECT_EQ( request( first.get(), L"https://one.invalid/", true ), S_OK );
    EXPECT_EQ( transport.rawCalls.load(), 4u );
    transport.xstsStatus = 401;
    EXPECT_EQ( request( first.get(), L"https://one.invalid/", true ), E_FAIL );
    EXPECT_EQ( request( first.get(), L"https://one.invalid/" ), E_FAIL );
    transport.xstsStatus = 200;
    ASSERT_EQ( first->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    EXPECT_EQ( request( first.get(), L"https://one.invalid/" ), S_OK );
    EXPECT_EQ( transport.rawCalls.load(), 7u );
    first->cancelled = true;
    EXPECT_EQ( request( first.get(), L"https://one.invalid/" ), E_ABORT );
    EXPECT_EQ( transport.rawCalls.load(), 7u );
}
TEST( NexusAuthorizationCache, ConcurrentRequestsShareOneRealTransportExchange )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.notAfter = FutureAuthorizationExpiry();
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1; user->initResult = S_OK;
    transport.blockAuthorization = true;
    std::vector<std::future<HRESULT>> work;
    for ( unsigned i = 0; i < 20; ++i ) work.push_back( std::async( std::launch::async, [&] {
        WCHAR *auth = nullptr;
        auto hr = user->GetAuthorization( L"https://one.invalid/", &auth );
        if ( SUCCEEDED( hr ) && ( !auth || wcscmp( auth, L"XBL3.0 x=synthetic-user-hash;synthetic-xsts" ) ) ) hr = E_FAIL;
        free( auth ); return hr;
    } ) );
    EXPECT_EQ( WaitForSingleObject( transport.authorizationEntered, 2000 ), WAIT_OBJECT_0 );
    SetEvent( transport.authorizationContinue );
    for ( auto &item : work ) EXPECT_EQ( item.get(), S_OK );
    EXPECT_EQ( transport.rawCalls.load(), 1u );
}
TEST( NexusAuthorizationCache, MissingInvalidOrExpiredServerLifetimeDoesNotBecomePersistent )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    user->initDone = 1; user->initResult = S_OK;
    for ( auto value : { "", "invalid", "2000-01-01T00:00:00Z", "2099-02-30T00:00:00Z", "2099-01-01T00:00:00+00:00" } )
    {
        transport.notAfter = value;
        auto count = transport.rawCalls.load();
        for ( int i = 0; i < 2; ++i )
        {
            WCHAR *auth = nullptr;
            EXPECT_EQ( user->GetAuthorization( L"https://one.invalid/", &auth ), S_OK );
            free( auth );
        }
        EXPECT_EQ( transport.rawCalls.load(), count + 2 );
    }
}
TEST( NexusAuthorizationCache, ServerExpirySkewClockRollbackAndMonotonicCapAreEnforced )
{
    using namespace nexus::user;
    EXPECT_EQ( AuthorizationExpiry( L"2024-02-29T12:34:56.1234567Z" ), AuthorizationExpiry( L"2024-02-29T12:34:56Z" ) );
    for ( auto bad : { L"2023-02-29T12:34:56Z", L"2024-01-01T24:00:00Z", L"2024-01-01T00:00:00.Z", L"2024-01-01T00:00:00.0xZ", L"2024-01-01T00:00:00Zjunk" } )
        EXPECT_EQ( AuthorizationExpiry( bad ), 0u );
    AuthorizationCache cache;
    AuthorizationClock::Time now{ AuthorizationExpiry( L"2024-01-01T00:00:00Z" ), 10000 };
    UINT64 expiry = now.wall + 120ull * 10000000;
    std::atomic<bool> cancelled{false};
    unsigned calls = 0;
    std::string token;
    auto fetch = [&]( std::string &out, UINT64 &end ) { ++calls; out = "token"; end = expiry; return S_OK; };
    auto get = [&] { return cache.Get( "audience", false, cancelled, fetch, token, [&] { return now; } ); };
    EXPECT_EQ( get(), S_OK ); EXPECT_EQ( get(), S_OK ); EXPECT_EQ( calls, 1u );
    now.wall += 60ull * 10000000;
    EXPECT_EQ( get(), S_OK ); EXPECT_EQ( calls, 2u );
    expiry = now.wall + 3600ull * 10000000;
    EXPECT_EQ( get(), S_OK ); EXPECT_EQ( calls, 3u );
    --now.wall;
    EXPECT_EQ( get(), S_OK ); EXPECT_EQ( calls, 4u );
    now.tick += 600000;
    EXPECT_EQ( get(), S_OK ); EXPECT_EQ( calls, 5u );
    --now.tick;
    EXPECT_EQ( get(), S_OK ); EXPECT_EQ( calls, 6u );
}
TEST( NexusAuthorizationCache, RefreshDoesNotAcceptOlderInflightResponseOrBlockOtherAudiences )
{
    nexus::user::AuthorizationCache cache;
    std::atomic<bool> cancelled{false};
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    auto old = std::async( std::launch::async, [&] {
        std::string value;
        return cache.Get( "one", false, cancelled, [&]( std::string &out, UINT64 &expires ) {
            entered.set_value(); released.wait(); out = "old";
            expires = nexus::user::AuthorizationClock{}().wall + 3600ull * 10000000; return S_OK;
        }, value );
    } );
    entered.get_future().wait();
    std::string value;
    auto fresh = []( std::string &out, UINT64 &expires ) { out = "new"; expires = nexus::user::AuthorizationClock{}().wall + 3600ull * 10000000; return S_OK; };
    // Independent calls complete while the first network request is blocked.
    EXPECT_EQ( cache.Get( "two", false, cancelled, fresh, value ), S_OK );
    EXPECT_EQ( cache.Get( "one", true, cancelled, fresh, value ), S_OK );
    EXPECT_EQ( value, "new" );
    release.set_value();
    EXPECT_EQ( old.get(), E_ABORT );
    EXPECT_EQ( cache.Get( "one", false, cancelled, []( std::string &, UINT64 & ) { return E_FAIL; }, value ), S_OK );
    EXPECT_EQ( value, "new" );
}
TEST( NexusAuthorizationCache, BoundedEntriesEvictAndClearInvalidatesInflightWork )
{
    nexus::user::AuthorizationCache cache;
    std::atomic<bool> cancelled{false};
    std::string token;
    unsigned calls = 0;
    auto fetch = [&]( std::string &out, UINT64 &expires ) { ++calls; out = "token"; expires = nexus::user::AuthorizationClock{}().wall + 3600ull * 10000000; return S_OK; };
    for ( unsigned i = 0; i < 40; ++i ) EXPECT_EQ( cache.Get( std::to_string( i ).c_str(), false, cancelled, fetch, token ), S_OK );
    EXPECT_EQ( cache.Get( "39", false, cancelled, fetch, token ), S_OK ); EXPECT_EQ( calls, 40u );
    EXPECT_EQ( cache.Get( "0", false, cancelled, fetch, token ), S_OK ); EXPECT_EQ( calls, 41u );
    cache.Clear();
    EXPECT_EQ( cache.Get( "0", false, cancelled, fetch, token ), S_OK ); EXPECT_EQ( calls, 42u );
    EXPECT_EQ( cache.Get( "pending", false, cancelled, [&]( std::string &out, UINT64 &expires ) {
        cache.Clear(); return fetch( out, expires );
    }, token ), E_ABORT );
    EXPECT_TRUE( token.empty() );
    EXPECT_EQ( cache.Get( "exception", false, cancelled, []( std::string &, UINT64 & ) -> HRESULT { throw std::bad_alloc(); }, token ), E_OUTOFMEMORY );
    EXPECT_EQ( cache.Get( "exception", false, cancelled, fetch, token ), S_OK );
}

TEST( NexusAuthorizationCache, PublicForceRefreshWorksInBothEncodingsAndSignsEachRequest )
{
    Apartment apartment;
    for ( bool wide : { false, true } )
    {
        SyntheticTransport transport;
        transport.notAfter = FutureAuthorizationExpiry();
        auto user = CreateUser( transport );
        XUserImpl api( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1; user->initResult = S_OK;
        IXThreadingImpl *threads = nullptr;
        ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
        XTaskQueueHandle queue = nullptr;
        ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
        std::string previous;
        for ( unsigned i = 0; i < 4; ++i )
        {
            XAsyncBlock block{}; block.queue = queue;
            const auto options = i == 2 ? XUserGetTokenAndSignatureOptions::ForceRefresh : XUserGetTokenAndSignatureOptions::None;
            const char body = 'a' + i;
            ASSERT_EQ( wide ? api.XUserGetTokenAndSignatureUtf16Async( user.get(), options, L"POST", L"https://service.example.invalid/api", 0, nullptr, 1, &body, &block )
                            : api.XUserGetTokenAndSignatureAsync( user.get(), options, "POST", "https://service.example.invalid/api", 0, nullptr, 1, &body, &block ), S_OK );
            ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 0 ) );
            ASSERT_EQ( threads->XAsyncGetStatus( &block, TRUE ), S_OK );
            SIZE_T size = 0;
            ASSERT_EQ( threads->XAsyncGetResultSize( &block, &size ), S_OK );
            std::vector<BYTE> bytes( size );
            std::string signature;
            if ( wide )
            {
                XUserGetTokenAndSignatureUtf16Data *result = nullptr;
                ASSERT_EQ( api.XUserGetTokenAndSignatureUtf16Result( &block, size, bytes.data(), &result, nullptr ), S_OK );
                signature.assign( result->signature, result->signature + wcslen( result->signature ) );
            }
            else
            {
                XUserGetTokenAndSignatureData *result = nullptr;
                ASSERT_EQ( api.XUserGetTokenAndSignatureResult( &block, size, bytes.data(), &result, nullptr ), S_OK );
                signature = result->signature;
            }
            EXPECT_EQ( signature.size(), 104u );
            EXPECT_NE( previous, signature ); previous = signature;
            EXPECT_EQ( transport.rawCalls.load(), i < 2 ? 1u : 2u );
            while ( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) ) {}
            EXPECT_EQ( WaitForUserSignInWorkers( 2000 ), S_OK );
        }
        threads->XTaskQueueCloseHandle( queue ); threads->Release();
    }
}
TEST( NexusAuthorizationCache, WaitingCallCancelsWithoutCancellingAnotherCaller )
{
    nexus::user::AuthorizationCache cache;
    std::atomic<bool> ownerCancelled{false}, waiterCancelled{false};
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    auto owner = std::async( std::launch::async, [&] {
        std::string value;
        return cache.Get( "one", false, ownerCancelled, [&]( std::string &out, UINT64 &expires ) {
            entered.set_value(); released.wait(); out = "token";
            expires = nexus::user::AuthorizationClock{}().wall + 3600ull * 10000000; return S_OK;
        }, value );
    } );
    entered.get_future().wait();
    auto waiter = std::async( std::launch::async, [&] {
        std::string value;
        return cache.Get( "one", false, waiterCancelled, []( std::string &, UINT64 & ) { return E_FAIL; }, value );
    } );
    EXPECT_EQ( waiter.wait_for( std::chrono::milliseconds( 50 ) ), std::future_status::timeout );
    waiterCancelled = true;
    EXPECT_EQ( waiter.wait_for( std::chrono::seconds( 1 ) ), std::future_status::ready );
    release.set_value();
    EXPECT_EQ( waiter.get(), E_ABORT );
    EXPECT_EQ( owner.get(), S_OK );
}
TEST( NexusAuthorizationCache, DelayedWaiterDoesNotReceiveAnExpiredToken )
{
    nexus::user::AuthorizationCache cache;
    std::atomic<bool> cancelled{false};
    const auto now = nexus::user::AuthorizationClock{}();
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    auto owner = std::async( std::launch::async, [&] {
        std::string token;
        return cache.Get( "one", false, cancelled, [&]( std::string &out, UINT64 &expires ) {
            entered.set_value(); released.wait(); out = "token"; expires = now.wall + 120ull * 10000000; return S_OK;
        }, token, [&] { return now; } );
    } );
    entered.get_future().wait();
    auto waiter = std::async( std::launch::async, [&] {
        std::string token;
        auto delayed = now; delayed.wall += 120ull * 10000000;
        auto hr = cache.Get( "one", false, cancelled, []( std::string &, UINT64 & ) { return E_FAIL; }, token, [&] { return delayed; } );
        EXPECT_TRUE( token.empty() );
        return hr;
    } );
    EXPECT_EQ( waiter.wait_for( std::chrono::milliseconds( 50 ) ), std::future_status::timeout );
    release.set_value();
    EXPECT_EQ( owner.get(), S_OK );
    EXPECT_EQ( waiter.get(), HRESULT_FROM_WIN32( ERROR_RETRY ) );
}


TEST( NexusAuthCriticalPath, SuccessfulColdHandshakeAndWarmAuthorizationRemainSeparate )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.phaseDelayMs = 20;
    transport.notAfter = FutureAuthorizationExpiry();
    XUserImpl api( transport );
    IXThreadingImpl *threads = nullptr;
    ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
    XAsyncBlock block{}; block.queue = queue;
    unsigned completions = 0; block.context = &completions;
    block.callback = []( XAsyncBlock *b ) WINAPI { ++*static_cast<unsigned *>( b->context ); };
    const auto started = GetTickCount64();
    ASSERT_EQ( api.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &block ), S_OK );
    ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    const auto coldMs = GetTickCount64() - started;
    XUserHandle user = nullptr;
    ASSERT_EQ( api.XUserAddResult( &block, &user ), S_OK );
    ASSERT_NE( user, nullptr );
    ASSERT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
    EXPECT_EQ( completions, 1u ); EXPECT_EQ( transport.httpCalls, 4u ); EXPECT_EQ( transport.backendCalls, 1u );
    EXPECT_EQ( transport.retryMilliseconds, 0u ); EXPECT_EQ( transport.rawCalls, 0u );
    const auto warmStart = GetTickCount64();
    for ( unsigned i = 0; i < 20; ++i )
    {
        WCHAR *auth = nullptr; ASSERT_EQ( user->GetAuthorization( L"https://service.example.invalid/", &auth ), S_OK );
        ASSERT_NE( auth, nullptr ); free( auth );
    }
    EXPECT_EQ( transport.rawCalls, 1u );
    printf( "AUTH_MEASURE cold_ms=%llu http=%u backend=%u warm20_ms=%llu xsts=%u completions=%u\n",
            coldMs, transport.httpCalls, transport.backendCalls, GetTickCount64() - warmStart,
            transport.rawCalls.load(), completions );
    user->Release(); threads->XTaskQueueCloseHandle( queue ); threads->Release();
}

TEST( NexusAuthCriticalPath, TerminalLocalErrorsDoNotRepeatTheHandshakeOrRetryWait )
{
    Apartment apartment;
    for ( HRESULT failure : { E_ABORT, E_INVALIDARG, E_OUTOFMEMORY, E_GAME_MISSING_GAME_CONFIG } )
    {
        SyntheticTransport transport;
        transport.phaseDelayMs = 10; transport.retrySliceDelayMs = 2;
        transport.measuredSisuFailure = failure;
        XUserImpl api( transport );
        IXThreadingImpl *threads = nullptr;
        ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
        XTaskQueueHandle queue = nullptr;
        ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
        XAsyncBlock block{}; block.queue = queue;
        unsigned completions = 0; block.context = &completions;
        block.callback = []( XAsyncBlock *b ) WINAPI { ++*static_cast<unsigned *>( b->context ); };
        const auto started = GetTickCount64();
        ASSERT_EQ( api.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &block ), S_OK );
        ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
        EXPECT_EQ( threads->XAsyncGetStatus( &block, TRUE ), failure );
        XUserHandle user = nullptr; EXPECT_EQ( api.XUserAddResult( &block, &user ), failure ); EXPECT_EQ( user, nullptr );
        ASSERT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
        printf( "AUTH_MEASURE terminal_hr=%08lx elapsed_ms=%llu http=%u backend=%u planned_retry_ms=%u retry_slices=%u completions=%u\n",
                static_cast<unsigned long>( failure ), GetTickCount64() - started, transport.httpCalls,
                transport.backendCalls, transport.retryMilliseconds, transport.retryCalls, completions );
        EXPECT_EQ( transport.httpCalls, 3u ); EXPECT_EQ( transport.backendCalls, 1u );
        EXPECT_EQ( transport.retryMilliseconds, 0u ); EXPECT_EQ( completions, 1u ); EXPECT_EQ( transport.unexpected, 0u );
        threads->XTaskQueueCloseHandle( queue ); threads->Release();
    }
}


TEST( NexusSilentAuthOverlap, SilentStartsIndependentPhasesButPublishesOnlyAfterBoth )
{
    Apartment apartment; SyntheticTransport transport;
    transport.blockedHttpStage = 1; transport.blockBackend = true;
    auto user = CreateUser( transport );
    auto work = std::async( std::launch::async, [&] { Apartment com; return user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ); } );
    EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( work.wait_for( std::chrono::milliseconds( 20 ) ), std::future_status::timeout );
    SetEvent( transport.httpContinue );
    EXPECT_EQ( work.wait_for( std::chrono::milliseconds( 20 ) ), std::future_status::timeout );
    SetEvent( transport.backendContinue );
    ASSERT_EQ( work.wait_for( std::chrono::seconds( 5 ) ), std::future_status::ready );
    EXPECT_EQ( work.get(), S_OK ); EXPECT_EQ( transport.httpCalls, 4u ); EXPECT_EQ( transport.backendCalls, 1u );
    EXPECT_FALSE( transport.allowUiObserved ); EXPECT_EQ( user->ref, 1 );
}

TEST( NexusSilentAuthOverlap, AllowingUiKeepsOrderedDiscoveryBeforeTickets )
{
    Apartment apartment; SyntheticTransport transport;
    transport.blockedHttpStage = 1; transport.blockBackend = true;
    auto user = CreateUser( transport );
    auto work = std::async( std::launch::async, [&] { Apartment com; return user->InitializeNetwork( XUserAddOptions::AddDefaultUserAllowingUI ); } );
    EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 50 ), WAIT_TIMEOUT );
    SetEvent( transport.httpContinue );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 1000 ), WAIT_OBJECT_0 );
    SetEvent( transport.backendContinue );
    ASSERT_EQ( work.wait_for( std::chrono::seconds( 5 ) ), std::future_status::ready );
    EXPECT_EQ( work.get(), S_OK ); EXPECT_TRUE( transport.allowUiObserved ); EXPECT_EQ( user->ref, 1 );
}

TEST( NexusSilentAuthOverlap, DefaultFailureCancelsChildAndRetainsItsOwnError )
{
    Apartment apartment; SyntheticTransport transport;
    transport.blockedHttpStage = 1; transport.defaultFailures = 1;
    transport.blockBackend = true; transport.cooperativeBackend = true;
    auto user = CreateUser( transport );
    auto work = std::async( std::launch::async, [&] { Apartment com; return user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ); } );
    EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 1000 ), WAIT_OBJECT_0 );
    SetEvent( transport.httpContinue );
    const auto ready = work.wait_for( std::chrono::seconds( 2 ) );
    SetEvent( transport.backendContinue ); // Also drains a failed fixture safely.
    ASSERT_EQ( ready, std::future_status::ready ); EXPECT_EQ( work.get(), E_ACCESSDENIED );
    EXPECT_FALSE( user->cancelled ); EXPECT_EQ( user->xuid, 0u ); EXPECT_EQ( user->xbox_msa_id[0], 0 );
    EXPECT_EQ( transport.httpCalls, 1u ); EXPECT_EQ( user->ref, 1 );
}

TEST( NexusSilentAuthOverlap, ParentCancellationWhileWaitingTicketsDrainsChild )
{
    Apartment apartment; SyntheticTransport transport;
    transport.blockBackend = true; transport.cooperativeBackend = true;
    auto user = CreateUser( transport );
    auto work = std::async( std::launch::async, [&] { Apartment com; return user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ); } );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 1000 ), WAIT_OBJECT_0 );
    user->cancelled = true;
    const auto ready = work.wait_for( std::chrono::seconds( 2 ) ); SetEvent( transport.backendContinue );
    ASSERT_EQ( ready, std::future_status::ready ); EXPECT_EQ( work.get(), E_ABORT );
    EXPECT_EQ( transport.httpCalls, 1u ); EXPECT_EQ( user->xuid, 0u ); EXPECT_EQ( user->ref, 1 );
}

TEST( NexusSilentAuthOverlap, LateLegacyReplyIsJoinedAndNeverPublishedAfterDefaultFailure )
{
    Apartment apartment; SyntheticTransport transport;
    transport.blockedHttpStage = 1; transport.defaultFailures = 1; transport.blockBackend = true;
    auto user = CreateUser( transport );
    auto work = std::async( std::launch::async, [&] { Apartment com; return user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ); } );
    EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 1000 ), WAIT_OBJECT_0 );
    SetEvent( transport.httpContinue );
    EXPECT_EQ( work.wait_for( std::chrono::milliseconds( 50 ) ), std::future_status::timeout );
    EXPECT_EQ( user->xuid, 0u ); EXPECT_EQ( user->ref, 2 );
    SetEvent( transport.backendContinue );
    ASSERT_EQ( work.wait_for( std::chrono::seconds( 5 ) ), std::future_status::ready );
    EXPECT_EQ( work.get(), E_ACCESSDENIED ); EXPECT_FALSE( user->cancelled );
    EXPECT_EQ( user->xbox_msa_id[0], 0 ); EXPECT_EQ( user->store_msa_id[0], 0 );
    EXPECT_EQ( transport.httpCalls, 1u ); EXPECT_EQ( user->ref, 1 );
}

TEST( NexusSilentAuthOverlap, TicketFailureWaitsForDefaultValidationWithoutPublishingIdentity )
{
    Apartment apartment; SyntheticTransport transport;
    transport.blockedHttpStage = 1; transport.backendFailure = E_ABORT;
    auto user = CreateUser( transport );
    auto work = std::async( std::launch::async, [&] { Apartment com; return user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ); } );
    EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( work.wait_for( std::chrono::milliseconds( 50 ) ), std::future_status::timeout );
    SetEvent( transport.httpContinue );
    ASSERT_EQ( work.wait_for( std::chrono::seconds( 5 ) ), std::future_status::ready );
    EXPECT_EQ( work.get(), E_ABORT ); EXPECT_FALSE( user->cancelled );
    EXPECT_EQ( transport.httpCalls, 1u ); EXPECT_EQ( transport.backendCalls, 1u );
    EXPECT_EQ( user->xuid, 0u ); EXPECT_EQ( user->ref, 1 );
}


TEST( NexusSilentAuthOverlap, ThreadStartupFailurePreservesSequentialHandshakeAndReadiness )
{
    Apartment apartment; SyntheticTransport transport;
    transport.failSilentTicketThread = true; transport.blockedHttpStage = 1; transport.blockBackend = true;
    auto user = CreateUser( transport );
    auto work = std::async( std::launch::async, [&] { Apartment com; return user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ); } );
    EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 50 ), WAIT_TIMEOUT );
    SetEvent( transport.httpContinue );
    EXPECT_EQ( WaitForSingleObject( transport.backendEntered, 1000 ), WAIT_OBJECT_0 );
    SetEvent( transport.backendContinue );
    ASSERT_EQ( work.wait_for( std::chrono::seconds( 5 ) ), std::future_status::ready );
    EXPECT_EQ( work.get(), S_OK ); EXPECT_FALSE( transport.allowUiObserved );
    EXPECT_EQ( transport.httpCalls, 4u ); EXPECT_EQ( transport.backendCalls, 1u ); EXPECT_EQ( user->ref, 1 );
}

TEST( NexusSilentAuthOverlap, CurrentMetadataStillGatesCompletionThenGamertagNeedsNoRequest )
{
    Apartment apartment; SyntheticTransport transport; transport.blockedHttpStage = 4;
    XUserImpl api( transport ); IXThreadingImpl *threads = nullptr;
    ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
    XAsyncBlock block{}; block.queue = queue;
    unsigned completions = 0; block.context = &completions;
    block.callback = []( XAsyncBlock *b ) WINAPI { ++*static_cast<unsigned *>( b->context ); };
    ASSERT_EQ( api.XUserAddAsync( XUserAddOptions::AddDefaultUserSilently, &block ), S_OK );
    EXPECT_EQ( WaitForSingleObject( transport.httpEntered, 1000 ), WAIT_OBJECT_0 );
    EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), E_PENDING );
    EXPECT_FALSE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) );
    EXPECT_EQ( completions, 0u ); SetEvent( transport.httpContinue );
    ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    XUserHandle user = nullptr; ASSERT_EQ( api.XUserAddResult( &block, &user ), S_OK );
    ASSERT_EQ( WaitForUserSignInWorkers( 5000 ), S_OK );
    const auto http = transport.httpCalls, backend = transport.backendCalls, raw = transport.rawCalls.load();
    char gamertag[32]{}; SIZE_T used = 0; const auto started = GetTickCount64();
    EXPECT_EQ( api.XUserGetGamertag( user, XUserGamertagComponent::Classic, sizeof( gamertag ), gamertag, &used ), S_OK );
    printf( "AUTH_MEASURE after_completion_gamertag_ms=%llu extra_http=%u extra_backend=%u extra_xsts=%u\n",
            GetTickCount64() - started, transport.httpCalls - http, transport.backendCalls - backend, transport.rawCalls.load() - raw );
    EXPECT_STREQ( gamertag, "Synthetic" ); EXPECT_EQ( completions, 1u );
    EXPECT_EQ( transport.httpCalls, http ); EXPECT_EQ( transport.backendCalls, backend ); EXPECT_EQ( transport.rawCalls.load(), raw );
    user->Release(); threads->XTaskQueueCloseHandle( queue ); threads->Release();
}


TEST( NexusSilentAuthOverlap, CancellationBetweenAdmissionAndChildRunStartsNoBackendRequest )
{
    Apartment apartment; SyntheticTransport transport;
    auto user = CreateUser( transport ); transport.cancelOnTicketThreadStart = &user->cancelled;
    EXPECT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), E_ABORT );
    EXPECT_EQ( transport.backendCalls, 0u ); EXPECT_EQ( transport.httpCalls, 0u );
    EXPECT_EQ( user->xuid, 0u ); EXPECT_EQ( user->ref, 1 );
}

namespace
{
class PictureTransport final : public UserTransport
{
public:
    SyntheticTransport authentication;
    std::atomic<unsigned> profileCalls{0}, imageCalls{0};
    bool blockImage = false;
    HANDLE imageEntered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    HANDLE imageContinue = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    HANDLE profileEntered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    HANDLE profileContinue = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    PictureTransport()
    {
        authentication.notAfter = FutureAuthorizationExpiry();
        authentication.currentEndpoints = R"({"SignaturePolicies":[{"Version":1,"MaxBodyBytes":1024}],"EndPoints":[{"Protocol":"https","Host":"profile.xboxlive.com","RelyingParty":"http://xboxlive.com","TokenType":"JWT","SignaturePolicyIndex":0}]})";
    }
    ~PictureTransport() { CloseHandle( profileEntered ); CloseHandle( profileContinue ); CloseHandle( imageEntered ); CloseHandle( imageContinue ); }
    HRESULT Backend( UINT16 type, const char *body, UINT16 size, char **response, UINT16 *length ) override
    { return authentication.Backend( type, body, size, response, length ); }
    HRESULT HttpRaw( const WCHAR *method, const WCHAR *url, const WCHAR *headers, const void *body, DWORD size,
                     DWORD *status, BYTE **output, SIZE_T *length ) override
    { return authentication.HttpRaw( method, url, headers, body, size, status, output, length ); }
    HRESULT Http( const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers,
                  const WCHAR **accept, BYTE **output, SIZE_T *length ) override
    {
        if ( !wcscmp( url, L"https://profile.xboxlive.com/users/me/profile/settings?settings=PublicGamerpic" ) )
        {
            ++profileCalls;
            EXPECT_TRUE( headers && wcsstr( headers, L"Authorization: " ) && wcsstr( headers, L"Signature: " ) );
            SetEvent( profileEntered );
            if ( WaitForSingleObject( profileContinue, 5000 ) != WAIT_OBJECT_0 ) return E_ABORT;
            return SyntheticTransport::Reply( R"({"profileUsers":[{"settings":[{"value":"https://images.example.invalid/avatar"}]}]})", output, length );
        }
        if ( !wcsncmp( url, L"https://images.example.invalid/avatar?", 38 ) )
        {
            ++imageCalls; EXPECT_TRUE( headers == nullptr );
            SetEvent( imageEntered );
            if ( blockImage && WaitForSingleObject( imageContinue, 5000 ) != WAIT_OBJECT_0 ) return E_ABORT;
            return SyntheticTransport::Reply( "synthetic-picture", output, length );
        }
        return authentication.Http( method, url, body, headers, accept, output, length );
    }
};
}

TEST( NexusPictureCancellation, HeldProfileReplyCannotStartImageAfterCancellation )
{
    Apartment apartment;
    for ( bool cancel : { false, true } )
    {
        PictureTransport transport; XUserImpl api( transport ); auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1; user->initResult = S_OK;
        IXThreadingImpl *threads = nullptr;
        ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
        XTaskQueueHandle queue = nullptr;
        ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
        LONG completions = 0; XAsyncBlock block{}; block.queue = queue; block.context = &completions; block.callback = CountTokenCompletion;
        ASSERT_EQ( api.XUserGetGamerPictureAsync( user.get(), XUserGamerPictureSize::Medium, &block ), S_OK );
        ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 0 ) );
        const auto entered = WaitForSingleObject( transport.profileEntered, 2000 );
        EXPECT_EQ( entered, WAIT_OBJECT_0 );
        if ( cancel ) threads->XAsyncCancel( &block );
        EXPECT_EQ( transport.imageCalls.load(), 0u );
        SetEvent( transport.profileContinue );
        ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
        const auto result = threads->XAsyncGetStatus( &block, FALSE );
        const auto expected = cancel ? E_ABORT : S_OK;
        EXPECT_EQ( result, expected ); EXPECT_EQ( completions, 1 );
        if ( !cancel )
        {
            SIZE_T size = 0; ASSERT_EQ( api.XUserGetGamerPictureResultSize( &block, &size ), S_OK );
            std::vector<BYTE> image( size );
            EXPECT_EQ( api.XUserGetGamerPictureResult( &block, image.size(), image.data(), nullptr ), S_OK );
            EXPECT_EQ( size, strlen( "synthetic-picture" ) );
        }
        const auto deadline = GetTickCount64() + 5000;
        while ( InterlockedCompareExchange( &user->ref, 0, 0 ) != 1 && GetTickCount64() < deadline ) Sleep( 1 );
        EXPECT_EQ( user->ref, 1 ); EXPECT_EQ( transport.profileCalls.load(), 1u );
        EXPECT_EQ( transport.imageCalls.load(), cancel ? 0u : 1u );
        EXPECT_FALSE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) );
        EXPECT_FALSE( user->cancelled );
        printf( "PICTURE_MEASURE canceled=%u profile=%u image=%u completions=%ld result=%08lx\n", cancel,
                transport.profileCalls.load(), transport.imageCalls.load(), completions, static_cast<unsigned long>( result ) );
        threads->XTaskQueueCloseHandle( queue ); threads->Release();
    }
}


TEST( NexusPictureCancellation, HeldAuthorizationAndImageCancellationRemainRequestLocal )
{
    Apartment apartment;
    for ( bool imageStage : { false, true } )
    {
        PictureTransport transport; XUserImpl api( transport ); auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        user->initDone = 1; user->initResult = S_OK;
        transport.authentication.blockAuthorization = !imageStage; transport.blockImage = imageStage;
        SetEvent( transport.profileContinue );
        IXThreadingImpl *threads = nullptr;
        ASSERT_EQ( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
        XTaskQueueHandle queue = nullptr;
        ASSERT_EQ( threads->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
        LONG completions = 0; XAsyncBlock block{}; block.queue = queue; block.context = &completions; block.callback = CountTokenCompletion;
        ASSERT_EQ( api.XUserGetGamerPictureAsync( user.get(), XUserGamerPictureSize::Medium, &block ), S_OK );
        ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 0 ) );
        const auto entered = WaitForSingleObject( imageStage ? transport.imageEntered : transport.authentication.authorizationEntered, 2000 );
        EXPECT_EQ( entered, WAIT_OBJECT_0 ); threads->XAsyncCancel( &block );
        EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), E_PENDING );
        EXPECT_EQ( InterlockedCompareExchange( &user->ref, 0, 0 ), 2 );
        SetEvent( transport.authentication.authorizationContinue ); SetEvent( transport.imageContinue );
        ASSERT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
        EXPECT_EQ( threads->XAsyncGetStatus( &block, FALSE ), E_ABORT );
        SIZE_T size = 0; EXPECT_EQ( api.XUserGetGamerPictureResultSize( &block, &size ), E_ABORT ); EXPECT_EQ( size, 0u );
        EXPECT_EQ( completions, 1 );
        const auto deadline = GetTickCount64() + 5000;
        while ( InterlockedCompareExchange( &user->ref, 0, 0 ) != 1 && GetTickCount64() < deadline ) Sleep( 1 );
        EXPECT_EQ( user->ref, 1 ); EXPECT_FALSE( user->cancelled );
        EXPECT_EQ( transport.profileCalls.load(), imageStage ? 1u : 0u ); EXPECT_EQ( transport.imageCalls.load(), imageStage ? 1u : 0u );
        EXPECT_FALSE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) );
        // The retained XUser and its independent authorization cache still work.
        WCHAR *auth = nullptr; EXPECT_EQ( user->GetAuthorization( L"http://xboxlive.com", &auth ), S_OK ); free( auth );
        printf( "PICTURE_MEASURE canceled_at=%s profile=%u image=%u result=E_ABORT bytes=%llu completions=%ld\n",
                imageStage ? "image" : "authorization", transport.profileCalls.load(), transport.imageCalls.load(), static_cast<unsigned long long>( size ), completions );
        threads->XTaskQueueCloseHandle( queue ); threads->Release();
    }
}

TEST( NexusSignedRequestRetry, TerminalTransportErrorsDoNotRepeatSignedRequests )
{
    for ( HRESULT failure : { E_ABORT, E_INVALIDARG, E_OUTOFMEMORY } )
    {
        Apartment apartment; SyntheticTransport transport; auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        transport.signedRetryFixture = true; transport.signedRetryResult = failure; transport.rawCalls = 0;
        BYTE *output = nullptr; SIZE_T size = 0; DWORD status = 0;
        auto began = GetTickCount64();
        EXPECT_EQ( xuser_signed_request( user.get(), "GET", "https://gamesave.example.invalid/containers", "synthetic-auth", nullptr, nullptr, 0, &status, &output, &size ), failure );
        printf( "SIGNED_TERMINAL hr=%08lx calls=%u wall_ms=%llu\n", (unsigned long)failure, transport.rawCalls.load(), (unsigned long long)(GetTickCount64()-began) );
        EXPECT_EQ( transport.rawCalls, 1u ); EXPECT_EQ( status, 0u ); EXPECT_EQ( output, nullptr ); EXPECT_EQ( size, 0u ); free(output);
    }
}
TEST( NexusSignedRequestRetry, GenericAndAccessDeniedTransportFailuresKeepThreeAttempts )
{
    for ( HRESULT failure : { E_FAIL, E_ACCESSDENIED } )
    {
        Apartment apartment; SyntheticTransport transport; auto user = CreateUser( transport );
        ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
        transport.signedRetryFixture = true; transport.signedRetryResult = failure; transport.rawCalls = 0;
        BYTE *output = nullptr; SIZE_T size = 0; DWORD status = 0;auto began=GetTickCount64();
        EXPECT_EQ( xuser_signed_request( user.get(), "GET", "https://gamesave.example.invalid/containers", nullptr, nullptr, nullptr, 0, &status, &output, &size ), failure );
        printf("SIGNED_TRANSIENT hr=%08lx calls=%u wall_ms=%llu\n",(unsigned long)failure,transport.rawCalls.load(),(unsigned long long)(GetTickCount64()-began));
        EXPECT_EQ( transport.rawCalls, 3u ); EXPECT_EQ( output, nullptr ); EXPECT_EQ( size, 0u ); free(output);
    }
}
TEST( NexusSignedRequestRetry, HttpServerErrorsRetainRetriesAndReleaseBodies )
{
    Apartment apartment; SyntheticTransport transport; auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    transport.signedRetryFixture = true; transport.signedRetryStatus = 503; transport.rawCalls = 0;
    BYTE *output = nullptr; SIZE_T size = 0; DWORD status = 0;
    EXPECT_EQ( xuser_signed_request( user.get(), "GET", "https://gamesave.example.invalid/containers", nullptr, nullptr, nullptr, 0, &status, &output, &size ), S_OK );
    EXPECT_EQ( transport.rawCalls, 3u ); EXPECT_EQ(status,503u);EXPECT_EQ(output,nullptr);EXPECT_EQ(size,0u);
    transport.rawCalls=0;transport.signedRetryStatus=403;
    EXPECT_EQ( xuser_signed_request( user.get(), "GET", "https://gamesave.example.invalid/containers", nullptr, nullptr, nullptr, 0, &status, &output, &size ), S_OK );
    EXPECT_EQ(transport.rawCalls,1u);EXPECT_EQ(status,403u);ASSERT_NE(output,nullptr);EXPECT_EQ(std::string((char*)output,size),"synthetic-response");free(output);
    transport.rawCalls=0;transport.signedRetryStatus=503;transport.signedRetryRecoverAfter=1;output=nullptr;size=0;
    EXPECT_EQ( xuser_signed_request( user.get(), "GET", "https://gamesave.example.invalid/containers", nullptr, nullptr, nullptr, 0, &status, &output, &size ), S_OK );
    EXPECT_EQ(transport.rawCalls,2u);EXPECT_EQ(status,200u);ASSERT_NE(output,nullptr);free(output);
}
TEST( NexusSignedRequestRetry, XstsCallerPropagatesTerminalFailureWithoutRetrying )
{
    Apartment apartment; SyntheticTransport transport; auto user=CreateUser(transport);
    ASSERT_EQ(user->InitializeNetwork(XUserAddOptions::AddDefaultUserSilently),S_OK);
    user->initDone=1;user->initResult=S_OK;
    transport.signedRetryFixture=true;transport.signedRetryResult=E_ABORT;transport.rawCalls=0;
    WCHAR *authorization=nullptr;
    EXPECT_EQ(user->GetAuthorization(L"https://service.example.invalid/",&authorization),E_ABORT);
    EXPECT_EQ(transport.rawCalls,1u);EXPECT_EQ(authorization,nullptr);free(authorization);
}
/* Configured wildcard host matching, exercised through the production
 * GetEndpointInfo/LoadEndpoints path with in-memory metadata. Patterns come
 * from the service endpoint table; no account, network or backend is used. */
namespace
{
std::string EndpointAudience( XUser *user, const char *url )
{
    endpoint info{};
    if ( FAILED( user->GetEndpointInfo( url, &info ) ) || !info.relyingParty ) return "<no-match>";
    char buffer[256]{};
    WideCharToMultiByte( CP_UTF8, 0, WindowsGetStringRawBuffer( info.relyingParty, nullptr ), -1, buffer,
                         sizeof( buffer ), nullptr, nullptr );
    return buffer;
}
std::string WildcardEndpoints( const char *host )
{
    return std::string( R"({"EndPoints":[{"Protocol":"https","Host":")" ) + host +
           R"(","HostType":"wildcard","RelyingParty":"https://wild.example.invalid/","TokenType":"JWT"}]})";
}
void LoadEndpointsInto( XUser *user, const std::string &metadata )
{
    // This fixture supplies endpoint metadata directly, without network identity initialization.
    user->initResult = S_OK;
    user->initDone = TRUE;
    ASSERT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( metadata.data() ), metadata.size() ), S_OK );
    ASSERT_EQ( user->endpointsLen, 1u );
}
constexpr const char *WildcardAudience = "https://wild.example.invalid/";
}

TEST( NexusEndpointWildcards, HostPatternsMatchCaseInsensitivelyIncludingTrailingStars )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    LoadEndpointsInto( user.get(), WildcardEndpoints( "*.wild.example.invalid" ) );
    EXPECT_EQ( EndpointAudience( user.get(), "https://a.wild.example.invalid/api" ), WildcardAudience );
    EXPECT_EQ( EndpointAudience( user.get(), "https://A.Wild.Example.Invalid/api" ), WildcardAudience );
    EXPECT_EQ( EndpointAudience( user.get(), "https://wild.example.invalid.evil.invalid/" ), "<no-match>" );
    EXPECT_EQ( EndpointAudience( user.get(), "https://evil.invalid/a.wild.example.invalid" ), "<no-match>" );
}
TEST( NexusEndpointWildcards, PatternExhaustionBacktracks )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    for ( auto [pattern, host] : { std::pair{ "*a", "https://aa/" }, std::pair{ "*a*b", "https://aabb/" },
                                   std::pair{ "api*", "https://api1/" } } )
    {
        user->ResetNetworkState();
        LoadEndpointsInto( user.get(), WildcardEndpoints( pattern ) );
        EXPECT_EQ( EndpointAudience( user.get(), host ), WildcardAudience ) << pattern;
    }
}
TEST( NexusEndpointWildcards, QuestionMatchesExactlyOneCharacter )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    LoadEndpointsInto( user.get(), WildcardEndpoints( "api?.example.invalid" ) );
    EXPECT_EQ( EndpointAudience( user.get(), "https://api1.example.invalid/" ), WildcardAudience );
    EXPECT_EQ( EndpointAudience( user.get(), "https://api.example.invalid/" ), "<no-match>" );
    EXPECT_EQ( EndpointAudience( user.get(), "https://api12.example.invalid/" ), "<no-match>" );
}
TEST( NexusEndpointWildcards, EmptyAndRepeatedStarsStayBounded )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    LoadEndpointsInto( user.get(), WildcardEndpoints( "" ) );
    EXPECT_EQ( EndpointAudience( user.get(), "https://anything.invalid/" ), "<no-match>" );
    user->ResetNetworkState();
    LoadEndpointsInto( user.get(), WildcardEndpoints( "**" ) );
    EXPECT_EQ( EndpointAudience( user.get(), "https://anything.invalid/" ), WildcardAudience );
    user->ResetNetworkState();
    LoadEndpointsInto( user.get(), WildcardEndpoints( "***.wild.example.invalid" ) );
    EXPECT_EQ( EndpointAudience( user.get(), "https://a.wild.example.invalid/" ), WildcardAudience );
}
TEST( NexusEndpointWildcards, MostSpecificWildcardIsOnlyPreferredForLegacySessions )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    const std::string metadata =
        R"({"EndPoints":[{"Protocol":"https","Host":"*","HostType":"wildcard","RelyingParty":"https://default.example.invalid/","TokenType":"JWT"},)"
        R"({"Protocol":"https","Host":"*.wild.example.invalid","HostType":"wildcard","RelyingParty":"https://wild.example.invalid/","TokenType":"JWT"}]})";
    ASSERT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( metadata.data() ), metadata.size() ), S_OK );
    ASSERT_EQ( user->endpointsLen, 2u );
    user->initResult = S_OK;
    user->initDone = TRUE;
    EXPECT_EQ( EndpointAudience( user.get(), "https://a.wild.example.invalid/" ), "https://default.example.invalid/" );
    user->selectedAccount = true;
    EXPECT_EQ( EndpointAudience( user.get(), "https://a.wild.example.invalid/" ), WildcardAudience );
}

TEST( NexusEndpointWildcards, ExactHostKeepsPrecedenceAndAudience )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto user = CreateUser( transport );
    const std::string metadata =
        R"({"EndPoints":[{"Protocol":"https","Host":"*.wild.example.invalid","HostType":"wildcard","RelyingParty":"https://wild.example.invalid/","TokenType":"JWT"},)"
        R"({"Protocol":"https","Host":"exact.wild.example.invalid","RelyingParty":"https://exact.example.invalid/","TokenType":"JWT"}]})";
    ASSERT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( metadata.data() ), metadata.size() ), S_OK );
    ASSERT_EQ( user->endpointsLen, 2u );
    user->initResult = S_OK;
    user->initDone = TRUE;
    EXPECT_EQ( EndpointAudience( user.get(), "https://exact.wild.example.invalid/" ), "https://exact.example.invalid/" );
    EXPECT_EQ( EndpointAudience( user.get(), "https://other.wild.example.invalid/" ), WildcardAudience );

}

// Selected-account session boundary. All replies below are synthetic; the
// production transport must never fall back to these or to message 3.
#include "../../src/System/User/PrivateAuth.h"
namespace
{
NexusAuthContextV1 SessionContext()
{
    return { sizeof( NexusAuthContextV1 ), 1, "https://xsts.auth.xboxlive.com", "fixture-account",
             "Fixture.Package_123", "fixture-client", 7, 4660, 0 };
}
NexusAuthRequestV1 SessionRequest()
{
    NexusAuthRequestV1 request{};
    request.size = sizeof( request ); request.version = 1;
    request.correlation_id = 123; request.account_generation = 7;
    request.method = "POST"; request.url = "https://service.example.invalid/api/data?x=1";
    return request;
}
NexusAuthApiV1 SessionApi()
{
    NexusAuthApiV1 api{}; api.size = sizeof( api );
    EXPECT_EQ( NexusAuthGetApi( 1, &api ), S_OK );
    return api;
}
}
TEST( NexusAuthSession, MissingSelectedAccountBrokerNeverUsesMessageThreeOrTheNetwork )
{
    Apartment apartment;
    SyntheticTransport transport;
    auto context = SessionContext();
    NexusAuthSession *session = nullptr;
    ASSERT_EQ( OpenAuthSession( &context, transport, &session ), S_OK );
    auto api = SessionApi(); auto request = SessionRequest();
    NexusAuthResultV1 *result = nullptr;
    ASSERT_EQ( api.request( session, &request, &result ), S_OK );
    ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthBackendRequired );
    EXPECT_EQ( result->correlation_id, 123u );
    EXPECT_EQ( result->token, nullptr );
    EXPECT_EQ( transport.backendCalls + transport.httpCalls + transport.rawCalls, 0u );
    api.free_result( result ); api.close( session );
}

#include "../../src/HttpClient.h"
#include "../../src/System/User/SessionWire.h"
namespace
{
class SessionTransport : public SyntheticTransport
{
public:
    std::atomic<UINT64> generation{7};
    unsigned ticketCalls = 0, validations = 0;
    bool switchedDuringXsts = false, switchDuringSisu = false, refreshObserved = false;
    bool requireInteraction = false;
    unsigned switchOnValidation = 0, validationsAfterXsts = 0;
    bool switchAfterSigning = false;
    std::function<void()> duringXsts;
    UINT64 ticketLifetime = 3600ull * 10000000;
    UINT64 clockOffset = 0;
    DWORD protocolStatus = 200;
    UINT64 SessionTime() noexcept override { return UserTransport::SessionTime() + clockOffset; }
    HRESULT SessionHttp( const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers,
                         DWORD *status, BYTE **output, SIZE_T *size, const std::atomic<bool> &cancel ) override
    {
        *status = 0;
        if ( cancel ) return E_ABORT;
        const WCHAR *accept[] = { L"application/json", nullptr };
        auto hr = Http( method, url, body, headers, accept, output, size );
        if ( SUCCEEDED( hr ) ) *status = protocolStatus;
        return hr;
    }
    bool userOnly = false, secondLease = false;
    unsigned userAuthCalls = 0, sisuCalls = 0, currentCalls = 0;
    bool msaBinding = false;
    std::string account = "provider-fixture-account-A";
    std::string environment = "prod", sandbox = "RETAIL";
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_KEY_HANDLE publicKey = nullptr;
    SessionTransport() { notAfter = "2099-01-01T00:00:00Z"; }
    ~SessionTransport()
    {
        if ( publicKey ) BCryptDestroyKey( publicKey );
        if ( algorithm ) BCryptCloseAlgorithmProvider( algorithm, 0 );
    }
    HRESULT ValidateSession( const nexus::auth::TicketRequest &request, const std::atomic<bool> &cancel ) override
    {
        ++validations;
        if ( switchOnValidation == validations ) ++generation;
        if ( switchAfterSigning && rawCalls && ++validationsAfterXsts == 2 ) ++generation;
        if ( cancel ) return E_ABORT;
        return request.generation == generation && request.title == 4660 &&
               request.package == "Fixture.Package_123" && request.userOnly == userOnly &&
               request.client == ( userOnly ? "" : "fixture-client" ) &&
               (request.account == "fixture-account" || (secondLease && request.account == "fixture-account-2")) ? S_OK : E_ACCESSDENIED;
    }
    HRESULT SessionTickets( const nexus::auth::TicketRequest &request, nexus::auth::Tickets &tickets,
                            const std::atomic<bool> &cancel ) override
    {
        ++ticketCalls;
        if ( requireInteraction ) return nexus::auth::wire::InteractionRequired;
        refreshObserved = request.refresh;
        if ( cancel ) return E_ABORT;
        tickets = { "synthetic-rps", "synthetic-device-rps", account, environment, sandbox,
                    std::stoull( xid ), generation.load(),
                    SessionTime() + ticketLifetime };
        tickets.userOnly = userOnly;
        if ( msaBinding ) { tickets.ticketGeneration = 1; tickets.bindingVersion = 2; tickets.xuid = 0; tickets.environment.clear(); tickets.sandbox.clear(); }
        return S_OK;
    }
    HRESULT Http( const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers,
                  const WCHAR **accept, BYTE **output, SIZE_T *size ) override
    {
        if ( !wcscmp( url, L"https://sisu.xboxlive.com/authorize" ) ) ++sisuCalls;
        if ( !wcscmp( url, L"https://title.mgt.xboxlive.com/titles/current/endpoints" ) ) ++currentCalls;
        if ( !wcscmp( url, L"https://device.auth.xboxlive.com/device/authenticate" ) )
        {
            IJsonObject *root = nullptr, *proof = nullptr;
            HSTRING x = nullptr, y = nullptr;
            EXPECT_EQ( parse_json( body, strlen( body ), &root ), S_OK );
            EXPECT_EQ( get_json_object( root, L"Properties", &proof ), S_OK );
            IJsonObject *jwk = nullptr;
            EXPECT_EQ( get_json_object( proof, L"ProofKey", &jwk ), S_OK );
            EXPECT_EQ( get_json_string( jwk, L"x", &x ), S_OK );
            EXPECT_EQ( get_json_string( jwk, L"y", &y ), S_OK );
            std::vector<BYTE> blob( sizeof( BCRYPT_ECCKEY_BLOB ) + 64 );
            auto *header = reinterpret_cast<BCRYPT_ECCKEY_BLOB *>( blob.data() );
            header->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC; header->cbKey = 32;
            for ( unsigned i = 0; i < 2; ++i )
            {
                char *text = hstring_to_utf8( i ? y : x );
                std::string encoded = text; free( text );
                std::replace( encoded.begin(), encoded.end(), '-', '+' );
                std::replace( encoded.begin(), encoded.end(), '_', '/' );
                encoded += '=';
                DWORD count = 32;
                EXPECT_TRUE( CryptStringToBinaryA( encoded.c_str(), encoded.size(), CRYPT_STRING_BASE64,
                    blob.data() + sizeof( BCRYPT_ECCKEY_BLOB ) + 32 * i, &count, nullptr, nullptr ) );
                EXPECT_EQ( count, 32u );
            }
            if ( publicKey ) { BCryptDestroyKey( publicKey ); publicKey = nullptr; }
            if ( !algorithm ) EXPECT_EQ( BCryptOpenAlgorithmProvider( &algorithm, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0 ), 0 );
            EXPECT_EQ( BCryptImportKeyPair( algorithm, nullptr, BCRYPT_ECCPUBLIC_BLOB, &publicKey,
                blob.data(), blob.size(), 0 ), 0 );
            WindowsDeleteString( x ); WindowsDeleteString( y ); jwk->Release(); proof->Release(); root->Release();
        }
        auto hr = SyntheticTransport::Http( method, url, body, headers, accept, output, size );
        if ( switchDuringSisu && !wcscmp( url, L"https://sisu.xboxlive.com/authorize" ) ) ++generation;
        return hr;
    }
    HRESULT HttpRaw( const WCHAR *method, const WCHAR *url, const WCHAR *headers, const void *body,
                     DWORD size, DWORD *status, BYTE **output, SIZE_T *length ) override
    {
        if ( userOnly && !wcscmp( url, L"https://user.auth.xboxlive.com/user/authenticate" ) )
        {
            ++userAuthCalls; *status = 200;
            EXPECT_NE( strstr(static_cast<const char *>(body), "synthetic-rps"), nullptr );
            EXPECT_EQ( strstr(static_cast<const char *>(body), "TitleToken"), nullptr );
            return Reply( R"({"Token":"synthetic-user-token","NotAfter":"2099-01-01T00:00:00Z"})", output, length );
        }
        auto hr = SyntheticTransport::HttpRaw( method, url, headers, body, size, status, output, length );
        if ( userOnly && SUCCEEDED(hr) && *status == 200 )
        {
            std::string response(reinterpret_cast<char *>(*output), *length);
            auto pos = response.find("\"uhs\"");
            if ( pos != std::string::npos ) response.insert(pos, "\"gtg\":\"Synthetic\",\"agg\":\"Adult\",");
            free(*output); *output = nullptr; *length = 0;
            hr = Reply(response, output, length);
            EXPECT_EQ(strstr(static_cast<const char *>(body), "TitleToken"), nullptr);
        }
        if ( switchedDuringXsts ) ++generation;
        if ( duringXsts ) duringXsts();
        return hr;
    }
};
struct SessionFixture
{
    Apartment apartment;
    SessionTransport transport;
    NexusAuthApiV1 api = SessionApi();
    NexusAuthSession *session = nullptr;
    SessionFixture()
    {
        auto context = SessionContext();
        EXPECT_EQ( OpenAuthSession( &context, transport, &session ), S_OK );
    }
    ~SessionFixture() { api.close( session ); }
    std::unique_ptr<NexusAuthResultV1, void(*)(NexusAuthResultV1 *)> Call( NexusAuthRequestV1 request = SessionRequest() )
    {
        NexusAuthResultV1 *result = nullptr;
        EXPECT_EQ( api.request( session, &request, &result ), S_OK );
        return { result, api.free_result };
    }
};
bool VerifySessionSignature( SessionTransport &transport, const char *signature, const BYTE *body, size_t size )
{
    BYTE raw[76]; DWORD count = sizeof( raw );
    if ( !signature || !CryptStringToBinaryA( signature, 104, CRYPT_STRING_BASE64, raw, &count, nullptr, nullptr ) || count != 76 ) return false;
    std::vector<BYTE> input;
    input.insert( input.end(), raw, raw + 4 ); input.push_back( 0 );
    input.insert( input.end(), raw + 4, raw + 12 ); input.push_back( 0 );
    // Independently specified request, including separators and embedded NULs.
    const char fields[] = "POST\0/api/data?x=1\0XBL3.0 x=synthetic-user-hash;synthetic-xsts";
    input.insert( input.end(), fields, fields + sizeof( fields ) );
    if ( size ) input.insert( input.end(), body, body + size );
    input.push_back( 0 );
    BYTE digest[32];
    return HashForVerification( input.data(), input.size(), digest ) == 0 &&
           BCryptVerifySignature( transport.publicKey, nullptr, digest, 32, raw + 12, 64, 0 ) == 0;
}
}
TEST( NexusAuthSession, SignsExactBinaryBodyWithTheProofKeyUsedForDeviceAndXsts )
{
    SessionFixture fixture;
    BYTE body[] = { 0, 0xff, 0x80, 'A', 0 };
    auto request = SessionRequest(); request.body = body; request.body_size = sizeof( body );
    auto result = fixture.Call( request ); ASSERT_NE( result, nullptr );
    ASSERT_EQ( result->outcome, NexusAuthSuccess );
    EXPECT_STREQ( result->xbox_user_id, "1234567890123456" );
    EXPECT_STREQ( result->account_id, "provider-fixture-account-A" );
    EXPECT_STREQ( result->gamertag, "Synthetic" ); EXPECT_STREQ( result->age_group, "Adult" );
    EXPECT_EQ( result->profile_provenance, 7u );
    ASSERT_TRUE( VerifySessionSignature( fixture.transport, result->signature, body, sizeof( body ) ) );
    body[3] ^= 1;
    EXPECT_FALSE( VerifySessionSignature( fixture.transport, result->signature, body, sizeof( body ) ) );
    EXPECT_FALSE( VerifySessionSignature( fixture.transport, result->signature, body, 0 ) );
    EXPECT_EQ( fixture.transport.backendCalls, 0u );
}

TEST( NexusAuthSession, PolicyHeaderIntentAndAccountDenialsStartNoNetworkWork )
{
    SessionFixture fixture;
    for ( unsigned variant = 0; variant < 6; ++variant )
    {
        auto request = SessionRequest();
        switch ( variant )
        {
        case 0: request.target = "unmeasured-target"; break;
        case 1: request.policy = "MBI_SSL"; break;
        case 2: request.scope = "xboxlive.signin"; break;
        case 3: request.headers = "X-Original: supplied"; break;
        case 4: request.client_id = "foreign-client"; break;
        case 5: request.intent = NexusAuthSwitch; break;
        }
        auto result = fixture.Call( request ); ASSERT_NE( result, nullptr );
        EXPECT_EQ( result->outcome, variant < 5 ? NexusAuthUnsupported : NexusAuthInteractionRequired );
        EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
    }
    auto request = SessionRequest(); request.account_generation = 8;
    auto result = fixture.Call( request ); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthAccountChanged );
    EXPECT_EQ( fixture.transport.httpCalls + fixture.transport.rawCalls + fixture.transport.ticketCalls, 0u );
}
TEST( NexusAuthSession, InteractiveMayReuseTheSelectedAccountWithoutOpeningUi )
{
    SessionFixture fixture;
    auto request = SessionRequest(); request.intent = NexusAuthInteractive;
    auto result = fixture.Call( request ); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthSuccess );
    EXPECT_GT( fixture.transport.ticketCalls, 0u );
}
TEST( NexusAuthSession, InteractiveDoesNotHideBrokerInteractionRequirement )
{
    SessionFixture fixture;
    fixture.transport.requireInteraction = true;
    auto request = SessionRequest(); request.intent = NexusAuthInteractive;
    auto result = fixture.Call( request ); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthInteractionRequired );
    EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
    EXPECT_EQ( fixture.transport.ticketCalls, 1u );
    EXPECT_EQ( fixture.transport.rawCalls, 0u );
}
TEST( NexusAuthSession, RejectsAccountSwitchDuringSisuXstsAndFinalSigningValidation )
{
    for ( unsigned stage = 0; stage < 3; ++stage )
    {
        SessionFixture fixture;
        fixture.transport.switchDuringSisu = stage == 0;
        fixture.transport.switchedDuringXsts = stage == 1;
        fixture.transport.switchAfterSigning = stage == 2;
        auto result = fixture.Call(); ASSERT_NE( result, nullptr );
        EXPECT_EQ( result->outcome, NexusAuthAccountChanged ) << stage;
        EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
        EXPECT_EQ( result->profile_provenance, 0u );
    }
}
TEST( NexusAuthSession, MissingForeignTitleAndWrongXstsIdentityNeverPublish )
{
    for ( unsigned variant = 0; variant < 3; ++variant )
    {
        SessionFixture fixture;
        if ( variant == 0 ) fixture.transport.titleToken = false;
        if ( variant == 1 ) fixture.transport.titleTokenClaim = R"(,"DisplayClaims":{"xti":{"tid":9999}})";
        if ( variant == 2 ) fixture.transport.claimXid = "9999999999";
        auto result = fixture.Call(); ASSERT_NE( result, nullptr );
        EXPECT_NE( result->outcome, NexusAuthSuccess );
        EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
    }
}
TEST( NexusAuthSession, EndpointAndPolicyLimitsNeverReturnUnsignedSuccess )
{
    for ( unsigned variant = 0; variant < 4; ++variant )
    {
        SessionFixture fixture;
        auto request = SessionRequest();
        std::vector<BYTE> body(1025, 0xff);
        if ( variant == 0 ) request.url = "https://foreign.example.invalid/api";
        if ( variant == 1 ) { request.body = body.data(); request.body_size = body.size(); }
        if ( variant == 2 ) fixture.transport.currentEndpoints = R"({"SignaturePolicies":[],"EndPoints":[{"Protocol":"https","Host":"service.example.invalid","RelyingParty":"http://xboxlive.com","TokenType":"JWT"}]})";
        if ( variant == 3 )
        {
            auto &endpoints = fixture.transport.currentEndpoints;
            endpoints.replace( endpoints.find("\"Version\":1"), strlen("\"Version\":1"), "\"Version\":9" );
        }
        auto result = fixture.Call( request ); ASSERT_NE( result, nullptr );
        EXPECT_EQ( result->outcome, NexusAuthUnsupported );
        EXPECT_EQ( fixture.transport.rawCalls, 0u );
        EXPECT_EQ( result->signature, nullptr );
    }
}
TEST( NexusAuthSession, CacheRefreshAndInvalidationReacquireTicketsWithoutChangingProofKey )
{
    SessionFixture fixture;
    auto first = fixture.Call(); ASSERT_NE( first, nullptr ); ASSERT_EQ( first->outcome, NexusAuthSuccess );
    auto cached = fixture.Call(); ASSERT_NE( cached, nullptr ); ASSERT_EQ( cached->outcome, NexusAuthSuccess );
    EXPECT_EQ( fixture.transport.rawCalls, 1u ); EXPECT_EQ( fixture.transport.ticketCalls, 1u );
    auto request = SessionRequest(); request.force_refresh = 1;
    auto refreshed = fixture.Call( request ); ASSERT_NE( refreshed, nullptr ); ASSERT_EQ( refreshed->outcome, NexusAuthSuccess );
    EXPECT_EQ( fixture.transport.rawCalls, 2u ); EXPECT_EQ( fixture.transport.ticketCalls, 2u );
    EXPECT_TRUE( fixture.transport.refreshObserved );
    EXPECT_TRUE( VerifySessionSignature( fixture.transport, first->signature, nullptr, 0 ) );
    fixture.api.invalidate( fixture.session );
    auto invalidated = fixture.Call(); ASSERT_NE( invalidated, nullptr ); ASSERT_EQ( invalidated->outcome, NexusAuthSuccess );
    EXPECT_EQ( fixture.transport.rawCalls, 3u ); EXPECT_EQ( fixture.transport.ticketCalls, 3u );
    EXPECT_GT( invalidated->cache_generation, first->cache_generation );
}
TEST( NexusAuthSession, ExpiredOrMissingXstsLifetimeNeverPublishesOrPersists )
{
    for ( const auto lifetime : { "", "2020-01-01T00:00:00Z", "malformed" } )
    {
        SessionFixture fixture; fixture.transport.notAfter = lifetime;
        auto first = fixture.Call(); ASSERT_NE( first, nullptr ); EXPECT_EQ( first->outcome, NexusAuthExpired );
        auto second = fixture.Call(); ASSERT_NE( second, nullptr ); EXPECT_EQ( second->outcome, NexusAuthExpired );
        EXPECT_EQ( fixture.transport.rawCalls, 2u );
        EXPECT_EQ( second->token, nullptr );
    }
}
TEST( NexusAuthSession, CancellationAndInvalidationDuringXstsDiscardLateReplies )
{
    for ( const bool cancel : { true, false } )
    {
        SessionFixture fixture;
        fixture.transport.duringXsts = [&] {
            if ( cancel ) fixture.api.cancel( fixture.session );
            else fixture.api.invalidate( fixture.session );
        };
        auto result = fixture.Call(); ASSERT_NE( result, nullptr );
        EXPECT_EQ( result->outcome, NexusAuthCancelled ); EXPECT_EQ( result->token, nullptr );
        EXPECT_EQ( result->signature, nullptr );
    }
}
TEST( NexusAuthSession, TransportFailuresStaySeparateFromCompletedProviderOutcomes )
{
    SessionFixture fixture;
    fixture.transport.backendFailure = E_FAIL;
    fixture.transport.measuredSisuFailure = HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT );
    auto request = SessionRequest(); NexusAuthResultV1 *result = reinterpret_cast<NexusAuthResultV1 *>(1);
    EXPECT_EQ( fixture.api.request( fixture.session, &request, &result ), HRESULT_FROM_WIN32( ERROR_WINHTTP_CANNOT_CONNECT ) );
    EXPECT_EQ( result, nullptr );
}

TEST( NexusAuthSession, CloseCancelsHeldXstsAndRetainsTransportUntilTheWorkerReturns )
{
    SessionFixture fixture;
    fixture.transport.blockAuthorization = true;
    const auto session = fixture.session;
    auto pending = std::async( std::launch::async, [&] {
        Apartment apartment;
        auto request = SessionRequest(); NexusAuthResultV1 *result = nullptr;
        auto hr = fixture.api.request( session, &request, &result );
        return std::pair{ hr, result };
    } );
    ASSERT_EQ( WaitForSingleObject( fixture.transport.authorizationEntered, 5000 ), WAIT_OBJECT_0 );
    fixture.api.close( fixture.session ); fixture.session = nullptr;
    EXPECT_EQ( pending.wait_for( std::chrono::milliseconds( 10 ) ), std::future_status::timeout );
    SetEvent( fixture.transport.authorizationContinue );
    auto [hr, result] = pending.get(); ASSERT_EQ( hr, S_OK ); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthCancelled ); EXPECT_EQ( result->token, nullptr );
    fixture.api.free_result( result );
}
TEST( NexusAuthSession, SeparateAccountsNeverShareAuthorizationOrAccountIdentifiers )
{
    SessionFixture first, second;
    second.transport.account = "provider-fixture-account-B";
    second.transport.xid = second.transport.claimXid = "2234567890123456";
    auto a = first.Call(); auto b = second.Call();
    ASSERT_NE( a, nullptr ); ASSERT_NE( b, nullptr );
    EXPECT_EQ( a->outcome, NexusAuthSuccess ); EXPECT_EQ( b->outcome, NexusAuthSuccess );
    EXPECT_STREQ( a->account_id, "provider-fixture-account-A" );
    EXPECT_STREQ( b->account_id, "provider-fixture-account-B" );
    EXPECT_STREQ( b->xbox_user_id, "2234567890123456" );
    EXPECT_EQ( first.transport.rawCalls, 1u ); EXPECT_EQ( second.transport.rawCalls, 1u );
    EXPECT_FALSE( VerifySessionSignature( second.transport, a->signature, nullptr, 0 ) );
}
TEST( NexusAuthSession, AbiRejectsInvalidVersionsAndBinaryLengthsBeforeAnyTransport )
{
    SessionFixture fixture;
    auto request = SessionRequest(); NexusAuthResultV1 *result = nullptr;
    request.body_size = 1;
    EXPECT_EQ( fixture.api.request( fixture.session, &request, &result ), E_INVALIDARG );
    request.body_size = 0; request.version = 2;
    EXPECT_EQ( fixture.api.request( fixture.session, &request, &result ), E_INVALIDARG );
    request.version = 1; request.size--;
    EXPECT_EQ( fixture.api.request( fixture.session, &request, &result ), E_INVALIDARG );
    NexusAuthApiV1 api{}; api.size = sizeof( api );
    EXPECT_EQ( NexusAuthGetApi( 2, &api ), E_INVALIDARG );
    EXPECT_EQ( fixture.transport.ticketCalls + fixture.transport.httpCalls, 0u );
}

TEST( NexusAuthSession, PublicEs256XblPolicyMetadataIsValidatedBeforeSigning )
{
    for ( const auto algorithm : { "ES256", "UnsupportedAlgorithm" } )
    {
        SessionFixture fixture;
        auto &metadata = fixture.transport.currentEndpoints;
        const auto position = metadata.find( "\"MaxBodyBytes\":1024" );
        ASSERT_NE( position, std::string::npos );
        metadata.insert( position, std::string( "\"SupportedAlgorithms\":[\"" ) + algorithm +
            "\"],\"SupportedSignatureTypes\":[\"XBL\"]," );
        auto result = fixture.Call(); ASSERT_NE( result, nullptr );
        if ( !strcmp( algorithm, "ES256" ) ) EXPECT_EQ( result->outcome, NexusAuthSuccess );
        else
        {
            EXPECT_EQ( result->outcome, NexusAuthUnsupported );
            EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
        }
    }
}
TEST( NexusAuthSession, UnknownSignaturePolicyFieldsNeverReturnASignature )
{
    SessionFixture fixture;
    auto &metadata = fixture.transport.currentEndpoints;
    const auto position = metadata.find( "\"MaxBodyBytes\":1024" );
    ASSERT_NE( position, std::string::npos );
    metadata.insert( position, "\"UnimplementedPolicyField\":[\"X-Fixture-Header\"]," );
    auto result = fixture.Call(); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthUnsupported );
    EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
    EXPECT_EQ( fixture.transport.rawCalls, 0u );
}
TEST( NexusAuthSession, AlternateAuthorityHeadersAndExpiredTicketsFailExplicitly )
{
    for ( const auto url : { "https://user:password@service.example.invalid/api/data",
                             "https://service.example.invalid:444/api/data",
                             "https://service.example.invalid/api/data#fragment" } )
    {
        SessionFixture fixture; auto request = SessionRequest(); request.url = url;
        auto result = fixture.Call( request ); ASSERT_NE( result, nullptr );
        EXPECT_EQ( result->outcome, NexusAuthUnsupported ); EXPECT_EQ( result->token, nullptr );
        EXPECT_EQ( fixture.transport.rawCalls, 0u );
    }
    SessionFixture headers; auto request = SessionRequest(); request.headers = "X-Test: value\r\nContent-Type: application/octet-stream\r\n";
    auto result = headers.Call( request ); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthUnsupported ); EXPECT_EQ( headers.transport.httpCalls, 0u );
    SessionFixture expired; expired.transport.ticketLifetime = 0;
    auto expiry = expired.Call(); ASSERT_NE( expiry, nullptr );
    EXPECT_NE( expiry->outcome, NexusAuthSuccess ); EXPECT_EQ( expiry->token, nullptr );
    EXPECT_EQ( expired.transport.rawCalls, 0u );
}

TEST( NexusAuthSession, TicketExpiryDuringXstsNeverPublishesAnExpiredMinimumLifetime )
{
    SessionFixture fixture;
    fixture.transport.duringXsts = [&] { fixture.transport.clockOffset = 3601ull * 10000000; };
    auto result = fixture.Call(); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthExpired );
    EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
}
TEST( NexusAuthSession, CompletedServiceDenialsRemainDistinctFromTransportFailures )
{
    for ( const bool xsts : { true, false } )
    {
        SessionFixture fixture;
        if ( xsts ) fixture.transport.xstsStatus = 401;
        else fixture.transport.protocolStatus = 403;
        auto result = fixture.Call(); ASSERT_NE( result, nullptr );
        EXPECT_EQ( result->outcome, NexusAuthProviderError );
        EXPECT_EQ( result->http_status, xsts ? 401u : 403u );
        EXPECT_EQ( result->token, nullptr ); EXPECT_EQ( result->signature, nullptr );
    }
}
TEST( NexusAuthSession, NativeCWorkerDoesNotNeedToInitializeComBeforeCallingTheAbi )
{
    SessionFixture fixture;
    auto pending = std::async( std::launch::async, [&] { return fixture.Call(); } );
    auto result = pending.get(); ASSERT_NE( result, nullptr );
    EXPECT_EQ( result->outcome, NexusAuthSuccess );
}

#include "../../src/System/User/SessionWire.h"
namespace
{
class BrokerWireTransport : public SyntheticTransport
{
public:
    std::string malformed, error;
    bool cancelAfter = false, failAllocation = false;
    bool clientCapability = false;
    bool userOnlyCapability = false, omitUserOnlyMode = false;
    std::string resolvedClient = "fixture-client";
    unsigned calls = 0;
    HRESULT transportStatus = S_OK;
    std::string id = "nexus-msa:" + std::string( 64, 'a' );
    HRESULT BackendCancellable( UINT16 type, const char *body, UINT16 size, char **response,
        UINT16 *responseSize, const std::atomic<bool> &cancel ) override
    {
        *response = nullptr; *responseSize = 0; ++calls;
        EXPECT_EQ( type, 11 );
        if ( cancel ) return E_ABORT;
        if ( failAllocation ) throw std::bad_alloc();
        if ( FAILED( transportStatus ) ) return transportStatus;
        nexus::XmlNode request;
        EXPECT_EQ( nexus::ParseXml( std::string_view( body, size ), request ), S_OK );
        EXPECT_EQ( request.name, "SessionBrokerRequest" );
        nexus::XmlNode result{ "SessionBrokerResponse" };
        auto add = [&]( const char *name, std::string value ) { result.children.push_back( { name, std::move( value ) } ); };
        add( "Version", "1" ); add( "Correlation", request.child( "Correlation" )->text );
        add( "Status", error.empty() ? "ok" : "error" );
        if ( !error.empty() ) add( "Error", error );
        else
        {
            const auto operation = request.child( "Operation" )->text;
            if ( operation != "capabilities" && request.child("CredentialMode") && !omitUserOnlyMode ) add("CredentialMode", "user-only");
            if ( operation == "capabilities" ) add( "Capabilities", std::string("open tickets validate msa-binding-v1 ticket-generation-v1") +
                (clientCapability ? " resolve-client-v1" : "") + (userOnlyCapability ? " user-only-rps-v1" : "") );
            else if ( operation == "resolve-client" )
            {
                EXPECT_TRUE( request.child( "Client" )->text.empty() );
                add( "Client", resolvedClient );
            }
            else if ( operation == "open" )
            {
                EXPECT_EQ( request.child( "Generation" )->text, "0" );
                add( "Account", std::string( 64, 'b' ) ); add( "AccountId", id );
                add( "IdentitySource", "authenticated-msa-derived-v1" ); add( "Generation", "18446744073709551601" );
                add( "Expires", std::to_string( SessionTime() + 36000000000ull ) );
            }
            else if ( operation == "tickets" )
            {
                add( "AccountId", id ); add( "IdentitySource", "authenticated-msa-derived-v1" );
                add( "Generation", request.child( "Generation" )->text ); add( "TicketGeneration", "3" );
                add( "User", "t=synthetic&ticket=value" ); add( "Device", "d=synthetic" );
                auto expires = std::to_string( SessionTime() + 36000000000ull );
                add( "UserExpires", expires ); add( "DeviceExpires", expires ); add( "Expires", expires );
            }
        }
        if ( malformed == "duplicate" ) add( "Version", "1" );
        if ( malformed == "correlation" ) result.children[1].text = "0";
        if ( malformed == "overflow" ) result.children[0].text = "18446744073709551616";
        std::string encoded;
        EXPECT_EQ( nexus::SerializeXml( result, encoded ), S_OK );
        if ( malformed == "empty" ) encoded.clear();
        *response = static_cast<char *>( malloc( encoded.size() ) );
        memcpy( *response, encoded.data(), encoded.size() ); *responseSize = encoded.size();
        if ( cancelAfter ) const_cast<std::atomic<bool> &>( cancel ) = true;
        return S_OK;
    }
};
}
TEST( NexusSessionBrokerWire, UserOnlyRequiresCapabilityAndEchoedCredentialMode )
{
    BrokerWireTransport transport;
    nexus::auth::TicketRequest request{ "https://xsts.auth.xboxlive.com", "", "Fixture.Package_123", "", 0, 4660 };
    request.userOnly = true;
    const std::atomic<bool> cancel{false};
    nexus::auth::Binding binding;
    EXPECT_EQ( nexus::auth::wire::Resolve(transport, request, binding, cancel), E_NOTIMPL );
    transport.userOnlyCapability = true;
    ASSERT_EQ( nexus::auth::wire::Resolve(transport, request, binding, cancel), S_OK );
    request.account = binding.account; request.generation = binding.generation;
    nexus::auth::Tickets tickets;
    ASSERT_EQ( nexus::auth::wire::TicketsFor(transport, request, tickets, cancel), S_OK );
    EXPECT_TRUE( tickets.userOnly );
    transport.omitUserOnlyMode = true;
    EXPECT_EQ( nexus::auth::wire::TicketsFor(transport, request, tickets, cancel), E_UNEXPECTED );
    EXPECT_TRUE( tickets.user.empty() );
}
TEST( NexusSessionBrokerWire, ResolvesOnlyAnExplicitlySupportedAndWellFormedClient )
{
    BrokerWireTransport transport;
    nexus::auth::TicketRequest request{ "https://xsts.auth.xboxlive.com", "", "Fixture.Package_123", "", 0, 4660 };
    request.correlation = 123;
    const std::atomic<bool> cancel{false};
    std::string client = "stale";
    EXPECT_EQ( nexus::auth::wire::ResolveClient( transport, request, client, cancel ), E_NOTIMPL );
    EXPECT_TRUE( client.empty() );
    transport.clientCapability = true;
    ASSERT_EQ( nexus::auth::wire::ResolveClient( transport, request, client, cancel ), S_OK );
    EXPECT_EQ( client, "fixture-client" );
    for ( const auto invalid : { "", "invalid/client", "bad\nvalue" } )
    {
        transport.resolvedClient = invalid;
        EXPECT_EQ( nexus::auth::wire::ResolveClient( transport, request, client, cancel ), E_UNEXPECTED );
        EXPECT_TRUE( client.empty() );
    }
    transport.resolvedClient = "fixture-client";
    transport.error = "context-denied";
    EXPECT_EQ( nexus::auth::wire::ResolveClient( transport, request, client, cancel ), E_ACCESSDENIED );
    EXPECT_TRUE( client.empty() );
}
TEST( NexusAuthSession, ClientResolverRejectsInvalidContextBeforeTransport )
{
    NexusAuthClientV1 client{ sizeof(client), 1 };
    EXPECT_EQ( NexusAuthResolveClient( nullptr, 1, nullptr ), E_POINTER );
    EXPECT_EQ( NexusAuthResolveClient( nullptr, 1, &client ), E_INVALIDARG );
    NexusAuthContextV1 context{ sizeof(context), 1, "https://xsts.auth.xboxlive.com", "", "Fixture.Package_123", "", 0, 0, 0 };
    EXPECT_EQ( NexusAuthResolveClient( &context, 1, &client ), E_INVALIDARG );
    context.title_id = 4660;
    context.client_id = "caller-selected";
    EXPECT_EQ( NexusAuthResolveClient( &context, 1, &client ), E_INVALIDARG );
    context.client_id = "";
    context.account_generation = 1;
    EXPECT_EQ( NexusAuthResolveClient( &context, 1, &client ), E_INVALIDARG );
    EXPECT_EQ( client.client_id[0], '\0' );
}
TEST( NexusSessionBrokerWire, DiscoversBootstrapsAndCarriesExactAccountAndTicketGenerations )
{
    BrokerWireTransport transport;
    nexus::auth::TicketRequest request{ "https://xsts.auth.xboxlive.com", "", "Fixture.Package_123", "fixture-client", 0, 4660 };
    request.correlation = 18446744073709551599ull;
    const std::atomic<bool> cancel{false};
    nexus::auth::Binding binding;
    ASSERT_EQ( nexus::auth::wire::Resolve( transport, request, binding, cancel ), S_OK );
    EXPECT_EQ( binding.generation, 18446744073709551601ull );
    request.account = binding.account; request.generation = binding.generation;
    nexus::auth::Tickets tickets;
    ASSERT_EQ( nexus::auth::wire::TicketsFor( transport, request, tickets, cancel ), S_OK );
    EXPECT_EQ( tickets.bindingVersion, 2u ); EXPECT_EQ( tickets.ticketGeneration, 3u );
    EXPECT_EQ( tickets.xuid, 0u ); EXPECT_TRUE( tickets.environment.empty() ); EXPECT_TRUE( tickets.sandbox.empty() );
    EXPECT_EQ( tickets.user, "t=synthetic&ticket=value" );
    request.ticketGeneration = tickets.ticketGeneration;
    EXPECT_EQ( nexus::auth::wire::Validate( transport, request, cancel ), S_OK );
    EXPECT_EQ( transport.calls, 4u );
}
TEST( NexusSessionBrokerWire, RejectsAmbiguousRepliesAndPreservesTypedAndTransportFailures )
{
    BrokerWireTransport transport;
    nexus::auth::TicketRequest request; request.correlation = 99;
    std::atomic<bool> cancel{false};
    for ( const auto invalid : { "duplicate", "correlation", "overflow" } )
    {
        transport.malformed = invalid;
        EXPECT_EQ( nexus::auth::wire::Validate( transport, request, cancel ), E_UNEXPECTED );
    }
    transport.malformed = "empty";
    EXPECT_EQ( nexus::auth::wire::Validate( transport, request, cancel ), E_NOTIMPL );
    transport.malformed.clear();
    for ( const auto &[error, expected] : std::initializer_list<std::pair<const char *, HRESULT>>{
        { "account-changed", E_ACCESSDENIED }, { "cancelled", E_ABORT },
        { "interaction-required", nexus::auth::wire::InteractionRequired },
        { "metadata-unavailable", nexus::auth::wire::ClaimsUnavailable },
        { "expired", nexus::auth::wire::Expired }, { "provider-failure", nexus::auth::wire::ProviderFailure }, { "unsupported-capability", E_NOTIMPL } } )
    {
        transport.error = error;
        EXPECT_EQ( nexus::auth::wire::Validate( transport, request, cancel ), expected );
    }
    transport.error.clear(); transport.transportStatus = HRESULT_FROM_WIN32( ERROR_CONNECTION_ABORTED );
    EXPECT_EQ( nexus::auth::wire::Validate( transport, request, cancel ), transport.transportStatus );
    transport.transportStatus = S_OK; transport.cancelAfter = true;
    EXPECT_EQ( nexus::auth::wire::Validate( transport, request, cancel ), E_ABORT );

    cancel = false;
    transport.failAllocation = true;
    nexus::auth::Binding binding;
    nexus::auth::Tickets tickets;
    EXPECT_EQ( nexus::auth::wire::Resolve( transport, request, binding, cancel ), E_OUTOFMEMORY );
    EXPECT_EQ( nexus::auth::wire::TicketsFor( transport, request, tickets, cancel ), E_OUTOFMEMORY );
    EXPECT_EQ( nexus::auth::wire::Validate( transport, request, cancel ), E_OUTOFMEMORY );
}
TEST( NexusAuthSession, MsaBrokerBindingUsesIssuedXboxClaimsAndLeavesUnavailableMetadataEmpty )
{
    SessionFixture fixture; fixture.transport.msaBinding = true;
    auto result = fixture.Call(); ASSERT_NE( result, nullptr );
    ASSERT_EQ( result->outcome, NexusAuthSuccess );
    EXPECT_STREQ( result->xbox_user_id, "1234567890123456" );
    EXPECT_STREQ( result->environment, "" ); EXPECT_STREQ( result->sandbox, "" );
    EXPECT_TRUE( result->profile_provenance & NEXUS_AUTH_PROFILE_MSA_BINDING );
    EXPECT_FALSE( result->profile_provenance & NEXUS_AUTH_PROFILE_BROKER );
}

TEST( NexusAuthSession, UserOnlyAuthenticatesWithoutSisuTitleTokenOrTitleEndpoints )
{
    Apartment apartment; SessionTransport transport; transport.userOnly = true; transport.msaBinding = true;
    auto context = SessionContext(); context.client_id = nullptr;
    NexusAuthSession *session = nullptr;
    auto api = SessionApi();
    ASSERT_EQ( OpenAuthSessionMode(&context, transport, &session, true), S_OK );
    auto request = SessionRequest(); request.target = "xboxlive.signin"; request.policy = "DELEGATION";
    NexusAuthResultV1 *result = nullptr;
    ASSERT_EQ(api.request(session, &request, &result), S_OK);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->outcome, NexusAuthSuccess);
    EXPECT_TRUE(result->profile_provenance & NEXUS_AUTH_PROFILE_USER_ONLY);
    EXPECT_FALSE(result->profile_provenance & NEXUS_AUTH_PROFILE_SISU);
    EXPECT_STREQ(result->xbox_user_id, "1234567890123456");
    EXPECT_STREQ(result->gamertag, "Synthetic"); EXPECT_STREQ(result->age_group, "Adult");
    EXPECT_EQ(transport.userAuthCalls, 1u); EXPECT_EQ(transport.sisuCalls, 0u); EXPECT_EQ(transport.currentCalls, 0u);
    ASSERT_NE(result->signature, nullptr);
    EXPECT_TRUE(VerifySessionSignature(transport, result->signature, nullptr, 0));
    api.free_result(result); api.close(session);
}

TEST( NexusAuthSession, CompactPolicyReturnsSignedXboxServiceTokenWithoutTitleCredentials )
{
    Apartment apartment; SessionTransport transport; transport.userOnly = true; transport.msaBinding = true;
    auto context = SessionContext(); context.client_id = "";
    NexusAuthSession *session = nullptr;
    auto api = SessionApi();
    ASSERT_EQ( OpenAuthSessionMode(&context, transport, &session, true), S_OK );
    auto request = SessionRequest(); request.target = "user.auth.xboxlive.com"; request.policy = "MBI_SSL";
    NexusAuthResultV1 *result = nullptr;
    ASSERT_EQ(api.request(session, &request, &result), S_OK);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->outcome, NexusAuthSuccess);
    ASSERT_NE(result->token, nullptr);
    EXPECT_EQ(strncmp(result->token, "XBL3.0 x=", 9), 0);
    EXPECT_TRUE(result->profile_provenance & NEXUS_AUTH_PROFILE_USER_ONLY);
    EXPECT_FALSE(result->profile_provenance & NEXUS_AUTH_PROFILE_SISU);
    EXPECT_STREQ(result->xbox_user_id, "1234567890123456");
    EXPECT_STREQ(result->gamertag, "Synthetic"); EXPECT_STREQ(result->age_group, "Adult");
    EXPECT_EQ(transport.userAuthCalls, 1u); EXPECT_EQ(transport.sisuCalls, 0u); EXPECT_EQ(transport.currentCalls, 0u);
    ASSERT_NE(result->signature, nullptr);
    EXPECT_TRUE(VerifySessionSignature(transport, result->signature, nullptr, 0));
    api.free_result(result); api.close(session);
}

TEST( NexusAuthSession, UserOnlyAuthorizationPolicySignsWithOriginalUnselectedHeaders )
{
    Apartment apartment; SessionTransport transport; transport.userOnly = true; transport.msaBinding = true;
    auto context = SessionContext(); context.client_id = "";
    NexusAuthSession *session = nullptr; auto api = SessionApi();
    ASSERT_EQ(OpenAuthSessionMode(&context,transport,&session,true),S_OK);
    const BYTE body[] = {1,0,2,0xff};
    auto request = SessionRequest(); request.target = "xboxlive.signin"; request.policy = "DELEGATION";
    request.headers = "x-xbl-contract-version: 2\r\nContent-Type: application/json\r\nAccept: application/json\r\n";
    request.body = body; request.body_size = sizeof(body);
    NexusAuthResultV1 *result = nullptr;
    ASSERT_EQ(api.request(session,&request,&result),S_OK); ASSERT_NE(result,nullptr);
    EXPECT_EQ(result->outcome,NexusAuthSuccess);
    if (result->signature) EXPECT_TRUE(VerifySessionSignature(transport,result->signature,body,sizeof(body)));
    else ADD_FAILURE() << "Missing request signature";
    api.free_result(result); api.close(session);
}
TEST( NexusAuthSession, UserOnlyRejectsAmbiguousOrConflictingOriginalHeadersBeforeAuthentication )
{
    for (const char *headers : {"X-Test: a\r\nx-test: b\r\n", "Authorization: old", "Signature: old",
        "NoColon", "X-Test: a\nX-Other: b", " folded: invalid", "X-Test: a\r\n\r\nX-Other: b"})
    {
        Apartment apartment; SessionTransport transport; transport.userOnly = true; transport.msaBinding = true;
        auto context = SessionContext(); context.client_id = "";
        NexusAuthSession *session = nullptr; auto api = SessionApi();
        ASSERT_EQ(OpenAuthSessionMode(&context,transport,&session,true),S_OK);
        auto request = SessionRequest(); request.target = "xboxlive.signin"; request.policy = "DELEGATION"; request.headers = headers;
        NexusAuthResultV1 *result = nullptr;
        ASSERT_EQ(api.request(session,&request,&result),S_OK); ASSERT_NE(result,nullptr);
        EXPECT_EQ(result->outcome,NexusAuthUnsupported); EXPECT_EQ(result->token,nullptr); EXPECT_EQ(transport.ticketCalls,0u);
        api.free_result(result);api.close(session);
    }
}

namespace
{
HRESULT InitializeBorrower( AuthSession &user, NexusAuthContextV1 context )
{
    user.selectedAccount = true;
    user.ticketRequest = {context.provider, context.account_handle, context.package_family, "",
                          context.account_generation, context.title_id, false};
    user.ticketRequest.userOnly = true;
    nexus::GameConfiguration config; config.packageFamilyName = context.package_family;
    user.SetConfiguration(config);
    return user.Initialize(XUserAddOptions::AddDefaultUserSilently);
}
}
TEST( NexusAuthSession, RestoresUserOnlyCredentialsForIndependentSaveSession )
{
    Apartment apartment; SessionTransport transport;
    transport.userOnly = true; transport.msaBinding = true; transport.secondLease = true;
    auto context = SessionContext(); context.client_id = "";
    auto api = SessionApi(); NexusAuthSession *raw = nullptr;
    ASSERT_EQ(OpenAuthSessionMode(&context, transport, &raw, true), S_OK);
    std::unique_ptr<NexusAuthSession, decltype(api.close)> owner(raw, api.close);
    auto request = SessionRequest(); request.target = "xboxlive.signin"; request.policy = "DELEGATION";
    NexusAuthResultV1 *result = nullptr;
    ASSERT_EQ(api.request(raw, &request, &result), S_OK); ASSERT_NE(result, nullptr);
    ASSERT_EQ(result->outcome, NexusAuthSuccess); api.free_result(result);
    AuthSession borrower(transport); context.account_handle = "fixture-account-2";
    ASSERT_EQ(InitializeBorrower(borrower, context), S_OK);
    ASSERT_EQ(RestoreUserOnlySession(borrower, transport.account), S_OK);
    EXPECT_EQ(transport.ticketCalls, 1u); EXPECT_EQ(transport.userAuthCalls, 1u);
    EXPECT_EQ(borrower.ticketRequest.account, "fixture-account-2");
    EXPECT_EQ(borrower.ticketRequest.ticketGeneration, 0u);
    EXPECT_EQ(borrower.titleToken, nullptr); EXPECT_EQ(borrower.titleTokenTitleId, 0u);
    borrower.initDone = 1; borrower.initResult = S_OK;
    WCHAR *authorization = nullptr;
    ASSERT_EQ(borrower.GetAuthorization(L"https://service.example.invalid/", &authorization), S_OK);
    free(authorization);
    EXPECT_EQ(transport.ticketCalls, 1u); EXPECT_EQ(transport.userAuthCalls, 1u);
    EXPECT_EQ(transport.rawCalls, 1u) << "Save initialization fetched an already current XSTS again";
    char signature[105]{};
    ASSERT_EQ(borrower.GetSignature(1, request.method, request.url,
        "XBL3.0 x=synthetic-user-hash;synthetic-xsts", 0, nullptr, signature), S_OK);
    EXPECT_TRUE(VerifySessionSignature(transport, signature, nullptr, 0));
    api.cancel(raw);
    AuthSession afterCancel(transport);
    ASSERT_EQ(InitializeBorrower(afterCancel, context), S_OK);
    EXPECT_EQ(RestoreUserOnlySession(afterCancel, transport.account), S_FALSE);
    EXPECT_EQ(afterCancel.userToken, nullptr);
    EXPECT_EQ(borrower.ValidateBinding(), S_OK); EXPECT_FALSE(borrower.cancelled);
    ASSERT_EQ(borrower.GetAuthorization(L"https://service.example.invalid/", &authorization), S_OK);
    free(authorization);
}
TEST( NexusAuthSession, SharedUserOnlyStateRequiresCurrentMatchingContextAndLifetime )
{
    Apartment apartment; SessionTransport transport;
    transport.userOnly = true; transport.msaBinding = true;
    auto context = SessionContext(); context.client_id = "";
    auto api = SessionApi(); NexusAuthSession *raw = nullptr;
    ASSERT_EQ(OpenAuthSessionMode(&context, transport, &raw, true), S_OK);
    std::unique_ptr<NexusAuthSession, decltype(api.close)> owner(raw, api.close);
    auto request = SessionRequest(); request.target = "xboxlive.signin"; request.policy = "DELEGATION";
    NexusAuthResultV1 *result = nullptr;
    ASSERT_EQ(api.request(raw, &request, &result), S_OK); ASSERT_NE(result, nullptr);
    ASSERT_EQ(result->outcome, NexusAuthSuccess); api.free_result(result);
    for (unsigned variant = 0; variant < 5; ++variant)
    {
        AuthSession borrower(transport); auto changed = context;
        if (variant == 0) ++changed.title_id;
        if (variant == 1) changed.package_family = "Other.Package_123";
        ASSERT_EQ(InitializeBorrower(borrower, changed), S_OK);
        if (variant == 2) transport.clockOffset = 7200ull * 10000000;
        if (variant == 3) ++transport.generation;
        EXPECT_EQ(RestoreUserOnlySession(borrower, variant == 4 ? "different-fixture-account" : transport.account), S_FALSE) << variant;
        EXPECT_EQ(borrower.userToken, nullptr); EXPECT_EQ(borrower.xuid, 0u);
        transport.clockOffset = 0;
        if (variant == 3) --transport.generation;
    }
    EXPECT_EQ(transport.ticketCalls, 1u); EXPECT_EQ(transport.userAuthCalls, 1u);
}

TEST( NexusAuthSession, SilentSelectedTicketsOverlapPublicMetadataDiscovery )
{
    class OverlapTransport : public SessionTransport
    {
    public:
        HANDLE ticketsEntered=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        bool overlapped=false;
        ~OverlapTransport() override { CloseHandle(ticketsEntered); }
        HRESULT SessionTickets(const nexus::auth::TicketRequest &request,nexus::auth::Tickets &tickets,
                               const std::atomic<bool> &cancel) override
        {
            SetEvent(ticketsEntered);
            return SessionTransport::SessionTickets(request,tickets,cancel);
        }
        HRESULT Http(const WCHAR *method,const WCHAR *url,char *body,const WCHAR *headers,
                     const WCHAR **accept,BYTE **out,SIZE_T *size) override
        {
            if(!wcscmp(url,L"https://title.mgt.xboxlive.com/titles/default/endpoints?type=1"))
                overlapped=WaitForSingleObject(ticketsEntered,500)==WAIT_OBJECT_0;
            return SessionTransport::Http(method,url,body,headers,accept,out,size);
        }
    } transport;
    Apartment apartment; transport.userOnly=true; transport.msaBinding=true;
    auto context=SessionContext(); context.client_id="";
    auto api=SessionApi(); NexusAuthSession *raw=nullptr;
    ASSERT_EQ(OpenAuthSessionMode(&context,transport,&raw,true),S_OK);
    std::unique_ptr<NexusAuthSession,decltype(api.close)> owner(raw,api.close);
    auto request=SessionRequest(); request.target="xboxlive.signin"; request.policy="DELEGATION";
    NexusAuthResultV1 *result=nullptr;
    ASSERT_EQ(api.request(raw,&request,&result),S_OK); ASSERT_NE(result,nullptr);
    EXPECT_EQ(result->outcome,NexusAuthSuccess); api.free_result(result);
    EXPECT_TRUE(transport.overlapped);
    EXPECT_EQ(transport.ticketCalls,1u);
}

TEST( NexusAuthSession, UserOnlyUsesMatchedUnsignedEndpointWithoutInventingSignature )
{
    class UnsignedEndpointTransport : public SessionTransport
    {
    public:
        bool wrongHash = false, refuseCanonical = true;
        HRESULT Http(const WCHAR *method, const WCHAR *url, char *body, const WCHAR *headers,
                const WCHAR **accept, BYTE **out, SIZE_T *size) override
        {
            if (!wcscmp(url, L"https://title.mgt.xboxlive.com/titles/default/endpoints?type=1"))
                return Reply(R"({"SignaturePolicies":[{"Version":1,"MaxBodyBytes":1024}],"EndPoints":[{"Protocol":"https","Host":"service.example.invalid","Path":"/api","RelyingParty":"https://service.example.invalid/","TokenType":"JWT","SignaturePolicyIndex":0},{"Protocol":"https","Host":"rta.xboxlive.com","HostType":"fqdn","RelyingParty":"http://xboxlive.com","TokenType":"JWT","SignaturePolicyIndex":0},{"Protocol":"https","Host":"playfabapi.com","HostType":"fqdn","RelyingParty":"http://playfab.xboxlive.com/","TokenType":"JWT"}]})", out, size);
            return SessionTransport::Http(method, url, body, headers, accept, out, size);
        }
        HRESULT HttpRaw(const WCHAR *method, const WCHAR *url, const WCHAR *headers, const void *body,
                DWORD size, DWORD *status, BYTE **out, SIZE_T *length) override
        {
            if (std::string_view(static_cast<const char *>(body), size).find("http://playfab.xboxlive.com/") != std::string_view::npos)
            {
                *status = 200;
                return Reply(std::string(R"({"Token":"synthetic-playfab-xsts","NotAfter":"2099-01-01T00:00:00Z","DisplayClaims":{"xui":[{"uhs":")") +
                        (wrongHash ? "different-user-hash" : "synthetic-user-hash") + R"("}]}})", out, length);
            }
            if (refuseCanonical && std::string_view(static_cast<const char *>(body), size).find("http://xboxlive.com") != std::string_view::npos)
                return E_ACCESSDENIED;
            return SessionTransport::HttpRaw(method, url, headers, body, size, status, out, length);
        }
    } transport;
    Apartment apartment; transport.userOnly = true; transport.msaBinding = true;
    auto context = SessionContext(); context.client_id = "";
    auto api = SessionApi(); NexusAuthSession *raw = nullptr;
    ASSERT_EQ(OpenAuthSessionMode(&context, transport, &raw, true), S_OK);
    std::unique_ptr<NexusAuthSession, decltype(api.close)> owner(raw, api.close);
    auto request = SessionRequest(); request.target = "xboxlive.signin"; request.policy = "DELEGATION";
    request.url = "https://playfabapi.com";
    NexusAuthResultV1 *result = nullptr;
    auto hr = api.request(raw, &request, &result);
    EXPECT_TRUE(FAILED(hr) || (result && result->outcome != NexusAuthSuccess));
    if (result) api.free_result(result); result = nullptr;
    transport.refuseCanonical = false;
    transport.wrongHash = true;
    hr = api.request(raw, &request, &result);
    EXPECT_TRUE(FAILED(hr) || (result && result->outcome != NexusAuthSuccess));
    if (result) api.free_result(result); result = nullptr;
    transport.wrongHash = false;
    ASSERT_EQ(api.request(raw, &request, &result), S_OK); ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->outcome, NexusAuthSuccess);
    ASSERT_NE(result->token, nullptr);
    EXPECT_STREQ(result->token, "XBL3.0 x=synthetic-user-hash;synthetic-playfab-xsts");
    ASSERT_NE(result->signature, nullptr); EXPECT_STREQ(result->signature, "");
    EXPECT_TRUE(result->profile_provenance & NEXUS_AUTH_PROFILE_UNSIGNED_ENDPOINT);
    EXPECT_GT(transport.rawCalls, 0u) << "The supplemental token alone must not establish the profile";
    api.free_result(result);
    request.url = "wss://rta.xboxlive.com/connect"; result = nullptr;
    ASSERT_EQ(api.request(raw, &request, &result), S_OK); ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->outcome, NexusAuthSuccess);
    ASSERT_NE(result->signature, nullptr); EXPECT_EQ(strlen(result->signature), 104u);
    EXPECT_FALSE(result->profile_provenance & NEXUS_AUTH_PROFILE_UNSIGNED_ENDPOINT);
    api.free_result(result);
    for (const auto *url : {"wss://rta.xboxlive.com:444/connect", "ws://rta.xboxlive.com/connect",
            "wss://user@rta.xboxlive.com/connect", "wss://rta.xboxlive.com.example.invalid/connect", "https://notplayfabapi.com", "https://playfabapi.com.example.invalid",
            "https://user@playfabapi.com", "https://playfabapi.com:444", "http://playfabapi.com"})
    {
        request.url = url; result = nullptr;
        ASSERT_EQ(api.request(raw, &request, &result), S_OK); ASSERT_NE(result, nullptr);
        EXPECT_EQ(result->outcome, NexusAuthUnsupported) << url;
        EXPECT_EQ(result->token, nullptr); EXPECT_EQ(result->signature, nullptr);
        api.free_result(result);
    }
}

/* Issue #666: an endpoint configured with neither TokenType nor a signature
 * policy explicitly requires neither a token nor a signature. The provider
 * must complete with the documented E_GAMEUSER_NO_TOKEN_REQUIRED instead of
 * succeeding with a null token. Every request below runs over the in-memory
 * loopback transport fixture: no account, network, backend or game. */
namespace
{
std::string TokenPolicyEndpoints()
{
    return R"({"SignaturePolicies":[{"Version":1,"MaxBodyBytes":1024}],"EndPoints":[)"
           R"({"Protocol":"https","Host":"service.example.invalid","Path":"/api","RelyingParty":"https://service.example.invalid/","TokenType":"JWT","SignaturePolicyIndex":0},)"
           R"({"Protocol":"https","Host":"signature.example.invalid","Path":"/api","RelyingParty":"https://signature.example.invalid/","SignaturePolicyIndex":0},)"
           R"({"Protocol":"https","Host":"none.example.invalid","Path":"/api","RelyingParty":"https://none.example.invalid/"}]})";
}

struct TokenRequestOutcome
{
    HRESULT status = E_PENDING;
    HRESULT resultSize = E_FAIL;
    SIZE_T size = 0;
    std::wstring token, signature;
};

/* One public token request on a manual queue. Completion is dispatched before
 * the waiting status query, because a waiting query only returns after the
 * completion callback has run. */
TokenRequestOutcome RunTokenRequest( XUserImpl &api, XUser *user, bool wide, const char *url )
{
    TokenRequestOutcome outcome;
    IXThreadingImpl *threads = nullptr;
    XTaskQueueHandle queue = nullptr;
    if ( FAILED( QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ) ) )
        return outcome;
    if ( FAILED( threads->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ) ) )
    {
        threads->Release();
        return outcome;
    }
    XAsyncBlock block{};
    block.queue = queue;
    const auto options = XUserGetTokenAndSignatureOptions::None;
    HRESULT started;
    if ( wide )
    {
        const std::wstring wideUrl( url, url + strlen( url ) );
        started = api.XUserGetTokenAndSignatureUtf16Async( user, options, L"GET", wideUrl.c_str(), 0, nullptr, 0,
                                                           nullptr, &block );
    }
    else
        started = api.XUserGetTokenAndSignatureAsync( user, options, "GET", url, 0, nullptr, 0, nullptr, &block );
    EXPECT_EQ( started, S_OK ) << url;
    if ( SUCCEEDED( started ) )
    {
        EXPECT_TRUE( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) ) << url;
        /* Without a completion callback the manual Completion port carries no
         * work and the waiting query returns as soon as the worker completes. */
        outcome.status = threads->XAsyncGetStatus( &block, TRUE );
        outcome.resultSize = threads->XAsyncGetResultSize( &block, &outcome.size );
        if ( SUCCEEDED( outcome.status ) )
        {
            std::vector<BYTE> bytes( outcome.size + 16, 0x7f );
            if ( wide )
            {
                XUserGetTokenAndSignatureUtf16Data *result = nullptr;
                EXPECT_EQ( api.XUserGetTokenAndSignatureUtf16Result( &block, outcome.size, bytes.data(), &result,
                                                                     nullptr ),
                           S_OK );
                if ( result )
                {
                    if ( result->token && result->tokenCount )
                        outcome.token.assign( result->token, result->tokenCount - 1 );
                    if ( result->signature && result->signatureCount )
                        outcome.signature.assign( result->signature, result->signatureCount - 1 );
                }
            }
            else
            {
                XUserGetTokenAndSignatureData *result = nullptr;
                EXPECT_EQ( api.XUserGetTokenAndSignatureResult( &block, outcome.size, bytes.data(), &result, nullptr ),
                           S_OK );
                if ( result )
                {
                    if ( result->token && result->tokenSize )
                        outcome.token.assign( result->token, result->token + result->tokenSize - 1 );
                    if ( result->signature && result->signatureSize )
                        outcome.signature.assign( result->signature, result->signature + result->signatureSize - 1 );
                }
            }
        }
    }
    while ( threads->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ) )
    {
    }
    threads->XTaskQueueCloseHandle( queue );
    threads->Release();
    return outcome;
}

/* Merges the fixture metadata into the production endpoint table and checks
 * the requested entry: the token-bearing entry keeps its JWT token type and
 * policy, the signature-only entry keeps policy without a token type, and the
 * third entry has neither. */
void LoadTokenPolicyEndpoints( XUser *user, const char *tokenUrl, const char *signatureUrl, const char *noneUrl )
{
    const auto metadata = TokenPolicyEndpoints();
    user->initResult = S_OK;
    user->initDone = TRUE;
    ASSERT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( metadata.data() ), metadata.size() ), S_OK );
    endpoint token{}, signature{}, none{};
    ASSERT_EQ( user->GetEndpointInfo( tokenUrl, &token ), S_OK ) << tokenUrl;
    ASSERT_EQ( user->GetEndpointInfo( signatureUrl, &signature ), S_OK ) << signatureUrl;
    ASSERT_EQ( user->GetEndpointInfo( noneUrl, &none ), S_OK ) << noneUrl;
    ASSERT_NE( token.tokenType, nullptr );
    ASSERT_STREQ( WindowsGetStringRawBuffer( token.tokenType, nullptr ), L"JWT" );
    ASSERT_NE( token.policy, nullptr );
    ASSERT_EQ( signature.tokenType, nullptr );
    ASSERT_NE( signature.policy, nullptr );
    ASSERT_EQ( none.tokenType, nullptr );
    ASSERT_EQ( none.policy, nullptr );
}
}

TEST( NexusTokenEndpointPolicy, ExplicitNoTokenNoSignatureEndpointReportsNoTokenRequired )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.currentEndpoints = TokenPolicyEndpoints();
    XUserImpl api( transport );
    auto user = CreateUser( transport );
    LoadTokenPolicyEndpoints( user.get(), "https://service.example.invalid/api", "https://signature.example.invalid/api",
                              "https://none.example.invalid/api" );
    EXPECT_EQ( transport.backendCalls, 0u );
    EXPECT_EQ( transport.httpCalls, 0u );
    EXPECT_EQ( transport.rawCalls.load(), 0u );
    for ( bool wide : { false, true } )
    {
        const auto outcome = RunTokenRequest( api, user.get(), wide, "https://none.example.invalid/api" );
        EXPECT_EQ( outcome.status, E_GAMEUSER_NO_TOKEN_REQUIRED ) << ( wide ? "utf16" : "ansi" );
        EXPECT_EQ( outcome.resultSize, E_GAMEUSER_NO_TOKEN_REQUIRED ) << ( wide ? "utf16" : "ansi" );
        EXPECT_EQ( outcome.size, 0u ) << ( wide ? "utf16" : "ansi" );
    }
    EXPECT_EQ( transport.backendCalls, 0u );
    EXPECT_EQ( transport.rawCalls.load(), 0u );
}

TEST( NexusTokenEndpointPolicy, TokenBearingAndSignatureOnlyEndpointsStillReturnTheirResults )
{
    Apartment apartment;
    SyntheticTransport transport;
    transport.currentEndpoints = TokenPolicyEndpoints();
    XUserImpl api( transport );
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    LoadTokenPolicyEndpoints( user.get(), "https://service.example.invalid/api", "https://signature.example.invalid/api",
                              "https://none.example.invalid/api" );
    transport.rawCalls = 0;
    for ( bool wide : { false, true } )
    {
        const auto where = wide ? "utf16" : "ansi";
        const auto tokenAndSignature = RunTokenRequest( api, user.get(), wide, "https://service.example.invalid/api" );
        EXPECT_EQ( tokenAndSignature.status, S_OK ) << where;
        EXPECT_EQ( tokenAndSignature.resultSize, S_OK ) << where;
        EXPECT_FALSE( tokenAndSignature.token.empty() ) << where;
        EXPECT_EQ( tokenAndSignature.signature.size(), 104u ) << where;

        const auto signatureOnly = RunTokenRequest( api, user.get(), wide, "https://signature.example.invalid/api" );
        EXPECT_EQ( signatureOnly.status, S_OK ) << where;
        EXPECT_EQ( signatureOnly.resultSize, S_OK ) << where;
        EXPECT_TRUE( signatureOnly.token.empty() ) << where;
        EXPECT_EQ( signatureOnly.signature.size(), 104u ) << where;
    }
    EXPECT_NE( transport.rawCalls.load(), 0u );
    EXPECT_EQ( transport.unexpected, 0u );
}

TEST( NexusTokenEndpointPolicy, UnmatchedUrlKeepsTheDocumentedFallbackAudience )
{
    /* The fixture table has no 007-style entry, so this URL matches nothing.
     * The production fallback then keeps the https://<host>/ JWT audience and
     * must not turn into E_GAMEUSER_NO_TOKEN_REQUIRED. */
    Apartment apartment;
    SyntheticTransport transport;
    transport.currentEndpoints = R"({"EndPoints":[{"Protocol":"https","Host":"service.example.invalid","Path":"/api","RelyingParty":"https://service.example.invalid/","TokenType":"JWT"}]})";
    XUserImpl api( transport );
    auto user = CreateUser( transport );
    ASSERT_EQ( user->InitializeNetwork( XUserAddOptions::AddDefaultUserSilently ), S_OK );
    /* The asynchronous user completion marks the sign-in ready; this fixture
     * drives the network phase directly, so mark it here. */
    user->initResult = S_OK;
    user->initDone = TRUE;
    ASSERT_EQ( user->LoadEndpoints( reinterpret_cast<const BYTE *>( transport.currentEndpoints.data() ),
                                    transport.currentEndpoints.size() ),
               S_OK );
    endpoint info{};
    ASSERT_TRUE( FAILED( user->GetEndpointInfo( "https://none.example.invalid/api", &info ) ) );
    ASSERT_EQ( transport.rawCalls.load(), 0u );
    for ( bool wide : { false, true } )
    {
        const auto outcome = RunTokenRequest( api, user.get(), wide, "https://none.example.invalid/api" );
        EXPECT_EQ( outcome.status, S_OK ) << ( wide ? "utf16" : "ansi" );
        EXPECT_FALSE( outcome.token.empty() ) << ( wide ? "utf16" : "ansi" );
        EXPECT_TRUE( outcome.signature.empty() ) << ( wide ? "utf16" : "ansi" );
    }
    EXPECT_GT( transport.rawCalls.load(), 0u );
    EXPECT_EQ( transport.unexpected, 0u );
}
