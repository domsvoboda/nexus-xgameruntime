// SPDX-License-Identifier: MIT
#include "../test_fixtures.h"
#include <windows.h>
#define WIDL_EXPLICIT_AGGREGATE_RETURNS
#include <xsystem.h>
#include <xstore.h>
#include <xasyncprovider.h>
#include <thread>
#include <atomic>
#include <cstring>

TEST( NexusSystem, TracksOnlyOwnedHandlesAndDrainsObservers )
{
    const auto dll = LoadLibraryW( L"xgameruntime.dll" );
    ASSERT_NE( dll, nullptr );
    using Query = HRESULT( WINAPI * )( REFCLSID, REFIID, void ** );
    const auto query = reinterpret_cast<Query>( GetProcAddress( dll, "QueryApiImpl" ) );
    ASSERT_NE( query, nullptr );
    IXSystemImpl5 *system = nullptr;
    IXThreadingImpl *threads = nullptr;
    IXStoreImpl *store = nullptr;
    ASSERT_EQ( query( CLSID_XSystemImpl, __uuidof( IXSystemImpl5 ), reinterpret_cast<void **>( &system ) ), S_OK );
    ASSERT_EQ( query( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
    ASSERT_EQ( query( CLSID_XStoreImpl, __uuidof( IXStoreImpl ), reinterpret_cast<void **>( &store ) ), S_OK );
    struct Events
    {
        IXSystemImpl5 *system;
        unsigned queues = 0, stores = 0;
        HANDLE entered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
        HANDLE gate = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    } events{ system };
    auto callback = []( XSystemHandle handle, XSystemHandleType type, XSystemHandleCallbackReason reason,
                        void *context ) WINAPI {
        auto &e = *static_cast<Events *>( context );
        EXPECT_EQ( !!e.system->XSystemIsHandleValid( handle ), reason == XSystemHandleCallbackReason::Created );
        if ( type == XSystemHandleType::TaskQueue ) ++e.queues;
        if ( type == XSystemHandleType::StoreContext ) ++e.stores;
    };
    EXPECT_FALSE( system->XSystemIsHandleValid( nullptr ) );
    EXPECT_FALSE( system->XSystemIsHandleValid( reinterpret_cast<void *>( -1 ) ) );
    EXPECT_EQ( system->XSystemHandleTrack( callback, &events ), S_OK );
    EXPECT_EQ( system->XSystemHandleTrack( callback, &events ), S_OK );
    XTaskQueueHandle a = nullptr, b = nullptr;
    constexpr auto manual = XTaskQueueDispatchMode::Manual;
    EXPECT_EQ( threads->XTaskQueueCreate( manual, manual, &a ), S_OK );
    EXPECT_EQ( threads->XTaskQueueDuplicateHandle( a, &b ), S_OK );
    threads->XTaskQueueCloseHandle( a );
    threads->XTaskQueueCloseHandle( a );
    EXPECT_FALSE( system->XSystemIsHandleValid( a ) );
    EXPECT_TRUE( system->XSystemIsHandleValid( b ) );
    threads->XTaskQueueCloseHandle( b );
    EXPECT_EQ( events.queues, 4u );
    XStoreContextHandle s = nullptr;
    EXPECT_EQ( store->XStoreCreateContext( nullptr, &s ), S_OK );
    EXPECT_TRUE( system->XSystemIsHandleValid( s ) );
    XTaskQueueRegistrationToken token{};
    EXPECT_EQ( store->XStoreRegisterGameLicenseChanged( s, nullptr, nullptr, []( void * ) WINAPI {}, &token ), S_OK );
    EXPECT_TRUE( store->XStoreUnregisterGameLicenseChanged( s, token, TRUE ) );
    EXPECT_EQ( events.queues, 4u ); // Neither end of the provider's private reference is published.
    store->XStoreCloseContextHandle( s );
    store->XStoreCloseContextHandle( s );
    EXPECT_FALSE( system->XSystemIsHandleValid( s ) );
    EXPECT_EQ( events.stores, 2u );
    auto block = []( XSystemHandle, XSystemHandleType, XSystemHandleCallbackReason, void *context ) WINAPI {
        auto &e = *static_cast<Events *>( context );
        ++e.queues;
        SetEvent( e.entered );
        EXPECT_EQ( WaitForSingleObject( e.gate, 5000 ), WAIT_OBJECT_0 );
    };
    EXPECT_EQ( system->XSystemHandleTrack( block, &events ), S_OK );
    std::thread producer( [&] { EXPECT_EQ( threads->XTaskQueueCreate( manual, manual, &a ), S_OK ); } );
    EXPECT_EQ( WaitForSingleObject( events.entered, 5000 ), WAIT_OBJECT_0 );
    std::atomic<bool> stopped{ false };
    std::thread stop( [&] {
        EXPECT_EQ( system->XSystemHandleTrack( nullptr, nullptr ), S_OK );
        stopped = true;
    } );
    Sleep( 20 );
    EXPECT_FALSE( stopped );
    SetEvent( events.gate );
    producer.join();
    stop.join();
    threads->XTaskQueueCloseHandle( a );
    EXPECT_EQ( events.queues, 5u );
    CloseHandle( events.entered );
    CloseHandle( events.gate );
    store->Release();
    threads->Release();
    system->Release();
    FreeLibrary( dll );
}

TEST( NexusSystem, ProcessQueueReentryAndShutdownRevokeNestedObserver )
{
    auto dll = LoadLibraryW( L"xgameruntime.dll" );
    ASSERT_TRUE( dll );
    using Query = HRESULT( WINAPI * )( REFCLSID, REFIID, void ** );
    auto query = reinterpret_cast<Query>( GetProcAddress( dll, "QueryApiImpl" ) );
    auto shutdown = reinterpret_cast<HRESULT( WINAPI * )()>( GetProcAddress( dll, "UninitializeApiImpl" ) );
    ASSERT_TRUE( query && shutdown );
    IXSystemImpl5 *system{};
    IXThreadingImpl *threads{};
    ASSERT_EQ( query( CLSID_XSystemImpl, __uuidof( IXSystemImpl5 ), reinterpret_cast<void **>( &system ) ), S_OK );
    ASSERT_EQ( query( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &threads ) ), S_OK );
    struct Context
    {
        IXThreadingImpl *threads;
        HRESULT( WINAPI *stop )();
        std::atomic<unsigned> calls{};
        HANDLE entered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
        HANDLE gate = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    } state{ threads, shutdown };
    auto callback = []( XSystemHandle, XSystemHandleType, XSystemHandleCallbackReason, void *p ) WINAPI {
        auto &s = *static_cast<Context *>( p );
        const auto call = ++s.calls;
        if ( call == 1 )
        {
            SetEvent( s.entered );
            EXPECT_EQ( WaitForSingleObject( s.gate, 5000 ), WAIT_OBJECT_0 );
        }
        if ( call == 2 )
        {
            XTaskQueueHandle nested{};
            EXPECT_TRUE( s.threads->XTaskQueueGetCurrentProcessTaskQueue( &nested ) );
            s.threads->XTaskQueueCloseHandle( nested );
            EXPECT_EQ( s.stop(), S_OK );
        }
    };
    ASSERT_EQ( system->XSystemHandleTrack( callback, &state ), S_OK );
    std::thread producer( [&] {
        XTaskQueueHandle a{};
        EXPECT_TRUE( threads->XTaskQueueGetCurrentProcessTaskQueue( &a ) );
        threads->XTaskQueueCloseHandle( a );
    } );
    EXPECT_EQ( WaitForSingleObject( state.entered, 5000 ), WAIT_OBJECT_0 );
    XTaskQueueHandle b{};
    EXPECT_TRUE( threads->XTaskQueueGetCurrentProcessTaskQueue( &b ) );
    threads->XTaskQueueCloseHandle( b );
    SetEvent( state.gate );
    producer.join();
    EXPECT_EQ( state.calls, 4u ); // Two outer creates, nested create and close, no calls after shutdown.
    EXPECT_EQ( system->XSystemHandleTrack( nullptr, nullptr ), S_OK );
    CloseHandle( state.entered );
    CloseHandle( state.gate );
    threads->Release();
    system->Release();
    FreeLibrary( dll );
}

TEST( NexusSystem, ConsoleIdLengthIsOptional )
{
    const auto dll = LoadLibraryW( L"xgameruntime.dll" );
    ASSERT_NE( dll, nullptr );
    using Query = HRESULT( WINAPI * )( REFCLSID, REFIID, void ** );
    const auto query = reinterpret_cast<Query>( GetProcAddress( dll, "QueryApiImpl" ) );
    ASSERT_NE( query, nullptr );
    IXSystemImpl *system = nullptr;
    ASSERT_EQ( query( CLSID_XSystemImpl, __uuidof( IXSystemImpl ), reinterpret_cast<void **>( &system ) ), S_OK );
    char id[40];
    memset( id, '!', sizeof( id ) );
    EXPECT_EQ( system->XSystemGetConsoleId( 38, id, nullptr ), HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER ) );
    EXPECT_EQ( system->XSystemGetConsoleId( 39, id, nullptr ), S_OK );
    EXPECT_EQ( id[38], 0 );
    EXPECT_EQ( id[39], '!' );
    SIZE_T length = 0;
    EXPECT_EQ( system->XSystemGetConsoleId( 39, id, &length ), S_OK );
    EXPECT_EQ( length, 39u );
    system->Release();
    FreeLibrary( dll );
}

TEST( NexusSystem, DesktopAnalyticsWithoutWinRTApartment )
{
    const auto dll = LoadLibraryW( L"xgameruntime.dll" );
    ASSERT_NE( dll, nullptr );
    using Query = HRESULT( WINAPI * )( REFCLSID, REFIID, void ** );
    const auto query = reinterpret_cast<Query>( GetProcAddress( dll, "QueryApiImpl" ) );
    ASSERT_NE( query, nullptr );
    IXSystemAnalyticsImpl *analytics = nullptr;
    ASSERT_EQ(
        query( CLSID_XSystemAnalyticsImpl, __uuidof( IXSystemAnalyticsImpl ), reinterpret_cast<void **>( &analytics ) ),
        S_OK );
    XSystemAnalyticsInfo data{};
    EXPECT_EQ( analytics->XSystemGetAnalyticsInfo( &data ), &data );
    EXPECT_EQ( std::strcmp( data.family, "Windows.Desktop" ), 0 );
    EXPECT_EQ( std::strcmp( data.form, "Desktop" ), 0 );
    EXPECT_GT( data.osVersion.major, 0 );
    EXPECT_EQ( data.osVersion.major, data.hostingOsVersion.major );
    EXPECT_EQ( data.osVersion.build, data.hostingOsVersion.build );
    EXPECT_EQ( data.osVersion.revision, 0 );
    analytics->Release();
    FreeLibrary( dll );
}

TEST( NexusSystem, QueryRejectsNullAndUnknownWithoutStaleOutput )
{
    const auto dll = LoadLibraryW( L"xgameruntime.dll" );
    ASSERT_NE( dll, nullptr );
    using Query = HRESULT( WINAPI * )( REFCLSID, REFIID, void ** );
    const auto query = reinterpret_cast<Query>( GetProcAddress( dll, "QueryApiImpl" ) );
    ASSERT_NE( query, nullptr );
    EXPECT_EQ( query( CLSID_XSystemImpl, __uuidof( IXSystemImpl ), nullptr ), E_POINTER );
    void *value = reinterpret_cast<void *>( 1 );
    const GUID absent{ 0x12345678, 0, 0, {} };
    EXPECT_EQ( query( CLSID_XSystemImpl, absent, &value ), E_NOINTERFACE );
    EXPECT_EQ( value, nullptr );
    value = reinterpret_cast<void *>( 1 );
    EXPECT_EQ( query( absent, __uuidof( IUnknown ), &value ), REGDB_E_CLASSNOTREG );
    EXPECT_EQ( value, nullptr );
    FreeLibrary( dll );
}
