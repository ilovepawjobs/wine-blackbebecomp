#define COBJMACROS
#include "objbase.h"
#include "combase_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ole);

static const GUID runtime_server_iid = {0x1fec1b52,0x5b90,0x4316,{0xb6,0xb2,0xcb,0xee,0xe2,0x55,0xc3,0xd7}};

struct runtime_client
{
    struct runtime_client *next;
    ULONGLONG cookie;
    IUnknown *callback;
    HANDLE process;
};

struct process_monitor;
struct monitor_vtbl
{
    HRESULT (WINAPI *QueryInterface)(struct process_monitor *, REFIID, void **);
    ULONG (WINAPI *AddRef)(struct process_monitor *);
    ULONG (WINAPI *Release)(struct process_monitor *);
    HRESULT (WINAPI *AcceptXRuntimeClient)(struct process_monitor *, IUnknown *, ULONGLONG *);
    HRESULT (WINAPI *DisconnectXRuntimeClient)(struct process_monitor *, ULONGLONG);
};

struct process_monitor
{
    const struct monitor_vtbl *lpVtbl;
    LONG refs;
    SRWLOCK lock;
    ULONGLONG next_cookie;
    struct runtime_client *clients;
};

static ULONG WINAPI monitor_addref(struct process_monitor *monitor)
{
    return InterlockedIncrement(&monitor->refs);
}

static void free_client(struct runtime_client *client)
{
    IUnknown_Release(client->callback);
    CloseHandle(client->process);
    free(client);
}

static ULONG WINAPI monitor_release(struct process_monitor *monitor)
{
    ULONG refs = InterlockedDecrement(&monitor->refs);
    if (!refs)
    {
        struct runtime_client *client = monitor->clients, *next;
        while (client)
        {
            next = client->next;
            free_client(client);
            client = next;
        }
        free(monitor);
    }
    return refs;
}

static HRESULT WINAPI monitor_query(struct process_monitor *monitor, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &runtime_server_iid)) return E_NOINTERFACE;
    *out = monitor;
    monitor_addref(monitor);
    return S_OK;
}

static HRESULT WINAPI monitor_accept(struct process_monitor *monitor, IUnknown *callback, ULONGLONG *cookie)
{
    struct runtime_client *client;
    if (!cookie) return E_POINTER;
    *cookie = 0;
    if (!callback) return E_INVALIDARG;
    if (!(client = calloc(1, sizeof(*client)))) return E_OUTOFMEMORY;
    client->process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, GetCurrentProcessId());
    if (!client->process)
    {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        free(client);
        return hr;
    }
    IUnknown_AddRef(callback);
    client->callback = callback;
    AcquireSRWLockExclusive(&monitor->lock);
    if (!(client->cookie = ++monitor->next_cookie)) client->cookie = ++monitor->next_cookie;
    client->next = monitor->clients;
    monitor->clients = client;
    *cookie = client->cookie;
    TRACE("Gaming runtime client %p registered with cookie %s\n", callback, wine_dbgstr_longlong(client->cookie));
    ReleaseSRWLockExclusive(&monitor->lock);
    return S_OK;
}

static HRESULT WINAPI monitor_disconnect(struct process_monitor *monitor, ULONGLONG cookie)
{
    struct runtime_client **entry, *client = NULL;
    if (!cookie) return E_INVALIDARG;
    AcquireSRWLockExclusive(&monitor->lock);
    for (entry = &monitor->clients; *entry; entry = &(*entry)->next)
        if ((*entry)->cookie == cookie)
        {
            client = *entry;
            *entry = client->next;
            break;
        }
    ReleaseSRWLockExclusive(&monitor->lock);
    if (!client) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    free_client(client);
    return S_OK;
}

static const struct monitor_vtbl monitor_vtbl =
{
    monitor_query, monitor_addref, monitor_release, monitor_accept, monitor_disconnect
};

HRESULT process_monitor_create(REFIID iid, void **out)
{
    struct process_monitor *monitor;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(monitor = calloc(1, sizeof(*monitor)))) return E_OUTOFMEMORY;
    monitor->lpVtbl = &monitor_vtbl;
    monitor->refs = 1;
    hr = monitor_query(monitor, iid, out);
    monitor_release(monitor);
    return hr;
}
