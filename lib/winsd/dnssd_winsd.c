/**
 *  Windows-native DNS-SD backend for UxPlay's dnssd.h interface.
 *  Copyright (C) 2026  Koyk Studio (castpc-airplay, based on UxPlay)
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  Uses Windows' own mDNS responder through DnsServiceRegister / DnsServiceDeRegister
 *  (dnsapi.dll, Windows 10 version 1809 and later), loaded at run time so the program
 *  still starts (and says why) on a Windows without them.
 */

#include <winsock2.h>
#include <windows.h>
#include <windns.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../dnssd.h"
#include "../dnssdint.h"
#include "../global.h"
#include "../utils.h"

#define WINSD_MAX_NAME 256
#define WINSD_MAX_TXT 24
#define WINSD_TXT_BYTES 1024

/* MinGW's windns.h may lack the DNS-SD service API: our own copies of the documented types. */
typedef struct {
    LPWSTR pszInstanceName;
    LPWSTR pszHostName;
    IP4_ADDRESS *ip4Address;
    IP6_ADDRESS *ip6Address;
    WORD wPort;
    WORD wPriority;
    WORD wWeight;
    DWORD dwPropertyCount;
    PWSTR *keys;
    PWSTR *values;
    DWORD dwInterfaceIndex;
} winsd_instance_t;

typedef VOID (WINAPI *winsd_complete_fn)(DWORD status, PVOID ctx, winsd_instance_t *instance);

typedef struct {
    ULONG Version;
    ULONG InterfaceIndex;
    winsd_instance_t *pServiceInstance;
    winsd_complete_fn pRegisterCompletionCallback;
    PVOID pQueryContext;
    HANDLE hCredentials;
    BOOL unicastEnabled;
} winsd_register_request_t;

typedef struct { PVOID reserved; } winsd_cancel_t;

typedef winsd_instance_t *(WINAPI *construct_fn)(PCWSTR, PCWSTR, IP4_ADDRESS *, IP6_ADDRESS *, WORD, WORD, WORD,
                                                 DWORD, PCWSTR *, PCWSTR *);
typedef DWORD (WINAPI *register_fn)(winsd_register_request_t *, winsd_cancel_t *);
typedef VOID (WINAPI *free_fn)(winsd_instance_t *);

static construct_fn p_construct;
static register_fn p_register;
static register_fn p_deregister;
static free_fn p_free;

typedef struct {
    int count;
    char keys[WINSD_MAX_TXT][32];
    char values[WINSD_MAX_TXT][128];
    unsigned char bytes[WINSD_TXT_BYTES];   /* the same record in DNS TXT wire form, for dnssd_get_*_txt */
    int length;
} winsd_txt_t;

typedef struct {
    winsd_txt_t txt;
    char name[WINSD_MAX_NAME];             /* e.g. "Cast to PC._airplay._tcp.local" */
    unsigned short port;
    int registered;
    winsd_instance_t *instance;
    winsd_register_request_t request;
    HANDLE done;                           /* set by the completion callback */
    DWORD status;
} winsd_service_t;

typedef struct dnssd_private_s {
    char host_name[WINSD_MAX_NAME];        /* "<computer name>.local" */
    winsd_service_t raop;
    winsd_service_t airplay;
} dnssd_private_t;

static int winsd_load(void)
{
    if (p_register) return 0;
    HMODULE dll = LoadLibraryW(L"dnsapi.dll");
    if (!dll) return -1;
    p_construct = (construct_fn) GetProcAddress(dll, "DnsServiceConstructInstance");
    p_register = (register_fn) GetProcAddress(dll, "DnsServiceRegister");
    p_deregister = (register_fn) GetProcAddress(dll, "DnsServiceDeRegister");
    p_free = (free_fn) GetProcAddress(dll, "DnsServiceFreeInstance");
    if (!p_construct || !p_register || !p_deregister || !p_free) {
        p_register = NULL;
        return -1;
    }
    return 0;
}

static wchar_t *winsd_wide(const char *utf8)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    wchar_t *w = (wchar_t *) calloc(n ? n : 1, sizeof(wchar_t));
    if (w && n) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, n);
    return w;
}

static int txt_add(winsd_txt_t *txt, const char *key, const char *value)
{
    size_t kl = strlen(key), vl = strlen(value);
    if (txt->count >= WINSD_MAX_TXT || kl >= 32 || vl >= 128) return -1;
    if (txt->length + 1 + kl + 1 + vl > WINSD_TXT_BYTES) return -1;
    snprintf(txt->keys[txt->count], 32, "%s", key);
    snprintf(txt->values[txt->count], 128, "%s", value);
    txt->count++;
    txt->bytes[txt->length++] = (unsigned char) (kl + 1 + vl);
    memcpy(txt->bytes + txt->length, key, kl); txt->length += kl;
    txt->bytes[txt->length++] = '=';
    memcpy(txt->bytes + txt->length, value, vl); txt->length += vl;
    return 0;
}

static VOID WINAPI winsd_on_complete(DWORD status, PVOID ctx, winsd_instance_t *instance)
{
    winsd_service_t *service = (winsd_service_t *) ctx;
    service->status = status;
    if (instance && p_free) p_free(instance);
    SetEvent(service->done);
}

static void winsd_free_instance(winsd_service_t *service)
{
    if (service->instance) {
        p_free(service->instance);
        service->instance = NULL;
    }
}

static int winsd_register(dnssd_private_t *dnssd, winsd_service_t *service)
{
    PCWSTR keys[WINSD_MAX_TXT], values[WINSD_MAX_TXT];
    wchar_t *wkeys[WINSD_MAX_TXT] = {0}, *wvalues[WINSD_MAX_TXT] = {0};
    int ret = -1;

    for (int i = 0; i < service->txt.count; i++) {
        wkeys[i] = winsd_wide(service->txt.keys[i]);
        wvalues[i] = winsd_wide(service->txt.values[i]);
        keys[i] = wkeys[i];
        values[i] = wvalues[i];
    }
    wchar_t *wname = winsd_wide(service->name);
    wchar_t *whost = winsd_wide(dnssd->host_name);

    winsd_free_instance(service);
    service->instance = p_construct(wname, whost, NULL, NULL, service->port, 0, 0,
                                    (DWORD) service->txt.count, keys, values);
    if (service->instance) {
        memset(&service->request, 0, sizeof(service->request));
        service->request.Version = 1;  /* DNS_QUERY_REQUEST_VERSION1 */
        service->request.InterfaceIndex = 0;  /* all interfaces */
        service->request.pServiceInstance = service->instance;
        service->request.pRegisterCompletionCallback = winsd_on_complete;
        service->request.pQueryContext = service;
        ResetEvent(service->done);
        DWORD rc = p_register(&service->request, NULL);
        if (rc == DNS_REQUEST_PENDING) {
            /* Windows probes the name first (about 1 s); wait for the answer. */
            if (WaitForSingleObject(service->done, 5000) == WAIT_OBJECT_0 && service->status == ERROR_SUCCESS) {
                ret = 0;
            } else {
                fprintf(stderr, "winsd: registering %s failed: status %lu\n", service->name,
                        (unsigned long) service->status);
            }
        } else {
            fprintf(stderr, "winsd: DnsServiceRegister(%s) returned %lu\n", service->name, (unsigned long) rc);
        }
    }
    for (int i = 0; i < service->txt.count; i++) { free(wkeys[i]); free(wvalues[i]); }
    free(wname);
    free(whost);
    service->registered = (ret == 0);
    return ret;
}

static void winsd_deregister(winsd_service_t *service)
{
    if (!service->registered) return;
    ResetEvent(service->done);
    DWORD rc = p_deregister(&service->request, NULL);
    if (rc == DNS_REQUEST_PENDING) WaitForSingleObject(service->done, 3000);
    service->registered = 0;
    winsd_free_instance(service);
}

void *
dnssd_private_init(dnssd_t *dnssd_public, int *error)
{
    char hwaddr[2 * MAX_HWADDR_LEN + 1];
    char host[128];
    if (error) *error = DNSSD_ERROR_NOERROR;

    if (winsd_load()) {
        if (error) *error = DNSSD_ERROR_LIBNOTFOUND;
        return NULL;
    }
    dnssd_private_t *dnssd = (dnssd_private_t *) calloc(1, sizeof(dnssd_private_t));
    if (!dnssd) {
        if (error) *error = DNSSD_ERROR_OUTOFMEM;
        return NULL;
    }
    if (utils_hwaddr_raop(hwaddr, sizeof(hwaddr), dnssd_public->hw_addr, dnssd_public->hw_addr_len) < 0 ||
        snprintf(dnssd->raop.name, WINSD_MAX_NAME, "%s@%s._raop._tcp.local", hwaddr, dnssd_public->name) >= WINSD_MAX_NAME ||
        snprintf(dnssd->airplay.name, WINSD_MAX_NAME, "%s._airplay._tcp.local", dnssd_public->name) >= WINSD_MAX_NAME) {
        free(dnssd);
        if (error) *error = DNSSD_ERROR_HWADDRLEN;
        return NULL;
    }
    /* Windows answers for its own host name only: use the computer's DNS host name. */
    DWORD n = sizeof(host);
    if (!GetComputerNameExA(ComputerNameDnsHostname, host, &n) || !host[0]) snprintf(host, sizeof(host), "localhost");
    snprintf(dnssd->host_name, WINSD_MAX_NAME, "%s.local", host);
    dnssd->raop.done = CreateEventW(NULL, FALSE, FALSE, NULL);
    dnssd->airplay.done = CreateEventW(NULL, FALSE, FALSE, NULL);
    return dnssd;
}

void
dnssd_private_unregister(void *private)
{
    dnssd_private_t *dnssd = (dnssd_private_t *) private;
    if (!dnssd) return;
    winsd_deregister(&dnssd->airplay);
    winsd_deregister(&dnssd->raop);
}

void
dnssd_private_destroy(void *private)
{
    dnssd_private_t *dnssd = (dnssd_private_t *) private;
    if (!dnssd) return;
    dnssd_private_unregister(dnssd);
    CloseHandle(dnssd->raop.done);
    CloseHandle(dnssd->airplay.done);
    free(dnssd);
}

int
dnssd_register_raop(dnssd_t *dnssd_public, unsigned short port)
{
    dnssd_private_t *dnssd = (dnssd_private_t *) dnssd_public->dnssd_private;
    winsd_txt_t *t = &dnssd->raop.txt;
    char features[22];
    const char *pw = "false", *sf = RAOP_SF;
    switch (dnssd_public->pin_pw) {
    case 1: pw = "true"; sf = "0x8c"; break;
    case 2: case 3: pw = "true"; sf = "0x84"; break;
    default: break;
    }
    snprintf(features, sizeof(features), "0x%X,0x%X", dnssd_public->features1, dnssd_public->features2);
    memset(t, 0, sizeof(*t));
    if (txt_add(t, "ch", RAOP_CH) || txt_add(t, "cn", RAOP_CN) || txt_add(t, "da", RAOP_DA) ||
        txt_add(t, "et", RAOP_ET) || txt_add(t, "vv", RAOP_VV) || txt_add(t, "ft", features) ||
        txt_add(t, "am", GLOBAL_MODEL) || txt_add(t, "md", RAOP_MD) || txt_add(t, "rhd", RAOP_RHD) ||
        txt_add(t, "pw", pw) || txt_add(t, "sr", RAOP_SR) || txt_add(t, "ss", RAOP_SS) ||
        txt_add(t, "sv", RAOP_SV) || txt_add(t, "tp", RAOP_TP) || txt_add(t, "txtvers", RAOP_TXTVERS) ||
        txt_add(t, "sf", sf) || txt_add(t, "vs", RAOP_VS) || txt_add(t, "vn", RAOP_VN) ||
        txt_add(t, "pk", dnssd_public->pk)) {
        return -1;
    }
    winsd_deregister(&dnssd->raop);
    dnssd->raop.port = port;
    return winsd_register(dnssd, &dnssd->raop);
}

int
dnssd_register_airplay(dnssd_t *dnssd_public, unsigned short port)
{
    dnssd_private_t *dnssd = (dnssd_private_t *) dnssd_public->dnssd_private;
    winsd_txt_t *t = &dnssd->airplay.txt;
    char device_id[3 * MAX_HWADDR_LEN];
    char features[22];
    if (utils_hwaddr_airplay(device_id, sizeof(device_id), dnssd_public->hw_addr, dnssd_public->hw_addr_len) < 0) {
        return -1;
    }
    snprintf(features, sizeof(features), "0x%X,0x%X", dnssd_public->features1, dnssd_public->features2);
    memset(t, 0, sizeof(*t));
    if (txt_add(t, "deviceid", device_id) || txt_add(t, "features", features) ||
        txt_add(t, "pw", dnssd_public->pin_pw ? "true" : "false") || txt_add(t, "flags", "0x4") ||
        txt_add(t, "model", GLOBAL_MODEL) || txt_add(t, "pk", dnssd_public->pk) ||
        txt_add(t, "pi", dnssd_public->pi) || txt_add(t, "srcvers", AIRPLAY_SRCVERS) || txt_add(t, "vv", AIRPLAY_VV)) {
        return -1;
    }
    winsd_deregister(&dnssd->airplay);
    dnssd->airplay.port = port;
    return winsd_register(dnssd, &dnssd->airplay);
}

const char *
dnssd_get_raop_txt(dnssd_t *dnssd_public, int *length)
{
    dnssd_private_t *dnssd = (dnssd_private_t *) dnssd_public->dnssd_private;
    *length = dnssd->raop.txt.length;
    return (const char *) dnssd->raop.txt.bytes;
}

const char *
dnssd_get_airplay_txt(dnssd_t *dnssd_public, int *length)
{
    dnssd_private_t *dnssd = (dnssd_private_t *) dnssd_public->dnssd_private;
    *length = dnssd->airplay.txt.length;
    return (const char *) dnssd->airplay.txt.bytes;
}

void
dnssd_unregister_raop(dnssd_t *dnssd_public)
{
    winsd_deregister(&((dnssd_private_t *) dnssd_public->dnssd_private)->raop);
}

void
dnssd_unregister_airplay(dnssd_t *dnssd_public)
{
    winsd_deregister(&((dnssd_private_t *) dnssd_public->dnssd_private)->airplay);
}

/* Windows' responder needs no servicing from us. */
int
dnssd_get_service_fd(dnssd_t *dnssd, int service)
{
    (void) dnssd; (void) service;
    return -1;
}

int
dnssd_process_service(dnssd_t *dnssd, int service)
{
    (void) dnssd; (void) service;
    return 0;
}

void dnssd_error_text(int *dnssd_error, const char *appname)
{
    (void) appname;
    printf("*** dnssd_implementation: Windows (DnsServiceRegister, dnsapi.dll)\n");
    if (*dnssd_error == DNSSD_ERROR_LIBNOTFOUND) {
        printf("This Windows has no DnsServiceRegister (needs Windows 10 version 1809 or later)\n");
    } else {
        printf("Registering the AirPlay services with Windows failed (error %d)\n", *dnssd_error);
    }
}
