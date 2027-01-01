// SPDX-License-Identifier: MIT
#include "../test_fixtures.h"
#include <xasyncprovider.h>
#include <atomic>
#include <thread>
#include <cstring>
#ifndef E_ILLEGAL_METHOD_CALL
#define E_ILLEGAL_METHOD_CALL _HRESULT_TYPEDEF_( 0x8000000E )
#endif

namespace
{
const char payloadIdentity = 0, wrongIdentity = 0;
struct Payload
{
    IXThreadingImpl *api;
    std::atomic<unsigned> reads{ 0 }, cleanups{ 0 };
};
HRESULT WINAPI PayloadProvider( XAsyncOp op, const XAsyncProviderData *data )
{
    auto payload = static_cast<Payload *>( data->context );
    switch ( op )
    {
    case XAsyncOp::Begin:
        return payload->api->XAsyncSchedule( data->async, 0 );
    case XAsyncOp::DoWork:
        payload->api->XAsyncComplete( data->async, S_OK, sizeof( DWORD ) );
        return E_PENDING;
    case XAsyncOp::GetResult:
    {
        ++payload->reads;
        Sleep( 20 );
        const DWORD value = 0x1234;
        memcpy( data->buffer, &value, sizeof( value ) );
        return S_OK;
    }
    case XAsyncOp::Cleanup:
        ++payload->cleanups;
        return S_OK;
    default:
        return S_OK;
    }
}
struct Fixture
{
    HMODULE module = LoadLibraryW( L"xgameruntime.dll" );
    IXThreadingImpl *api = nullptr;
    XTaskQueueHandle queue = nullptr;
    ~Fixture()
    {
        if ( queue ) api->XTaskQueueCloseHandle( queue );
        if ( api ) api->Release();
        if ( module ) FreeLibrary( module );
    }
    HRESULT Initialize()
    {
        using Query = HRESULT( WINAPI * )( REFCLSID, REFIID, void ** );
        auto query = module ? reinterpret_cast<Query>( GetProcAddress( module, "QueryApiImpl" ) ) : nullptr;
        if ( !query ) return E_FAIL;
        auto hr = query( CLSID_XThreadingImpl, __uuidof( IXThreadingImpl ), reinterpret_cast<void **>( &api ) );
        return FAILED( hr )
                   ? hr
                   : api->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue );
    }
};
}
TEST( NexusAsyncResults, OwnerConsumesBadBuffersOnceWithoutReadingOrWriting )
{
    Fixture fixture;
    ASSERT_EQ( fixture.Initialize(), S_OK );
    for ( bool nullBuffer : { false, true } )
        for ( bool delayedCallback : { false, true } )
        {
            Payload payload{ fixture.api };
            XAsyncBlock async{};
            unsigned callbacks = 0;
            async.queue = fixture.queue;
            async.context = &callbacks;
            if ( delayedCallback ) async.callback = []( XAsyncBlock *a ) WINAPI { ++*static_cast<unsigned *>( a->context ); };
            ASSERT_EQ( fixture.api->XAsyncBegin( &async, &payload, &payloadIdentity, "Payload", PayloadProvider ), S_OK );
            DWORD value = 123;
            SIZE_T used = 42;
            EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, 1, &value, &used ), E_PENDING );
            ASSERT_TRUE( fixture.api->XTaskQueueDispatch( fixture.queue, XTaskQueuePort::Work, 5000 ) );
            EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, nullBuffer ? sizeof( value ) : 1,
                                                    nullBuffer ? nullptr : &value, &used ),
                       nullBuffer ? E_INVALIDARG : HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER ) );
            EXPECT_EQ( payload.cleanups, delayedCallback ? 0u : 1u );
            if ( delayedCallback ) ASSERT_TRUE( fixture.api->XTaskQueueDispatch( fixture.queue, XTaskQueuePort::Completion, 5000 ) );
            EXPECT_EQ( callbacks, delayedCallback ? 1u : 0u );
            EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( value ), &value, &used ),
                       E_ILLEGAL_METHOD_CALL );
            EXPECT_EQ( value, 123u );
            EXPECT_EQ( used, 42u );
            EXPECT_EQ( payload.reads, 0u );
            EXPECT_EQ( payload.cleanups, 1u );
            EXPECT_EQ( fixture.api->XAsyncGetResultSize( &async, &used ), S_OK );
            EXPECT_EQ( used, 0u );
        }
}
TEST( NexusAsyncResults, ForeignIdentityCannotDiscardTheOwnersPayload )
{
    Fixture fixture;
    ASSERT_EQ( fixture.Initialize(), S_OK );
    Payload payload{ fixture.api };
    XAsyncBlock async{};
    async.queue = fixture.queue;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &payload, &payloadIdentity, "Payload", PayloadProvider ), S_OK );
    ASSERT_TRUE( fixture.api->XTaskQueueDispatch( fixture.queue, XTaskQueuePort::Work, 5000 ) );
    ASSERT_EQ( fixture.api->XAsyncGetStatus( &async, TRUE ), S_OK );
    DWORD value = 0;
    EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &wrongIdentity, sizeof( value ), &value, nullptr ), E_INVALIDARG );
    EXPECT_EQ( payload.reads, 0u );
    EXPECT_EQ( payload.cleanups, 0u );
    ASSERT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( value ), &value, nullptr ), S_OK );
    EXPECT_EQ( value, 0x1234u );
    EXPECT_EQ( payload.reads, 1u );
    EXPECT_EQ( payload.cleanups, 1u );
    EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( value ), &value, nullptr ),
               E_ILLEGAL_METHOD_CALL );
}
static void CompetingResultReaders( bool shortSecond )
{
    Fixture fixture;
    ASSERT_EQ( fixture.Initialize(), S_OK );
    Payload payload{ fixture.api };
    XAsyncBlock async{};
    async.queue = fixture.queue;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &payload, &payloadIdentity, "Payload", PayloadProvider ), S_OK );
    ASSERT_TRUE( fixture.api->XTaskQueueDispatch( fixture.queue, XTaskQueuePort::Work, 5000 ) );
    HANDLE start = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    ASSERT_NE( start, nullptr );
    HRESULT results[2] = { E_PENDING, E_PENDING };
    DWORD values[2]{};
    auto read = [&]( unsigned i )
    {
        WaitForSingleObject( start, 5000 );
        results[i] = fixture.api->XAsyncGetResult( &async, &payloadIdentity, i && shortSecond ? 1 : sizeof( DWORD ),
                                                   &values[i], nullptr );
    };
    std::thread first( read, 0 ), second( read, 1 );
    SetEvent( start );
    first.join();
    second.join();
    CloseHandle( start );
    const auto secondResult = shortSecond ? HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER ) : S_OK;
    EXPECT_TRUE( ( results[0] == S_OK && results[1] == E_ILLEGAL_METHOD_CALL ) ||
                 ( results[1] == secondResult && results[0] == E_ILLEGAL_METHOD_CALL ) );
    const bool success = results[0] == S_OK || results[1] == S_OK;
    EXPECT_EQ( payload.reads, success ? 1u : 0u );
    EXPECT_EQ( payload.cleanups, 1u );
    EXPECT_EQ( values[0] + values[1], success ? 0x1234u : 0u );
}
TEST( NexusAsyncResults, ConcurrentResultReadersCannotConsumeTheSamePayloadTwice )
{
    CompetingResultReaders( false );
    CompetingResultReaders( true );
}

namespace
{
struct Deferred
{
    IXThreadingImpl *api;
    XAsyncBlock *async = nullptr;
    std::atomic<unsigned> cancels{ 0 }, cleanups{ 0 };
};
HRESULT WINAPI DeferredProvider( XAsyncOp op, const XAsyncProviderData *data )
{
    auto deferred = static_cast<Deferred *>( data->context );
    switch ( op )
    {
    case XAsyncOp::Begin:
        deferred->async = data->async;
        return S_OK;
    case XAsyncOp::Cancel:
        // Counted only: the termination path completes the call itself.
        ++deferred->cancels;
        return S_OK;
    case XAsyncOp::GetResult:
        memset( data->buffer, 0x5A, data->bufferSize );
        return S_OK;
    case XAsyncOp::Cleanup:
        ++deferred->cleanups;
        return S_OK;
    default:
        return S_OK;
    }
}
}
namespace
{
// Fixture-only bounded query racer. The destructor always joins, so a failed
// assertion can never leave a joinable thread or hang the component run.
struct QueryRacer
{
    IXThreadingImpl *api;
    XAsyncBlock *block;
    std::atomic<bool> running{ true };
    std::atomic<unsigned> probes{ 0 };
    std::thread thread;

    QueryRacer( IXThreadingImpl *api_, XAsyncBlock *block_ ) : api( api_ ), block( block_ ),
        thread( [this] {
            while ( running.load( std::memory_order_acquire ) )
            {
                (void)api->XAsyncGetStatus( block, FALSE );
                probes.fetch_add( 1, std::memory_order_release );
                std::this_thread::yield();
            }
        } )
    {
        while ( probes.load( std::memory_order_acquire ) == 0 )
            std::this_thread::yield();
    }

    unsigned Stop()
    {
        running.store( false, std::memory_order_release );
        if ( thread.joinable() ) thread.join();
        return probes.load();
    }

    ~QueryRacer()
    {
        running.store( false, std::memory_order_release );
        if ( thread.joinable() ) thread.join();
    }
};
}

TEST( NexusAsyncResults, ReusedBlockLateCompletionLeavesANewerCallPending )
{
    // A caller zeroes its block and starts a new call on it while the first
    // call is still pending. The first call must not complete the second.
    Fixture fixture;
    ASSERT_EQ( fixture.Initialize(), S_OK );
    Deferred first{ fixture.api }, second{ fixture.api };
    XAsyncBlock async{};
    async.queue = fixture.queue;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &first, &payloadIdentity, "First", DeferredProvider ), S_OK );
    ASSERT_NE( first.async, nullptr );
    async = XAsyncBlock{};
    async.queue = fixture.queue;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &second, &payloadIdentity, "Second", DeferredProvider ), S_OK );
    ASSERT_NE( second.async, nullptr );

    fixture.api->XAsyncComplete( first.async, S_OK, 0 );
    EXPECT_EQ( first.cleanups, 1u );
    EXPECT_EQ( fixture.api->XAsyncGetStatus( &async, FALSE ), E_PENDING );

    fixture.api->XAsyncComplete( second.async, S_OK, sizeof( DWORD ) );
    ASSERT_EQ( fixture.api->XAsyncGetStatus( &async, TRUE ), S_OK );
    DWORD value = 0;
    ASSERT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( value ), &value, nullptr ), S_OK );
    EXPECT_EQ( value, 0x5A5A5A5Au );
    EXPECT_EQ( second.cleanups, 1u );
}
TEST( NexusAsyncResults, ReusedBlockHandoffRaceCancelsOnlyTheOldCall )
{
    // Query threads run only around API-visible work; the XAsyncBlock itself is
    // never overwritten while a query thread can touch it. Terminal reuse is
    // API-only (XAsyncBegin on a completed block). Cycles cover a terminal
    // transition during the caller to provider handoff and a raw reuse followed
    // by an old-queue termination racing queries of the newer call.
    Fixture fixture;
    ASSERT_EQ( fixture.Initialize(), S_OK );
    XAsyncBlock async{};
    async.queue = fixture.queue;

    // Terminal transition during the handoff while another thread queries.
    Deferred first{ fixture.api };
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &first, &payloadIdentity, "First", DeferredProvider ), S_OK );
    unsigned probes = 0;
    {
        QueryRacer racer( fixture.api, &async );
        fixture.api->XAsyncComplete( first.async, S_OK, 0 );
        probes = racer.Stop();
    }
    EXPECT_GT( probes, 0u );
    EXPECT_EQ( first.cleanups, 1u );

    // Reuse the completed block through the public API, without rewriting it.
    Deferred second{ fixture.api };
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &second, &payloadIdentity, "Second", DeferredProvider ), S_OK );
    EXPECT_EQ( fixture.api->XAsyncGetStatus( &async, FALSE ), E_PENDING );
    {
        QueryRacer racer( fixture.api, &async );
        fixture.api->XAsyncComplete( second.async, S_OK, sizeof( DWORD ) );
        probes = racer.Stop();
    }
    EXPECT_GT( probes, 0u );
    EXPECT_EQ( fixture.api->XAsyncGetStatus( &async, FALSE ), S_OK );
    DWORD value = 0;
    EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( value ), &value, nullptr ), S_OK );
    EXPECT_EQ( value, 0x5A5A5A5Au );
    EXPECT_EQ( second.cleanups, 1u );

    // Raw reuse is performed only while no query thread runs. The newer call is
    // then queried while the older queue terminates and completes.
    XTaskQueueHandle queue = nullptr;
    ASSERT_EQ( fixture.api->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ), S_OK );
    Deferred third{ fixture.api }, fourth{ fixture.api };
    async = XAsyncBlock{};
    async.queue = queue;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &third, &payloadIdentity, "Third", DeferredProvider ), S_OK );
    ASSERT_EQ( fixture.api->XAsyncSchedule( third.async, 0 ), S_OK );
    async = XAsyncBlock{};
    async.queue = fixture.queue;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &fourth, &payloadIdentity, "Fourth", DeferredProvider ), S_OK );
    {
        QueryRacer racer( fixture.api, &async );
        EXPECT_EQ( fixture.api->XTaskQueueTerminate( queue, FALSE, nullptr, nullptr ), S_OK );
        for ( int i = 0; i < 10; ++i )
        {
            fixture.api->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 10 );
            fixture.api->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 10 );
        }
        probes = racer.Stop();
    }
    EXPECT_GT( probes, 0u );
    EXPECT_EQ( third.cancels, 1u );
    EXPECT_EQ( third.cleanups, 1u );
    EXPECT_EQ( fourth.cancels, 0u );
    EXPECT_EQ( fixture.api->XAsyncGetStatus( &async, FALSE ), E_PENDING );

    fixture.api->XAsyncComplete( fourth.async, S_OK, sizeof( DWORD ) );
    EXPECT_EQ( fixture.api->XAsyncGetStatus( &async, FALSE ), S_OK );
    value = 0;
    EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( value ), &value, nullptr ), S_OK );
    EXPECT_EQ( value, 0x5A5A5A5Au );
    EXPECT_EQ( fourth.cleanups, 1u );
    fixture.api->XTaskQueueCloseHandle( queue );
}

namespace
{
struct BlockingCancel
{
    XAsyncBlock *async = nullptr;
    std::atomic<unsigned> cancels{ 0 }, cleanups{ 0 };
    HANDLE entered = nullptr, release = nullptr;
};
HRESULT WINAPI BlockingCancelProvider( XAsyncOp op, const XAsyncProviderData *data )
{
    auto blocked = static_cast<BlockingCancel *>( data->context );
    switch ( op )
    {
    case XAsyncOp::Begin:
        blocked->async = data->async;
        return S_OK;
    case XAsyncOp::Cancel:
        blocked->cancels.fetch_add( 1 );
        SetEvent( blocked->entered );
        if ( WaitForSingleObject( blocked->release, 5000 ) != WAIT_OBJECT_0 ) return E_ABORT;
        return S_OK;
    case XAsyncOp::GetResult:
        memset( data->buffer, 0x5A, data->bufferSize );
        return S_OK;
    case XAsyncOp::Cleanup:
        blocked->cleanups.fetch_add( 1 );
        return S_OK;
    default:
        return S_OK;
    }
}
struct BlockingRead
{
    XAsyncBlock *async = nullptr;
    std::atomic<unsigned> cancels{ 0 }, cleanups{ 0 }, reads{ 0 };
    HANDLE entered = nullptr, release = nullptr;
};
HRESULT WINAPI BlockingReadProvider( XAsyncOp op, const XAsyncProviderData *data )
{
    auto blocked = static_cast<BlockingRead *>( data->context );
    switch ( op )
    {
    case XAsyncOp::Begin:
        blocked->async = data->async;
        return S_OK;
    case XAsyncOp::Cancel:
        blocked->cancels.fetch_add( 1 );
        return S_OK;
    case XAsyncOp::GetResult:
        blocked->reads.fetch_add( 1 );
        SetEvent( blocked->entered );
        if ( WaitForSingleObject( blocked->release, 5000 ) != WAIT_OBJECT_0 ) return E_ABORT;
        memset( data->buffer, 0x5A, data->bufferSize );
        return S_OK;
    case XAsyncOp::Cleanup:
        blocked->cleanups.fetch_add( 1 );
        return S_OK;
    default:
        return S_OK;
    }
}
/* A failed assertion must still release a blocked provider and join, never
 * leave a joinable std::thread to terminate the test process. */
struct JoiningThread
{
    std::thread thread;
    HANDLE release = nullptr;
    void Join()
    {
        if ( release ) SetEvent( release );
        if ( thread.joinable() ) thread.join();
    }
    ~JoiningThread() { Join(); }
};
struct ReentrantCompletion
{
    IXThreadingImpl *api;
    std::atomic<unsigned> callbacks{ 0 };
    HRESULT status = E_FAIL, result = E_FAIL;
    DWORD value = 0;
};
void WINAPI ReenterFromCompletion( XAsyncBlock *block )
{
    auto state = static_cast<ReentrantCompletion *>( block->context );
    state->callbacks.fetch_add( 1 );
    /* Canceling from the completion callback is after a terminal result and
     * must not reach the provider a second time. */
    state->api->XAsyncCancel( block );
    state->status = state->api->XAsyncGetStatus( block, FALSE );
    state->result = state->api->XAsyncGetResult( block, &payloadIdentity, sizeof( DWORD ), &state->value, nullptr );
}
}

TEST( NexusAsyncResults, ConcurrentCancelCompletionAndCallbackReentranceCleanUpOnce )
{
    Fixture fixture;
    ASSERT_EQ( fixture.Initialize(), S_OK );
    BlockingCancel provider;
    provider.entered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    provider.release = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    ASSERT_NE( provider.entered, nullptr );
    ASSERT_NE( provider.release, nullptr );
    ReentrantCompletion callback{ fixture.api };
    XAsyncBlock async{};
    async.queue = fixture.queue;
    async.context = &callback;
    async.callback = ReenterFromCompletion;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &provider, &payloadIdentity, "BlockingCancel",
                                         BlockingCancelProvider ),
               S_OK );
    ASSERT_NE( provider.async, nullptr );
    JoiningThread canceler{ std::thread( [&] { fixture.api->XAsyncCancel( &async ); } ), provider.release };
    ASSERT_EQ( WaitForSingleObject( provider.entered, 5000 ), WAIT_OBJECT_0 );

    /* The provider cancel is still inside its callback while the result
     * completes and the completion callback reads and cancels it. */
    fixture.api->XAsyncComplete( provider.async, S_OK, sizeof( DWORD ) );
    ASSERT_EQ( fixture.api->XAsyncGetStatus( &async, FALSE ), S_OK );
    ASSERT_TRUE( fixture.api->XTaskQueueDispatch( fixture.queue, XTaskQueuePort::Completion, 5000 ) );
    EXPECT_EQ( callback.callbacks, 1u );
    EXPECT_EQ( callback.status, S_OK );
    EXPECT_EQ( callback.result, S_OK );
    EXPECT_EQ( callback.value, 0x5A5A5A5Au );
    EXPECT_EQ( provider.cancels, 1u );
    EXPECT_EQ( provider.cleanups, 0u );

    canceler.Join();
    EXPECT_EQ( provider.cleanups, 1u );
    DWORD value = 0;
    EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( value ), &value, nullptr ),
               E_ILLEGAL_METHOD_CALL );
    EXPECT_EQ( fixture.api->XAsyncGetStatus( &async, FALSE ), S_OK );
    CloseHandle( provider.entered );
    CloseHandle( provider.release );
}

TEST( NexusAsyncResults, CancelDuringResultRetrievalAfterCompletionDoesNotReachProvider )
{
    Fixture fixture;
    ASSERT_EQ( fixture.Initialize(), S_OK );
    BlockingRead provider;
    provider.entered = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    provider.release = CreateEventW( nullptr, TRUE, FALSE, nullptr );
    ASSERT_NE( provider.entered, nullptr );
    ASSERT_NE( provider.release, nullptr );
    XAsyncBlock async{};
    async.queue = fixture.queue;
    ASSERT_EQ( fixture.api->XAsyncBegin( &async, &provider, &payloadIdentity, "BlockingRead",
                                         BlockingReadProvider ),
               S_OK );
    ASSERT_NE( provider.async, nullptr );
    fixture.api->XAsyncComplete( provider.async, S_OK, sizeof( DWORD ) );
    HRESULT result = E_FAIL;
    DWORD value = 0;
    JoiningThread reader{ std::thread( [&]
    {
        result = fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( DWORD ), &value, nullptr );
    } ), provider.release };
    ASSERT_EQ( WaitForSingleObject( provider.entered, 5000 ), WAIT_OBJECT_0 );

    /* GetResult is already inside its provider while Cancel is called on a
     * terminal result. Cancellation must stay a no-op during that overlap. */
    fixture.api->XAsyncCancel( &async );
    EXPECT_EQ( provider.cancels, 0u );
    EXPECT_EQ( provider.cleanups, 0u );
    reader.Join();
    EXPECT_EQ( result, S_OK );
    EXPECT_EQ( value, 0x5A5A5A5Au );
    EXPECT_EQ( provider.reads, 1u );
    EXPECT_EQ( provider.cleanups, 1u );
    DWORD again = 0;
    EXPECT_EQ( fixture.api->XAsyncGetResult( &async, &payloadIdentity, sizeof( again ), &again, nullptr ),
               E_ILLEGAL_METHOD_CALL );
    EXPECT_EQ( provider.reads, 1u );
    CloseHandle( provider.entered );
    CloseHandle( provider.release );
}
