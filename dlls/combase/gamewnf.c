#define COBJMACROS
#include "objbase.h"
#include "winstring.h"
#include "combase_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ole);

static const GUID gamewnf_client_iid = {0x66e7f310,0xe333,0x40ec,{0x98,0xc3,0xe4,0xe2,0x2c,0x94,0x55,0x05}};
static const GUID gamewnf_server_iid = {0xef8615e3,0xb070,0x48de,{0xb1,0x15,0x30,0x2f,0xf9,0xa8,0xa1,0xb8}};

struct shared_node
{
    DWORD next, prev;
};

struct shared_listener
{
    struct shared_node node;
    WCHAR name[65];
};

struct shared_header
{
    DWORD version, allocated;
    BYTE data_head[32];
    struct shared_listener listeners, free_list;
};

C_ASSERT(sizeof(struct shared_header) == 320);
C_ASSERT(sizeof(struct shared_listener) == 140);

struct gamewnf_client;
struct client_vtbl
{
    HRESULT (WINAPI *QueryInterface)(struct gamewnf_client *, REFIID, void **);
    ULONG (WINAPI *AddRef)(struct gamewnf_client *);
    ULONG (WINAPI *Release)(struct gamewnf_client *);
    HRESULT (WINAPI *GetListenerName)(struct gamewnf_client *, HSTRING *);
};

struct gamewnf_client
{
    const struct client_vtbl *lpVtbl;
    LONG refs;
    HANDLE event, mapping, mutex;
    WCHAR name[65];
};

static ULONG WINAPI client_addref(struct gamewnf_client *client)
{
    return InterlockedIncrement(&client->refs);
}

static ULONG WINAPI client_release(struct gamewnf_client *client)
{
    ULONG refs = InterlockedDecrement(&client->refs);
    if (!refs)
    {
        if (client->event) CloseHandle(client->event);
        if (client->mapping) CloseHandle(client->mapping);
        if (client->mutex) CloseHandle(client->mutex);
        free(client);
    }
    return refs;
}

static HRESULT WINAPI client_query(struct gamewnf_client *client, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &gamewnf_client_iid)) return E_NOINTERFACE;
    *out = client;
    client_addref(client);
    return S_OK;
}

static HRESULT WINAPI client_name(struct gamewnf_client *client, HSTRING *name)
{
    if (!name) return E_POINTER;
    return WindowsCreateString(client->name, wcslen(client->name), name);
}

static const struct client_vtbl client_vtbl =
{
    client_query, client_addref, client_release, client_name
};

static struct shared_node *get_node(struct shared_header *header, DWORD offset)
{
    return (struct shared_node *)((BYTE *)header + offset);
}

static void unlink_node(struct shared_header *header, DWORD offset)
{
    struct shared_node *node = get_node(header, offset);
    get_node(header, node->prev)->next = node->next;
    get_node(header, node->next)->prev = node->prev;
}

static void insert_node(struct shared_header *header, DWORD head, DWORD offset)
{
    struct shared_node *node = get_node(header, offset), *list = get_node(header, head);
    node->prev = list->prev;
    node->next = head;
    get_node(header, list->prev)->next = offset;
    list->prev = offset;
}

static BOOL validate_list(struct shared_header *header, DWORD head)
{
    DWORD offset = get_node(header, head)->next, prev = head, count = 0;
    while (offset != head)
    {
        struct shared_node *node;
        if (++count > 0x100000 / sizeof(struct shared_node) || offset % sizeof(DWORD) ||
            offset < sizeof(*header) || offset > header->allocated - sizeof(struct shared_listener))
            return FALSE;
        node = get_node(header, offset);
        if (node->prev != prev) return FALSE;
        prev = offset;
        offset = node->next;
    }
    return get_node(header, head)->prev == prev;
}

static HRESULT register_listener(struct gamewnf_client *client)
{
    struct shared_header *header;
    struct shared_listener *listener;
    DWORD wait, offset, next, head = offsetof(struct shared_header, listeners);
    HANDLE event;
    HRESULT hr = S_OK;
    BOOL created;
    GUID guid;
    WCHAR text[39], *dst;
    const WCHAR *src;

    if (FAILED(hr = CoCreateGuid(&guid))) return hr;
    StringFromGUID2(&guid, text, ARRAY_SIZE(text));
    wcscpy(client->name, L"Global\\GameWnf_Listener_");
    dst = client->name + wcslen(client->name);
    for (src = text; *src; ++src)
        if (*src != '{' && *src != '}' && *src != '-') *dst++ = *src;
    *dst = 0;
    if (!(client->event = CreateEventW(NULL, FALSE, FALSE, client->name)))
        return HRESULT_FROM_WIN32(GetLastError());
    if (!(client->mutex = CreateMutexW(NULL, FALSE, L"Global\\GameWnf_Mutex")))
        return HRESULT_FROM_WIN32(GetLastError());
    wait = WaitForSingleObject(client->mutex, 30000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
        return HRESULT_FROM_WIN32(wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
    client->mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                        0x100000, L"Global\\GameWnf_Memory");
    created = GetLastError() != ERROR_ALREADY_EXISTS;
    if (!client->mapping)
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        goto unlock;
    }
    header = MapViewOfFile(client->mapping, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0, 0x100000);
    if (!header)
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        goto unlock;
    }
    if (created)
    {
        header->version = 1;
        header->allocated = sizeof(*header);
        get_node(header, 8)->next = get_node(header, 8)->prev = 8;
        header->listeners.node.next = header->listeners.node.prev = head;
        header->free_list.node.next = header->free_list.node.prev = offsetof(struct shared_header, free_list);
    }
    if (header->version != 1 || header->allocated < sizeof(*header) || header->allocated > 0x100000 ||
        !validate_list(header, head) || !validate_list(header, offsetof(struct shared_header, free_list)))
    {
        hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        goto unmap;
    }
    for (offset = header->listeners.node.next; offset != head; offset = next)
    {
        if (offset < sizeof(*header) || offset > header->allocated - sizeof(*listener))
        {
            hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            goto unmap;
        }
        listener = (struct shared_listener *)get_node(header, offset);
        next = listener->node.next;
        if (wcsnlen(listener->name, ARRAY_SIZE(listener->name)) == ARRAY_SIZE(listener->name))
        {
            hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            goto unmap;
        }
        event = OpenEventW(SYNCHRONIZE, FALSE, listener->name);
        if (event) CloseHandle(event);
        else if (GetLastError() == ERROR_FILE_NOT_FOUND)
        {
            unlink_node(header, offset);
            insert_node(header, offsetof(struct shared_header, free_list), offset);
        }
    }
    offset = header->free_list.node.next;
    if (offset != offsetof(struct shared_header, free_list))
        unlink_node(header, offset);
    else
    {
        if (header->allocated > 0x100000 - sizeof(*listener))
        {
            hr = E_OUTOFMEMORY;
            goto unmap;
        }
        offset = header->allocated;
        header->allocated += sizeof(*listener);
    }
    listener = (struct shared_listener *)get_node(header, offset);
    wcscpy(listener->name, client->name);
    insert_node(header, head, offset);
    TRACE("GameWNF listener %s at %#lx\n", debugstr_w(client->name), offset);
unmap:
    UnmapViewOfFile(header);
unlock:
    ReleaseMutex(client->mutex);
    return hr;
}

struct gamewnf_server;
struct server_vtbl
{
    HRESULT (WINAPI *QueryInterface)(struct gamewnf_server *, REFIID, void **);
    ULONG (WINAPI *AddRef)(struct gamewnf_server *);
    ULONG (WINAPI *Release)(struct gamewnf_server *);
    HRESULT (WINAPI *CreateClient)(struct gamewnf_server *, struct gamewnf_client **);
};

struct gamewnf_server
{
    const struct server_vtbl *lpVtbl;
    LONG refs;
};

static ULONG WINAPI server_addref(struct gamewnf_server *server)
{
    return InterlockedIncrement(&server->refs);
}

static ULONG WINAPI server_release(struct gamewnf_server *server)
{
    ULONG refs = InterlockedDecrement(&server->refs);
    if (!refs) free(server);
    return refs;
}

static HRESULT WINAPI server_query(struct gamewnf_server *server, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &gamewnf_server_iid)) return E_NOINTERFACE;
    *out = server;
    server_addref(server);
    return S_OK;
}

static HRESULT WINAPI server_client(struct gamewnf_server *server, struct gamewnf_client **out)
{
    struct gamewnf_client *client;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(client = calloc(1, sizeof(*client)))) return E_OUTOFMEMORY;
    client->lpVtbl = &client_vtbl;
    client->refs = 1;
    if (FAILED(hr = register_listener(client)))
    {
        client_release(client);
        return hr;
    }
    *out = client;
    return S_OK;
}

static const struct server_vtbl server_vtbl =
{
    server_query, server_addref, server_release, server_client
};

HRESULT gamewnf_create(REFIID iid, void **out)
{
    struct gamewnf_server *server;
    HRESULT hr;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(server = calloc(1, sizeof(*server)))) return E_OUTOFMEMORY;
    server->lpVtbl = &server_vtbl;
    server->refs = 1;
    hr = server_query(server, iid, out);
    server_release(server);
    return hr;
}
