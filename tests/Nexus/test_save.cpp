// SPDX-License-Identifier: MIT
#include <gtest/gtest.h>
#include "../../src/System/XGameSave.h"
#include "../../src/System/User/XUser.h"
#include "../../src/Runtime/Configuration.h"
#include <cstring>
#include <vector>

namespace
{
BOOLEAN CALLBACK IgnoreContainerInfo( const XGameSaveContainerInfo *, void * ) { return FALSE; }
BOOLEAN CALLBACK IgnoreBlobInfo( const XGameSaveBlobInfo *, void * ) { return FALSE; }

class OfflineTransport final : public UserTransport
{
public:
    unsigned calls = 0;
    HRESULT Backend( UINT16, const char *, UINT16, char **out, UINT16 *size ) override
    {
        ++calls;
        *out = nullptr;
        *size = 0;
        return E_ACCESSDENIED;
    }
    HRESULT Http( const WCHAR *, const WCHAR *, char *, const WCHAR *, const WCHAR **, BYTE **out,
                  SIZE_T *size ) override
    {
        ++calls;
        *out = nullptr;
        *size = 0;
        return E_ACCESSDENIED;
    }
    HRESULT HttpRaw( const WCHAR *, const WCHAR *, const WCHAR *, const void *, DWORD, DWORD *status, BYTE **out,
                     SIZE_T *size ) override
    {
        ++calls;
        *status = 403;
        *out = nullptr;
        *size = 0;
        return E_ACCESSDENIED;
    }
};
class SaveFixture : public testing::Test
{
protected:
    OfflineTransport transport;
    XUser *user = nullptr;
    IXGameSaveImpl *save = nullptr;
    IXThreadingImpl *threading = nullptr;
    XGameSaveProviderHandle provider = nullptr;
    XGameSaveContainerHandle container = nullptr;
    XTaskQueueHandle queue = nullptr;
    char scid[40]{};
    void SetUp() override
    {
        static const auto initialized = []
        {
            InitializeLogging();
            return true;
        }();
        ASSERT_EQ( nexus::GetGameConfiguration(), nullptr ); // A real title cannot enter this offline fixture.
        user = new XUser( transport );
        user->ref = 1;
        user->xuid = 42;
        user->initDone = 1;
        user->initResult = S_OK;
        GUID id{};
        ASSERT_EQ( CoCreateGuid( &id ), S_OK );
        WCHAR wide[40]{};
        ASSERT_GT( StringFromGUID2( id, wide, 40 ), 0 );
        ASSERT_EQ( WideCharToMultiByte( CP_UTF8, 0, wide + 1, 36, scid, 39, nullptr, nullptr ), 36 );
        ASSERT_EQ( QueryApiImpl( CLSID_XGameSaveImpl, __uuidof( IXGameSaveImpl ), reinterpret_cast<void **>( &save ) ),
                   S_OK );
        ASSERT_EQ(
            QueryApiImpl( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threading ) ),
            S_OK );
        ASSERT_EQ( save->XGameSaveInitializeProvider( user, scid, FALSE, &provider ), S_OK );
        ASSERT_EQ( save->XGameSaveCreateContainer( provider, "Save", &container ), S_OK );
        ASSERT_EQ(
            threading->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ),
            S_OK );
    }
    void Seed()
    {
        XGameSaveUpdateHandle update = nullptr;
        ASSERT_EQ( save->XGameSaveCreateUpdate( container, "Synthetic save", &update ), S_OK );
        BYTE bytes[] = { 1, 2, 3, 4, 5 };
        EXPECT_EQ( save->XGameSaveSubmitBlobWrite( update, "state.dat", bytes, sizeof( bytes ) ), S_OK );
        EXPECT_EQ( save->XGameSaveSubmitUpdate( update ), S_OK );
        save->XGameSaveCloseUpdate( update );
    }
    void TearDown() override
    {
        EXPECT_EQ( transport.calls, 0u ); // No live service or transport fallback is possible.
        if ( container ) save->XGameSaveCloseContainer( container );
        if ( provider ) save->XGameSaveCloseProvider( provider );
        if ( queue ) threading->XTaskQueueCloseHandle( queue );
        if ( threading ) threading->Release();
        if ( save ) save->Release();
        if ( user ) user->Release();
    }
};
}
TEST_F( SaveFixture, MissingUserAndProviderFailThroughTheirOwnCompletionOnly )
{
    const HRESULT noUser = HRESULT_FROM_WIN32( ERROR_NO_SUCH_LOGON_SESSION );
    XGameSaveProviderHandle out = provider;
    EXPECT_EQ( save->XGameSaveInitializeProvider( nullptr, scid, TRUE, &out ), noUser );
    EXPECT_EQ( out, nullptr );
    out = provider;
    EXPECT_EQ( save->XGameSaveInitializeProvider( nullptr, nullptr, TRUE, &out ), noUser );
    EXPECT_EQ( out, nullptr );
    XAsyncBlock block{};
    unsigned callbacks = 0;
    block.queue = queue;
    block.context = &callbacks;
    block.callback = []( XAsyncBlock *a ) WINAPI { ++*static_cast<unsigned *>( a->context ); };
    INT64 quota = 1;
    EXPECT_TRUE( FAILED( save->XGameSaveInitializeProviderResult( &block, &out ) ) );
    EXPECT_TRUE( FAILED( save->XGameSaveGetRemainingQuotaResult( &block, &quota ) ) );
    EXPECT_TRUE( FAILED( save->XGameSaveDeleteContainerResult( &block ) ) );
    EXPECT_TRUE( FAILED( save->XGameSaveSubmitUpdateResult( &block ) ) );
    ASSERT_EQ( save->XGameSaveInitializeProviderAsync( nullptr, scid, TRUE, &block ), S_OK );
    EXPECT_EQ( threading->XAsyncGetStatus( &block, FALSE ), E_PENDING );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    EXPECT_EQ( callbacks, 1u );
    EXPECT_EQ( save->XGameSaveSubmitUpdateResult( &block ), E_INVALIDARG );
    EXPECT_EQ( save->XGameSaveInitializeProviderResult( &block, &out ), noUser );
    EXPECT_EQ( out, nullptr );
    ASSERT_EQ( save->XGameSaveGetRemainingQuotaAsync( nullptr, &block ), S_OK );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 5000 ) );
    EXPECT_EQ( callbacks, 2u );
    EXPECT_EQ( save->XGameSaveGetRemainingQuotaResult( &block, &quota ), E_GAMERUNTIME_INVALID_HANDLE );
    EXPECT_EQ( quota, 1 );
    ASSERT_EQ( save->XGameSaveGetRemainingQuota( provider, &quota ), S_OK );
    EXPECT_GT( quota, 1 );
}
TEST_F( SaveFixture, LocalBlobPersistsAfterProviderCloseAndReopen )
{
    Seed();
    save->XGameSaveCloseContainer( container );
    container = nullptr;
    save->XGameSaveCloseProvider( provider );
    provider = nullptr;
    ASSERT_EQ( save->XGameSaveInitializeProvider( user, scid, FALSE, &provider ), S_OK );
    ASSERT_EQ( save->XGameSaveCreateContainer( provider, "Save", &container ), S_OK );
    std::vector<BYTE> buffer( 512 );
    UINT32 count = 0;
    ASSERT_EQ( save->XGameSaveReadBlobData( container, nullptr, &count, buffer.size(),
                                            reinterpret_cast<XGameSaveBlob *>( buffer.data() ) ),
               S_OK );
    ASSERT_EQ( count, 1u );
    auto blob = reinterpret_cast<XGameSaveBlob *>( buffer.data() );
    EXPECT_STREQ( blob->info.name, "state.dat" );
    ASSERT_EQ( blob->info.size, 5u );
    const BYTE expected[] = { 1, 2, 3, 4, 5 };
    EXPECT_EQ( memcmp( blob->data, expected, sizeof( expected ) ), 0 );
}
TEST_F( SaveFixture, AsyncReadCanRetrySmallBufferAndReturnsActualBlobCount )
{
    Seed();
    XAsyncBlock async{};
    async.queue = queue;
    ASSERT_EQ( save->XGameSaveReadBlobDataAsync( container, nullptr, 0, &async ), S_OK );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );
    std::vector<BYTE> buffer( 512 );
    UINT32 count = 99;
    EXPECT_TRUE( FAILED(
        save->XGameSaveReadBlobDataResult( &async, 1, reinterpret_cast<XGameSaveBlob *>( buffer.data() ), &count ) ) );
    EXPECT_EQ( count, 0u );
    ASSERT_EQ( save->XGameSaveReadBlobDataResult( &async, buffer.size(),
                                                  reinterpret_cast<XGameSaveBlob *>( buffer.data() ), &count ),
               S_OK );
    ASSERT_EQ( count, 1u );
    auto blob = reinterpret_cast<XGameSaveBlob *>( buffer.data() );
    EXPECT_STREQ( blob->info.name, "state.dat" );
    EXPECT_EQ( blob->info.size, 5u );
}
TEST_F( SaveFixture, EmptyAsyncReadDoesNotNeedAnOpaqueAsyncLayoutOrDummyCallerBuffer )
{
    XAsyncBlock async{};
    async.queue = queue;
    ASSERT_EQ( save->XGameSaveReadBlobDataAsync( container, nullptr, 0, &async ), S_OK );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );
    UINT32 count = 99;
    EXPECT_EQ( save->XGameSaveReadBlobDataResult( &async, 0, nullptr, &count ), S_OK );
    EXPECT_EQ( count, 0u );
}

TEST_F( SaveFixture, WrongAsyncResultTypeDoesNotConsumeOrReinterpretThePayload )
{
    XAsyncBlock async{};
    async.queue = queue;
    ASSERT_EQ( save->XGameSaveGetRemainingQuotaAsync( provider, &async ), S_OK );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    std::vector<BYTE> bytes( 512 );
    UINT32 count = 99;
    EXPECT_EQ( save->XGameSaveReadBlobDataResult( &async, bytes.size(),
                                                  reinterpret_cast<XGameSaveBlob *>( bytes.data() ), &count ),
               E_INVALIDARG );
    EXPECT_EQ( count, 0u );
    INT64 quota = 0;
    ASSERT_EQ( save->XGameSaveGetRemainingQuotaResult( &async, &quota ), S_OK );
    EXPECT_GT( quota, 0 );
}
TEST_F( SaveFixture, RejectedAsyncBeginsReleaseAllRetainedUserReferences )
{
    const auto before = InterlockedCompareExchange( &user->ref, 0, 0 );
    EXPECT_EQ( save->XGameSaveInitializeProviderAsync( user, scid, FALSE, nullptr ), E_INVALIDARG );
    EXPECT_EQ( InterlockedCompareExchange( &user->ref, 0, 0 ), before );
    XAsyncBlock busy{};
    busy.queue = queue;
    ASSERT_EQ( save->XGameSaveGetRemainingQuotaAsync( provider, &busy ), S_OK );
    EXPECT_EQ( save->XGameSaveInitializeProviderAsync( user, scid, FALSE, &busy ), E_INVALIDARG );
    EXPECT_EQ( InterlockedCompareExchange( &user->ref, 0, 0 ), before );
    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    INT64 quota = 0;
    EXPECT_EQ( save->XGameSaveGetRemainingQuotaResult( &busy, &quota ), S_OK );
}

TEST_F( SaveFixture, ReadsTheExistingDecimalUserNamespaceAndLegacyIndexFormat )
{
    char local[2048]{};
    ASSERT_GT( GetEnvironmentVariableA( "LOCALAPPDATA", local, sizeof( local ) ), 0u );
    std::string directory = std::string( local ) + "\\XodusGameSave\\42\\" + scid + "\\53617665";
    ASSERT_TRUE( CreateDirectoryA( directory.c_str(), nullptr ) );
    auto write = []( const std::string &path, const char *bytes, DWORD size )
    {
        auto file = CreateFileA( path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr );
        if ( file == INVALID_HANDLE_VALUE ) return false;
        DWORD written = 0;
        const bool result =
            WriteFile( file, bytes, size, &written, nullptr ) && written == size && FlushFileBuffers( file );
        CloseHandle( file );
        return result;
    };
    constexpr char index[] =
        "display 4c6567616379\ntime 1760000000\nremote -\ndirty 1\nrevision 7\nblob 73746174652e646174 4 -\n";
    ASSERT_TRUE( write( directory + "\\index", index, sizeof( index ) - 1 ) );
    ASSERT_TRUE( write( directory + "\\b_73746174652e646174", "past", 4 ) );
    save->XGameSaveCloseContainer( container );
    container = nullptr;
    save->XGameSaveCloseProvider( provider );
    provider = nullptr;
    ASSERT_EQ( save->XGameSaveInitializeProvider( user, scid, FALSE, &provider ), S_OK );
    ASSERT_EQ( save->XGameSaveCreateContainer( provider, "Save", &container ), S_OK );
    std::vector<BYTE> buffer( 512 );
    UINT32 count = 0;
    ASSERT_EQ( save->XGameSaveReadBlobData( container, nullptr, &count, buffer.size(),
                                            reinterpret_cast<XGameSaveBlob *>( buffer.data() ) ),
               S_OK );
    ASSERT_EQ( count, 1u );
    auto blob = reinterpret_cast<XGameSaveBlob *>( buffer.data() );
    EXPECT_STREQ( blob->info.name, "state.dat" );
    ASSERT_EQ( blob->info.size, 4u );
    EXPECT_EQ( memcmp( blob->data, "past", 4 ), 0 );
}

TEST_F( SaveFixture, AsyncSubmitSurvivesImmediateCloseOfUpdateAndContainer )
{
    XGameSaveUpdateHandle update = nullptr;
    ASSERT_EQ( save->XGameSaveCreateUpdate( container, "Async closed update", &update ), S_OK );
    std::vector<BYTE> primary( 4096 );
    for ( size_t i = 0; i < primary.size(); ++i ) primary[i] = static_cast<BYTE>( ( i * 31 + 7 ) & 0xFF );
    BYTE secondary[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x42, 0x19, 0x80, 0x01 };
    ASSERT_EQ( save->XGameSaveSubmitBlobWrite( update, "primary.dat", primary.data(), primary.size() ), S_OK );
    ASSERT_EQ( save->XGameSaveSubmitBlobWrite( update, "secondary.dat", secondary, sizeof( secondary ) ), S_OK );

    XAsyncBlock async{};
    async.queue = queue;
    ASSERT_EQ( save->XGameSaveSubmitUpdateAsync( update, &async ), S_OK );

    // Close both handles before the manual work port executes submit_update().
    save->XGameSaveCloseUpdate( update );
    update = nullptr;
    save->XGameSaveCloseContainer( container );
    container = nullptr;
    EXPECT_EQ( threading->XAsyncGetStatus( &async, FALSE ), E_PENDING );

    // Churn heap allocations of matching sizes so any dangling handle, name,
    // or payload pointers are clobbered before DoWork runs.
    {
        const size_t sizes[] = { 16, 32, 48, 64, 256, 4096 };
        std::vector<std::vector<BYTE>> poison;
        for ( size_t sz : sizes )
            for ( int rep = 0; rep < 8; ++rep ) poison.emplace_back( sz, static_cast<BYTE>( 0xA5 ) );
    }

    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );
    ASSERT_EQ( save->XGameSaveSubmitUpdateResult( &async ), S_OK );

    // Reopen the container and verify both blobs were written uncorrupted.
    ASSERT_EQ( save->XGameSaveCreateContainer( provider, "Save", &container ), S_OK );
    const char *names[] = { "primary.dat", "secondary.dat" };
    std::vector<BYTE> buffer( 8192 );
    UINT32 count = 2;
    ASSERT_EQ( save->XGameSaveReadBlobData( container, names, &count, buffer.size(),
                                            reinterpret_cast<XGameSaveBlob *>( buffer.data() ) ),
               S_OK );
    ASSERT_EQ( count, 2u );
    auto blobs = reinterpret_cast<XGameSaveBlob *>( buffer.data() );
    EXPECT_STREQ( blobs[0].info.name, "primary.dat" );
    ASSERT_EQ( blobs[0].info.size, primary.size() );
    EXPECT_EQ( memcmp( blobs[0].data, primary.data(), primary.size() ), 0 );
    EXPECT_STREQ( blobs[1].info.name, "secondary.dat" );
    ASSERT_EQ( blobs[1].info.size, sizeof( secondary ) );
    EXPECT_EQ( memcmp( blobs[1].data, secondary, sizeof( secondary ) ), 0 );
}

TEST_F( SaveFixture, AsyncReadSurvivesImmediateCloseOfContainer )
{
    Seed();
    const char *names[] = { "state.dat" };
    XAsyncBlock async{};
    async.queue = queue;
    ASSERT_EQ( save->XGameSaveReadBlobDataAsync( container, names, 1, &async ), S_OK );

    // Close the container before the manual work port executes prepare_read().
    save->XGameSaveCloseContainer( container );
    container = nullptr;
    EXPECT_EQ( threading->XAsyncGetStatus( &async, FALSE ), E_PENDING );

    // Churn heap allocations so any dangling container/name pointers are
    // clobbered before DoWork runs.
    {
        const size_t sizes[] = { 16, 32, 48, 64 };
        std::vector<std::vector<BYTE>> poison;
        for ( size_t sz : sizes )
            for ( int rep = 0; rep < 8; ++rep ) poison.emplace_back( sz, static_cast<BYTE>( 0xA5 ) );
    }

    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );

    std::vector<BYTE> buffer( 512 );
    UINT32 count = 99;
    ASSERT_EQ( save->XGameSaveReadBlobDataResult( &async, buffer.size(),
                                                  reinterpret_cast<XGameSaveBlob *>( buffer.data() ), &count ),
               S_OK );
    ASSERT_EQ( count, 1u );
    auto blob = reinterpret_cast<XGameSaveBlob *>( buffer.data() );
    EXPECT_STREQ( blob->info.name, "state.dat" );
    ASSERT_EQ( blob->info.size, 5u );
    const BYTE expected[] = { 1, 2, 3, 4, 5 };
    EXPECT_EQ( memcmp( blob->data, expected, sizeof( expected ) ), 0 );
}

TEST_F( SaveFixture, BlobWriteWhileAsyncSubmitInFlightReturnsPending )
{
    XGameSaveUpdateHandle update = nullptr;
    ASSERT_EQ( save->XGameSaveCreateUpdate( container, "In-flight update", &update ), S_OK );
    BYTE initial[] = { 10, 20, 30, 40 };
    ASSERT_EQ( save->XGameSaveSubmitBlobWrite( update, "first.dat", initial, sizeof( initial ) ), S_OK );

    XAsyncBlock async{};
    async.queue = queue;
    ASSERT_EQ( save->XGameSaveSubmitUpdateAsync( update, &async ), S_OK );
    ASSERT_EQ( threading->XAsyncGetStatus( &async, FALSE ), E_PENDING );

    BYTE late[] = { 99, 98, 97 };
    EXPECT_EQ( save->XGameSaveSubmitBlobWrite( update, "second.dat", late, sizeof( late ) ), E_PENDING );

    ASSERT_TRUE( threading->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_EQ( threading->XAsyncGetStatus( &async, TRUE ), S_OK );
    ASSERT_EQ( save->XGameSaveSubmitUpdateResult( &async ), S_OK );
    save->XGameSaveCloseUpdate( update );

    std::vector<BYTE> buffer( 512 );
    UINT32 count = 0;
    ASSERT_EQ( save->XGameSaveReadBlobData( container, nullptr, &count, buffer.size(),
                                            reinterpret_cast<XGameSaveBlob *>( buffer.data() ) ),
               S_OK );
    ASSERT_EQ( count, 1u );
    auto blob = reinterpret_cast<XGameSaveBlob *>( buffer.data() );
    EXPECT_STREQ( blob->info.name, "first.dat" );
    ASSERT_EQ( blob->info.size, sizeof( initial ) );
    EXPECT_EQ( memcmp( blob->data, initial, sizeof( initial ) ), 0 );
}

TEST_F( SaveFixture, NullHandlesReportInvalidHandleAndProviderChoiceIsExclusive )
{
    EXPECT_EQ( save->XGameSaveGetContainerInfo( nullptr, "Save", nullptr, IgnoreContainerInfo ),
               E_GAMERUNTIME_INVALID_HANDLE );
    EXPECT_EQ( save->XGameSaveEnumerateContainerInfo( nullptr, nullptr, IgnoreContainerInfo ),
               E_GAMERUNTIME_INVALID_HANDLE );
    EXPECT_EQ( save->XGameSaveEnumerateContainerInfoByName( nullptr, "Sa", nullptr, IgnoreContainerInfo ),
               E_GAMERUNTIME_INVALID_HANDLE );
    EXPECT_EQ( save->XGameSaveEnumerateBlobInfo( nullptr, nullptr, IgnoreBlobInfo ),
               E_GAMERUNTIME_INVALID_HANDLE );
    EXPECT_EQ( save->XGameSaveEnumerateBlobInfoByName( nullptr, "st", nullptr, IgnoreBlobInfo ),
               E_GAMERUNTIME_INVALID_HANDLE );

    /* A real provider and container remain usable, and the measured Windows
     * error order still rejects a missing callback only after a valid handle. */
    Seed();
    EXPECT_EQ( save->XGameSaveGetContainerInfo( provider, "Save", nullptr, IgnoreContainerInfo ), S_OK );
    EXPECT_EQ( save->XGameSaveEnumerateBlobInfo( container, nullptr, IgnoreBlobInfo ), S_OK );
    EXPECT_EQ( save->XGameSaveGetContainerInfo( provider, "Save", nullptr, nullptr ), E_INVALIDARG );
    EXPECT_EQ( save->XGameSaveEnumerateBlobInfo( container, nullptr, nullptr ), E_INVALIDARG );

    /* SetUp already selected connected storage. The file-based family must be
     * refused before examining its arguments, as on Windows. */
    INT64 quota = 1234;
    IXGameSaveImpl3 *files = nullptr;
    ASSERT_EQ( QueryApiImpl( CLSID_XGameSaveImpl, IID_IXGameSaveImpl3, reinterpret_cast<void **>( &files ) ), S_OK );
    EXPECT_EQ( files->XGameSaveFilesGetRemainingQuota( user, scid, &quota ), ( HRESULT )0x8083000F );
    files->Release();
    EXPECT_EQ( quota, 1234 );
    EXPECT_EQ( save->XGameSaveGetRemainingQuota( provider, &quota ), S_OK );
}
