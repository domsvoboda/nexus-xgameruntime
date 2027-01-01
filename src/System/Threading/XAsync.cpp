/*
 * XAsync Implementation
 *  From https://github.com/microsoft/libHttpClient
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

#include "../../private.h"
#include "SpinLock.h"
#include "XTaskQueue.h"

#include <atomic>
#include <condition_variable>
#include "AsyncIdentity.h"
#include <type_traits>

// Signatures can be anything because these are not exposed to the client.
#define ASYNC_BLOCK_SIG         0x41535942 // ASYB
#define ASYNC_BLOCK_RESULT_SIG  0x41535242 // ASRB
#define ASYNC_BLOCK_DONE_SIG    0x41534442 // ASDB
#define ASYNC_STATE_SIG         0x41535445 // ASTE

std::atomic<uint32_t> s_AsyncLibGlobalStateCount{ 0 };

bool s_AsyncLibEnablePumpingWait = false;

enum class ProviderCleanupLocation
{
    Destructor,
    AfterDoWork,
    InCancel,
    CleanedUp
};

struct AsyncState
{
    uint32_t signature = ASYNC_STATE_SIG;
    std::atomic<uint32_t> refs{ 1 };
    std::atomic<ProviderCleanupLocation> providerCleanup{ ProviderCleanupLocation::Destructor };
    std::atomic<bool> workScheduled{ false };
    bool valid = true;
    XAsyncProvider* provider = nullptr;
    XAsyncProviderData providerData{ };
    XAsyncBlock providerAsyncBlock { };
    XAsyncBlock* userAsyncBlock = nullptr;
    XTaskQueueHandle queue = nullptr;
    std::mutex waitMutex;
    std::condition_variable waitCondition;
    bool waitSatisfied = false;
    HANDLE waitEvent = nullptr;
    std::atomic<HRESULT> completionResult{E_PENDING};
    AsyncState* completionNext = nullptr;
    bool completionRegistered = false;

    SIZE_T resultBufferSize = 0; // Immutable after terminal status publication.
    std::atomic<bool> resultRetrievalStarted{false};
    const void* identity = nullptr;
    const char* identityName = nullptr;

    void* operator new(size_t size, size_t additional, const std::nothrow_t& tag)
    {
        return ::operator new(size + additional, tag);
    }

    void operator delete(void* ptr)
    {
        ::operator delete(ptr);
    }

    AsyncState() noexcept
    {
        ++s_AsyncLibGlobalStateCount;
    }

    void AddRef() noexcept
    {
        ++refs;
    }

    void Release() noexcept
    {
        if (--refs == 0)
        {
            delete this;
        }
    }

private:

    ~AsyncState() noexcept
    {
        if (provider != nullptr)
        {
            ProviderCleanupLocation loc = providerCleanup.exchange(ProviderCleanupLocation::CleanedUp);
            if (loc != ProviderCleanupLocation::CleanedUp)
            {
                (void)provider(XAsyncOp::Cleanup, &providerData);
            }
        }

        if (queue != nullptr)
        {
            XTaskQueueCloseHandle(queue);
        }

        if (waitEvent != nullptr)
        {
            CloseHandle(waitEvent);
        }

        --s_AsyncLibGlobalStateCount;
    }
};

struct AsyncBlockInternal
{
    // Once state is detached, the same pointer-sized slot retains only the
    // operation identity. The signature discriminates it, including on x86
    // where the public opaque buffer has no spare pointer-sized storage.
    union
    {
        AsyncState* state = nullptr;
        const void* completedIdentity;
    };
    HRESULT status = E_PENDING;
    std::atomic<DWORD> signature{ASYNC_BLOCK_SIG};
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
};

static_assert(std::atomic<DWORD>::is_always_lock_free, "Async signature publication must remain lock-free");
static_assert(sizeof(AsyncBlockInternal) <= sizeof(XAsyncBlock::internal),
    "Unexpected size for AsyncBlockInternal");
static_assert(std::alignment_of<AsyncBlockInternal>::value == std::alignment_of<void*>::value,
    "Unexpected alignment for AsyncBlockInternal");
static_assert(std::is_trivially_destructible<AsyncBlockInternal>::value,
    "Unexpected nontrivial destructor for AsyncBlockInternal");

class AsyncStateRef
{
public:
    AsyncStateRef() noexcept
        : m_state{ nullptr }
    {}
    explicit AsyncStateRef(AsyncState* state) noexcept
        : m_state{ state }
    {
        if (m_state)
        {
            m_state->AddRef();
        }
    }
    AsyncStateRef(const AsyncStateRef&) = delete;
    AsyncStateRef(AsyncStateRef&& other) noexcept
        : m_state{ other.m_state }
    {
        other.m_state = nullptr;
    }
    AsyncStateRef& operator=(const AsyncStateRef&) = delete;
    AsyncStateRef& operator=(AsyncStateRef&& other) noexcept
    {
        if (&other != this) { std::swap(m_state, other.m_state); }
        return *this;
    }
    ~AsyncStateRef() noexcept
    {
        if (m_state)
        {
            m_state->Release();
        }
    }
    AsyncState* operator->() const noexcept
    {
        return m_state;
    }
    bool operator==(std::nullptr_t) const noexcept
    {
        return m_state == nullptr;
    }
    bool operator!=(std::nullptr_t) const noexcept
    {
        return m_state != nullptr;
    }
    void Attach(AsyncState* state) noexcept
    {
        assert(!m_state);
        m_state = state;
    }
    AsyncState* Detach() noexcept
    {
        AsyncState* p = m_state;
        m_state = nullptr;
        return p;
    }

    AsyncState* Get() const { return m_state; }

private:
    AsyncState* m_state;
};

// Completed zero-payload operations detach their state from XAsyncBlock before
// dispatching completion. Keep an intrusive wait reference outside caller memory
// until the callback returns, so waiting cannot skip completion or read a block
// that a completion callback has already freed or reused.
static std::mutex completionWaitLock;
static AsyncState* completionWaitHead = nullptr;
static thread_local AsyncState* currentCompletion = nullptr;

static void RegisterCompletionWait(const AsyncStateRef& state)
{
    std::lock_guard<std::mutex> guard(completionWaitLock);
    if (state->completionRegistered) return;
    state->AddRef();
    state->completionNext = completionWaitHead;
    completionWaitHead = state.Get();
    state->completionRegistered = true;
}

static AsyncStateRef FindCompletionWait(XAsyncBlock* block)
{
    std::lock_guard<std::mutex> guard(completionWaitLock);
    for (auto* item = completionWaitHead; item; item = item->completionNext)
        if (item->userAsyncBlock == block) return AsyncStateRef(item);
    return {};
}

static void RemoveCompletionWait(AsyncState* state)
{
    bool removed = false;
    {
        std::lock_guard<std::mutex> guard(completionWaitLock);
        for (auto** item = &completionWaitHead; *item; item = &(*item)->completionNext)
            if (*item == state)
            {
                *item = state->completionNext;
                state->completionNext = nullptr;
                state->completionRegistered = false;
                removed = true;
                break;
            }
    }
    if (removed) state->Release();
}

static void RetirePreviousCompletionWait(XAsyncBlock* block)
{
    AsyncState* retired = nullptr;
    {
        std::lock_guard<std::mutex> guard(completionWaitLock);
        auto** item = &completionWaitHead;
        while (*item)
        {
            auto* state = *item;
            if (state->userAsyncBlock != block) { item = &state->completionNext; continue; }
            *item = state->completionNext;
            state->completionRegistered = false;
            state->completionNext = retired;
            retired = state;
        }
    }
    while (retired)
    {
        auto* state = retired;
        retired = retired->completionNext;
        state->completionNext = nullptr;
        state->Release();
    }
}

class AsyncBlockInternalGuard
{
public:
    AsyncBlockInternalGuard(XAsyncBlock* asyncBlock) noexcept :
        m_internal(DoLock(asyncBlock))
    {
        // DoLock returns the caller block locked for every valid pointer,
        // including terminal and zeroed snapshots.
        m_locked = m_internal != nullptr;

        m_userInternal = m_internal;
        if (m_internal->signature == ASYNC_BLOCK_SIG && m_internal->state != nullptr)
        {
            // A caller may zero or reuse its block for a newer call while this
            // call is still pending. Only mirror status into the caller's block
            // while it still belongs to this state; a block that now describes
            // another call is left untouched instead of being completed or
            // orphaned by the late completion of the older call.
            auto* userInternal = reinterpret_cast<AsyncBlockInternal*>(m_internal->state->userAsyncBlock->internal);
            // DoLock can fall back to the caller block itself while holding its
            // lock; never acquire the same lock twice in that alias case.
            if (userInternal != m_internal)
            {
                SpinLock::Lock(userInternal->lock);
                // Recheck under the lock: the caller may have reused the block
                // between the state handoff above and this acquisition.
                if (userInternal->signature == ASYNC_BLOCK_SIG && userInternal->state == m_internal->state)
                {
                    m_userInternal = userInternal;
                }
                else
                {
                    userInternal->lock.clear();
                }
            }
        }
    }

    ~AsyncBlockInternalGuard() noexcept
    {
        if (m_locked)
        {
            m_internal->lock.clear();
            if (m_userInternal != m_internal)
            {
                m_userInternal->lock.clear();
            }
        }
    }

    AsyncStateRef GetState() const noexcept
    {
        AsyncStateRef state{ m_internal->signature == ASYNC_BLOCK_SIG ? m_internal->state : nullptr };

        if (state != nullptr && state->signature != ASYNC_STATE_SIG)
        {
            assert(false);
            return AsyncStateRef{};
        }

        return state;
    }

    AsyncStateRef ExtractState(bool resultsRetrieved = false) const noexcept
    {
        AsyncStateRef state{ m_internal->signature == ASYNC_BLOCK_SIG ? m_internal->state : nullptr };
        const void* identity = state != nullptr ? state->identity : nullptr;
        m_internal->completedIdentity = identity;
        m_userInternal->completedIdentity = identity;

        if (resultsRetrieved)
        {
            m_internal->signature = ASYNC_BLOCK_RESULT_SIG;
            m_userInternal->signature = ASYNC_BLOCK_RESULT_SIG;
        }
        else
        {
            m_internal->signature = ASYNC_BLOCK_DONE_SIG;
            m_userInternal->signature = ASYNC_BLOCK_DONE_SIG;
        }

        if (state != nullptr && state->signature != ASYNC_STATE_SIG)
        {
            assert(false);
            return AsyncStateRef{};
        }

        return state;
    }

    HRESULT GetStatus() const noexcept
    {
        return m_internal->status;
    }

    bool MatchesIdentity(const void* identity) const noexcept
    {
        if (m_internal->signature == ASYNC_BLOCK_SIG)
            return m_internal->state != nullptr && m_internal->state->identity == identity;
        if (m_internal->signature == ASYNC_BLOCK_DONE_SIG || m_internal->signature == ASYNC_BLOCK_RESULT_SIG)
            return m_internal->completedIdentity == identity;
        return false;
    }

    bool GetResultsRetrieved()
    {
        return m_internal->signature == ASYNC_BLOCK_RESULT_SIG;
    }

    bool TrySetTerminalStatus(HRESULT status) noexcept
    {
        assert(m_locked || m_internal->status != E_PENDING);
        if (m_locked && m_internal->status == E_PENDING)
        {
            assert(m_userInternal->status == E_PENDING);
            m_userInternal->status = status;
            m_internal->status = status;

            return true;
        }
        else
        {
            return false;
        }
    }

private:
    AsyncBlockInternal * m_internal;
    AsyncBlockInternal * m_userInternal;
    bool m_locked = false;

    static AsyncBlockInternal* DoLock(XAsyncBlock* asyncBlock)
    {
        auto* caller = reinterpret_cast<AsyncBlockInternal*>(asyncBlock->internal);
        assert(caller);

        // The caller lock is held at the top of every iteration and is returned
        // locked for every valid input pointer, including terminal and zeroed
        // snapshots, so no caller can become active again between resolution and
        // the guard reading it. Terminal completions keep their recorded
        // identity; only an unknown snapshot is scrubbed so its union cannot be
        // read as AsyncState. A caller that was reused during the handoff is
        // revalidated under its own lock and retried.
        SpinLock::Lock(caller->lock);
        for (;;)
        {
            if (caller->signature != ASYNC_BLOCK_SIG)
            {
                if (caller->signature != ASYNC_BLOCK_DONE_SIG && caller->signature != ASYNC_BLOCK_RESULT_SIG)
                    caller->state = nullptr;
                return caller;
            }

            AsyncState* state = caller->state;
            if (state == nullptr || asyncBlock == &state->providerAsyncBlock)
                return caller;

            AsyncStateRef stateRef(state);
            caller->lock.clear();

            AsyncBlockInternal* provider = reinterpret_cast<AsyncBlockInternal*>(stateRef->providerAsyncBlock.internal);
            SpinLock::Lock(provider->lock);
            // Lock order is provider then caller, matching the guard destructor.
            SpinLock::Lock(caller->lock);

            if (caller->signature != ASYNC_BLOCK_SIG || caller->state != stateRef.Get())
            {
                // The caller now references a newer operation. Retry while
                // keeping the caller lock for the next iteration.
                provider->lock.clear();
                continue;
            }

            if (provider->signature != ASYNC_BLOCK_SIG || provider->state != stateRef.Get())
            {
                // This call completed during the handoff. The caller still
                // references it, so return the caller with its lock held.
                provider->lock.clear();
                return caller;
            }

            caller->lock.clear();
            return provider;
        }
    }
};

HRESULT nexus::GetAsyncStatusForIdentity(XAsyncBlock* async,const void* identity) noexcept
{
    if (!async || !identity) return E_INVALIDARG;
    AsyncBlockInternalGuard internal{async};
    return internal.MatchesIdentity(identity) ? internal.GetStatus() : E_INVALIDARG;
}

HRESULT nexus::GetAsyncResultSizeForIdentity(XAsyncBlock* async,const void* identity,SIZE_T* size) noexcept
{
    if (!async || !identity || !size) return E_INVALIDARG;
    AsyncBlockInternalGuard internal{async};
    if (!internal.MatchesIdentity(identity)) return E_INVALIDARG;
    if (internal.GetResultsRetrieved()) return E_ILLEGAL_METHOD_CALL;
    HRESULT hr = internal.GetStatus();
    if (SUCCEEDED(hr))
    {
        auto state = internal.GetState();
        *size = state == nullptr ? 0 : state->resultBufferSize;
    }
    return hr;
}

static void CALLBACK CompletionCallback(void* context, BOOLEAN canceled);
static void CALLBACK WorkerCallback(void* context, BOOLEAN canceled);
static void SignalWait(AsyncStateRef const& state);
static HRESULT SignalCompletion(AsyncStateRef const& state);
static HRESULT AllocStateNoCompletion(XAsyncBlock* asyncBlock, AsyncBlockInternal* internal, size_t contextSize);
static HRESULT AllocState(XAsyncBlock* asyncBlock, size_t contextSize);
static void CleanupState(AsyncStateRef&& state);
static void CleanupProviderForLocation(AsyncStateRef& state, ProviderCleanupLocation location);
static bool TrySetProviderCleanup(AsyncStateRef& state, ProviderCleanupLocation location);
static void RevertProviderCleanup(AsyncStateRef& state, ProviderCleanupLocation expected);

static HRESULT AllocStateNoCompletion(XAsyncBlock* asyncBlock, AsyncBlockInternal* internal, size_t contextSize)
{
    AsyncStateRef state;
    state.Attach(new (contextSize, std::nothrow) AsyncState);
    RETURN_IF_NULL_ALLOC(state);

    if (contextSize != 0)
    {
        state->providerData.context = (state.Get() + 1);
    }

    XTaskQueueHandle queue = asyncBlock->queue;
    if (queue == nullptr)
    {
        RETURN_HR_IF(HRESULT_FROM_WIN32(ERROR_NO_TASK_QUEUE), XTaskQueueGetCurrentProcessTaskQueueWithOptions(
            XTaskQueueDuplicateOptions::Reference,
            &state->queue) == false);
    }
    else
    {
        RETURN_IF_FAILED(XTaskQueueDuplicateHandleWithOptions(
            queue,
            XTaskQueueDuplicateOptions::Reference,
            &state->queue));
    }

    state->userAsyncBlock = asyncBlock;
    state->providerData.async = &state->providerAsyncBlock;

    state->waitEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    RETURN_LAST_ERROR_IF(state->waitEvent == nullptr);

    RETURN_IF_FAILED(XTaskQueueSuspendTermination(state->queue));

    internal->state = state.Detach();

    internal->state->providerAsyncBlock = *asyncBlock;
    internal->state->providerAsyncBlock.queue = internal->state->queue;

    return S_OK;
}

static HRESULT AllocState(XAsyncBlock* asyncBlock, size_t contextSize)
{
    auto internal = reinterpret_cast<AsyncBlockInternal*>(asyncBlock->internal);
    if (internal->signature == ASYNC_BLOCK_SIG)
    {
        RETURN_HR(E_INVALIDARG);
    }

    RetirePreviousCompletionWait(asyncBlock);
    for (auto i = 0u; i < sizeof(asyncBlock->internal); ++i)
    {
        asyncBlock->internal[i] = 0;
    }

    internal = new (asyncBlock->internal) AsyncBlockInternal{};

    HRESULT hr = AllocStateNoCompletion(asyncBlock, internal, contextSize);

    if (FAILED(hr))
    {
        internal->signature = 0;
        internal->status = hr;
    }

    RETURN_IF_FAILED(hr);
    return S_OK;
}

static void CleanupState(AsyncStateRef&& state)
{
    if (state != nullptr)
    {
        // ExtractState must have replaced ownership with the exact immutable
        // identity, never a pointer still interpreted as an active state.
        const auto* internal=reinterpret_cast<AsyncBlockInternal*>(state->providerData.async->internal);
        assert(internal->signature==ASYNC_BLOCK_DONE_SIG || internal->signature==ASYNC_BLOCK_RESULT_SIG);
        assert(internal->completedIdentity==state->identity);

        state->valid = false;
        state->Release();
    }
}

static void CleanupProviderForLocation(AsyncStateRef& state, ProviderCleanupLocation location)
{
    if (state->providerCleanup.compare_exchange_strong(location, ProviderCleanupLocation::CleanedUp))
    {
        (void)state->provider(XAsyncOp::Cleanup, &state->providerData);
    }
}

static bool TrySetProviderCleanup(AsyncStateRef& state, ProviderCleanupLocation location)
{
    ProviderCleanupLocation expected = ProviderCleanupLocation::Destructor;
    return state->providerCleanup.compare_exchange_strong(expected, location);
}

static void RevertProviderCleanup(AsyncStateRef& state, ProviderCleanupLocation expected)
{
    state->providerCleanup.compare_exchange_strong(expected, ProviderCleanupLocation::Destructor);
}

static HRESULT SignalCompletion(AsyncStateRef const& state)
{
    HRESULT hr = S_OK;

    if (state->providerData.async->callback != nullptr)
    {
        AsyncStateRef callbackState(state.Get());
        hr = XTaskQueueSubmitCallback(
            state->queue,
            XTaskQueuePort::Completion,
            callbackState.Get(),
            CompletionCallback);

        if (SUCCEEDED(hr))
        {
            callbackState.Detach();
        }
    }
    else
    {
        SignalWait(state);
    }

    return hr;
}

static void SignalWait(AsyncStateRef const& state)
{
    bool newlySatisfied;
    {
        std::lock_guard<std::mutex> lock(state->waitMutex);
        newlySatisfied = !state->waitSatisfied;
        state->waitSatisfied = true;
        state->waitCondition.notify_all();
    }
    SetEvent(state->waitEvent);

    assert(newlySatisfied);
    if (newlySatisfied)
    {
        XTaskQueueResumeTermination(state->queue);
    }
    RemoveCompletionWait(state.Get());
}

static void CALLBACK CompletionCallback(
    void* context,
    BOOLEAN canceled)
{
    UNREFERENCED_PARAMETER(canceled);

    AsyncStateRef state;
    state.Attach(static_cast<AsyncState*>(context));

    XAsyncBlock* asyncBlock = state->userAsyncBlock;
    struct CompletionScope
    {
        AsyncState* previous;
        explicit CompletionScope(AsyncState* value) : previous(currentCompletion) { currentCompletion = value; }
        ~CompletionScope() { currentCompletion = previous; }
    };
    {
        CompletionScope scope(state.Get());
        if (state->providerAsyncBlock.callback != nullptr)
        {
            state->providerAsyncBlock.callback(asyncBlock);
        }
    }

    SignalWait(state);
}

static void CALLBACK WorkerCallback(
    void* context,
    BOOLEAN canceled)
{
    AsyncStateRef state;
    state.Attach(static_cast<AsyncState*>(context));
    state->workScheduled = false;

    if (!state->valid)
    {
        return;
    }

    if (canceled)
    {
        // Address the call through its own provider block: the caller's block
        // may already belong to a newer call on the same address.
        XAsyncCancel(&state->providerAsyncBlock);
        HRESULT callStatus;
        {
            AsyncBlockInternalGuard internal{ &state->providerAsyncBlock };
            callStatus = internal.GetStatus();
        }

        if (callStatus != E_ABORT)
        {
            XAsyncComplete(&state->providerAsyncBlock, E_ABORT, 0);
        }
    }
    else
    {
        HRESULT result = state->provider(XAsyncOp::DoWork, &state->providerData);

        if (result != E_PENDING)
        {
            if (SUCCEEDED(result))
            {
                result = E_UNEXPECTED;
            }

            XAsyncComplete(&state->providerAsyncBlock, result, 0);
        }
    }

    CleanupProviderForLocation(state, ProviderCleanupLocation::AfterDoWork);
}


HRESULT WINAPI XAsyncGetStatus(
    XAsyncBlock *asyncBlock,
    BOOLEAN wait
) {
    HRESULT result = E_PENDING;
    AsyncStateRef state;
    {
        AsyncBlockInternalGuard internal{ asyncBlock };
        result = internal.GetStatus();
        state = internal.GetState();
    }

    if (wait && state == nullptr) state = FindCompletionWait(asyncBlock);
    if (wait)
    {
        if (state == nullptr)
        {
            assert(result != E_PENDING);
            RETURN_HR_IF(E_INVALIDARG, result == E_PENDING);
        }
        else if (currentCompletion != state.Get())
        {
            if (s_AsyncLibEnablePumpingWait)
            {
                APTTYPE aptType;
                APTTYPEQUALIFIER aptQualifier;
                if (SUCCEEDED(CoGetApartmentType(&aptType, &aptQualifier)) && aptType != APTTYPE_MTA && aptType != APTTYPE_NA)
                {
                    DWORD idx;
                    CoWaitForMultipleHandles(COWAIT_DEFAULT, INFINITE, 1, &state->waitEvent, &idx);
                }
            }
            {
                std::unique_lock<std::mutex> lock(state->waitMutex);

                if (!state->waitSatisfied)
                {
                    AsyncState* s = state.Get();
                    state->waitCondition.wait(lock, [s] { return s->waitSatisfied; });
                }
            }

            result = state->completionResult.load();
        }
    }

    return result;
}

HRESULT WINAPI XAsyncGetResultSize(
    XAsyncBlock* asyncBlock,
    SIZE_T* bufferSize
) {
    HRESULT result = E_PENDING;
    AsyncStateRef state;
    {
        AsyncBlockInternalGuard internal{ asyncBlock };
        result = internal.GetStatus();
        state = internal.GetState();
    }

    *bufferSize = state == nullptr ? 0 : state->resultBufferSize;

    return result;
}

void WINAPI XAsyncCancel(
    XAsyncBlock* asyncBlock
) {
    AsyncStateRef state;
    HRESULT status = E_PENDING;
    {
        AsyncBlockInternalGuard internal{ asyncBlock };
        state = internal.GetState();
        status = internal.GetStatus();
    }

    /* Canceling an operation that already has a terminal result is a no-op.
     * The provider may still hold a completed payload for result retrieval. */
    if (state != nullptr && status == E_PENDING)
    {
        if (TrySetProviderCleanup(state, ProviderCleanupLocation::InCancel))
        {
            state->provider(XAsyncOp::Cancel, &state->providerData);
            RevertProviderCleanup(state, ProviderCleanupLocation::InCancel);
        }
    }
}

static HRESULT __stdcall XAsyncRunProvider(
    XAsyncOp op,
    const XAsyncProviderData* data
)
{
    switch (op)
    {
        case XAsyncOp::Begin:
            return XAsyncSchedule(data->async, 0);

        case XAsyncOp::DoWork:
        {
            auto* work = reinterpret_cast<XAsyncWork*>(data->context);
            HRESULT hr = work(data->async);
            XAsyncComplete(data->async, hr, 0);
            return hr;
        }

        case XAsyncOp::Cancel:
        case XAsyncOp::Cleanup:
        case XAsyncOp::GetResult:
            break;
    }

    return S_OK;
}

HRESULT WINAPI XAsyncRun(
    XAsyncBlock* asyncBlock,
    XAsyncWork* work
) {
    RETURN_IF_FAILED(XAsyncBegin(
        asyncBlock,
        reinterpret_cast<void*>(work),
        reinterpret_cast<void*>(XAsyncRun),
        __FUNCTION__,
        XAsyncRunProvider));

    return S_OK;
}

HRESULT WINAPI XAsyncBegin(
    XAsyncBlock* asyncBlock,
    void* context,
    const void* identity,
    const char* identityName,
    XAsyncProvider* provider
) {
    RETURN_IF_FAILED(AllocState(asyncBlock, 0));

    AsyncStateRef state;
    {
        AsyncBlockInternalGuard internal{ asyncBlock };
        state = internal.GetState();
    }

    state->provider = provider;
    state->providerData.context = context;
    state->identity = identity;
    state->identityName = identityName;

    HRESULT hr = provider(XAsyncOp::Begin, &state->providerData);
    if (FAILED(hr))
    {
        XAsyncComplete(asyncBlock, hr, 0);
    }

    return S_OK;
}

HRESULT WINAPI XAsyncBeginAlloc(
    XAsyncBlock* asyncBlock,
    const void* identity,
    const char* identityName,
    XAsyncProvider* provider,
    size_t contextSize,
    size_t parameterBlockSize,
    void* parameterBlock
) {
    RETURN_HR_IF(E_INVALIDARG, contextSize == 0);

    if (parameterBlockSize != 0)
    {
        RETURN_HR_IF(E_INVALIDARG, parameterBlock == nullptr || parameterBlockSize > contextSize);
    }
    else
    {
        RETURN_HR_IF(E_INVALIDARG, parameterBlock != nullptr);
    }

    RETURN_IF_FAILED(AllocState(asyncBlock, contextSize));

    AsyncStateRef state;
    {
        AsyncBlockInternalGuard internal{ asyncBlock };
        state = internal.GetState();
    }

    assert(state != nullptr);

    state->provider = provider;
    state->identity = identity;
    state->identityName = identityName;

    assert(state->providerData.context != nullptr);
    memset(state->providerData.context, 0, contextSize);

    if (parameterBlockSize != 0)
    {
        memcpy(state->providerData.context, parameterBlock, parameterBlockSize);
    }

    HRESULT hr = provider(XAsyncOp::Begin, &state->providerData);

    if (FAILED(hr))
    {
        XAsyncComplete(asyncBlock, hr, 0);
    }

    return S_OK;
}

HRESULT WINAPI XAsyncSchedule(
    XAsyncBlock* asyncBlock,
    UINT32 delayInMs
) {
    RETURN_HR_IF(E_INVALIDARG, asyncBlock == nullptr);
    HRESULT existingStatus;
    AsyncStateRef state;
    {
        AsyncBlockInternalGuard internal{ asyncBlock };
        state = internal.GetState();
        existingStatus = internal.GetStatus();
    }

    RETURN_HR_IF(existingStatus, FAILED(existingStatus) && existingStatus != E_PENDING);

    RETURN_HR_IF(E_INVALIDARG, state == nullptr);

    bool priorScheduled = false;
    state->workScheduled.compare_exchange_strong(priorScheduled, true);

    if (priorScheduled)
    {
        RETURN_HR(E_UNEXPECTED);
    }

    RETURN_IF_FAILED(XTaskQueueSubmitDelayedCallback(
        state->queue,
        XTaskQueuePort::Work,
        delayInMs,
        state.Get(),
        WorkerCallback));

    state.Detach();

    return S_OK;
}

void WINAPI XAsyncComplete(
    XAsyncBlock* asyncBlock,
    HRESULT result,
    SIZE_T requiredBufferSize
) {
    if (result == E_PENDING)
    {
        return;
    }

    bool completedNow = false;
    bool doCleanup = false;
    AsyncStateRef state;
    {
        AsyncBlockInternalGuard internal{ asyncBlock };

        completedNow = internal.TrySetTerminalStatus(result);

        if ((requiredBufferSize == 0 || FAILED(result)) && completedNow)
        {
            doCleanup = true;
            requiredBufferSize = 0;
            state = internal.ExtractState();
        }
        else
        {
            state = internal.GetState();
        }

        if (completedNow)
        {
            state->providerData.bufferSize = requiredBufferSize;
            state->resultBufferSize = requiredBufferSize;
            state->completionResult.store(result);
            if (state->providerAsyncBlock.callback) RegisterCompletionWait(state);
        }
    }

    if (completedNow)
    {
        FAIL_FAST_IF_FAILED(SignalCompletion(state));
    }

    if (doCleanup)
    {
        TrySetProviderCleanup(state, ProviderCleanupLocation::AfterDoWork);
        CleanupState(std::move(state));
    }
}

HRESULT WINAPI XAsyncGetResult(
    XAsyncBlock* asyncBlock,
    const void* identity,
    SIZE_T bufferSize,
    void* buffer,
    SIZE_T* bufferUsed
) {
    HRESULT result = E_PENDING;
    AsyncStateRef state;
    bool resultsAlreadyReturned;
    bool resultAccessed = false;

    {
        AsyncBlockInternalGuard internal{ asyncBlock };
        result = internal.GetStatus();
        state = internal.GetState();
        resultsAlreadyReturned = internal.GetResultsRetrieved();
    }

    if (SUCCEEDED(result))
    {
        RETURN_HR_IF(E_ILLEGAL_METHOD_CALL, resultsAlreadyReturned);

        if (state == nullptr)
        {
            if (bufferUsed != nullptr)
            {
                *bufferUsed = 0;
            }
        }
        else if (identity != state->identity)
        {
            char buf[100];
            int sprintfResult;
            if (state->identityName != nullptr)
            {
                sprintfResult = snprintf(
                    buf,
                    sizeof(buf),
                    "Call/Result mismatch.  This XAsyncBlock was initiated by '%s'.\r\n",
                    state->identityName);
            }
            else
            {
                sprintfResult = snprintf(buf, sizeof(buf), "Call/Result mismatch\r\n");
            }

            result = E_INVALIDARG;
            // A mismatched call/result is a recoverable API argument error.
            assert(sprintfResult > 0);
        }
        else if (state->resultBufferSize == 0)
        {
            result = E_NOTIMPL;
        }
        else if (state->resultRetrievalStarted.exchange(true))
        {
            result = E_ILLEGAL_METHOD_CALL;
        }
        else
        {
            // Claim even a short read, but never let a foreign identity discard
            // another operation's payload. Leave both outputs alone on failure.
            resultAccessed = true;
            if (!buffer) result = E_INVALIDARG;
            else if (bufferSize < state->resultBufferSize) result = E_NOT_SUFFICIENT_BUFFER;
            else
            {
                if (bufferUsed) *bufferUsed = state->resultBufferSize;
                state->providerData.bufferSize = bufferSize;
                state->providerData.buffer = buffer;
                result = state->provider(XAsyncOp::GetResult, &state->providerData);
            }
        }
    }

    if (resultAccessed && result == E_PENDING) state->resultRetrievalStarted = false;

    // Completion may still own a reference. Never call Cleanup directly here.
    if (resultAccessed && result != E_PENDING && state != nullptr)
    {
        {
            AsyncBlockInternalGuard internal{ asyncBlock };
            internal.ExtractState(true);
        }

        CleanupState(std::move(state));
    }

    return result;
}
