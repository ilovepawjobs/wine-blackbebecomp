#define COBJMACROS
#include "objbase.h"
#include "combase_private.h"

struct service_factory
{
    IClassFactory IClassFactory_iface;
    LONG refs;
    const GUID clsid;
    HRESULT (*create)(REFIID, void **);
};

static struct service_factory *factory_from_iface(IClassFactory *iface)
{
    return CONTAINING_RECORD(iface, struct service_factory, IClassFactory_iface);
}

static HRESULT WINAPI factory_query(IClassFactory *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_IClassFactory)) return E_NOINTERFACE;
    *out = iface;
    IClassFactory_AddRef(iface);
    return S_OK;
}

static ULONG WINAPI factory_addref(IClassFactory *iface)
{
    return InterlockedIncrement(&factory_from_iface(iface)->refs);
}

static ULONG WINAPI factory_release(IClassFactory *iface)
{
    return InterlockedDecrement(&factory_from_iface(iface)->refs);
}

static HRESULT WINAPI factory_create(IClassFactory *iface, IUnknown *outer, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    return factory_from_iface(iface)->create(iid, out);
}

static HRESULT WINAPI factory_lock(IClassFactory *iface, BOOL lock)
{
    if (lock) factory_addref(iface);
    else factory_release(iface);
    return S_OK;
}

static const IClassFactoryVtbl factory_vtbl =
{
    factory_query, factory_addref, factory_release, factory_create, factory_lock
};

static struct service_factory factories[] =
{
    {{&factory_vtbl}, 1, {0x42a916ac,0x911d,0x47db,{0x86,0x76,0x88,0x62,0xec,0x17,0xcc,0x54}}, gamewnf_create},
    {{&factory_vtbl}, 1, {0x8a27d3ce,0x19f3,0x4ce7,{0x8e,0x51,0xcb,0xbd,0xc8,0xde,0xe2,0x91}}, process_monitor_create}
};

HRESULT gaming_services_get_class_object(REFCLSID clsid, REFIID iid, void **out)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(factories); ++i)
        if (IsEqualGUID(clsid, &factories[i].clsid))
            return IClassFactory_QueryInterface(&factories[i].IClassFactory_iface, iid, out);
    return CLASS_E_CLASSNOTAVAILABLE;
}
