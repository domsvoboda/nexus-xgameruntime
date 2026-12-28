// SPDX-License-Identifier: MIT
// Closed transports and synthetic local peers only. Never calls XUserAdd.
#include "../../src/System/GameInvite/Events.h"
#include "../../src/System/GameInvite/Network.h"
#include "../../src/System/GameInvite/Dialog.h"
#include "../../src/System/XGameUi.h"
#include "../../src/System/GameInvite/PlayerPicker.h"
#include <thread>
#include <cstdio>
#include <string>
#include <vector>
using namespace nexus::invites;
static unsigned checks, failures;
#define CHECK(label, expression) do { ++checks; if ( !( expression ) ) { ++failures; printf( "FAIL %s line=%u\n", label, __LINE__ ); } } while ( 0 )
static const char id[] = "12345678-1234-1234-1234-123456789abc";
static const char scid[] = "87654321-4321-4321-4321-cba987654321";
static const char uri[] = "ms-xbl-multiplayer://inviteHandleAccept?handle=12345678-1234-1234-1234-123456789abc&invitedXuid=42&senderXuid=43&context=";
struct Closed final : Transport { unsigned calls = 0; HRESULT Exchange( const std::vector<std::string> &, std::vector<std::string> & ) noexcept override { ++calls; return E_ACCESSDENIED; } };
struct Network final : NetworkTransport
{
    struct Call { std::string method, url, body, contract; };
    std::vector<Call> calls;
    std::string activity = "{\"userActivities\":[{\"userId\":\"42\",\"activities\":[{\"titleId\":123,\"connectionString\":\"actual synthetic activity\",\"maxPlayers\":4,\"currentPlayers\":1}]}]}";
    std::string answer = "{\"id\":\"12345678-1234-1234-1234-123456789abc\"}";
    DWORD code = 201, queryCode = 200;
    HRESULT result = S_OK, queryResult = S_OK;
    HRESULT Request( XUserHandle, const char *method, const std::string &url, const std::string &body, const char *contract, DWORD &status, std::string &reply ) noexcept override
    {
        const bool query = url.ends_with( "/activities/query" );
        calls.push_back( { method, url, body, contract } ); status = query ? queryCode : code; reply = query ? activity : answer; return query ? queryResult : result;
    }
};
struct Seen { unsigned accepted = 0, pending = 0, protocol = 0, modernAccepted = 0, modernPending = 0; std::string last; };
static void CALLBACK Accepted( void *context, const char *text ) { auto &seen = *static_cast<Seen *>( context ); ++seen.accepted; seen.last = text; }
static void CALLBACK Pending( void *context, const char *text ) { auto &seen = *static_cast<Seen *>( context ); ++seen.pending; seen.last = text; }
static void CALLBACK Protocol( void *context, const char *text ) { auto &seen = *static_cast<Seen *>( context ); ++seen.protocol; seen.last = text; }
static void CALLBACK Modern( void *context, const XGameActivationInfo *info ) { auto &seen = *static_cast<Seen *>( context ); if ( info->type == XGameActivationType::PendingGameInvite ) ++seen.modernPending; else if ( info->type == XGameActivationType::AcceptedGameInvite ) ++seen.modernAccepted; else ++failures; seen.last = info->inviteUri; }
static void Drain( XTaskQueueHandle queue ) { for ( unsigned i = 0; i < 10000 && x_threading_impl->XTaskQueueDispatch( queue, XTaskQueuePort::Completion, 0 ); ++i ) {} }
struct Self { Events *events; XTaskQueueRegistrationToken token{}; bool called = false; };
static void CALLBACK SelfUnregister( void *context, const char * ) { auto &self = *static_cast<Self *>( context ); self.called = true; CHECK( "self-wait-does-not-deadlock", !self.events->Unregister( EventKind::Accepted, self.token, TRUE ) ); }
static void Callbacks()
{
    Closed closed; Events events( closed, false ); XTaskQueueHandle queue = nullptr;
    CHECK( "create-real-manual-queue", x_threading_impl->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::Manual, &queue ) == S_OK );
    Seen seen; XTaskQueueRegistrationToken accepted{}, pending{}, modern{}, protocol{}, invalid{ 99 };
    CHECK( "null-callback-rejected", events.Register( EventKind::Accepted, queue, &seen, {}, &invalid ) == E_INVALIDARG && !invalid.token );
    CHECK( "null-token-rejected", events.Register( EventKind::Accepted, queue, &seen, { Accepted }, nullptr ) == E_INVALIDARG );
    CHECK( "accepted-registration", events.Register( EventKind::Accepted, queue, &seen, { Accepted }, &accepted ) == S_OK && accepted.token );
    CHECK( "pending-registration", events.Register( EventKind::Pending, queue, &seen, { Pending }, &pending ) == S_OK && pending.token != accepted.token );
    CHECK( "modern-registration", events.Register( EventKind::Activation, queue, &seen, { nullptr, Modern }, &modern ) == S_OK );
    CHECK( "protocol-registration", events.Register( EventKind::Protocol, queue, &seen, { nullptr, nullptr, Protocol }, &protocol ) == S_OK );
    CHECK( "wrong-family-token-rejected", !events.Unregister( EventKind::Pending, accepted, TRUE ) );
    events.Deliver( uri, true ); CHECK( "no-inline-callback", !seen.pending && !seen.modernPending ); Drain( queue );
    CHECK( "pending-routed", seen.pending == 1 && seen.modernPending == 1 && !seen.accepted && !seen.protocol );
    events.Deliver( uri, true ); Drain( queue ); CHECK( "duplicate-pending-suppressed", seen.pending == 1 );
    events.Deliver( uri, false ); Drain( queue ); CHECK( "accepted-routed", seen.accepted == 1 && seen.protocol == 1 && seen.modernAccepted == 1 && seen.pending == 1 ); CHECK( "exact-uri", seen.last == uri );
    Seen late; XTaskQueueRegistrationToken lateToken{};
    CHECK( "late-registration", events.Register( EventKind::Accepted, queue, &late, { Accepted }, &lateToken ) == S_OK ); Drain( queue ); CHECK( "cold-start-replay", late.accepted == 1 && late.last == uri );
    CHECK( "late-unregister", events.Unregister( EventKind::Accepted, lateToken, TRUE ) );
    events.Deliver( std::string( uri ) + "next", true ); CHECK( "pending-unregister-queued", events.Unregister( EventKind::Pending, pending, TRUE ) ); Drain( queue ); CHECK( "removed-callback-not-called", seen.pending == 1 );
    Self self{ &events }; CHECK( "self-registration", events.Register( EventKind::Accepted, queue, &self, { SelfUnregister }, &self.token ) == S_OK ); Drain( queue ); CHECK( "self-called", self.called );
    for ( unsigned i = 0; i < 128; ++i ) { events.Deliver( std::string( uri ) + std::to_string( i ), false ); Drain( queue ); }
    CHECK( "repeated-accepts-are-events", seen.accepted == 129 && seen.protocol == 129 && seen.modernAccepted == 129 );
    CHECK( "accepted-unregister", events.Unregister( EventKind::Accepted, accepted, TRUE ) ); CHECK( "modern-unregister", events.Unregister( EventKind::Activation, modern, TRUE ) ); CHECK( "protocol-unregister", events.Unregister( EventKind::Protocol, protocol, TRUE ) );
    CHECK( "invalid-unregister", !events.Unregister( EventKind::Accepted, accepted, TRUE ) );
    CHECK( "no-network-in-closed-fixture", !closed.calls ); x_threading_impl->XTaskQueueCloseHandle( queue );
}
static void PlayerSelections()
{
    UINT64 ids[]{ 41, 42, 43 }, initial[]{ 42, 43 }, bad[]{ 42, 42 }, other = 88;
    PlayerPicker picker;
    CHECK( "players-prepare", picker.Prepare( "Team", 3, ids, 2, initial, 1, 2 ) );
    picker.present[1] = id;
    CHECK( "players-copy", ( picker.present == std::vector<std::string>{ "present-players-v1", id, "Team", "1", "2", "41,42,43", "42,43" } ) );
    CHECK( "players-no-duplicates", !PlayerPicker{}.Prepare( "", 2, bad, 0, nullptr, 0, 1 ) );
    CHECK( "players-no-foreign-preselection", !PlayerPicker{}.Prepare( "", 3, ids, 1, &other, 0, 2 ) );
    CHECK( "players-no-duplicate-preselection", !PlayerPicker{}.Prepare( "", 3, ids, 2, bad, 0, 2 ) );
    CHECK( "players-no-overselection", !PlayerPicker{}.Prepare( "", 3, ids, 2, initial, 0, 1 ) );
    CHECK( "players-minimum-reachable", !PlayerPicker{}.Prepare( "", 3, ids, 0, nullptr, 4, 5 ) );
    CHECK( "players-maximum-larger-than-list", PlayerPicker{}.Prepare( "", 3, ids, 0, nullptr, 0, 10 ) );
    CHECK( "players-no-truncation", !PlayerPicker{}.Prepare( std::string( 8193, 'a' ).c_str(), 3, ids, 0, nullptr, 0, 1 ) );
    CHECK( "players-no-invalid-utf8", !PlayerPicker{}.Prepare( "\xff", 3, ids, 0, nullptr, 0, 1 ) );
    CHECK( "players-no-control", !PlayerPicker{}.Prepare( "\xc2\x81", 3, ids, 0, nullptr, 0, 1 ) );
    std::vector<UINT64> output;
    for ( auto invalid : { "", "88", "41,41", "41,42,43", "042", "42,", ",42", "42x", "18446744073709551616" } )
        CHECK( "players-validate-result", FAILED( picker.Decode( invalid, output ) ) && output.empty() );
    struct Peer final : Transport
    {
        std::vector<std::string> ops;
        HRESULT show = S_OK, select = S_OK, firstHello = S_OK;
        HRESULT Exchange( const std::vector<std::string> &request, std::vector<std::string> &reply ) noexcept override
        {
            ops.push_back( request[0] );
            if ( request[0] == "hello" && ops.size() == 1 ) return firstHello;
            if ( request[0] == "present-players-v1" ) return show;
            if ( request[0] == "selection-players-v1" ) { reply = { "43,41" }; return select; }
            return S_OK;
        }
    } peer;
    auto active = [] { return true; };
    CHECK( "players-select", picker.Run( peer, 42, 123, active, output ) == S_OK && ( output == std::vector<UINT64>{ 43, 41 } ) );
    CHECK( "players-no-send", ( peer.ops == std::vector<std::string>{ "hello", "present-players-v1", "selection-players-v1" } ) );
    peer.ops.clear(); peer.show = E_NOTIMPL;
    CHECK( "players-old-peer-no-fallback", picker.Run( peer, 42, 123, active, output ) == E_NOTIMPL && peer.ops.size() == 2 );
    peer.ops.clear(); peer.show = S_OK; peer.select = E_ABORT;
    CHECK( "players-cancel", picker.Run( peer, 42, 123, active, output ) == E_ABORT && peer.ops.back() == "cancel-players-v1" );
    peer.ops.clear();
    CHECK( "players-user-change", picker.Run( peer, 42, 123, [&] { return peer.ops.size() < 2; }, output ) == E_ABORT && peer.ops.back() == "cancel-players-v1" );
    peer.ops.clear(); peer.firstHello = E_PENDING; peer.select = S_OK;
    CHECK( "identity-pending-retry-hello-only", picker.Run( peer, 42, 123, active, output ) == S_OK && ( peer.ops == std::vector<std::string>{ "hello", "hello", "present-players-v1", "selection-players-v1" } ) );
    peer.ops.clear();
    CHECK( "identity-cancel-while-pending", PickerHello( peer, 42, 123, [&] { return peer.ops.empty(); } ) == E_ABORT && peer.ops.size() == 1 );
    peer.ops.clear();
    CHECK( "identity-timeout-no-presentation", PickerHello( peer, 42, 123, active, 50 ) == HRESULT_FROM_WIN32( ERROR_TIMEOUT ) && peer.ops.size() == 1 );
    peer.ops.clear(); peer.firstHello = E_ACCESSDENIED;
    CHECK( "identity-denied-no-retry", picker.Run( peer, 42, 123, active, output ) == E_ACCESSDENIED && peer.ops.size() == 1 );
    XTaskQueueHandle queue{};
    CHECK( "players-queue", x_threading_impl->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ) == S_OK );
    XGameUiImpl ui;
    for ( const bool empty : { false, true } )
    {
        XAsyncBlock async{}; async.queue = queue;
        auto values = std::make_shared<std::vector<UINT64>>();
        if ( !empty ) *values = { 43, 41 };
        CHECK( "players-schedule", ScheduleDialog( &async, false, []( const auto & ) { return S_OK; }, values ) == S_OK );
        UINT32 count = 9, used = 9; UINT64 result[]{ 0, 0, 99 };
        CHECK( "players-pending", ui.XGameUiShowPlayerPickerResultCount( &async, &count ) == E_PENDING && !count );
        CHECK( "players-dispatch", x_threading_impl->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 1000 ) );
        CHECK( "players-ready", x_threading_impl->XAsyncGetStatus( &async, TRUE ) == S_OK );
        CHECK( "players-type", ShowInviteResult( &async ) == E_INVALIDARG );
        CHECK( "players-count", ui.XGameUiShowPlayerPickerResultCount( &async, &count ) == S_OK && count == values->size() );
        if ( !empty )
        {
            CHECK( "players-too-small", ui.XGameUiShowPlayerPickerResult( &async, 1, result, &used ) == E_NOT_SUFFICIENT_BUFFER && !used && !result[0] );
            CHECK( "players-null", ui.XGameUiShowPlayerPickerResult( &async, 3, nullptr, nullptr ) == E_INVALIDARG );
        }
        CHECK( "players-result", ui.XGameUiShowPlayerPickerResult( &async, empty ? 0 : 3, empty ? nullptr : result, &used ) == S_OK && used == count && result[2] == 99 && ( empty || ( result[0] == 43 && result[1] == 41 ) ) );
        CHECK( "players-consumed", FAILED( ui.XGameUiShowPlayerPickerResult( &async, 3, result, nullptr ) ) );
    }
    x_threading_impl->XTaskQueueCloseHandle( queue );
}
static void GroupInvites()
{
    const std::vector<std::string> session{ scid, "room", "live-session", "///text", "context" };
    InviteProgress progress;
    struct GroupNetwork final : NetworkTransport
    {
        Network stub;
        unsigned failAt = 0;
        HRESULT Request( XUserHandle user, const char *method, const std::string &url, const std::string &body,
                         const char *contract, DWORD &status, std::string &reply ) noexcept override
        {
            const auto hr = stub.Request( user, method, url, body, contract, status, reply );
            if ( stub.calls.size() == failAt ) { status = 403; return E_ACCESSDENIED; }
            return hr;
        }
    } network;
    auto &calls = network.stub.calls;
    auto send = [&]( bool activity, const std::string &csv, bool many = true, size_t stopAt = SIZE_MAX ) {
        calls.clear();
        return SendPickerSelection( network, nullptr, 42, 123, session, activity, many, csv,
                                    [&] { return calls.size() < stopAt; }, progress );
    };
    for ( const bool activity : { false, true } )
    {
        for ( auto invalid : { "", "0", "43,42", "43,43", "43,", ",43", "43,,44", "43, 44", "43,+44", "43,044", "43,18446744073709551616" } )
            CHECK( "group-no-partial-malformed", send( activity, invalid ) == E_INVALIDARG && calls.empty() && !progress.accepted && !progress.attempted );
        CHECK( "group-no-legacy-truncation", send( activity, "43,44", false ) == E_INVALIDARG && calls.empty() );
        CHECK( "group-legacy-single", send( activity, "43", false ) == S_OK && progress.attempted == 1 && progress.accepted == 1 );
        CHECK( "group-pre-cancel", send( activity, "43,44", true, 0 ) == E_ABORT && calls.empty() && !progress.attempted );
    }
    CHECK( "mpsd-one-per-person", send( false, "43,44,45" ) == S_OK && calls.size() == 3 && progress.accepted == 3 && progress.attempted == 3 );
    for ( size_t i = 0; i < calls.size(); ++i )
        CHECK( "mpsd-preserve-session-order", calls[i].url.ends_with( "/handles" ) && calls[i].body.find( "\"invitedXuid\":\"" + std::to_string( 43 + i ) + "\"" ) != std::string::npos && calls[i].body.find( "live-session" ) != std::string::npos && calls[i].body.find( "///text" ) != std::string::npos );
    network.failAt = 2;
    CHECK( "mpsd-partial-no-replay", send( false, "43,44,45" ) == E_ACCESSDENIED && calls.size() == 3 && progress.attempted == 3 && progress.accepted == 2 && calls.back().body.find( "\"45\"" ) != std::string::npos );
    CHECK( "mpa-batch-rejected-no-retry", send( true, "43,44,45" ) == E_ACCESSDENIED && calls.size() == 2 && progress.attempted == 3 && !progress.accepted );
    network.failAt = 0;
    CHECK( "mpsd-stop-between-handles", send( false, "43,44,45", true, 1 ) == E_ABORT && calls.size() == 1 && progress.attempted == 1 && progress.accepted == 1 );
    CHECK( "mpa-stop-after-query", send( true, "43,44", true, 1 ) == E_ABORT && calls.size() == 1 && !progress.attempted && !progress.accepted );
    CHECK( "mpa-one-batch", send( true, "43,44,45" ) == S_OK && calls.size() == 2 && progress.attempted == 3 && progress.accepted == 3 && calls[0].url.ends_with( "/activities/query" ) && calls[1].url.ends_with( "/invites" ) && calls[1].body == R"({"connectionString":"actual synthetic activity","invitedUsers":["43","44","45"]})" );
    std::string csv;
    for ( unsigned i = 0; i < 1365; ++i ) csv += std::to_string( 10000 + i ) + ',';
    csv += "99";
    CHECK( "group-exact-wire-limit", csv.size() == 8192 && send( true, csv ) == S_OK && progress.accepted == 1366 );
    CHECK( "group-no-oversize-truncation", send( true, csv + "9" ) == E_INVALIDARG && calls.empty() );
    network.stub.activity = R"({"userActivities":[]})";
    CHECK( "mpa-picker-needs-real-connection", send( true, "43,44" ) == E_ACCESSDENIED && calls.size() == 1 && !progress.attempted );
}
static void Requests()
{
    GroupInvites();
    PlayerSelections();
    const std::vector<std::string> session{ scid, "lobby", "actual-session", "", "opaque context" };
    Network network;
    CHECK( "actual-mpsd-shape", SendNetworkInvite( network, nullptr, 123, session, "43" ) == S_OK );
    CHECK( "one-post-no-retry", network.calls.size() == 1 && network.calls[0].method == "POST" && network.calls[0].url == "https://sessiondirectory.xboxlive.com/handles" && network.calls[0].contract == "107" );
    CHECK( "real-session-ref-not-guessed", network.calls[0].body.find( "actual-session" ) != std::string::npos && network.calls[0].body.find( "\"invitedXuid\":\"43\"" ) != std::string::npos );
    network.calls.clear(); CHECK( "bad-user-before-request", FAILED( SendNetworkInvite( network, nullptr, 123, session, "../escape" ) ) && network.calls.empty() );
    network.code = 403; CHECK( "denied-is-not-success", FAILED( SendNetworkInvite( network, nullptr, 123, session, "43" ) ) && network.calls.size() == 1 );
    network.calls.clear(); network.code = 201; network.answer = "{}"; CHECK( "missing-handle-is-not-success", FAILED( SendNetworkInvite( network, nullptr, 123, session, "43" ) ) && network.calls.size() == 1 );
    network.calls.clear(); network.code = 204;
    CHECK( "actual-mpa-activity", SendActivityInvite( network, nullptr, 42, 123, "43" ) == S_OK );
    CHECK( "mpa-query-then-one-send", network.calls.size() == 2 && network.calls[0].url.ends_with( "/titles/123/activities/query" ) && network.calls[1].url.ends_with( "/titles/123/invites" ) );
    CHECK( "connection-from-service", network.calls[1].body.find( "actual synthetic activity" ) != std::string::npos );
    network.calls.clear(); network.activity = "{\"userActivities\":[]}"; CHECK( "no-activity-no-send", FAILED( SendActivityInvite( network, nullptr, 42, 123, "43" ) ) && network.calls.size() == 1 );
    network.calls.clear(); network.activity = "{\"userActivities\":[{\"userId\":\"99\",\"activities\":[{\"titleId\":123,\"connectionString\":\"wrong owner\"}]}]}"; CHECK( "other-account-no-send", FAILED( SendActivityInvite( network, nullptr, 42, 123, "43" ) ) && network.calls.size() == 1 );
    network.calls.clear(); CHECK( "self-not-invited", FAILED( SendActivityInvite( network, nullptr, 42, 123, "42" ) ) && network.calls.empty() );
    Network stages;
    stages.queryCode = 403;
    CHECK( "lookup-403-never-sends", FAILED( SendActivityInvite( stages, nullptr, 42, 123, "43" ) ) && stages.calls.size() == 1 );
    stages.calls.clear(); stages.queryCode = 0; stages.queryResult = E_ACCESSDENIED;
    CHECK( "auth-error-never-sends", SendActivityInvite( stages, nullptr, 42, 123, "43" ) == E_ACCESSDENIED && stages.calls.size() == 1 );
    stages.calls.clear(); stages.queryCode = 200; stages.queryResult = S_OK; stages.code = 403;
    CHECK( "send-403-never-retries", FAILED( SendActivityInvite( stages, nullptr, 42, 123, "43" ) ) && stages.calls.size() == 2 );
    stages.calls.clear(); stages.activity = "{}";
    CHECK( "malformed-lobby-never-sends", FAILED( SendActivityInvite( stages, nullptr, 42, 123, "43" ) ) && stages.calls.size() == 1 );
    const auto overlay = []( Network &n ) { return SendActivityInvite( n, nullptr, 42, 123, "43", ActivityInviteMode::AllowCurrentActivity ); };
    Network current;
    current.code = 204;
    const auto onlyRecipient = R"({"invitedUsers":["43"]})";
    for ( const auto *response : {
        R"({"userActivities":[]})",
        R"({"userActivities":[{"userId":"42","activities":[]}]})",
        R"({"userActivities":[{"userId":"42","activities":[{"titleId":123,"joinRestriction":"InviteOnly"}]}]})",
        R"({"userActivities":[{"userId":"42","activities":[{"titleId":123,"connectionString":null}]}]})"
    } )
    {
        current.calls.clear(); current.activity = response;
        CHECK( "current-activity-one-send-no-invented-connection", overlay( current ) == S_OK && current.calls.size() == 2 && current.calls[1].url.ends_with( "/titles/123/invites" ) && current.calls[1].body == onlyRecipient );
    }
    current.calls.clear(); current.code = 404;
    CHECK( "missing-server-activity-not-success-or-retried", FAILED( overlay( current ) ) && current.calls.size() == 2 && current.calls[1].body == onlyRecipient );
    for ( const auto *response : {
        R"({"userActivities":[{"userId":"99","activities":[]}]})",
        R"({"userActivities":[{"userId":"42","activities":[{"titleId":456}]}]})",
        R"({"userActivities":[{"userId":"42","activities":[{"titleId":123,"joinRestriction":"Closed"}]}]})",
        R"({"userActivities":[{"userId":"42","activities":[{"titleId":123,"maxPlayers":4,"currentPlayers":4}]}]})",
        R"({"userActivities":[{"userId":"42","activities":[{"titleId":123,"connectionString":42}]}]})",
        R"({"userActivities":[{"userId":"42","activities":[{"titleId":123,"connectionString":"a"},{"titleId":123,"connectionString":"b"}]}]})",
        R"({})"
    } )
    {
        current.calls.clear(); current.activity = response;
        CHECK( "invalid-or-blocked-activity-no-fallback", FAILED( overlay( current ) ) && current.calls.size() == 1 );
    }
    current.calls.clear(); current.queryCode = 403;
    CHECK( "denied-lookup-no-current-activity-send", FAILED( overlay( current ) ) && current.calls.size() == 1 );
    current = Network{}; current.code = 204;
    CHECK( "existing-overlay-route-still-sends-verified-connection", overlay( current ) == S_OK && current.calls.size() == 2 && current.calls[1].body.find( "actual synthetic activity" ) != std::string::npos );
}
static void Dialogs()
{
    XTaskQueueHandle queue = nullptr;
    CHECK( "dialog-queue", x_threading_impl->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ) == S_OK );
    XAsyncBlock block{}; block.queue = queue; std::atomic<bool> entered{ false }, release{ false };
    CHECK( "dialog-null-result", ShowInviteResult( nullptr ) == E_INVALIDARG && ShowActivityInviteResult( nullptr ) == E_INVALIDARG );
    CHECK( "uninitialized-result", ShowInviteResult( &block ) == E_INVALIDARG );
    CHECK( "empty-task-rejected", ScheduleDialog( &block, false, {} ) == E_INVALIDARG );
    CHECK( "dialog-schedule", ScheduleDialog( &block, false, [&]( const std::atomic<bool> &cancel ) { entered = true; while ( !release && !cancel ) Sleep( 1 ); return S_OK; } ) == S_OK );
    CHECK( "dialog-work-dispatched", x_threading_impl->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 1000 ) );
    const auto deadline = GetTickCount64() + 5000; while ( !entered && GetTickCount64() < deadline ) Sleep( 1 );
    CHECK( "dialog-worker-started", entered );
    CHECK( "external-ui-keeps-async-pending", ShowInviteResult( &block ) == E_PENDING );
    CHECK( "pending-wrong-typed-result", ShowActivityInviteResult( &block ) == E_INVALIDARG );
    release = true; CHECK( "dialog-completes-only-after-task", x_threading_impl->XAsyncGetStatus( &block, TRUE ) == S_OK );
    CHECK( "dialog-typed-completion", ShowInviteResult( &block ) == S_OK && ShowActivityInviteResult( &block ) == E_INVALIDARG );
    entered = false;
    CHECK( "activity-dialog-schedule", ScheduleDialog( &block, true, [&]( const std::atomic<bool> &cancel ) { entered = true; while ( !cancel ) Sleep( 1 ); return S_OK; } ) == S_OK );
    CHECK( "activity-work-dispatched", x_threading_impl->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 1000 ) );
    const auto cancelDeadline = GetTickCount64() + 5000; while ( !entered && GetTickCount64() < cancelDeadline ) Sleep( 1 );
    CHECK( "activity-worker-started", entered ); x_threading_impl->XAsyncCancel( &block );
    CHECK( "dialog-cancel-completes", x_threading_impl->XAsyncGetStatus( &block, TRUE ) == E_ABORT );
    CHECK( "cancel-typed-result", ShowActivityInviteResult( &block ) == E_ABORT && ShowInviteResult( &block ) == E_INVALIDARG );
    CHECK( "denied-dialog-schedule", ScheduleDialog( &block, false, []( const std::atomic<bool> & ) { return E_ACCESSDENIED; } ) == S_OK );
    CHECK( "denied-work-dispatched", x_threading_impl->XTaskQueueDispatch( queue, XTaskQueuePort::Work, 1000 ) );
    CHECK( "denied-dialog-result", x_threading_impl->XAsyncGetStatus( &block, TRUE ) == E_ACCESSDENIED && ShowInviteResult( &block ) == E_ACCESSDENIED && ShowActivityInviteResult( &block ) == E_INVALIDARG );
    x_threading_impl->XTaskQueueCloseHandle( queue );
}
struct Blocked { HANDLE entered, release; };
static void CALLBACK BlockedCallback( void *context, const char * )
{
    auto &state = *static_cast<Blocked *>( context ); SetEvent( state.entered ); WaitForSingleObject( state.release, 5000 );
}
static void UnregisterWait()
{
    Closed closed; Events events( closed, false ); XTaskQueueHandle queue = nullptr;
    CHECK( "concurrent-queue", x_threading_impl->XTaskQueueCreate( XTaskQueueDispatchMode::ThreadPool, XTaskQueueDispatchMode::ThreadPool, &queue ) == S_OK );
    Blocked blocked{ CreateEventW( nullptr, TRUE, FALSE, nullptr ), CreateEventW( nullptr, TRUE, FALSE, nullptr ) };
    XTaskQueueRegistrationToken token{};
    CHECK( "concurrent-registration", events.Register( EventKind::Accepted, queue, &blocked, { BlockedCallback }, &token ) == S_OK );
    events.Deliver( uri, false ); CHECK( "callback-entered", WaitForSingleObject( blocked.entered, 5000 ) == WAIT_OBJECT_0 );
    std::atomic<bool> done{ false }; bool result = false;
    std::thread waiter( [&] { result = events.Unregister( EventKind::Accepted, token, TRUE ); done = true; } );
    Sleep( 40 ); CHECK( "unregister-waits-running-callback", !done ); SetEvent( blocked.release ); waiter.join(); CHECK( "unregister-drained", done && result );
    CloseHandle( blocked.entered ); CloseHandle( blocked.release ); x_threading_impl->XTaskQueueCloseHandle( queue );
    CHECK( "revoke-manual-queue", x_threading_impl->XTaskQueueCreate( XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue ) == S_OK );
    Seen seen; CHECK( "revoke-registration", events.Register( EventKind::Accepted, queue, &seen, { Accepted }, &token ) == S_OK );
    events.Deliver( uri, false ); events.Revoke(); Drain( queue ); CHECK( "revoked-queued-identity-not-delivered", !seen.accepted );
    CHECK( "new-registration-after-revoke", events.Register( EventKind::Accepted, queue, &seen, { Accepted }, &token ) == S_OK ); Drain( queue ); CHECK( "revoked-cached-capability-not-replayed", !seen.accepted );
    events.Unregister( EventKind::Accepted, token, TRUE ); x_threading_impl->XTaskQueueCloseHandle( queue );
}
static HRESULT DispatchFrame( const std::string &body, UINT32 subscription, bool registered, UINT64 receiver, UINT32 title, const Invitation &callback )
{
    IJsonArray *array = nullptr; DOUBLE operation = 0;
    auto hr = ParseRtaFrame( body, &array, &operation );
    if ( FAILED( hr ) ) return hr;
    hr = DispatchNotification( array, subscription, registered, receiver, title, callback );
    array->Release();
    if ( hr == E_NOINTERFACE ) printf( "RTA event: E_NOINTERFACE\n" );
    return hr;
}
static HRESULT ParseNotification( const std::string &payload, UINT64 receiver, UINT32 title, const Invitation &callback )
{
    return DispatchFrame( "[3,7," + payload + "]", 7, true, receiver, title, callback );
}
static void Incoming()
{
    unsigned delivered = 0; std::string actual;
    const Invitation callback = [&]( const std::string &token, const std::string &text, const std::string &sender, UINT64 expires ) { ++delivered; actual = text; CHECK( "actual-notification-fields", !token.empty() && token != id && sender == "Example" && expires > 0 ); };
    const std::string first = std::string( "{\"inviteHandle\":{\"id\":\"" ) + id + "\",\"invitedXuid\":\"42\",\"senderXuid\":\"43\",\"inviteProtocol\":\"ms-xbl-multiplayer\",\"expiration\":\"2030-01-01T00:00:00Z\",\"inviteAttributes\":{\"titleId\":\"123\",\"context\":\"\"},\"inviteInfo\":{\"sender\":\"Example\"}}}";
    const auto frame = "[3,7," + first + "]";
    CHECK( "wrong-subscription", FAILED( DispatchFrame( frame, 8, true, 42, 123, callback ) ) );
    CHECK( "missing-subscription", FAILED( DispatchFrame( "[3,0," + first + "]", 0, true, 42, 123, callback ) ) );
    CHECK( "unregistered-endpoint", FAILED( DispatchFrame( frame, 7, false, 42, 123, callback ) ) );
    CHECK( "wrong-operation", FAILED( DispatchFrame( "[1,7," + first + "]", 7, true, 42, 123, callback ) ) );
    CHECK( "missing-event", FAILED( DispatchFrame( "[3,7]", 7, true, 42, 123, callback ) ) );
    CHECK( "invalid-envelope-never-delivered", delivered == 0 );
    CHECK( "mpsd-notification", ParseNotification( first, 42, 123, callback ) == S_OK && delivered == 1 && actual == uri );
    CHECK( "receiver-bound", FAILED( ParseNotification( first, 99, 123, callback ) ) && delivered == 1 );
    CHECK( "title-bound", FAILED( ParseNotification( first, 42, 124, callback ) ) && delivered == 1 );
    const std::string second = "{\"notificationData\":{\"sender\":{\"xuid\":\"43\",\"gamertag\":\"Example\"},\"invitedUser\":\"42\",\"titleName\":\"Synthetic\",\"connectionString\":\"opaque &= % data\",\"expirationTime\":\"2030-01-01T00:00:00Z\"}}";
    CHECK( "mpa-notification", ParseNotification( second, 42, 123, callback ) == S_OK && delivered == 2 );
    CHECK( "opaque-connection-preserved", actual.find( "opaque%20%26%3D%20%25%20data" ) != std::string::npos );
    CHECK( "wrong-mpa-receiver", FAILED( ParseNotification( second, 43, 123, callback ) ) && delivered == 2 );
    for ( const auto &date : { "2030-02-30T00:00:00Z", "2030-01-01T00:00:00badZ", "2030-01-01T00:00:00.Z", "2030-01-01T00:00:00.abcZ" } )
    {
        auto invalid = first; invalid.replace( invalid.find( "2030-01-01T00:00:00Z" ), 20, date );
        CHECK( "malformed-expiration-rejected", FAILED( ParseNotification( invalid, 42, 123, callback ) ) && delivered == 2 );
    }
    CHECK( "other-service-rejected", FAILED( ParseNotification( "{\"service\":\"achievements\"," + first.substr( 1 ), 42, 123, callback ) ) && delivered == 2 );
    auto minimal = first;
    const auto begin = minimal.find( "\"inviteAttributes\":" );
    minimal.erase( begin, minimal.find( "\"inviteInfo\":" ) - begin );
    CHECK( "absent-attributes", ParseNotification( minimal, 42, 123, callback ) == S_OK && delivered == 3 && actual == uri );
    CHECK( "minimal-wrong-receiver", FAILED( ParseNotification( minimal, 99, 123, callback ) ) );
    for ( const auto *bad : { "null", "[]", "{\"titleId\":124}", "{\"titleId\":\"124\"}", "{\"context\":42}" } )
    {
        auto invalid = minimal;
        invalid.insert( begin, std::string( "\"inviteAttributes\":" ) + bad + "," );
        CHECK( "invalid-attributes", FAILED( ParseNotification( invalid, 42, 123, callback ) ) );
    }
    auto missingInfo = minimal;
    missingInfo.replace( begin, sizeof( "\"inviteInfo\"" ) - 1, "\"otherInfo\"" );
    CHECK( "missing-info", FAILED( ParseNotification( missingInfo, 42, 123, callback ) ) );
    for ( const auto &bad : { std::string( "{}" ), std::string( "[]" ), std::string( "null" ), std::string( "not JSON" ), std::string( 65537, 'x' ) } ) CHECK( "malformed-notification", FAILED( ParseNotification( bad, 42, 123, callback ) ) );
    CHECK( "invalid-payload-never-delivered", delivered == 3 );
    auto contextual = first;
    contextual.insert( contextual.find( "\"context\":\"" ) + sizeof( "\"context\":\"" ) - 1, "A & B" );
    CHECK( "mpsd-context-preserved", ParseNotification( contextual, 42, 123, callback ) == S_OK && delivered == 4 && actual == std::string( uri ) + "A%20%26%20B" );
}
static void Socket( const char *text )
{
    const auto port = static_cast<INTERNET_PORT>( strtoul( text, nullptr, 10 ) );
    HINTERNET session = WinHttpOpen( L"Nexus synthetic local probe", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, WINHTTP_FLAG_ASYNC ); CHECK( "socket-session", session );
    HINTERNET connection = WinHttpConnect( session, L"127.0.0.1", port, 0 ); CHECK( "socket-connection", connection );
    WebSocketReader reader; CHECK( "reader-opened", reader.Open( connection, L"/synthetic", 0, L"" ) == S_OK );
    std::vector<std::string> frames; const auto deadline = GetTickCount64() + 5000;
    while ( frames.size() < 2 && GetTickCount64() < deadline ) { std::string frame; const auto hr = reader.Next( frame ); if ( hr == S_OK ) frames.push_back( frame ); else if ( hr != E_PENDING ) break; Sleep( 5 ); }
    CHECK( "actual-socket-message", frames.size() == 2 && frames[0] == "synthetic first" );
    CHECK( "actual-fragment-reassembly", frames.size() == 2 && frames[1] == "synthetic fragmented" );
    const auto before = GetTickCount64(); reader.Stop(); CHECK( "blocked-reader-cancel-is-bounded", GetTickCount64() - before < 3000 );
    WinHttpCloseHandle( connection ); WinHttpCloseHandle( session );
}
int main( int argc, char **argv )
{
    InitializeLogging(); const auto com = CoInitializeEx( nullptr, COINIT_MULTITHREADED );
    if ( argc == 2 && !strcmp( argv[1], "--component" ) ) { Callbacks(); Dialogs(); UnregisterWait(); }
    else if ( argc == 3 && !strcmp( argv[1], "--socket" ) ) Socket( argv[2] );
    else if ( argc == 2 && !strcmp( argv[1], "--bridge" ) )
    {
        std::vector<std::string> reply;
        CHECK( "actual-wire-hello", GetBridge().Exchange( { "hello-events", "42", "123" }, reply ) == S_OK );
        CHECK( "actual-wire-present", GetBridge().Exchange( { "present", id, scid, "lobby", "synthetic-session", "", "" }, reply ) == S_OK );
        CHECK( "actual-wire-selection", GetBridge().Exchange( { "selection", id }, reply ) == S_OK && reply == std::vector<std::string>{ "43" } );
        CHECK( "actual-wire-completion", GetBridge().Exchange( { "complete", id, "0" }, reply ) == S_OK );
    }
    else { Callbacks(); Requests(); Incoming(); Dialogs(); UnregisterWait(); }
    if ( SUCCEEDED( com ) ) CoUninitialize();
    printf( "CHECKS %u FAILURES %u\n", checks, failures ); return failures ? 1 : 0;
}
