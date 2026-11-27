/* rr_driver.c - installazione/avvio/arresto del driver SmxRing.
 * Risorsa 201 se presente, altrimenti driver.sys accanto all'exe. */
#include "rr_driver.h"
#include <shlobj.h>
#include <stdio.h>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

#define RR_DRV_SVC  L"SmxRingDrv"
#define RR_DRV_DEV  L"\\\\.\\SmxRing"
#define RR_DRV_RES  201

static int data_dir(wchar_t* out, DWORD chars) {
    wchar_t base[MAX_PATH];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base))) return 0;
    if (wcslen(base) + 10 >= chars) return 0;
    wcscpy_s(out, chars, base);
    wcscat_s(out, chars, L"\\hexacfg");
    CreateDirectoryW(out, NULL);
    return 1;
}

static int target_path(wchar_t* out, DWORD chars) {
    if (!data_dir(out, chars)) return 0;
    if (wcslen(out) + 16 >= chars) return 0;
    wcscat_s(out, chars, L"\\SmxRingDrv.sys");
    return 1;
}

static int exe_dir_file(wchar_t* out, DWORD chars) {
    DWORD n = GetModuleFileNameW(NULL, out, chars);
    wchar_t* p;
    if (!n || n >= chars) return 0;
    p = wcsrchr(out, L'\\');
    if (!p) return 0;
    *p = 0;
    if (wcslen(out) + 12 >= chars) return 0;
    wcscat_s(out, chars, L"\\driver.sys");
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

static int device_present(void) {
    HANDLE h = CreateFileW(RR_DRV_DEV, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    return 1;
}

static int token_present(void) {
    HKEY hk;
    DWORD v = 0, sz = sizeof(v), t = 0;
    LONG r = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\SmxRing", 0, KEY_READ, &hk);
    if (r != ERROR_SUCCESS) return 0;
    r = RegQueryValueExW(hk, L"RingToken", NULL, &t, (LPBYTE)&v, &sz);
    RegCloseKey(hk);
    return r == ERROR_SUCCESS;
}

int rr_driver_state(void) {
    SC_HANDLE scm, svc;
    SERVICE_STATUS st;
    int rc;

    if (device_present()) return RR_DRV_RUNNING;

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return RR_DRV_NOADMIN;

    svc = OpenServiceW(scm, RR_DRV_SVC, SERVICE_QUERY_STATUS);
    if (!svc) { CloseServiceHandle(scm); return RR_DRV_ABSENT; }

    rc = RR_DRV_STOPPED;
    if (QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_RUNNING)
        rc = token_present() ? RR_DRV_NODEVICE : RR_DRV_STOPPED;

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return rc;
}

const char* rr_driver_text(int st, char* buf, DWORD n) {
    const char* t;
    switch (st) {
    case RR_DRV_RUNNING:  t = "Attivo"; break;
    case RR_DRV_STOPPED:  t = "Installato ma fermo"; break;
    case RR_DRV_ABSENT:   t = "Non installato"; break;
    case RR_DRV_NOADMIN:  t = "Avvia come amministratore"; break;
    case RR_DRV_NODEVICE: t = "Servizio attivo ma device assente"; break;
    default:              t = "Sconosciuto"; break;
    }
    if (buf && n) { strncpy_s(buf, n, t, _TRUNCATE); return buf; }
    return t;
}

static DWORD prepare(wchar_t* out, DWORD chars) {
    HMODULE mod = GetModuleHandleW(NULL);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(RR_DRV_RES), MAKEINTRESOURCEW(10));
    HGLOBAL data;
    const void* bytes;
    DWORD size;
    FILE* f = NULL;
    wchar_t src[MAX_PATH];

    if (!target_path(out, chars)) return ERROR_PATH_NOT_FOUND;

    if (res) {
        data = LoadResource(mod, res);
        bytes = data ? LockResource(data) : NULL;
        size = SizeofResource(mod, res);
        if (bytes && size) {
            if (_wfopen_s(&f, out, L"wb") != 0 || !f) return ERROR_WRITE_FAULT;
            if (fwrite(bytes, 1, size, f) != size) { fclose(f); return ERROR_WRITE_FAULT; }
            fclose(f);
            return 0;
        }
    }

    if (!exe_dir_file(src, MAX_PATH)) return ERROR_FILE_NOT_FOUND;
    if (!CopyFileW(src, out, FALSE)) return GetLastError();
    return 0;
}

static DWORD svc_start(SC_HANDLE svc) {
    DWORD e;
    if (StartServiceW(svc, 0, NULL)) return 0;
    e = GetLastError();
    return (e == ERROR_SERVICE_ALREADY_RUNNING) ? 0 : e;
}

static DWORD do_install(void) {
    wchar_t path[MAX_PATH];
    SC_HANDLE scm, svc;
    DWORD e, r;

    r = prepare(path, MAX_PATH);
    if (r) return r;

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return GetLastError();

    svc = CreateServiceW(scm, RR_DRV_SVC, RR_DRV_SVC, SERVICE_ALL_ACCESS,
                         SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_IGNORE,
                         path, NULL, NULL, NULL, NULL, NULL);
    if (svc) {
        e = svc_start(svc);
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return e;
    }

    e = GetLastError();
    if (e != ERROR_SERVICE_EXISTS && e != ERROR_SERVICE_ALREADY_EXISTS) {
        CloseServiceHandle(scm);
        return e;
    }

    svc = OpenServiceW(scm, RR_DRV_SVC, SERVICE_ALL_ACCESS);
    if (!svc) { e = GetLastError(); CloseServiceHandle(scm); return e; }
    ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DEMAND_START, SERVICE_ERROR_IGNORE,
                         path, NULL, NULL, NULL, NULL, NULL, NULL);
    e = svc_start(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return e;
}

static DWORD do_start(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc;
    DWORD e;
    if (!scm) return GetLastError();
    svc = OpenServiceW(scm, RR_DRV_SVC, SERVICE_START | SERVICE_QUERY_STATUS);
    if (!svc) { e = GetLastError(); CloseServiceHandle(scm); return e; }
    e = svc_start(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return e;
}

static DWORD do_stop(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc;
    SERVICE_STATUS st;
    DWORD e;
    if (!scm) return GetLastError();
    svc = OpenServiceW(scm, RR_DRV_SVC, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) { e = GetLastError(); CloseServiceHandle(scm); return e; }
    if (!ControlService(svc, SERVICE_CONTROL_STOP, &st)) e = GetLastError();
    else e = 0;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return e;
}

void rr_driver_cmd(const char* arg, void (*send)(const char*)) {
    char m[96];
    char txt[64];
    DWORD e = 0;
    int st;

    if (arg && strcmp(arg, "install") == 0) e = do_install();
    else if (arg && strcmp(arg, "start") == 0) e = do_start();
    else if (arg && strcmp(arg, "stop") == 0) e = do_stop();

    if (e) {
        sprintf_s(m, "drv:state:error:%lu", (unsigned long)e);
        send(m);
        return;
    }
    Sleep(400);
    st = rr_driver_state();
    sprintf_s(m, "drv:state:%d:%s", st, rr_driver_text(st, txt, sizeof(txt)));
    send(m);
}