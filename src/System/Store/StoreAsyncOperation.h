/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Shared WinRT Store operation lifetime and cancellation. Task work runs off the
 * calling apartment. Cancellation publishes once while the worker retains its
 * operation, callback and native query storage until transport has drained. */
#ifndef NEXUS_STORE_ASYNC_NOTE
#define NEXUS_STORE_ASYNC_NOTE(phase, hr) ((void)0)
#endif
template<class ResultInterface> struct StoreAsyncInterface;
template<class ResultInterface> struct StoreAsyncHandler : IUnknown {
 virtual HRESULT STDMETHODCALLTYPE Invoke(StoreAsyncInterface<ResultInterface> *,int)=0;
};
template<class ResultInterface> struct StoreAsyncInterface : IInspectable {
 virtual HRESULT STDMETHODCALLTYPE put_Completed(StoreAsyncHandler<ResultInterface> *)=0;
 virtual HRESULT STDMETHODCALLTYPE get_Completed(StoreAsyncHandler<ResultInterface> **)=0;
 virtual HRESULT STDMETHODCALLTYPE GetResults(ResultInterface **)=0;
};
template<class ResultInterface, const GUID *Id, class Task>
class StoreAsyncOperation final : public StoreAsyncInterface<ResultInterface>, public IAsyncInfo_
{
    Task task;
    const UINT32 operation_id = next_store_operation_id();
    std::atomic<ULONG> refs{ 1 };
    SRWLOCK lock = SRWLOCK_INIT;
    int status = STATUS_STARTED;
    BOOL handler_set = FALSE;
    bool closed = false;
    std::atomic<bool> canceled{ false };
    HANDLE cancel_event = nullptr;
    HRESULT error = S_OK;
    StoreAsyncHandler<ResultInterface> *handler = nullptr;
    ResultInterface *result = nullptr;

    static void CALLBACK worker( PTP_CALLBACK_INSTANCE, void *arg )
    {
        auto *operation = static_cast<StoreAsyncOperation *>( arg );
        StoreAsyncHandler<ResultInterface> *notify;
        ResultInterface *value = nullptr;
        HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HRESULT hr = com;
        try { if (SUCCEEDED(com)) hr = operation->task(operation->canceled, operation->cancel_event, &value); }
        catch (const std::bad_alloc &) { hr=E_OUTOFMEMORY; }
        if (SUCCEEDED(hr) && !value) hr=E_UNEXPECTED;
        NEXUS_STORE_ASYNC_NOTE("store-winrt-async-task", hr);
        AcquireSRWLockExclusive( &operation->lock );
        if ( operation->status != STATUS_STARTED )
        {
            ReleaseSRWLockExclusive( &operation->lock );
            if ( value ) value->Release();
            operation->Release();
            if (SUCCEEDED(com)) CoUninitialize();
            return;
        }
        operation->result = value;
        operation->error = hr;
        operation->status = SUCCEEDED( hr ) ? STATUS_COMPLETED : STATUS_ERROR;
        const int terminal = operation->status;
        notify = operation->handler;
        if ( notify ) notify->AddRef();
        ReleaseSRWLockExclusive( &operation->lock );

        if ( notify )
        {
            HRESULT callback_hr = notify->Invoke( operation, terminal );
            NEXUS_STORE_ASYNC_NOTE("store-winrt-async-callback", callback_hr);
            notify->Release();
        }
        operation->Release(); /* worker reference */
        if (SUCCEEDED(com)) CoUninitialize();
        return;
    }

public:
    explicit StoreAsyncOperation(Task value):task(std::move(value)){}
    HRESULT start()
    {
        cancel_event = CreateEventW( nullptr, TRUE, canceled.load(), nullptr );
        if ( !cancel_event ) return HRESULT_FROM_WIN32( GetLastError() );
        AddRef(); /* worker reference */
        if ( !TrySubmitThreadpoolCallback( worker, this, nullptr ) )
        {
            const HRESULT hr = HRESULT_FROM_WIN32( GetLastError() );
            Release();
            return hr;
        }
        return S_OK;
    }

    ~StoreAsyncOperation()
    {
        if ( cancel_event ) CloseHandle( cancel_event );
        if ( handler ) handler->Release();
        if ( result ) result->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface( REFIID iid, void **out ) override
    {
        if ( !out ) return E_POINTER;
        if ( IsEqualGUID( iid, IID_IUnknown ) || IsEqualGUID( iid, IID_IInspectable ) ||
             IsEqualGUID( iid, IID_IAgileObject_ ) || IsEqualGUID( iid, *Id ) )
            *out = static_cast<StoreAsyncInterface<ResultInterface> *>( this );
        else if ( IsEqualGUID( iid, IID_IAsyncInfo_ ) )
            *out = static_cast<IAsyncInfo_ *>( this );
        else
        {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG count = --refs;
        if ( !count ) delete this;
        return count;
    }
    INSPECTABLE_STUBS
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName( HSTRING *name ) override
    {
        if ( !name ) return E_POINTER;
        *name = nullptr;
        return E_NOTIMPL;
    }

    /* IAsyncOperation<StoreAppLicense> */
    HRESULT STDMETHODCALLTYPE put_Completed( StoreAsyncHandler<ResultInterface> *value ) override
    {
        int terminal;
        AcquireSRWLockExclusive( &lock );
        if ( closed ) { ReleaseSRWLockExclusive( &lock ); return RO_E_CLOSED; }
        if ( handler_set )
        {
            ReleaseSRWLockExclusive( &lock );
            return E_ILLEGAL_DELEGATE_ASSIGNMENT_;
        }
        handler_set = TRUE;
        terminal = status;
        if ( value ) value->AddRef();
        handler = value;
        if ( terminal != STATUS_STARTED && value ) value->AddRef();
        ReleaseSRWLockExclusive( &lock );
        if ( terminal != STATUS_STARTED && value )
        {
            value->Invoke( this, terminal );
            value->Release();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Completed( StoreAsyncHandler<ResultInterface> **value ) override
    {
        if ( !value ) return E_POINTER;
        *value = nullptr;
        AcquireSRWLockShared( &lock );
        if ( closed ) { ReleaseSRWLockShared( &lock ); return RO_E_CLOSED; }
        *value = handler;
        if ( handler ) handler->AddRef();
        ReleaseSRWLockShared( &lock );
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetResults( ResultInterface **value ) override
    {
        if ( !value ) return E_POINTER;
        *value = nullptr;
        HRESULT hr = S_OK;
        AcquireSRWLockShared( &lock );
        if ( closed ) hr = RO_E_CLOSED;
        else if ( status == STATUS_CANCELED ) hr = E_ABORT;
        else if ( status == STATUS_ERROR ) hr = error;
        else if ( status != STATUS_COMPLETED )
            hr = E_ILLEGAL_METHOD_CALL_;
        else if ( !result )
            hr = E_OUTOFMEMORY;
        else
        {
            *value = result;
            result->AddRef();
        }
        ReleaseSRWLockShared( &lock );
        NEXUS_STORE_ASYNC_NOTE("store-winrt-async-results", hr);
        return hr;
    }

    /* IAsyncInfo */
    HRESULT STDMETHODCALLTYPE get_Id( UINT32 *id ) override
    {
        if ( !id ) return E_POINTER;
        *id = operation_id;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Status( int *value ) override
    {
        if ( !value ) return E_POINTER;
        AcquireSRWLockShared( &lock );
        if ( closed ) { ReleaseSRWLockShared( &lock ); return RO_E_CLOSED; }
        *value = status;
        ReleaseSRWLockShared( &lock );
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_ErrorCode( HRESULT *code ) override
    {
        if ( !code ) return E_POINTER;
        AcquireSRWLockShared( &lock );
        if ( closed ) { ReleaseSRWLockShared( &lock ); return RO_E_CLOSED; }
        *code = error;
        ReleaseSRWLockShared( &lock );
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Cancel() override
    {
        StoreAsyncHandler<ResultInterface> *notify = nullptr;
        AcquireSRWLockExclusive( &lock );
        if ( closed ) { ReleaseSRWLockExclusive( &lock ); return RO_E_CLOSED; }
        if ( status == STATUS_STARTED )
        {
            canceled = true;
            if ( cancel_event ) SetEvent( cancel_event );
            status = STATUS_CANCELED;
            error = E_ABORT;
            notify = handler;
            if ( notify ) notify->AddRef();
        }
        ReleaseSRWLockExclusive( &lock );
        if ( notify ) { notify->Invoke( this, STATUS_CANCELED ); notify->Release(); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Close() override
    {
        AcquireSRWLockExclusive( &lock );
        if ( status == STATUS_STARTED ) { ReleaseSRWLockExclusive( &lock ); return E_ILLEGAL_METHOD_CALL_; }
        closed = true;
        ReleaseSRWLockExclusive( &lock );
        return S_OK;
    }
};
