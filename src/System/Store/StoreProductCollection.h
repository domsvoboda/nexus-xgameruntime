/* SPDX-License-Identifier: LGPL-2.1-or-later
 * WinRT product listings and owned-product collections.
 * Included inside nexus_store_context after StoreLicenseMap.h. */
static const GUID IID_ProductMap = {0xdbaac6e5,0x61a4,0x5c88,{0xb5,0xd8,0x3a,0x3e,0x16,0x1c,0x3e,0x4a}};
static const GUID IID_ProductPair = {0x0e89a311,0x437a,0x5957,{0x95,0x93,0x8e,0xd6,0x45,0x11,0x54,0x5b}};
static const GUID IID_ProductIterable = {0x78a33722,0xabfb,0x57c0,{0x85,0x3f,0x56,0x16,0xa3,0xab,0x8d,0x57}};
static const GUID IID_ProductIterator = {0x0edb142c,0x9d04,0x532b,{0x81,0xe9,0x4c,0x84,0xab,0x09,0xb3,0x4b}};
static const GUID IID_IAsyncOperation_StoreProductQueryResult = {0x9699e7bb,0xea1f,0x5e03,{0x94,0x39,0xc8,0x0e,0x69,0x77,0xb7,0x11}};
static const GUID IID_StoreStringIterable = {0xe2fcc7c1,0x3bfc,0x5a0b,{0xb2,0xb0,0x72,0xe7,0x69,0xd1,0xcb,0x7e}};

static const GUID IID_CollectionProduct = {0x320e2c52,0xd760,0x450a,{0xa4,0x2b,0x67,0xd1,0xe9,0x01,0xac,0x90}};
static const GUID IID_CollectionResult = {0xd805e6c5,0xd456,0x4ff6,{0x80,0x49,0x90,0x76,0xd5,0x16,0x5f,0x73}};
static const HRESULT PRODUCT_E_BOUNDS = static_cast<HRESULT>(0x8000000b);
struct CollectionProductData
{
    std::string sku, offer, title, description, language, kind;
    bool download = false;
    UINT64 owned_until = 0;
};
enum class ProductQueryMode { Owned, Catalog };
struct ProductQuery
{
    ProductQueryMode mode = ProductQueryMode::Owned;
    UINT32 kinds = 0;
    std::vector<std::string> ids;
};
struct CollectionProductSnapshot
{
    std::vector<CollectionProductData> products;
    UINT64 proof_until = 0;
    ProductQueryMode mode = ProductQueryMode::Owned;
    HRESULT extended_error = S_OK;

    bool has_valid_proof() const { return proof_until > static_cast<UINT64>(std::time(nullptr)); }
    bool listings_available() const { return mode == ProductQueryMode::Catalog || has_valid_proof(); }
};
using ProductSnapshot = std::shared_ptr<const CollectionProductSnapshot>;
static HRESULT query_collection_products(const ProductQuery &, const std::atomic<bool> &, HANDLE,
                                         CollectionProductSnapshot *);
struct ICollectionProduct : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE StoreId(HSTRING *)=0;
    virtual HRESULT STDMETHODCALLTYPE Language(HSTRING *)=0;
    virtual HRESULT STDMETHODCALLTYPE Title(HSTRING *)=0;
    virtual HRESULT STDMETHODCALLTYPE Description(HSTRING *)=0;
    virtual HRESULT STDMETHODCALLTYPE Kind(HSTRING *)=0;
    virtual HRESULT STDMETHODCALLTYPE Download(boolean *)=0;
    virtual HRESULT STDMETHODCALLTYPE Keywords(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Images(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Videos(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Skus(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Owned(boolean *)=0;
    virtual HRESULT STDMETHODCALLTYPE Price(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Json(HSTRING *)=0;
    virtual HRESULT STDMETHODCALLTYPE Link(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Installed(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Purchase(IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE PurchaseProperties(IInspectable *, IInspectable **)=0;
    virtual HRESULT STDMETHODCALLTYPE Offer(HSTRING *)=0;
};
struct IProductPair : IInspectable
{
    virtual HRESULT STDMETHODCALLTYPE Key(HSTRING *) = 0;
    virtual HRESULT STDMETHODCALLTYPE Value(ICollectionProduct **) = 0;
};
struct IProductIterator : IInspectable
{
    virtual HRESULT STDMETHODCALLTYPE Current(IProductPair **) = 0;
    virtual HRESULT STDMETHODCALLTYPE HasCurrent(boolean *) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveNext(boolean *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMany(UINT32, IProductPair **, UINT32 *) = 0;
};
struct IProductIterable : IInspectable
{
    virtual HRESULT STDMETHODCALLTYPE First(IProductIterator **) = 0;
};
struct IProductMap : IInspectable
{
    virtual HRESULT STDMETHODCALLTYPE Lookup(HSTRING, ICollectionProduct **) = 0;
    virtual HRESULT STDMETHODCALLTYPE Size(UINT32 *) = 0;
    virtual HRESULT STDMETHODCALLTYPE HasKey(HSTRING, boolean *) = 0;
    virtual HRESULT STDMETHODCALLTYPE Split(IProductMap **, IProductMap **) = 0;
};
#define PRODUCT_OBJECT_METHODS(type, iid, runtime_name)                                                           \
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override                                      \
    {                                                                                                             \
        if (!out)                                                                                                 \
            return E_POINTER;                                                                                     \
        *out = nullptr;                                                                                           \
        if (!IsEqualGUID(id, IID_IUnknown) && !IsEqualGUID(id, IID_IInspectable) &&                               \
            !IsEqualGUID(id, IID_IAgileObject_) && !IsEqualGUID(id, iid))                                         \
            return E_NOINTERFACE;                                                                                 \
        *out = static_cast<type *>(this);                                                                         \
        AddRef();                                                                                                 \
        return S_OK;                                                                                              \
    }                                                                                                             \
    ULONG STDMETHODCALLTYPE AddRef() override                                                                     \
    {                                                                                                             \
        return ++refs;                                                                                            \
    }                                                                                                             \
    ULONG STDMETHODCALLTYPE Release() override                                                                    \
    {                                                                                                             \
        ULONG n = --refs;                                                                                         \
        if (!n)                                                                                                   \
            delete this;                                                                                          \
        return n;                                                                                                 \
    }                                                                                                             \
    INSPECTABLE_STUBS                                                                                             \
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *name) override                                         \
    {                                                                                                             \
        return make_hstring(runtime_name, name);                                                                  \
    }
class CollectionProduct final : public ICollectionProduct {
    std::atomic<ULONG> refs{1}; ProductSnapshot snapshot; UINT32 index;
    HRESULT text(const std::string &s,HSTRING *v) { if (!v) return E_POINTER; *v=nullptr; if (!snapshot->listings_available()) return E_ACCESSDENIED; return license_string(s,v); }
public:
    CollectionProduct(ProductSnapshot s,UINT32 i):snapshot(std::move(s)),index(i){}
    PRODUCT_OBJECT_METHODS(ICollectionProduct, IID_CollectionProduct, "Windows.Services.Store.StoreProduct")
    HRESULT STDMETHODCALLTYPE StoreId(HSTRING *v) override {return text(snapshot->products[index].sku,v);}
    HRESULT STDMETHODCALLTYPE Language(HSTRING *v) override {return text(snapshot->products[index].language,v);}
    HRESULT STDMETHODCALLTYPE Title(HSTRING *v) override {return text(snapshot->products[index].title,v);}
    HRESULT STDMETHODCALLTYPE Description(HSTRING *v) override {return text(snapshot->products[index].description,v);}
    HRESULT STDMETHODCALLTYPE Kind(HSTRING *v) override {return text(snapshot->products[index].kind,v);}
    HRESULT STDMETHODCALLTYPE Offer(HSTRING *v) override {return text(snapshot->products[index].offer,v);}
    HRESULT STDMETHODCALLTYPE Download(boolean *v) override {if(!v)return E_POINTER;*v=false;if(!snapshot->listings_available())return E_ACCESSDENIED;*v=snapshot->products[index].download;return S_OK;}
    HRESULT STDMETHODCALLTYPE Owned(boolean *v) override
    {
        if (!v) return E_POINTER;
        *v = false;
        if (!snapshot->listings_available()) return E_ACCESSDENIED;
        *v = snapshot->products[index].owned_until > static_cast<UINT64>(std::time(nullptr));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Keywords(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Images(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Videos(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Skus(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Price(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Json(HSTRING *v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Link(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Installed(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE Purchase(IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE PurchaseProperties(IInspectable *,IInspectable **v) override {if(v)*v=nullptr;return E_NOTIMPL;}
};
class ProductPair final : public IProductPair
{
    std::atomic<ULONG> refs{1};
    ProductSnapshot snapshot;
    UINT32 index;

  public:
    ProductPair(ProductSnapshot value, UINT32 i) : snapshot(std::move(value)), index(i)
    {
    }
    PRODUCT_OBJECT_METHODS(IProductPair, IID_ProductPair, "Windows.Foundation.Collections.IKeyValuePair`2")
    HRESULT STDMETHODCALLTYPE Key(HSTRING *v) override
    {
        return license_string(snapshot->products[index].sku, v);
    }
    HRESULT STDMETHODCALLTYPE Value(ICollectionProduct **v) override
    {
        if (!v)
            return E_POINTER;
        *v = nullptr;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        *v = new (std::nothrow) CollectionProduct(snapshot, index);
        return *v ? S_OK : E_OUTOFMEMORY;
    }
};
class ProductIterator final : public IProductIterator
{
    std::atomic<ULONG> refs{1};
    ProductSnapshot snapshot;
    std::atomic<UINT32> position;
    UINT32 end;

  public:
    ProductIterator(ProductSnapshot v, UINT32 b, UINT32 e) : snapshot(std::move(v)), position(b), end(e)
    {
    }
    PRODUCT_OBJECT_METHODS(IProductIterator, IID_ProductIterator, "Windows.Foundation.Collections.IIterator`1")
    HRESULT STDMETHODCALLTYPE Current(IProductPair **v) override
    {
        if (!v)
            return E_POINTER;
        *v = nullptr;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        UINT32 i = position;
        if (i >= end)
            return PRODUCT_E_BOUNDS;
        *v = new (std::nothrow) ProductPair(snapshot, i);
        return *v ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE HasCurrent(boolean *v) override
    {
        if (!v)
            return E_POINTER;
        *v = false;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        *v = position < end;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE MoveNext(boolean *v) override
    {
        if (!v)
            return E_POINTER;
        *v = false;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        UINT32 i = position;
        while (i < end && !position.compare_exchange_weak(i, i + 1))
        {
        }
        *v = position < end;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMany(UINT32 capacity, IProductPair **values, UINT32 *actual) override
    {
        if (!actual || (capacity && !values))
            return E_POINTER;
        *actual = 0;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        UINT32 first = position, n;
        do
        {
            n = std::min(capacity, end - first);
        } while (!position.compare_exchange_weak(first, first + n));
        for (UINT32 i = 0; i < n; ++i)
        {
            values[i] = new (std::nothrow) ProductPair(snapshot, first + i);
            if (!values[i])
            {
                for (UINT32 j = 0; j < i; ++j)
                {
                    values[j]->Release();
                    values[j] = nullptr;
                }
                return E_OUTOFMEMORY;
            }
        }
        *actual = n;
        return S_OK;
    }
};
class ProductMap final : public IProductMap, public IProductIterable
{
    std::atomic<ULONG> refs{1};
    ProductSnapshot snapshot;
    UINT32 begin, end;
    bool matches(HSTRING key, UINT32 i) const
    {
        UINT32 n;
        const WCHAR *s = WindowsGetStringRawBuffer(key, &n);
        const auto &sku = snapshot->products[i].sku;
        if (n != sku.size())
            return false;
        for (UINT32 j = 0; j < n; ++j)
            if (s[j] != (unsigned char)sku[j])
                return false;
        return true;
    }

  public:
    ProductMap(ProductSnapshot v, UINT32 b, UINT32 e) : snapshot(std::move(v)), begin(b), end(e)
    {
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (IsEqualGUID(id, IID_ProductIterable))
            *out = static_cast<IProductIterable *>(this);
        else if (IsEqualGUID(id, IID_IUnknown) || IsEqualGUID(id, IID_IInspectable) ||
                 IsEqualGUID(id, IID_IAgileObject_) || IsEqualGUID(id, IID_ProductMap))
            *out = static_cast<IProductMap *>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++refs;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG n = --refs;
        if (!n)
            delete this;
        return n;
    }
    INSPECTABLE_STUBS
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING *n) override
    {
        return make_hstring("Windows.Foundation.Collections.IMapView`2", n);
    }
    HRESULT STDMETHODCALLTYPE Lookup(HSTRING key, ICollectionProduct **v) override
    {
        if (!v)
            return E_POINTER;
        *v = nullptr;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        for (UINT32 i = begin; i < end; ++i)
            if (matches(key, i))
            {
                *v = new (std::nothrow) CollectionProduct(snapshot, i);
                return *v ? S_OK : E_OUTOFMEMORY;
            }
        return PRODUCT_E_BOUNDS;
    }
    HRESULT STDMETHODCALLTYPE Size(UINT32 *v) override
    {
        if (!v)
            return E_POINTER;
        *v = 0;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        *v = end - begin;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE HasKey(HSTRING key, boolean *v) override
    {
        if (!v)
            return E_POINTER;
        *v = false;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        for (UINT32 i = begin; i < end; ++i)
            if (matches(key, i))
            {
                *v = true;
                break;
            }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Split(IProductMap **a, IProductMap **b) override
    {
        if (a && a == b)
            return E_INVALIDARG;
        if (!a || !b)
            return E_POINTER;
        *a = *b = nullptr;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        if (end - begin < 2)
            return S_OK;
        UINT32 mid = begin + (end - begin) / 2;
        *a = new (std::nothrow) ProductMap(snapshot, begin, mid);
        *b = new (std::nothrow) ProductMap(snapshot, mid, end);
        if (!*a || !*b)
        {
            if (*a)
                (*a)->Release();
            if (*b)
                (*b)->Release();
            *a = *b = nullptr;
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE First(IProductIterator **v) override
    {
        if (!v)
            return E_POINTER;
        *v = nullptr;
        if (!snapshot->listings_available())
            return E_ACCESSDENIED;
        *v = new (std::nothrow) ProductIterator(snapshot, begin, end);
        return *v ? S_OK : E_OUTOFMEMORY;
    }
};

struct ICollectionResult : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Products(IProductMap **)=0;
    virtual HRESULT STDMETHODCALLTYPE ExtendedError(HRESULT *)=0;
};
class CollectionResult final : public ICollectionResult {
    std::atomic<ULONG> refs{1}; ProductSnapshot snapshot;
public:
    explicit CollectionResult(CollectionProductSnapshot s):snapshot(std::make_shared<const CollectionProductSnapshot>(std::move(s))){}
    PRODUCT_OBJECT_METHODS(ICollectionResult,IID_CollectionResult,"Windows.Services.Store.StoreProductQueryResult")
    HRESULT STDMETHODCALLTYPE Products(IProductMap **v) override {
        if(!v)return E_POINTER;*v=nullptr;if(!snapshot->listings_available())return E_ACCESSDENIED;
        *v=new(std::nothrow) ProductMap(snapshot,0,snapshot->products.size());return *v?S_OK:E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE ExtendedError(HRESULT *v) override {if(!v)return E_POINTER;*v=snapshot->extended_error;return S_OK;}
};
#undef PRODUCT_OBJECT_METHODS
struct CollectionTask
{
    ProductQuery query;

    HRESULT operator()(const std::atomic<bool> &canceled, HANDLE event, ICollectionResult **out) const
    {
        *out = nullptr;
        CollectionProductSnapshot snapshot;
        HRESULT hr = query_collection_products(query, canceled, event, &snapshot);
        if (FAILED(hr))
        {
            if (query.mode == ProductQueryMode::Owned || canceled || hr == E_ABORT || hr == E_OUTOFMEMORY) return hr;
            snapshot = {};
            snapshot.mode = query.mode;
            snapshot.extended_error = hr;
        }
        try { *out = new (std::nothrow) CollectionResult(std::move(snapshot)); }
        catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
        return *out ? S_OK : E_OUTOFMEMORY;
    }
};
using CollectionOperation=StoreAsyncOperation<ICollectionResult,&IID_IAsyncOperation_StoreProductQueryResult,CollectionTask>;

struct IStoreStringIterator : IInspectable {
 virtual HRESULT STDMETHODCALLTYPE Current(HSTRING *)=0;
 virtual HRESULT STDMETHODCALLTYPE HasCurrent(boolean *)=0;
 virtual HRESULT STDMETHODCALLTYPE MoveNext(boolean *)=0;
 virtual HRESULT STDMETHODCALLTYPE GetMany(UINT32,HSTRING *,UINT32 *)=0;
};
struct IStoreStringIterable : IInspectable { virtual HRESULT STDMETHODCALLTYPE First(IStoreStringIterator **)=0; };
template<typename Accept>
static HRESULT for_each_store_string(IInspectable *input, UINT32 limit, Accept accept)
{
    if (!input) return E_INVALIDARG;

    IStoreStringIterable *iterable = nullptr;
    HRESULT hr = input->QueryInterface(IID_StoreStringIterable, (void **)&iterable);
    if (FAILED(hr)) return hr;
    IStoreStringIterator *iterator = nullptr;
    hr = iterable->First(&iterator);
    iterable->Release();
    if (FAILED(hr)) return hr;
    if (!iterator) return E_UNEXPECTED;

    UINT32 count = 0;
    boolean more = false;
    hr = iterator->HasCurrent(&more);
    while (SUCCEEDED(hr) && more)
    {
        if (count == limit)
        {
            hr = E_INVALIDARG;
            break;
        }
        HSTRING value = nullptr;
        hr = iterator->Current(&value);
        if (SUCCEEDED(hr)) hr = accept(value);
        WindowsDeleteString(value);
        ++count;
        if (SUCCEEDED(hr)) hr = iterator->MoveNext(&more);
    }
    iterator->Release();
    return SUCCEEDED(hr) && !count ? E_INVALIDARG : hr;
}

static HRESULT collection_kinds(IInspectable *input, UINT32 *out)
{
    *out = 0;
    return for_each_store_string(input, 32, [&](HSTRING value) -> HRESULT
    {
        UINT32 length;
        const WCHAR *kind = WindowsGetStringRawBuffer(value, &length);
        if (wcslen(kind) != length) return E_INVALIDARG;
        if (!wcscmp(kind, L"Consumable")) *out |= 1;
        else if (!wcscmp(kind, L"Durable")) *out |= 2;
        else if (!wcscmp(kind, L"Game") || !wcscmp(kind, L"Application")) *out |= 4;
        else if (!wcscmp(kind, L"Pass")) *out |= 8;
        else if (!wcscmp(kind, L"UnmanagedConsumable")) *out |= 16;
        else return E_INVALIDARG;
        return S_OK;
    });
}

static HRESULT collection_store_ids(IInspectable *input, std::vector<std::string> &ids)
{
    return for_each_store_string(input, store_catalog_max_ids, [&](HSTRING value) -> HRESULT
    {
        UINT32 length;
        const WCHAR *text = WindowsGetStringRawBuffer(value, &length);
        char id[13] = {};
        if (length != sizeof(id) - 1) return E_INVALIDARG;
        for (UINT32 i = 0; i < length; ++i)
        {
            WCHAR ch = text[i];
            if (ch >= L'a' && ch <= L'z') ch -= L'a' - L'A';
            if (!((ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9'))) return E_INVALIDARG;
            id[i] = static_cast<char>(ch);
        }
        try { ids.emplace_back(id); }
        catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
        return S_OK;
    });
}

static HRESULT start_collection(IInspectable *kinds, IInspectable **out, IInspectable *ids = nullptr)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    CollectionTask task{};
    HRESULT hr = collection_kinds(kinds, &task.query.kinds);
    if (FAILED(hr)) return hr;
    if (ids)
    {
        task.query.mode = ProductQueryMode::Catalog;
        if (FAILED(hr = collection_store_ids(ids, task.query.ids))) return hr;
    }
    auto *op = new (std::nothrow) CollectionOperation(std::move(task));
    if (!op) return E_OUTOFMEMORY;
    hr = op->start();
    if (FAILED(hr))
    {
        op->Release();
        return hr;
    }
    *out = static_cast<StoreAsyncInterface<ICollectionResult> *>(op);
    return S_OK;
}
