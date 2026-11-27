/* menu_webview.cpp - WebView2 host for the embedded HTML launcher and menu.
 *
 * Two windows, two pages: launcher (IDR_LAUNCHER_HTML) and in-game menu
 * (IDR_MENU_HTML), selected by g_launcher_mode.
 *
 *   HTML -> host (launcher): launcher:hello, launcher:start, launcher:close,
 *                            launcher:minimize, launcher:spoof[:hwid],
 *                            launcher:spoof-restore, launcher:elevate,
 *                            launcher:reboot, launcher:spoof-log, license:<key>,
 *                            launcher:driver:install, launcher:driver:remove,
 *                            launcher:driver:state, launcher:driver:fix,
 *                            accent:#rrggbb, drag:..., dragend:
 *   host -> HTML (launcher): launcher:accent:#rrggbb, launcher:unlocked,
 *                            launcher:status:<text>, launcher:error:<text>,
 *                            launcher:spoof:<kind>:<text>,
 *                            launcher:driver:<kind>:<text>,
 *                            launcher:driver:state:<0|1>
 *   HTML -> host (menu):     set:<key>:<int>, col:<index>:r,g,b,, close:, hello:
 *   host -> HTML (menu):     state:<json>, telem:<json>, toast:<text>
 *
 * WebView2 is only touched from the thread that created it: the spoof and
 * driver workers push strings into a critical-section queue and the window
 * thread drains it on WM_APP_SPOOF.
 *
 * The menu page is 1.2 MB, past the reliable NavigateToString size, so it is
 * written next to the browser profile and loaded through file://. The write is
 * verified byte for byte, the copy lives outside %TEMP% so the spoof wipe
 * cannot eat it. Retries are spaced 6 s apart because a shorter interval
 * restarts the parse of a heavy page before it can finish; the third attempt
 * loads a tiny probe page so a dead renderer is distinguishable from a page
 * that is merely slow. The profile is wiped at every start and on every
 * environment failure. The controller is created on the first show and stays
 * hidden until the page says hello.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <setupapi.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cwchar>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>
#include <deque>

#include "menu_bridge.h"
#include "rr_capture.h"
#include "app_resources.h"
#include "rr_driver.h"
#include "wv2_cb.h"
#include "rr_game.h"
#include "rr_mem.h"
#include "rr_silent.h"
#include "rr_weapon.h"
#include "rr_unity.h"

/* Include the COM declarations before the WebView2 SDK header. */
#include <objbase.h>
#include <rpc.h>
#include <rpcndr.h>
#include <combaseapi.h>
#include "WebView2.h"
#include "wv2_cb_impl.h"

#pragma comment(lib, "WebView2LoaderStatic.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "rpcrt4.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(linker, "/ENTRY:wWinMainCRTStartup")

/* Menu window state. */
static HWND              g_hwnd   = NULL;
static ICoreWebView2Environment*         g_env  = nullptr;
static ICoreWebView2*                   g_wv   = nullptr;
static ICoreWebView2Controller*          g_ctl  = nullptr;

static HANDLE  g_thread     = NULL;
static DWORD   g_thread_id  = 0;
static volatile LONG g_quit = 0;
static volatile LONG g_visible = 1;
static bool    g_dragging   = false;
static bool    g_page_ready = false;
static HRESULT g_start_error = S_OK;
static HWND    g_prev_fg = NULL;
static POINT   g_drag_origin= {0,0};
static volatile LONG g_launcher_mode = 0;
static volatile LONG g_launcher_result = 0;
static volatile LONG g_launcher_waiting = 0;
static volatile LONG g_launcher_unlocked = 0;
static DWORD g_launcher_started = 0;
static DWORD g_launcher_last_probe = 0;
static DWORD g_game_seen = 0;
static bool g_config_dirty = false;
static DWORD g_config_changed_at = 0;

/* Compositor nudge and loop lifetime. */
static DWORD g_ready_at = 0, g_nudge_at = 0, g_show_at = 0, g_hide_at = 0;
static int  g_prime_left = 0;
static bool g_prime_hiding = false;
static DWORD g_check_at = 0;
static bool  g_nudge_step = false;
static bool  g_nudge_done = false;
static bool  g_wv_started = false;
static wchar_t g_data_dir[MAX_PATH] = {0};
static bool  g_nav_file = false;
static DWORD g_nav_at = 0;
static DWORD g_nav_started = 0;
static int   g_nav_tries = 0;
static bool  g_surface_shown = false;
static DWORD g_loop_beat = 0;
static volatile LONG g_loop_abort = 0;
static volatile LONG g_wd_run = 0;
static HANDLE g_wd_thread = NULL;
static HBRUSH g_bg_brush = NULL;
static volatile LONG g_ins_state = 0, g_esc_state = 0;

/* ---------------------------------------------------------------- */
/* Elevation                                                         */
/* ---------------------------------------------------------------- */
static bool is_elevated() {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation = {0};
    DWORD size = sizeof(elevation);
    bool ok = GetTokenInformation(token, TokenElevation, &elevation, size, &size) != 0;
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

/* ---------------------------------------------------------------- */
/* License                                                           */
/* ---------------------------------------------------------------- */
static bool saved_admin_key_valid() {
    wchar_t path[MAX_PATH];
    if (!br_data_path(path, _countof(path), L"license.key")) return false;
    FILE* file = _wfopen(path, L"rb");
    if (!file) return false;
    char line[64] = {};
    bool read = fgets(line, sizeof(line), file) != nullptr;
    fclose(file);
    if (!read) return false;
    line[strcspn(line, "\r\n")] = '\0';
    return strcmp(line, "Admin252") == 0;
}

static bool save_admin_key() {
    wchar_t path[MAX_PATH], temp[MAX_PATH + 20];
    if (!br_data_path(path, _countof(path), L"license.key") ||
        swprintf_s(temp, _countof(temp), L"%ls.%lu.tmp", path, GetCurrentProcessId()) < 0)
        return false;
    FILE* file = _wfopen(temp, L"wb");
    if (!file) return false;
    bool ok = fputs("Admin252\n", file) >= 0;
    if (fclose(file) != 0) ok = false;
    if (ok && MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(temp);
    return false;
}


static HRESULT STDMETHODCALLTYPE msg_cb(ICoreWebView2* sender,
    ICoreWebView2WebMessageReceivedEventArgs* args, void* ctx);
static void wv_send(const std::string& msg);
static void drv_send(const char* s) { wv_send(s); }

static void config_changed() {
    g_config_dirty = true;
    g_config_changed_at = GetTickCount();
}

static const int WIN_W = 1110;
static const int WIN_H = 610;
static const int WIN_CORNER_RADIUS = 2;

static void round_menu_window(HWND h) {
    RECT rect{};
    if (!GetClientRect(h, &rect)) return;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width < 1 || height < 1) return;
    HRGN region = CreateRoundRectRgn(0, 0, width + 1, height + 1,
                                     WIN_CORNER_RADIUS * 2, WIN_CORNER_RADIUS * 2);
    if (region && !SetWindowRgn(h, region, TRUE)) DeleteObject(region);
}

static void menu_log(const char* stage, HRESULT hr) {
    if (FILE* f = fopen("wv2_error.log", "a")) {
        fprintf(f, "%lu Port menu: %s (0x%08lX)\n",
                GetTickCount(), stage, static_cast<unsigned long>(hr));
        fclose(f);
    }
}

static void menu_log_nav(const char* stage, size_t bytes, bool file_mode, HRESULT hr) {
    if (FILE* f = fopen("wv2_error.log", "a")) {
        fprintf(f, "%lu Port menu: %s (%u bytes, %s) (0x%08lX)\n",
                GetTickCount(), stage, (unsigned)bytes, file_mode ? "file" : "inline",
                static_cast<unsigned long>(hr));
        fclose(f);
    }
}

static void menu_failed(const char* stage, HRESULT hr) {
    g_start_error = FAILED(hr) ? hr : E_FAIL;
    menu_log(stage, g_start_error);
    InvalidateRect(g_hwnd, NULL, TRUE);
}

/* ---------------------------------------------------------------- */
/* Page loading                                                      */
/* ---------------------------------------------------------------- */
/* NavigateToString is only reliable well below 2 MB; the menu page is
 * 1.2 MB, so it goes through a file and file:// instead. */
#define NAV_INLINE_LIMIT (800 * 1024)

/* Intervallo fra i tentativi: sotto i 4 s si riavvia il parse di una pagina
 * pesante prima che finisca e non si arriva mai a hello. */
#define NAV_RETRY_MS 6000

static const char* PROBE_HTML =
    "<!doctype html><html><body style=\"margin:0;background:#0b0b10;color:#f1ebfb;"
    "font:14px system-ui,sans-serif\"><p style=\"padding:28px\">"
    "La pagina del menu non ha risposto. Renderer attivo: sonda caricata.</p>"
    "<script>chrome.webview.postMessage('hello');</script></body></html>";

static bool load_menu_html(std::string& out) {
    HMODULE module = GetModuleHandleW(NULL);
    int resource_id = g_launcher_mode ? IDR_LAUNCHER_HTML : IDR_MENU_HTML;
    HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(resource_id), MAKEINTRESOURCEW(10));
    if (!resource) return false;
    HGLOBAL data = LoadResource(module, resource);
    const char* bytes = static_cast<const char*>(LockResource(data));
    int size = (int)SizeofResource(module, resource);
    if (!bytes || size <= 0) return false;
    out.assign(bytes, (size_t)size);
    return true;
}

/* Il file della pagina vive accanto al profilo del browser, non in %TEMP%:
 * lo spoof svuota %TEMP% e con esso la pagina gia' scritta. */
static bool menu_page_path(wchar_t* out, size_t chars) {
    if (g_data_dir[0])
        return swprintf_s(out, chars, L"%s\\menu_page.html", g_data_dir) >= 0;
    wchar_t temp[MAX_PATH];
    if (!GetTempPathW(_countof(temp), temp)) return false;
    return swprintf_s(out, chars, L"%srr_menu_%lu.html", temp, GetCurrentProcessId()) >= 0;
}

static HRESULT navigate_menu_inline(ICoreWebView2* webview, const std::string& html) {
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, html.data(), (int)html.size(), NULL, 0);
    if (!count) return E_FAIL;
    std::wstring wide((size_t)count, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, html.data(), (int)html.size(), &wide[0], count))
        return E_FAIL;
    return webview->NavigateToString(wide.c_str());
}

static HRESULT navigate_menu_file(ICoreWebView2* webview, const std::string& html) {
    wchar_t path[MAX_PATH] = {0};
    if (!menu_page_path(path, _countof(path))) return E_FAIL;

    FILE* file = _wfopen(path, L"wb");
    if (!file) return E_FAIL;
    bool ok = fwrite(html.data(), 1, html.size(), file) == html.size();
    if (fflush(file) != 0) ok = false;
    if (fclose(file) != 0) ok = false;

    /* Scrittura verificata: un file troncato produce una pagina bianca. */
    if (ok) {
        HANDLE probe = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   NULL, OPEN_EXISTING, 0, NULL);
        if (probe == INVALID_HANDLE_VALUE) ok = false;
        else {
            LARGE_INTEGER size{};
            if (!GetFileSizeEx(probe, &size) || size.QuadPart != (LONGLONG)html.size()) ok = false;
            CloseHandle(probe);
        }
    }
    if (!ok) { DeleteFileW(path); return E_FAIL; }

    wchar_t url[2084] = {0};
    DWORD url_len = _countof(url);
    if (FAILED(UrlCreateFromPathW(path, url, &url_len, 0))) return E_FAIL;
    return webview->Navigate(url);
}

static HRESULT navigate_menu(ICoreWebView2* webview, bool prefer_file) {
    std::string html;
    if (!load_menu_html(html)) return E_FAIL;

    HRESULT hr;
    if (prefer_file) {
        g_nav_file = true;
        hr = navigate_menu_file(webview, html);
        if (FAILED(hr)) {
            menu_log_nav("file loader failed, falling back inline", html.size(), true, hr);
            g_nav_file = false;
            hr = navigate_menu_inline(webview, html);
            menu_log_nav("navigate menu", html.size(), false, hr);
        } else {
            menu_log_nav("navigate menu", html.size(), true, hr);
        }
    } else {
        g_nav_file = false;
        hr = navigate_menu_inline(webview, html);
        if (FAILED(hr)) {
            menu_log_nav("inline loader failed, falling back to file", html.size(), false, hr);
            g_nav_file = true;
            hr = navigate_menu_file(webview, html);
            menu_log_nav("navigate menu", html.size(), true, hr);
        } else {
            menu_log_nav("navigate menu", html.size(), false, hr);
        }
    }
    if (SUCCEEDED(hr)) {
        g_nav_at = GetTickCount();
        g_nav_started = g_nav_at;
    }
    return hr;
}

/* Ricarica la pagina invertendo il metodo di caricamento. */
static HRESULT nav_retry(ICoreWebView2* webview) {
    if (!webview) return E_FAIL;
    return navigate_menu(webview, !g_nav_file);
}

static void delete_menu_file(void) {
    wchar_t path[MAX_PATH] = {0};
    if (menu_page_path(path, _countof(path))) DeleteFileW(path);
}

/* JSON serialization helpers. */
static void jcat_int(std::string& s, const char* k, int v, bool first=false){
    char b[96]; snprintf(b,sizeof(b),"%s\"%s\":%d", first?"":",",k,v); s+=b;
}
static void jcat_friends(std::string& s, const BR_Config* b) {
    s += ",\"friends\":[";
    bool first = true;
    for (int i = 0; i < BR_MAX_FRIENDS; ++i) if (b->friends[i].address) {
        if (!first) s += ",";
        s += std::to_string(b->friends[i].id); first = false;
    }
    s += "]";
}
static std::string build_state_json(BR_Config* b) {
    std::string s("{");
#define BR_JSON(field, initial, minimum, maximum) jcat_int(s, #field, b->field, s.size() == 1);
    BR_SETTINGS(BR_JSON)
#undef BR_JSON
    jcat_int(s,"instant_inventory_reveal",b->instant_inventory_reveal);
    s += ",\"colors\":{";
    for (int i = 0; i < BR_COLOR_COUNT; ++i) {
        char rgb[40];
        snprintf(rgb, sizeof(rgb), "%s\"%d\":[%u,%u,%u]", i ? "," : "", i,
                 (unsigned)b->color[i].rgb[0], (unsigned)b->color[i].rgb[1], (unsigned)b->color[i].rgb[2]);
        s += rgb;
    }
    s += "}}";
    return s;
}

static std::string build_telem_json(BR_Config* b) {
    std::string s("{");
    jcat_int(s,"pid",(int)g_rr_pid,1);
    jcat_int(s,"backend",rr_drv_ready());
    jcat_int(s,"targets",b->telem_targets);
    jcat_int(s,"los",b->telem_los_state);
    jcat_int(s,"capture_menu",b->telem_capture_menu);
    jcat_int(s,"capture_overlay",b->telem_capture_overlay);
    jcat_int(s,"overlay_fps",timeGetTime() - b->telem_fps_at < 2000 ? b->telem_overlay_fps : 0);
    jcat_int(s,"overlay_target",240);
    jcat_int(s,"startup_ms",b->telem_startup_ms);
    jcat_int(s,"startup_fast",b->telem_startup_fast);
    jcat_int(s,"reveal_state",b->telem_reveal_state);
    jcat_int(s,"reveal_fields",b->telem_reveal_fields);
    jcat_int(s,"reveal_skipped",b->telem_reveal_skipped);
    jcat_int(s,"sa_state",rr_silent_status());
    jcat_int(s,"sa_writes",rr_silent_writes());
    jcat_int(s,"recoil_state",rr_weapon_recoil_status());
    jcat_int(s,"spread_state",rr_weapon_spread_status());
    char status[256] = {0};
    game_status(status, sizeof(status));
    s += ",\"reader_status\":\"";
    for (const unsigned char* p = (const unsigned char*)status; *p; ++p) {
        if (*p == '\\' || *p == '"') s += '\\';
        if (*p >= 32) s += (char)*p;
    }
    s += "\"";
    s += "}";
    return s;
}

/* SEH: un puntatore marcio del gioco non deve uccidere il thread del menu. */
static void state_json_copy(BR_Config* b, std::string& out) { out = build_state_json(b); }
static void telem_json_copy(BR_Config* b, std::string& out) { out = build_telem_json(b); }

static void state_json(BR_Config* b, std::string& out) {
    __try { state_json_copy(b, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { out.assign("{}"); }
}
static void telem_json(BR_Config* b, std::string& out) {
    __try { telem_json_copy(b, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { out.assign("{}"); }
}
static int safe_capture(HWND h, int streamer, RR_CaptureState* st) {
    __try { return rr_capture_update(h, streamer, st); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static void wv_send(const std::string& msg){
    if(!g_wv) return;
    std::wstring w(msg.begin(), msg.end());
    g_wv->PostWebMessageAsString(w.c_str());
}

static void send_state(BR_Config* b) {
    std::string s; state_json(b, s);
    wv_send("state:" + s);
}

static void send_telem(BR_Config* b) {
    std::string s; telem_json(b, s);
    wv_send("telem:" + s);
}

/* Forza il compositor: alterna 1x1 e bounds reali su iterazioni diverse,
 * perche' nello stesso callback la COM le fonde in un no-op. */
static void show_webview(void) {
    if (!g_ctl) return;
    RECT r{}; GetClientRect(g_hwnd, &r);
    RECT n = r;
if (g_nudge_step && r.right - r.left > 8) n.right = r.right - 1;
    g_nudge_step = !g_nudge_step;
    g_ctl->put_Bounds(n);
    g_ctl->put_IsVisible(TRUE);
    InvalidateRect(g_hwnd, NULL, FALSE);
}

/* ================================================================ */
/* Spoof                                                            */
/* ================================================================ */
#define WM_APP_SPOOF        (WM_APP + 2)
#define WM_APP_DRIVER_DONE  (WM_APP + 3)

/* Codici gia' calcolati: CTL_CODE(9, 21/53/6/7, 0, 0). */
#define SPOOF_FSCTL_SET_SERIAL      0x00090054u
#define SPOOF_FSCTL_SET_SERIAL_ALT  0x000900D4u
#define SPOOF_FSCTL_SET_SERIAL_DEV  0x001C0054u
#define SPOOF_FSCTL_LOCK_VOLUME     0x00090018u
#define SPOOF_FSCTL_UNLOCK_VOLUME   0x0009001Cu
#define SPOOF_FSCTL_DISMOUNT_VOLUME 0x00090000u

#define SPOOF_BPB_NTFS   0x48
#define SPOOF_BPB_EXFAT  0x64
#define SPOOF_BPB_FAT32  0x43
#define SPOOF_BPB_FAT    0x27

#define MACHINE_GUID_KEY L"SOFTWARE\\Microsoft\\Cryptography"
#define SQM_CLIENT_KEY   L"SOFTWARE\\Microsoft\\SQMClient"
#define SUS_CLIENT_KEY   L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate"
#define HW_PROFILE_KEY   L"SYSTEM\\CurrentControlSet\\Control\\IDConfigDB\\Hardware Profiles\\0001"
#define NET_CLASS_KEY    L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e972-e325-11ce-bfc1-08002be10318}"
#define WINVER_KEY       L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"
#define BIOS_HIVE_KEY    L"HARDWARE\\DESCRIPTION\\System\\BIOS"

static volatile LONG g_spoof_state = 0;
static DWORD         g_spoof_rng = 0;
static volatile LONG g_driver_busy = 0;

static CRITICAL_SECTION g_q_cs;
static bool g_q_ready = false;
static std::deque<std::string> g_q;

static void spoof_drain(void);

/* Log su file accanto alla licenza. */
static void spoof_log(const char* text) {
    wchar_t path[MAX_PATH];
    if (!br_data_path(path, _countof(path), L"spooflog.txt")) return;
    FILE* f = _wfopen(path, L"a");
    if (!f) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fprintf(f, "[%02u:%02u:%02u] %s\n", st.wHour, st.wMinute, st.wSecond, text);
    fclose(f);
}

static void spoof_send(const char* kind, const std::string& text) {
    std::string m = std::string("launcher:spoof:") + kind + ":" + text;
    if (g_q_ready) {
        EnterCriticalSection(&g_q_cs);
        g_q.push_back(m);
        LeaveCriticalSection(&g_q_cs);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_SPOOF, 0, 0);
    spoof_log((std::string(kind) + ": " + text).c_str());
}

static void spoof_note(const char* kind, const char* fmt, ...) {
    char buf[400];
    va_list ap; va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    spoof_send(kind, buf);
}

/* RNG deterministico seminato a ogni run. */
static void spoof_seed() {
    g_spoof_rng = GetTickCount() ^ (GetCurrentProcessId() << 8) ^ 0x9E3779B9u;
    if (!g_spoof_rng) g_spoof_rng = 0x1234567u;
}
static DWORD spoof_next() {
    g_spoof_rng ^= g_spoof_rng << 13;
    g_spoof_rng ^= g_spoof_rng >> 17;
    g_spoof_rng ^= g_spoof_rng << 5;
    return g_spoof_rng;
}
static void spoof_hex(char* out, int n) {
    static const char* H = "0123456789ABCDEF";
    for (int i = 0; i < n; ++i) out[i] = H[spoof_next() & 15];
    out[n] = 0;
}
static void spoof_guid(wchar_t* out, size_t chars) {
    char ba[9], bb[5], bc[5], bd[5], be[13];
    spoof_hex(ba, 8); spoof_hex(bb, 4); spoof_hex(bc, 4); spoof_hex(bd, 4); spoof_hex(be, 12);
    wchar_t a[9], b[5], c[5], d[5], e[13];
    MultiByteToWideChar(CP_ACP, 0, ba, -1, a, 9);
    MultiByteToWideChar(CP_ACP, 0, bb, -1, b, 5);
    MultiByteToWideChar(CP_ACP, 0, bc, -1, c, 5);
    MultiByteToWideChar(CP_ACP, 0, bd, -1, d, 5);
    MultiByteToWideChar(CP_ACP, 0, be, -1, e, 13);
    swprintf_s(out, chars, L"{%s-%s-%s-%s-%s}", a, b, c, d, e);
}

/* Esecuzione con tetto di tempo: il worker non resta mai appeso. */
struct SpoofCall { void (*fn)(void*); void* p; HANDLE done; };

static DWORD WINAPI spoof_call_tramp(LPVOID lp) {
    SpoofCall* c = (SpoofCall*)lp;
    c->fn(c->p);
    SetEvent(c->done);
    return 0;
}

static bool spoof_bounded(void (*fn)(void*), void* p, DWORD ms) {
    SpoofCall* c = (SpoofCall*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(SpoofCall));
    if (!c) return false;
    c->fn = fn; c->p = p;
    c->done = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!c->done) { HeapFree(GetProcessHeap(), 0, c); return false; }

    HANDLE th = CreateThread(NULL, 0, spoof_call_tramp, c, 0, NULL);
    if (!th) { CloseHandle(c->done); HeapFree(GetProcessHeap(), 0, c); return false; }

    DWORD w = WaitForSingleObject(c->done, ms);
    if (w == WAIT_TIMEOUT) { CloseHandle(th); return false; }
    CloseHandle(th);
    CloseHandle(c->done);
    HeapFree(GetProcessHeap(), 0, c);
    return true;
}

/* Cancellazione ricorsiva. */
static void spoof_delete(const wchar_t* path) {
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return;

    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        wchar_t pat[MAX_PATH];
        swprintf_s(pat, L"%s\\*", path);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                wchar_t full[MAX_PATH];
                swprintf_s(full, L"%s\\%s", path, fd.cFileName);
                spoof_delete(full);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(path);
    } else {
        SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(path);
    }
}

/* Svuota il contenuto di una cartella con una sola chiamata. */
static void spoof_wipe(const wchar_t* dir) {
    if (!dir || !*dir) return;
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return;

    wchar_t from[MAX_PATH + 4] = {0};
    swprintf_s(from, L"%s\\*", dir);

    SHFILEOPSTRUCTW op = {0};
    op.wFunc  = FO_DELETE;
    op.pFrom  = from;
    op.fFlags = FOF_NO_UI | FOF_NOCONFIRMATION;
    SHFileOperationW(&op);
}

/* Registro. */
static bool reg_read_sz(HKEY root, const wchar_t* sub, const wchar_t* name, std::wstring& out) {
    HKEY k = NULL;
    if (RegOpenKeyExW(root, sub, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return false;
    wchar_t buf[512] = {0};
    DWORD type = 0, size = sizeof(buf);
    LONG r = RegQueryValueExW(k, name, NULL, &type, (BYTE*)buf, &size);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || type != REG_SZ) return false;
    out.assign(buf);
    return true;
}

static bool reg_write_sz(HKEY root, const wchar_t* sub, const wchar_t* name, const wchar_t* value) {
    HKEY k = NULL;
    if (RegCreateKeyExW(root, sub, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS)
        return false;
    LONG r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)value,
                            (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

/* Backup degli originali. */
static void backup_add(const char* key, const wchar_t* value) {
    wchar_t path[MAX_PATH];
    if (!br_data_path(path, _countof(path), L"spoof_backup.ini")) return;

    FILE* r = _wfopen(path, L"rb");
    if (r) {
        char line[512]; bool found = false;
        while (fgets(line, sizeof(line), r)) {
            if (!strncmp(line, key, strlen(key)) && line[strlen(key)] == '=') { found = true; break; }
        }
        fclose(r);
        if (found) return;
    }

    FILE* f = _wfopen(path, L"ab");
    if (!f) return;
    char utf8[512] = {0};
    WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8, sizeof(utf8), NULL, NULL);
    fprintf(f, "%s=%s\n", key, utf8);
    fclose(f);
}

static bool backup_get(const char* key, wchar_t* out, DWORD chars) {
    wchar_t path[MAX_PATH];
    if (!br_data_path(path, _countof(path), L"spoof_backup.ini")) return false;
    FILE* f = _wfopen(path, L"rb");
    if (!f) return false;
    char line[512]; bool found = false; size_t klen = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, key, klen) && line[klen] == '=') {
            MultiByteToWideChar(CP_UTF8, 0, line + klen + 1, -1, out, chars);
            found = true; break;
        }
    }
    fclose(f);
    return found;
}

/* Volume. */
static int spoof_fs_offset(const unsigned char* sec) {
    if (!memcmp(sec + 3, "NTFS    ", 8)) return SPOOF_BPB_NTFS;
    if (!memcmp(sec + 3, "EXFAT   ", 8)) return SPOOF_BPB_EXFAT;
    if (!memcmp(sec + 54, "FAT32   ", 8)) return SPOOF_BPB_FAT32;
    if (!memcmp(sec + 54, "FAT     ", 8)) return SPOOF_BPB_FAT;
    if (!memcmp(sec + 54, "FAT16   ", 8)) return SPOOF_BPB_FAT;
    return -1;
}

static bool spoof_system_drive(wchar_t drive) {
    wchar_t win[MAX_PATH];
    DWORD n = GetWindowsDirectoryW(win, _countof(win));
    if (n < 2) return false;
    return win[0] == drive || win[0] == drive + 32;
}

struct SpoofSerialJob { wchar_t drive; DWORD serial; bool ok; DWORD err; };

static void spoof_serial_job(void* p) {
    SpoofSerialJob* j = (SpoofSerialJob*)p;
    wchar_t path[8] = { L'\\', L'\\', L'.', L'\\', j->drive, L':', 0 };

    HANDLE vol = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
    if (vol == INVALID_HANDLE_VALUE) {
        vol = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                          OPEN_EXISTING, 0, NULL);
    }
    if (vol == INVALID_HANDLE_VALUE) { j->err = GetLastError(); j->ok = false; return; }

    struct { ULONG serial; ULONG pad[2]; } info = { j->serial, {0,0} };
    static const DWORD codes[3] = { SPOOF_FSCTL_SET_SERIAL, SPOOF_FSCTL_SET_SERIAL_ALT, SPOOF_FSCTL_SET_SERIAL_DEV };
    DWORD br = 0;
    bool ok = false;
    for (int i = 0; i < 3 && !ok; ++i)
        ok = DeviceIoControl(vol, codes[i], &info, sizeof(info), NULL, 0, &br, NULL) != 0;

    /* Volume non di sistema: smonto e riprovo, cosi' il seriale passa. */
    if (!ok && !spoof_system_drive(j->drive)) {
        if (DeviceIoControl(vol, SPOOF_FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &br, NULL)) {
            for (int i = 0; i < 3 && !ok; ++i)
                ok = DeviceIoControl(vol, codes[i], &info, sizeof(info), NULL, 0, &br, NULL) != 0;
        }
    }

    /* Ultimo tentativo: lock esclusivo del volume. */
    if (!ok) {
        if (DeviceIoControl(vol, SPOOF_FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &br, NULL)) {
            for (int i = 0; i < 3 && !ok; ++i)
                ok = DeviceIoControl(vol, codes[i], &info, sizeof(info), NULL, 0, &br, NULL) != 0;

            /* Ancora nulla: riscrivo il BPB a mano mentre il volume e' bloccato.
             * Funziona anche su C:, dove il boot sector non e' altrimenti scrivibile. */
            if (!ok) {
                unsigned char sec[512];
                DWORD got = 0, put = 0;
                if (ReadFile(vol, sec, sizeof(sec), &got, NULL) && got >= 512) {
                    int off = spoof_fs_offset(sec);
                    if (off > 0) {
                        sec[off + 0] = (unsigned char)(j->serial & 0xFF);
                        sec[off + 1] = (unsigned char)((j->serial >> 8) & 0xFF);
                        sec[off + 2] = (unsigned char)((j->serial >> 16) & 0xFF);
                        sec[off + 3] = (unsigned char)((j->serial >> 24) & 0xFF);
                        SetFilePointer(vol, 0, NULL, FILE_BEGIN);
                        ok = WriteFile(vol, sec, 512, &put, NULL) && put == 512;
                    }
                }
            }
            DeviceIoControl(vol, SPOOF_FSCTL_UNLOCK_VOLUME, NULL, 0, NULL, 0, &br, NULL);
        }
    }

    if (!ok) j->err = GetLastError();
    j->ok = ok;
    CloseHandle(vol);
}

/* MAC. */
static bool spoof_is_virtual(const wchar_t* desc) {
    static const wchar_t* names[] = {
        L"wan miniport", L"virtual", L"vmware", L"virtualbox", L"hyper-v", L"loopback",
        L"tap-", L"teredo", L"isatap", L"npcap", L"wintun", L"openvpn", L"wireguard",
        L"zerotier", L"radmin", L"hamachi", L"bluetooth"
    };
    for (const wchar_t* n : names)
        if (StrStrIW(desc, n)) return true;
    return false;
}

static void spoof_mac_job(void* p) {
    int* changed = (int*)p;
    *changed = 0;

    for (int idx = 0; idx < 64; ++idx) {
        wchar_t sub[160];
        swprintf_s(sub, L"%s\\%04d", NET_CLASS_KEY, idx);

        std::wstring desc, id;
        if (!reg_read_sz(HKEY_LOCAL_MACHINE, sub, L"DriverDesc", desc)) continue;
        if (!reg_read_sz(HKEY_LOCAL_MACHINE, sub, L"NetCfgInstanceId", id)) continue;
        if (spoof_is_virtual(desc.c_str())) continue;

        char mac[13];
        spoof_hex(mac, 12);
        mac[0] = "26AE"[spoof_next() & 3];
        mac[1] = "048C"[spoof_next() & 3];
        wchar_t wmac[13];
        MultiByteToWideChar(CP_ACP, 0, mac, -1, wmac, 13);

        if (reg_write_sz(HKEY_LOCAL_MACHINE, sub, L"NetworkAddress", wmac)) ++*changed;
    }
}

/* GUID di sistema. */
static void spoof_guid_job(void* p) {
    int* changed = (int*)p;
    *changed = 0;

    struct Item { const wchar_t* sub; const wchar_t* name; const char* backup; bool braced; };
    static const Item items[] = {
        { MACHINE_GUID_KEY, L"MachineGuid", "MachineGuid", false },
        { SQM_CLIENT_KEY,   L"MachineId",   "MachineId",   true  },
        { SUS_CLIENT_KEY,   L"SusClientId", "SusClientId", true  },
        { HW_PROFILE_KEY,   L"HwProfileGuid", "HwProfileGuid", true },
    };

    for (const Item& it : items) {
        wchar_t g[64];
        spoof_guid(g, _countof(g));
        if (!it.braced && g[0] == L'{') {
            size_t n = wcslen(g);
            memmove(g, g + 1, (n - 1) * sizeof(wchar_t));
            g[n - 2] = 0;
        }
        if (reg_write_sz(HKEY_LOCAL_MACHINE, it.sub, it.name, g)) {
            backup_add(it.backup, g);
            ++*changed;
        }
    }
}

/* SMBIOS: UUID e seriali, stessa lunghezza, in place. */
static void spoof_smbios(void) {
    HKEY k = NULL;
    DWORD cb = 0, type = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\mssmbios\\Data",
                      0, KEY_READ | KEY_WRITE, &k) != ERROR_SUCCESS) return;
    if (RegQueryValueExW(k, L"SMBiosData", NULL, &type, NULL, &cb) != ERROR_SUCCESS ||
        type != REG_BINARY || cb < 64) { RegCloseKey(k); return; }

    BYTE* blob = (BYTE*)HeapAlloc(GetProcessHeap(), 0, cb);
    if (!blob) { RegCloseKey(k); return; }
    DWORD got = cb;
    if (RegQueryValueExW(k, L"SMBiosData", NULL, &type, blob, &got) != ERROR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, blob); RegCloseKey(k); return;
    }

    DWORD off = 8;                 /* salta l'header RawSMBIOSData */
    int changed = 0;
    while (off + 4 < got) {
        BYTE stype = blob[off], slen = blob[off + 1];
        if (slen < 4 || off + slen >= got) break;

        if ((stype == 1 || stype == 2 || stype == 3) && slen > 8) {
            /* La prima stringa della struttura e' il seriale: la sovrascrivo
             * con la stessa lunghezza, cosi' la tabella non si sposta. */
            DWORD s = off + slen, e = s;
            while (e < got && blob[e]) ++e;
            DWORD n = e - s;
            if (n >= 4) {
                char hex[80];
                if (n > 79) n = 79;
                spoof_hex(hex, (int)n);
                memcpy(blob + s, hex, n);
                ++changed;
            }
            if (stype == 1 && slen >= 0x19) {
                for (int i = 0; i < 16; ++i) blob[off + 8 + i] = (BYTE)spoof_next();
                blob[off + 8 + 6] = (BYTE)((blob[off + 8 + 6] & 0x0F) | 0x40); /* UUID v4 */
                blob[off + 8 + 8] = (BYTE)((blob[off + 8 + 8] & 0x3F) | 0x80); /* variante RFC */
                ++changed;
            }
        }

        DWORD p = off + slen;
        while (p + 1 < got && !(blob[p] == 0 && blob[p + 1] == 0)) ++p;
        off = p + 2;
    }

    if (changed) RegSetValueExW(k, L"SMBiosData", 0, REG_BINARY, blob, got);
    HeapFree(GetProcessHeap(), 0, blob);
    RegCloseKey(k);
}

/* Seriali nella hive BIOS (volatile: si applica al riavvio). */
static void spoof_bios_hive(void) {
    static const wchar_t* names[] = { L"SystemSerialNumber", L"BaseBoardSerialNumber" };
    for (const wchar_t* n : names) {
        char raw[16];
        wchar_t v[16];
        spoof_hex(raw, 10);
        MultiByteToWideChar(CP_ACP, 0, raw, -1, v, 16);
        reg_write_sz(HKEY_LOCAL_MACHINE, BIOS_HIVE_KEY, n, v);
    }
}

/* ProductId, BuildGUID, InstallDate e nome del computer. */
static void spoof_product_id(void) {
    wchar_t pid[40];
    int o = 0;
    for (int g = 0; g < 5; ++g) {
        for (int i = 0; i < 5; ++i) pid[o++] = (wchar_t)(L'0' + (spoof_next() % 10));
        if (g < 4) pid[o++] = L'-';
    }
    pid[o] = 0;
    reg_write_sz(HKEY_LOCAL_MACHINE, WINVER_KEY, L"ProductId", pid);

    wchar_t guid[64];
    spoof_guid(guid, _countof(guid));
    reg_write_sz(HKEY_LOCAL_MACHINE, WINVER_KEY, L"BuildGUID", guid);

    HKEY k = NULL;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, WINVER_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) == ERROR_SUCCESS) {
        DWORD days = 1 + spoof_next() % 90;
        DWORD when = (DWORD)time(NULL) - days * 86400u;
        RegSetValueExW(k, L"InstallDate", 0, REG_DWORD, (const BYTE*)&when, sizeof(when));
        RegCloseKey(k);
    }

    char raw[16];
    wchar_t tail[16], name[32];
    spoof_hex(raw, 10);
    MultiByteToWideChar(CP_ACP, 0, raw, -1, tail, 16);
    swprintf_s(name, L"DESKTOP-%s", tail);
    SetComputerNameExW(ComputerNamePhysicalDnsHostname, name);
}

/* Cache di Easy Anti-Cheat: vengono rigenerate al primo avvio. */
static void spoof_eac_caches(void) {
    wchar_t p[MAX_PATH];
    spoof_delete(L"C:\\ProgramData\\EasyAntiCheat");

    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, p))) {
        wchar_t w[MAX_PATH];
        swprintf_s(w, L"%s\\EasyAntiCheat", p);
        spoof_delete(w);
    }
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROGRAM_FILESX86, NULL, 0, p))) {
        wchar_t w[MAX_PATH];
        swprintf_s(w, L"%s\\EasyAntiCheat\\Certificates", p);
        spoof_delete(w);
    }
}

/* Profili web. */
static void spoof_clean_profile(const wchar_t* base) {
    static const wchar_t* subs[] = {
        L"Cookies", L"Network", L"Local Storage", L"Session Storage",
        L"Service Worker", L"IndexedDB", L"Web Data"
    };
    for (const wchar_t* s : subs) {
        wchar_t p[MAX_PATH];
        swprintf_s(p, L"%s\\%s", base, s);
        spoof_delete(p);
    }
}

static void spoof_clean_browsers(void) {
    wchar_t la[MAX_PATH] = {0};
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, la))) return;

    static const wchar_t* roots[] = {
        L"Google\\Chrome\\User Data",
        L"Microsoft\\Edge\\User Data",
        L"BraveSoftware\\Brave-Browser\\User Data",
        L"Opera Software\\Opera Stable"
    };
    for (const wchar_t* r : roots) {
        wchar_t base[MAX_PATH];
        swprintf_s(base, L"%s\\%s", la, r);
        spoof_clean_profile(base);

        wchar_t pat[MAX_PATH];
        swprintf_s(pat, L"%s\\*", base);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (wcscmp(fd.cFileName, L"Default") && wcsncmp(fd.cFileName, L"Profile", 7)) continue;
            wchar_t prof[MAX_PATH];
            swprintf_s(prof, L"%s\\%s", base, fd.cFileName);
            spoof_clean_profile(prof);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    wchar_t ff[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, ff))) {
        wchar_t base[MAX_PATH];
        swprintf_s(base, L"%s\\Mozilla\\Firefox\\Profiles", ff);
        wchar_t pat[MAX_PATH];
        swprintf_s(pat, L"%s\\*", base);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                wchar_t prof[MAX_PATH], f[MAX_PATH];
                swprintf_s(prof, L"%s\\%s", base, fd.cFileName);
                swprintf_s(f, L"%s\\cookies.sqlite", prof);      spoof_delete(f);
                swprintf_s(f, L"%s\\cookies.sqlite-wal", prof);  spoof_delete(f);
                swprintf_s(f, L"%s\\localstorage", prof);        spoof_delete(f);
                swprintf_s(f, L"%s\\storage", prof);             spoof_delete(f);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
}

/* Steam: chiusura, logout, cache. */
static bool spoof_kill_name(const wchar_t* exe) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {0}; pe.dwSize = sizeof(pe);
    bool killed = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe)) continue;
            HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
            if (p) {
                if (TerminateProcess(p, 0)) killed = true;
                CloseHandle(p);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return killed;
}

static bool spoof_steam_running(void) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {0}; pe.dwSize = sizeof(pe);
    bool running = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (!_wcsicmp(pe.szExeFile, L"steam.exe") ||
                !_wcsicmp(pe.szExeFile, L"steamwebhelper.exe")) { running = true; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return running;
}

static void spoof_steam_close(void) {
    if (!spoof_steam_running()) { spoof_send("ok", "Steam non era aperto"); return; }

    for (int i = 0; i < 20 && spoof_steam_running(); ++i) {
        spoof_kill_name(L"steam.exe");
        spoof_kill_name(L"steamwebhelper.exe");
        spoof_kill_name(L"GameOverlayUI.exe");
        Sleep(500);
    }

    if (spoof_steam_running())
        spoof_send("warn", "Steam ancora attivo: logout forzato ma i file ssfn potrebbero restare");
    else
        spoof_send("ok", "Steam chiuso");

    Sleep(1500);
}

static wchar_t* spoof_steam_path(void) {
    static wchar_t steam[MAX_PATH];
    steam[0] = 0;

    HKEY k = NULL;
    DWORD type = 0, cb = sizeof(steam);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegQueryValueExW(k, L"SteamPath", NULL, &type, (BYTE*)steam, &cb);
        RegCloseKey(k);
    }
    if (!steam[0]) {
        wchar_t pf[MAX_PATH] = {0};
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROGRAM_FILESX86, NULL, 0, pf)))
            swprintf_s(steam, L"%s\\Steam", pf);
    }
    return steam[0] ? steam : NULL;
}

static void spoof_steam_logout(void) {
    wchar_t* steam = spoof_steam_path();
    int removed = 0;
    wchar_t w[MAX_PATH];

    if (steam) {
        swprintf_s(w, L"%s\\ssfn*", steam);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(w, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                wchar_t f[MAX_PATH];
                swprintf_s(f, L"%s\\%s", steam, fd.cFileName);
                if (GetFileAttributesW(f) != INVALID_FILE_ATTRIBUTES) { spoof_delete(f); ++removed; }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }

        swprintf_s(w, L"%s\\config\\loginusers.vdf", steam);
        if (GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES) { spoof_delete(w); ++removed; }

        swprintf_s(w, L"%s\\userdata\\*", steam);
        HANDLE u = FindFirstFileW(w, &fd);
        if (u != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                wchar_t lc[MAX_PATH];
                swprintf_s(lc, L"%s\\userdata\\%s\\config\\localconfig.vdf", steam, fd.cFileName);
                spoof_delete(lc);
            } while (FindNextFileW(u, &fd));
            FindClose(u);
        }

        static const wchar_t* caches[] = { L"appcache", L"logs", L"depotcache" };
        for (const wchar_t* c : caches) {
            swprintf_s(w, L"%s\\%s", steam, c);
            spoof_delete(w);
        }
    }

    wchar_t la[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, la))) {
        static const wchar_t* lc[] = { L"htmlcache", L"Cache", L"Code Cache", L"GPUCache", L"ShaderCache" };
        for (const wchar_t* c : lc) {
            swprintf_s(w, L"%s\\Steam\\%s", la, c);
            spoof_delete(w);
        }
        swprintf_s(w, L"%s\\Steam\\ssfn*", la);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(w, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                wchar_t f[MAX_PATH];
                swprintf_s(f, L"%s\\Steam\\%s", la, fd.cFileName);
                spoof_delete(f);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    if (removed) spoof_note("ok", "Steam: %d file di credenziali rimossi, cache svuotata", removed);
    else         spoof_send("warn", "Steam: nessun file di credenziali trovato");
}

/* Sistema e tracce. */
static void spoof_clean_system(void) {
    wchar_t p[MAX_PATH] = {0};

    GetTempPathW(_countof(p), p);
    spoof_wipe(p);
    spoof_wipe(L"C:\\Windows\\Temp");
    spoof_wipe(L"C:\\Windows\\Prefetch");

    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, p))) {
        wchar_t w[MAX_PATH];
        swprintf_s(w, L"%s\\Microsoft\\Windows\\WER", p);
        spoof_delete(w);
    }
    spoof_delete(L"C:\\ProgramData\\Microsoft\\Windows\\WER");

    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, p))) {
        wchar_t w[MAX_PATH];
        swprintf_s(w, L"%s\\Rockstar Games", p);
        spoof_delete(w);
    }
}

static void spoof_clear_traces(void) {
    SHDeleteKeyW(HKEY_CURRENT_USER, L"Software\\Kefir");

    wchar_t p[MAX_PATH];
    if (br_data_path(p, _countof(p), L"hotkeys.log")) DeleteFileW(p);
    if (br_data_path(p, _countof(p), L"wv2_error.log")) DeleteFileW(p);
}

/* Job wrapper: le pulizie pesanti girano con tetto di tempo. */
static void spoof_browsers_job(void*) { spoof_clean_browsers(); }
static void spoof_system_job(void*)   { spoof_clean_system(); }
static void spoof_steam_close_job(void*)  { spoof_steam_close(); }
static void spoof_steam_logout_job(void*) { spoof_steam_logout(); }

/* Chiusura gioco e anti-cheat. */
static bool kill_process(const wchar_t* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {0}; pe.dwSize = sizeof(pe);
    bool killed = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name)) continue;
            HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
            if (p) { TerminateProcess(p, 0); CloseHandle(p); killed = true; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return killed;
}

static void close_game(void) {
    static const wchar_t* names[] = {
        L"ROB RUN.exe", L"EasyAntiCheat.exe", L"EasyAntiCheat_EOS.exe", L"start_protected_game.exe"
    };
    bool killed = false;
    for (const wchar_t* n : names) if (kill_process(n)) killed = true;
    if (killed) Sleep(2500);

    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm) {
        static const wchar_t* svc[] = { L"EasyAntiCheat", L"EasyAntiCheat_EOS" };
        for (const wchar_t* s : svc) {
            SC_HANDLE h = OpenServiceW(scm, s, SERVICE_STOP | SERVICE_QUERY_STATUS);
            if (h) {
                SERVICE_STATUS st = {0};
                ControlService(h, SERVICE_CONTROL_STOP, &st);
                CloseServiceHandle(h);
            }
        }
        CloseServiceHandle(scm);
    }
}

/* Driver in risorsa: estratto e installato al primo avvio. */
static bool extract_driver(wchar_t* out, DWORD chars) {
    HMODULE module = GetModuleHandleW(NULL);
    HRSRC res = FindResourceW(module, MAKEINTRESOURCEW(IDR_DRIVER_SYS), MAKEINTRESOURCEW(10));
    if (!res) return false;
    HGLOBAL data = LoadResource(module, res);
    const void* bytes = LockResource(data);
    DWORD size = SizeofResource(module, res);
    if (!bytes || !size) return false;

    if (!br_data_path(out, chars, L"SmxRingDrv.sys")) return false;

    FILE* f = _wfopen(out, L"wb");
    if (!f) return false;
    bool ok = fwrite(bytes, 1, size, f) == size;
    fclose(f);
    return ok;
}

static DWORD install_driver(const wchar_t* path) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return GetLastError();

    SC_HANDLE svc = CreateServiceW(scm, L"SmxRingDrv", L"SmxRingDrv",
                                   SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                                   SERVICE_DEMAND_START, SERVICE_ERROR_IGNORE,
                                   path, NULL, NULL, NULL, NULL, NULL);
    if (!svc) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_EXISTS) {
            svc = OpenServiceW(scm, L"SmxRingDrv", SERVICE_ALL_ACCESS);
            if (svc) {
                StartServiceW(svc, 0, NULL);
                DWORD se = GetLastError();
                CloseServiceHandle(svc);
                CloseServiceHandle(scm);
                return (se == ERROR_SERVICE_ALREADY_RUNNING) ? 0 : se;
            }
        }
        CloseServiceHandle(scm);
        return err;
    }

    StartServiceW(svc, 0, NULL);
    DWORD se = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return (se == ERROR_SERVICE_ALREADY_RUNNING) ? 0 : se;
}

static DWORD WINAPI driver_bootstrap(LPVOID) {
    wchar_t path[MAX_PATH];
    DWORD result = ERROR_FILE_NOT_FOUND;

    if (extract_driver(path, _countof(path))) {
        result = install_driver(path);
        if (result == ERROR_SERVICE_ALREADY_RUNNING) result = 0;
    } else {
        spoof_log("driver: risorsa assente o scrittura fallita");
    }

    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DRIVER_DONE, (WPARAM)result, 0);
    return 0;
}

/* ---------------------------------------------------------------- */
/* Driver: protocollo verso la pagina                                */
/* ---------------------------------------------------------------- */
static void driver_say(const char* kind, const char* fmt, ...) {
    char buf[400];
    va_list ap; va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    std::string m = std::string("launcher:driver:") + kind + ":" + buf;
    if (g_q_ready) {
        EnterCriticalSection(&g_q_cs);
        g_q.push_back(m);
        LeaveCriticalSection(&g_q_cs);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_SPOOF, 0, 0);
    spoof_log((std::string("driver ") + kind + ": " + buf).c_str());
}

static void driver_finish(void) {
    driver_say("end", "");
    InterlockedExchange(&g_driver_busy, 0);
}

static DWORD remove_driver_service(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return GetLastError();

    SC_HANDLE svc = OpenServiceW(scm, L"SmxRingDrv", SERVICE_ALL_ACCESS);
    if (!svc) {
        DWORD err = GetLastError();
        CloseServiceHandle(scm);
        return err == ERROR_SERVICE_DOES_NOT_EXIST ? 0 : err;
    }

    SERVICE_STATUS st = {0};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);

    for (int i = 0; i < 40; ++i) {
        SERVICE_STATUS_PROCESS ssp = {0};
        DWORD needed = 0;
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (BYTE*)&ssp, sizeof(ssp), &needed)) break;
        if (ssp.dwCurrentState == SERVICE_STOPPED) break;
        Sleep(250);
    }

    DWORD err = 0;
    if (!DeleteService(svc)) {
        DWORD e = GetLastError();
        if (e != ERROR_SERVICE_MARKED_FOR_DELETE) err = e;
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return err;
}

static DWORD WINAPI driver_worker(LPVOID param) {
    const bool install = param != NULL;

    if (!is_elevated()) {
        driver_say("needadmin", "Serve l'amministratore: riavvia il launcher elevato.");
        driver_finish();
        return 0;
    }

    if (install) {
        wchar_t path[MAX_PATH];

        driver_say("step", "Estrazione del driver...");
        if (!extract_driver(path, _countof(path))) {
            driver_say("err", "Risorsa driver assente o scrittura fallita in LocalAppData.");
            driver_finish();
            return 0;
        }
        driver_say("ok", "Driver estratto.");

        driver_say("step", "Registrazione del servizio...");
        DWORD result = install_driver(path);
        if (result == ERROR_SERVICE_ALREADY_RUNNING) result = 0;

        if (result == 0) {
            driver_say("ok", "Servizio SmxRingDrv attivo.");
            if (rr_drv_open()) driver_say("ok", "Canale del driver aperto.");
            else              driver_say("warn", "Servizio attivo ma canale non apribile: riavvia il PC.");
            driver_say("done", "Driver installato.");
        } else if (result == ERROR_INVALID_IMAGE_HASH) {
            driver_say("err", "Firma del driver non valida (err 577): Windows non lo carica.");
            driver_say("warn", "Abilita la firma test e riavvia, poi riprova.");
            driver_say("done", "Installazione sospesa: manca la firma.");
        } else {
            char m[220];
            snprintf(m, sizeof(m), "Installazione fallita (err %lu).", (unsigned long)result);
            driver_say("err", m);
            driver_say("done", "Installazione non riuscita.");
        }
        driver_finish();
        return 0;
    }

    driver_say("step", "Arresto e rimozione del servizio...");
    DWORD result = remove_driver_service();

    if (result == 0) {
        wchar_t path[MAX_PATH];
        if (br_data_path(path, _countof(path), L"SmxRingDrv.sys")) {
            if (!DeleteFileW(path))
                driver_say("warn", "SmxRingDrv.sys resta su disco finche' il launcher e' aperto.");
        }
        driver_say("ok", "Servizio rimosso.");
        driver_say("done", "Driver rimosso.");
    } else {
        char m[220];
        snprintf(m, sizeof(m), "Rimozione fallita (err %lu).", (unsigned long)result);
        driver_say("err", m);
        driver_say("done", "Rimozione non riuscita.");
    }
    driver_finish();
    return 0;
}

static bool game_running(void) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {0}; pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (!_wcsicmp(pe.szExeFile, L"ROB RUN.exe")) { found = true; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static void try_launch_now(void) {
    if (!g_launcher_unlocked || g_launcher_waiting) return;

    if (rr_drv_open() && rr_attach("ROB RUN.exe")) {
        InterlockedExchange(&g_launcher_result, 1);
        InterlockedExchange(&g_quit, 1);
        return;
    }

    HINSTANCE opened = ShellExecuteW(g_hwnd, L"open", L"steam://run/4262460", NULL, NULL, SW_SHOWNORMAL);
    if ((INT_PTR)opened <= 32) {
        wv_send("launcher:error:Could not start ROB RUN through Steam. Check that Steam is installed.");
        return;
    }
    g_launcher_started = GetTickCount();
    g_game_seen = 0;
    g_launcher_last_probe = g_launcher_started - 500;
    InterlockedExchange(&g_launcher_waiting, 1);
    wv_send("launcher:status:Waiting for the game...");
}

/* Worker spoof. */
static DWORD WINAPI spoof_worker(LPVOID param) {
    std::string hwid = param ? (const char*)param : "";
    delete[] (char*)param;
    InterlockedExchange(&g_spoof_state, 1);
    spoof_seed();

    if (!is_elevated()) {
        spoof_send("needadmin", "Spoof needs administrator rights. Restart the launcher elevated.");
        spoof_send("end", "");
        InterlockedExchange(&g_spoof_state, 0);
        return 0;
    }

    spoof_send("step", "Chiusura di Steam...");
    spoof_bounded(spoof_steam_close_job, NULL, 25000);

    spoof_send("step", "Chiusura gioco e Easy Anti-Cheat...");
    close_game();

    spoof_send("step", "Backup identificativi...");
    {
        std::wstring cur;
        if (reg_read_sz(HKEY_LOCAL_MACHINE, MACHINE_GUID_KEY, L"MachineGuid", cur))
            backup_add("MachineGuid", cur.c_str());
        if (reg_read_sz(HKEY_LOCAL_MACHINE, SQM_CLIENT_KEY, L"MachineId", cur))
            backup_add("MachineId", cur.c_str());
        if (reg_read_sz(HKEY_LOCAL_MACHINE, SUS_CLIENT_KEY, L"SusClientId", cur))
            backup_add("SusClientId", cur.c_str());
        if (reg_read_sz(HKEY_LOCAL_MACHINE, HW_PROFILE_KEY, L"HwProfileGuid", cur))
            backup_add("HwProfileGuid", cur.c_str());
    }
    spoof_send("ok", "Originali salvati in spoof_backup.ini");

    spoof_send("step", "Volume...");
    {
        int done = 0;
        for (wchar_t d = L'C'; d <= L'H'; ++d) {
            wchar_t root[4] = { d, L':', L'\\', 0 };
            if (GetDriveTypeW(root) != DRIVE_FIXED) continue;

            char msg[96];
            snprintf(msg, sizeof(msg), "Volume %c:...", (char)d);
            spoof_send("step", msg);

            SpoofSerialJob sj;
            sj.drive = d; sj.serial = spoof_next(); sj.ok = false; sj.err = 0;

            if (spoof_bounded(spoof_serial_job, &sj, 15000) && sj.ok) {
                snprintf(msg, sizeof(msg), "Volume %c: serial sostituito", (char)d);
                spoof_send("ok", msg);
                wchar_t key[8], hex[16];
                swprintf_s(key, L"Vol_%c", d);
                swprintf_s(hex, L"%08lX", (unsigned long)sj.serial);
                char k[8]; WideCharToMultiByte(CP_ACP, 0, key, -1, k, sizeof(k), NULL, NULL);
                backup_add(k, hex);
                ++done;
            } else {
                snprintf(msg, sizeof(msg), "Volume %c: saltato (err %lu)", (char)d, (unsigned long)sj.err);
                spoof_send("warn", msg);
            }
        }
        if (!done) spoof_send("warn", "Nessun volume modificato");
    }

    spoof_send("step", "SMBIOS e seriali BIOS...");
    spoof_smbios();
    spoof_bios_hive();
    spoof_send("ok", "SMBIOS e seriali BIOS sostituiti (attivi al riavvio)");

    spoof_send("step", "ProductId, BuildGUID, nome PC...");
    spoof_product_id();
    spoof_send("ok", "Identificativi software sostituiti");

    spoof_send("step", "Adattatori di rete...");
    {
        int changed = 0;
        if (spoof_bounded(spoof_mac_job, &changed, 15000) && changed)
            spoof_note("ok", "MAC ruotati su %d adattatori", changed);
        else
            spoof_send("warn", "MAC: nessun adattatore fisico modificabile");
    }

    spoof_send("step", "GUID sistema...");
    {
        int changed = 0;
        if (spoof_bounded(spoof_guid_job, &changed, 10000) && changed)
            spoof_note("ok", "%d GUID sostituiti", changed);
        else
            spoof_send("warn", "GUID: scrittura negata");
    }

    spoof_send("step", "Cache Easy Anti-Cheat...");
    spoof_eac_caches();
    spoof_send("ok", "Cache EAC rimossa");

    spoof_send("step", "Browser...");
    spoof_bounded(spoof_browsers_job, NULL, 25000);
    spoof_send("ok", "Browser puliti");

    spoof_send("step", "Sistema e giochi...");
    spoof_bounded(spoof_system_job, NULL, 40000);
    spoof_send("ok", "Sistema e giochi puliti");

    spoof_send("step", "Logout Steam e cache...");
    spoof_bounded(spoof_steam_logout_job, NULL, 30000);

    spoof_send("step", "Pulizia tracce...");
    spoof_clear_traces();
    spoof_send("ok", "Tracce rimosse");

    if (!hwid.empty()) spoof_note("ok", "HWID di riferimento: %s", hwid.c_str());

    spoof_send("done", "Completato. Riavvia prima di avviare il gioco: SMBIOS e seriale volume si applicano al boot.");
    spoof_send("end", "");
    InterlockedExchange(&g_spoof_state, 0);
    return 0;
}

/* Worker ripristino. */
static DWORD WINAPI spoof_restore_worker(LPVOID) {
    InterlockedExchange(&g_spoof_state, 1);

    spoof_send("step", "Ripristino identificativi...");
    wchar_t value[128];

    struct Item { const char* backup; const wchar_t* sub; const wchar_t* name; };
    static const Item items[] = {
        { "MachineGuid",   MACHINE_GUID_KEY, L"MachineGuid" },
        { "MachineId",     SQM_CLIENT_KEY,   L"MachineId" },
        { "SusClientId",   SUS_CLIENT_KEY,   L"SusClientId" },
        { "HwProfileGuid", HW_PROFILE_KEY,   L"HwProfileGuid" },
    };
    for (const Item& it : items) {
        if (backup_get(it.backup, value, _countof(value)))
            reg_write_sz(HKEY_LOCAL_MACHINE, it.sub, it.name, value);
    }
    spoof_send("ok", "GUID ripristinati");

    spoof_send("step", "Ripristino volumi...");
    for (wchar_t d = L'C'; d <= L'H'; ++d) {
        wchar_t key[8];
        swprintf_s(key, L"Vol_%c", d);
        char k[8]; WideCharToMultiByte(CP_ACP, 0, key, -1, k, sizeof(k), NULL, NULL);
        if (!backup_get(k, value, _countof(value))) continue;

        SpoofSerialJob sj;
        sj.drive = d; sj.serial = wcstoul(value, NULL, 16); sj.ok = false; sj.err = 0;
        if (spoof_bounded(spoof_serial_job, &sj, 15000) && sj.ok)
            spoof_note("ok", "Volume %c ripristinato", (char)d);
        else
            spoof_note("warn", "Volume %c non ripristinato", (char)d);
    }

    spoof_send("done", "Ripristino completato. Riavvia il PC.");
    spoof_send("end", "");
    InterlockedExchange(&g_spoof_state, 0);
    return 0;
}

static void start_spoof(std::string hwid) {
    if (InterlockedCompareExchange(&g_spoof_state, 1, 0) != 0) {
        spoof_send("warn", "Spoof gia' in corso");
        return;
    }
    if (hwid.size() > 64) hwid = hwid.substr(0, 64);
    if (hwid.empty()) { char g[64]; spoof_hex(g, 32); hwid = g; }

    char* copy = new char[hwid.size() + 1];
    memcpy(copy, hwid.c_str(), hwid.size() + 1);

    HANDLE th = CreateThread(NULL, 0, spoof_worker, copy, 0, NULL);
    if (!th) { delete[] copy; InterlockedExchange(&g_spoof_state, 0); spoof_send("err", "Thread non creato"); return; }
    CloseHandle(th);
}

static void start_restore(void) {
    if (InterlockedCompareExchange(&g_spoof_state, 1, 0) != 0) {
        spoof_send("warn", "Operazione gia' in corso");
        return;
    }
    HANDLE th = CreateThread(NULL, 0, spoof_restore_worker, NULL, 0, NULL);
    if (!th) { InterlockedExchange(&g_spoof_state, 0); spoof_send("err", "Thread non creato"); return; }
    CloseHandle(th);
}

static void spoof_drain(void) {
    if (!g_q_ready) return;
    std::deque<std::string> local;
    EnterCriticalSection(&g_q_cs);
    local.swap(g_q);
    LeaveCriticalSection(&g_q_cs);
    for (auto& m : local) wv_send(m);
}

static void start_driver(bool install) {
    if (!g_launcher_unlocked) {
        wv_send("launcher:driver:err:Inserisci prima la key");
        wv_send("launcher:driver:end:");
        return;
    }
    if (InterlockedCompareExchange(&g_driver_busy, 1, 0) != 0) {
        wv_send("launcher:driver:err:Operazione driver gia' in corso");
        wv_send("launcher:driver:end:");
        return;
    }
    HANDLE th = CreateThread(NULL, 0, driver_worker, install ? (LPVOID)1 : (LPVOID)0, 0, NULL);
    if (th) { CloseHandle(th); return; }
    InterlockedExchange(&g_driver_busy, 0);
    wv_send("launcher:driver:err:Thread non creato");
    wv_send("launcher:driver:end:");
}

              
static HRESULT STDMETHODCALLTYPE msg_cb(ICoreWebView2* sender,
    ICoreWebView2WebMessageReceivedEventArgs* args, void* ctx)
{
    (void)sender;(void)ctx;
    if(!args) return S_OK;
    LPWSTR w = nullptr;
    if(FAILED(args->TryGetWebMessageAsString(&w)) || !w) return S_OK;
    std::string msg;
    for(const wchar_t* p=w; *p; ++p){
        if(*p<128) msg+=(char)*p;
    }
    CoTaskMemFree(w);
    BR_Config* b = br_get();

    size_t c1 = msg.find(':');
    if(c1==std::string::npos) return S_OK;
std::string cmd = msg.substr(0,c1), body = msg.substr(c1+1);

    if (cmd == "drv") { rr_driver_cmd(body.c_str(), drv_send); return S_OK; }

    if (g_launcher_mode && cmd != "drag" && cmd != "dragend") {
        if (cmd == "launcher") {
            if (body == "hello") {
                if (!g_page_ready) {
                    if (g_nav_started) {
                        char t[80];
                        snprintf(t, sizeof(t), "embedded menu ready after %lu ms",
                                 (unsigned long)(GetTickCount() - g_nav_started));
                        menu_log(t, S_OK);
                    } else {
                        menu_log("embedded menu ready", S_OK);
                    }
                }
g_page_ready = true;
                g_start_error = S_OK;
                g_nav_at = 0;
                g_nav_started = 0;
                g_nav_tries = 0;
                g_ready_at = GetTickCount();
                g_nudge_done = false;
                char color[48];
                snprintf(color, sizeof(color), "launcher:accent:#%06X", b->launcher_accent_color & 0xFFFFFF);
                wv_send(color);
                if (g_launcher_unlocked) wv_send("launcher:unlocked");
                {
                    char state[48];
                    snprintf(state, sizeof(state), "launcher:driver:state:%d", rr_drv_ready() ? 1 : 0);
                    wv_send(state);
                }
                show_webview();
            } else if (body == "close") {
                InterlockedExchange(&g_quit, 1);
            } else if (body == "minimize" && g_hwnd) {
                ShowWindow(g_hwnd, SW_MINIMIZE);
            } else if (body == "start" && g_launcher_unlocked) {
                try_launch_now();
            } else if (body == "elevate") {
                wchar_t exe[MAX_PATH];
                GetModuleFileNameW(NULL, exe, _countof(exe));
                HINSTANCE r = ShellExecuteW(g_hwnd, L"runas", exe, NULL, NULL, SW_SHOWNORMAL);
                if ((INT_PTR)r > 32) InterlockedExchange(&g_quit, 1);
                else wv_send("launcher:error:Elevation refused.");
            } else if (body == "reboot") {
                system("shutdown /r /t 3");
            } else if (body == "spoof-log") {
                wchar_t p[MAX_PATH];
                if (br_data_path(p, _countof(p), L"spooflog.txt"))
                    ShellExecuteW(g_hwnd, L"open", L"notepad.exe", p, NULL, SW_SHOWNORMAL);
            } else if (body == "driver:install") {
                start_driver(true);
            } else if (body == "driver:remove") {
                start_driver(false);
            } else if (body == "driver:state") {
                char state[48];
                snprintf(state, sizeof(state), "launcher:driver:state:%d", rr_drv_ready() ? 1 : 0);
                wv_send(state);
            } else if (body == "driver:fix") {
                if (!is_elevated()) {
                    wv_send("launcher:driver:err:Serve l'amministratore.");
                    wv_send("launcher:driver:end:");
                } else {
                    int rc = system("bcdedit /set testsigning on");
                    if (rc == 0) {
                        wv_send("launcher:driver:ok:Firma test attiva.");
                        wv_send("launcher:driver:done:Riavvia il PC, poi reinstalla il driver.");
                    } else {
                        wv_send("launcher:driver:err:bcdedit rifiutato: disattiva Secure Boot nel BIOS.");
                        wv_send("launcher:driver:done:Nessuna modifica.");
                    }
                    wv_send("launcher:driver:end:");
                }
            } else if (body == "spoof" || !body.compare(0, 6, "spoof:")) {
                if (!g_launcher_unlocked) wv_send("launcher:spoof:err:Inserisci prima la key");
                else start_spoof(body.size() > 6 ? body.substr(6) : "");
            } else if (body == "spoof-restore") {
                start_restore();
            }
        } else if (cmd == "accent" && g_launcher_unlocked && body.size() == 7 && body[0] == '#') {
            char* end = nullptr;
            unsigned long color = strtoul(body.c_str() + 1, &end, 16);
            if (end == body.c_str() + body.size() && color <= 0xFFFFFFul) {
                b->launcher_accent_color = (int)color;
                br_config_save();
            }
        } else if (cmd == "license" && !g_launcher_unlocked) {
            if (body != "Admin252") {
                wv_send("launcher:error:Invalid license key. Try again.");
            } else if (!save_admin_key()) {
                wv_send("launcher:error:Could not save the key in LocalAppData. Check folder permissions and try again.");
            } else {
                InterlockedExchange(&g_launcher_unlocked, 1);
                wv_send("launcher:unlocked");
            }
        }
        return S_OK;
    }

    if (cmd == "friend") {
        if (body == "clear") {
            br_exclude_friend(-1, 0);
            send_state(b);
            wv_send("toast:All friend exclusions removed");
        } else {
            size_t cut = body.find(':');
            std::string action = body.substr(0,cut);
            const char* value = cut == std::string::npos ? "" : body.c_str()+cut+1;
            char* end = nullptr; long id = strtol(value, &end, 10);
            if (end != value && !*end && id >= 0 &&
                (action == "add" || action == "remove") &&
                br_exclude_friend((int)id, action == "add")) {
                send_state(b);
                wv_send(action == "add" ? "toast:Friend excluded" : "toast:Player exclusion removed");
            } else wv_send("toast:Player unavailable or exclusion list full");
        }
    }
    else if (cmd == "set") {
        size_t c2 = body.find(':');
        if (c2 != std::string::npos) {
            std::string key = body.substr(0, c2);
            int value = atoi(body.substr(c2 + 1).c_str());
            if (key == "instant_inventory_reveal") {
                b->instant_inventory_reveal = value ? 1 : 0;
                if (!b->instant_inventory_reveal) game_inventory_reveal_restore();
            } else {
                if (br_config_set(b, key.c_str(), value)) {
                    config_changed();
                    if (key == "aa_legit" || key == "aa_on" ||
                        (b->aa_legit && (key == "aa_smooth" || key == "aa_fov_px")))
                        send_state(b);
                }
            }
        }
    }
    else if (cmd == "col") {
        int index, red, green, blue;
        if (sscanf(body.c_str(), "%d:%d,%d,%d", &index, &red, &green, &blue) == 4 &&
            index >= 0 && index < BR_COLOR_COUNT && index != 14 &&
            (unsigned)red <= 255 && (unsigned)green <= 255 && (unsigned)blue <= 255) {
            b->color[index].rgb[0] = (unsigned char)red;
            b->color[index].rgb[1] = (unsigned char)green;
            b->color[index].rgb[2] = (unsigned char)blue;
            config_changed();
        }
    }
    else if(cmd=="drag"){
        int sx=0, sy=0, dx=0, dy=0;
        if(sscanf(body.c_str(),"%d,%d,%d,%d",&sx,&sy,&dx,&dy)==4){
            if(!g_dragging){
                g_dragging=true;
                RECT wr; GetWindowRect(g_hwnd,&wr);
                g_drag_origin.x=wr.left; g_drag_origin.y=wr.top;
            }
            SetWindowPos(g_hwnd,NULL,
                         g_drag_origin.x+dx, g_drag_origin.y+dy,
                         0,0, SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
            (void)sx; (void)sy;
        }
    }
    else if(cmd=="dragend"){
        g_dragging=false;
        g_drag_origin.x=g_drag_origin.y=0;
    }
    else if(cmd=="close"){
        br_set_menu_visible(0);
    }
    else if (cmd == "hello") {
        if (!g_page_ready) {
            if (g_nav_started) {
                char t[80];
                snprintf(t, sizeof(t), "embedded menu ready after %lu ms",
                         (unsigned long)(GetTickCount() - g_nav_started));
                menu_log(t, S_OK);
            } else {
                menu_log("embedded menu ready", S_OK);
            }
        }
        g_page_ready = true;
        g_start_error = S_OK;
        g_nav_at = 0;
        g_nav_started = 0;
        g_nav_tries = 0;
g_nudge_done = false;
g_prime_left = 12;
        g_hide_at = GetTickCount() + 500;
        send_state(b);
        send_telem(b);
    }
    return S_OK;
}

/* ---------------------------------------------------------------- */
/* Window messages                                                   */
/* ---------------------------------------------------------------- */
static LRESULT WINAPI wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l){
    switch(m){
    case WM_APP_SPOOF:
        spoof_drain();
        return 0;
    case WM_APP_DRIVER_DONE: {
        DWORD result = (DWORD)w;
        if (result == 0) {
            if (g_page_ready) wv_send("launcher:status:Driver pronto.");
        } else {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "launcher:error:Driver non avviato (err %lu). Serve il riavvio come amministratore.",
                     (unsigned long)result);
            if (g_page_ready) wv_send(msg);
        }
        InterlockedExchange(&g_driver_busy, 0);
        return 0;
    }
    case WM_SIZE:
        round_menu_window(h);
        if (g_ctl && g_page_ready) {
            RECT bounds{};
            GetClientRect(h, &bounds);
            g_ctl->put_Bounds(bounds);
        }
        return 0;
    case WM_DESTROY: PostQuitMessage(0); break;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(h, &paint);
        if (!g_page_ready) {
            RECT rect;
            GetClientRect(h, &rect);
           FillRect(dc, &rect, g_bg_brush ? g_bg_brush : static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            SetTextColor(dc, RGB(241, 235, 251));
            SetBkMode(dc, TRANSPARENT);
            const wchar_t* text = FAILED(g_start_error)
                ? L"Hexa Studios could not open WebView2. Check wv2_error.log. Press Alt+F4 to close."
                : g_launcher_mode ? L"Loading Hexa Studios Launcher..." : L"Loading Hexa Studios Menu...";
            DrawTextW(dc, text, -1, &rect, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }
        EndPaint(h, &paint);
        return 0;
    }
    }
    return DefWindowProcW(h,m,w,l);
}

static HRESULT controller_ready(HRESULT hr, ICoreWebView2Controller* controller) {
    if (FAILED(hr) || !controller) {
        menu_failed("create browser controller", hr);
        return S_OK;
    }
    g_ctl = controller;
    g_ctl->AddRef();

    /* Sfondo scuro: senza questo il controller dipinge bianco prima della pagina. */
    ICoreWebView2Controller2* dark = nullptr;
    if (SUCCEEDED(g_ctl->QueryInterface(IID_ICoreWebView2Controller2, (void**)&dark)) && dark) {
        COREWEBVIEW2_COLOR bg;
        bg.A = 255; bg.R = 11; bg.G = 11; bg.B = 16;
        dark->put_DefaultBackgroundColor(bg);
        dark->Release();
    }

    RECT bounds;
    GetClientRect(g_hwnd, &bounds);
    g_ctl->put_Bounds(bounds);
    /* Nascosto finche' la pagina non dice hello: mai un rettangolo bianco. */
    g_ctl->put_IsVisible(g_page_ready ? TRUE : FALSE);

    hr = g_ctl->get_CoreWebView2(&g_wv);
    if (SUCCEEDED(hr) && g_wv) {
        auto handler = MakeMsgCb([](ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) {
            return msg_cb(sender, args, nullptr);
        });
        EventRegistrationToken token{};
        hr = g_wv->add_WebMessageReceived(handler, &token);
        handler->Release();
        if (SUCCEEDED(hr)) {
            g_nav_tries = 0;
            hr = navigate_menu(g_wv, g_launcher_mode ? false : true);
        }
    } else if (SUCCEEDED(hr)) {
        hr = E_FAIL;
    }
    if (FAILED(hr)) {
        g_ctl->put_IsVisible(FALSE);
        menu_failed("open embedded menu", hr);
    }
    return S_OK;
}

static void start_webview(const wchar_t* data_dir, bool allow_retry);

static void browser_start_failed(HRESULT hr, bool allow_retry) {
    wchar_t fallback[MAX_PATH];
    DWORD length = GetTempPathW(_countof(fallback), fallback);
    if (allow_retry && length && length < _countof(fallback) &&
        swprintf_s(fallback + length, _countof(fallback) - length,
                   L"RRToolPortWebView2_%lu", GetCurrentProcessId()) >= 0) {
        menu_log("retry browser with a separate profile", hr);
        if (g_data_dir[0]) spoof_delete(g_data_dir);
        start_webview(fallback, false);
        return;
    }
    menu_failed("create browser environment", hr);
}

static void start_webview(const wchar_t* data_dir, bool allow_retry) {
    menu_log("starting browser", S_OK);
    auto handler = MakeEnvCb([allow_retry](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(hr) || !env) {
            browser_start_failed(FAILED(hr) ? hr : E_FAIL, allow_retry);
            return S_OK;
        }
        g_env = env;
        g_env->AddRef();
        menu_log("browser environment ready", S_OK);
        auto controller = MakeCtlCb(controller_ready);
        hr = env->CreateCoreWebView2Controller(g_hwnd, controller);
        controller->Release();
        if (FAILED(hr)) menu_failed("request browser controller", hr);
        return S_OK;
    });
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, data_dir, nullptr, handler);
    handler->Release();
    if (FAILED(hr)) browser_start_failed(hr, allow_retry);
}

/* INS/ESC con rilevamento di fronte, condiviso fra loop e watchdog.
 * INS passa anche da br_request_toggle: il debounce interno assorbe il
 * doppio evento se rr_esp ha registrato lo stesso tasto. */
static bool key_edge(int vk, volatile LONG* state) {
    bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    LONG was = InterlockedExchange(state, down ? 1 : 0);
    return down && !was;
}

static void poll_keys(void) {
    if (!g_hwnd || g_launcher_mode) return;
if (key_edge(VK_INSERT, &g_ins_state)) {
        br_request_toggle();
    } else if (key_edge(VK_ESCAPE, &g_esc_state)) {
        if (GetForegroundWindow() == g_hwnd) br_set_menu_visible(0);
    }
}

/* Se il loop si impianta il watchdog lo fa ripartire; INS resta vivo comunque. */
static DWORD WINAPI vis_watchdog(LPVOID) {
    while (InterlockedCompareExchange(&g_wd_run, 1, 1)) {
        Sleep(200);
        if (!g_hwnd) continue;
        if (GetTickCount() - g_loop_beat > 2500) {
            InterlockedExchange(&g_loop_abort, 1);
            PostMessageW(g_hwnd, WM_NULL, 0, 0);
        }
        poll_keys();
    }
    return 0;
}

/* La pagina bianca e' ~255 sui due angoli alti; il menu e' scuro. */
static bool looks_blank(void) {
    if (!IsWindowVisible(g_hwnd)) return true;
    RECT r{};
    if (!GetWindowRect(g_hwnd, &r)) return true;
    HDC dc = GetDC(NULL);
    if (!dc) return true;
    int y = r.top + 8;
    int xs[2] = { r.left + 8, r.right - 8 };
    bool blank = false;
    for (int i = 0; i < 2; ++i) {
        COLORREF c = GetPixel(dc, xs[i], y);
        if (c == CLR_INVALID) continue;
        int lum = (GetRValue(c) * 30 + GetGValue(c) * 59 + GetBValue(c) * 11) / 100;
        if (lum > 235) blank = true;
    }
    ReleaseDC(NULL, dc);
    return blank;
}

static int run_loop(void) {
    BR_Config* b = br_get();
    DWORD last_telem = 0, shown_at = 0;
    RR_CaptureState capture = {-1, -1, 0};
    MSG msg; ZeroMemory(&msg,sizeof(msg));

    while(msg.message!=WM_QUIT && !g_quit && !InterlockedCompareExchange(&g_loop_abort, 0, 0)){
        g_loop_beat = GetTickCount();
        spoof_drain();

        if (!g_launcher_mode && g_config_dirty && GetTickCount() - g_config_changed_at >= 600) {
            if (br_config_save()) g_config_dirty = false;
            else g_config_changed_at = GetTickCount();
        }
        b->telem_capture_menu = safe_capture(g_hwnd, b->streamer_mode, &capture);

        if(PeekMessageW(&msg,NULL,0,0,PM_REMOVE)){
            TranslateMessage(&msg); DispatchMessageW(&msg); continue;
        }
        poll_keys();

if (!InterlockedCompareExchange(&g_visible, 0, 0)) {
            if (IsWindowVisible(g_hwnd)) {
                ShowWindow(g_hwnd, SW_HIDE);
                if (g_prev_fg && IsWindow(g_prev_fg)) SetForegroundWindow(g_prev_fg);
                g_prev_fg = NULL;
            }
            MsgWaitForMultipleObjectsEx(0, NULL, 80, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
if (!IsWindowVisible(g_hwnd) && !g_prime_hiding) {
            shown_at = GetTickCount();
            g_prev_fg = GetForegroundWindow();
            SetWindowPos(g_hwnd, g_launcher_mode ? HWND_TOP : HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
            /* WebView2 nasce alla prima apertura: su una finestra gia' visibile
             * il compositor produce il primo frame. */
            if (!g_wv_started) {
                g_wv_started = true;
                if (g_data_dir[0]) start_webview(g_data_dir, true);
} else if (g_ctl) {
                if (g_page_ready) {
                    RECT r{}; GetClientRect(g_hwnd, &r);
                    g_ctl->put_Bounds(r);
                    g_ctl->put_IsVisible(TRUE);
                    InvalidateRect(g_hwnd, NULL, FALSE);
                } else {
                    RECT r{}; GetClientRect(g_hwnd, &r);
                    g_ctl->put_Bounds(r);
                    g_ctl->put_IsVisible(FALSE);
                }
            }
        }

        DWORD now=GetTickCount();

        if (g_check_at && now >= g_check_at) {
            g_check_at = 0;
            if (!looks_blank()) {
                g_prime_left = 0;
                g_hide_at = 0;
                if (g_ctl) { RECT r{}; GetClientRect(g_hwnd, &r); g_ctl->put_Bounds(r); }
            }
        }


if (g_hide_at && now >= g_hide_at) {
            g_hide_at = 0;
            if (g_ctl) g_ctl->put_IsVisible(FALSE);
            g_show_at = now + 1;
        }
        if (g_show_at && now >= g_show_at) {
            g_show_at = 0;
            if (!IsWindowVisible(g_hwnd)) ShowWindow(g_hwnd, SW_SHOW);
            if (g_ctl) {
                RECT r{}; GetClientRect(g_hwnd, &r);
                g_ctl->put_Bounds(r);
                g_ctl->put_IsVisible(TRUE);
            }
            g_nudge_step = false;
            g_ready_at = now;
            InvalidateRect(g_hwnd, NULL, FALSE);
if (g_prime_left > 0) {
                --g_prime_left;
                if (g_prime_left == 0) {
                    if (g_ctl) { RECT r{}; GetClientRect(g_hwnd, &r); g_ctl->put_Bounds(r); }
} else {
                    g_hide_at = now + 160;
                    g_check_at = now + 100;
                }
            }
        }
if (g_page_ready && g_prime_left > 0 && IsWindowVisible(g_hwnd) && now - g_nudge_at > 120) {
            g_nudge_at = now;
            show_webview();
        }

        /* Scala di tentativi, distanziata: un retry troppo vicino riavvia il
         * parse e la pagina pesante non arriva mai a hello. */
        if (!g_page_ready && g_nav_at && now - g_nav_at > NAV_RETRY_MS) {
            g_nav_at = now;
            ++g_nav_tries;

            if (g_nav_tries <= 2) {
                if (g_wv) {
                    menu_log("menu page silent, retrying navigation", S_OK);
                    nav_retry(g_wv);
                }
            } else if (g_nav_tries == 3) {
                menu_log("menu page silent, loading probe page", S_OK);
                if (g_wv) {
                    g_nav_file = false;
                    std::string probe(PROBE_HTML);
                    navigate_menu_inline(g_wv, probe);
                    g_nav_at = now;
                }
            } else if (g_nav_tries == 4) {
                if (g_ctl) {
                    RECT r{}; GetClientRect(g_hwnd, &r);
                    g_ctl->put_Bounds(r);
                    g_ctl->put_IsVisible(TRUE);
                }
                g_surface_shown = true;
                menu_log("menu page silent, showing surface", S_OK);
                InvalidateRect(g_hwnd, NULL, FALSE);
            } else if (g_nav_tries >= 5) {
                g_nav_at = 0;
                if (g_ctl) g_ctl->put_IsVisible(FALSE);
                menu_failed("wait for embedded menu", HRESULT_FROM_WIN32(ERROR_TIMEOUT));
            }
        }
        if (!g_page_ready && !g_nav_at && SUCCEEDED(g_start_error) && shown_at && now - shown_at > 60000) {
            if (g_ctl) g_ctl->put_IsVisible(FALSE);
            menu_failed("wait for embedded menu", HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        }

if (g_launcher_mode && g_launcher_waiting && now - g_launcher_last_probe >= 500) {
            g_launcher_last_probe = now;
            if (!g_game_seen) {
                if (game_running()) {
                    g_game_seen = now;
                    wv_send("launcher:status:Gioco trovato. Iniezione tra 10 secondi...");
                }
            } else if (now - g_game_seen >= 10000) {
                if (rr_attach("ROB RUN.exe")) {
                    InterlockedExchange(&g_launcher_result, 1);
                    InterlockedExchange(&g_quit, 1);
                    continue;
                }
            }
            if (now - g_launcher_started >= 120000) {
                InterlockedExchange(&g_launcher_waiting, 0);
                wv_send("launcher:error:ROB RUN did not open within two minutes. Check Steam, then try again.");
            }
        }
        if(!g_launcher_mode && g_wv && g_page_ready && now-last_telem>500){
            last_telem=now;
            send_telem(b);
        }
        MsgWaitForMultipleObjectsEx(0, NULL, 15, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }

    if (!g_launcher_mode && g_config_dirty && br_config_save()) g_config_dirty = false;
    return (msg.message == WM_QUIT || g_quit) ? 0 : 1;
}

/* Profilo freddo a ogni avvio: un profilo sporco o tenuto da processi orfani
 * lascia la superficie bianca senza mai navigare. */
static void reset_browser_profile(void) {
    if (!g_data_dir[0]) return;
    kill_process(L"msedgewebview2.exe");
    Sleep(250);
    spoof_delete(g_data_dir);
    CreateDirectoryW(g_data_dir, NULL);
}

/* Menu window thread. */
static DWORD WINAPI menu_thread(LPVOID){
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) { menu_log("initialize COM", com); return 1; }
    if (!g_bg_brush) g_bg_brush = CreateSolidBrush(RGB(11, 11, 16));
    WNDCLASSEXW wc={0};
    wc.cbSize=sizeof(wc); wc.style=CS_CLASSDC;
    wc.lpfnWndProc=wnd_proc; wc.hInstance=GetModuleHandleW(NULL);
    wc.lpszClassName=L"mrzvCoreWebMenu";
    wc.hCursor=LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    wc.hbrBackground=g_bg_brush ? g_bg_brush : (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassExW(&wc);

    int sw=GetSystemMetrics(SM_CXSCREEN), sh=GetSystemMetrics(SM_CYSCREEN);
    int width = g_launcher_mode ? 870 : WIN_W;
    int height = g_launcher_mode ? 547 : WIN_H;
    if (width > sw - 32) width = sw - 32;
    if (height > sh - 32) height = sh - 32;
    g_hwnd=CreateWindowExW(
        g_launcher_mode ? WS_EX_APPWINDOW : (WS_EX_TOPMOST|WS_EX_TOOLWINDOW),
        wc.lpszClassName, g_launcher_mode ? L"Hexa Studios" : L"Hexa Studios Menu",
        WS_POPUP,
        sw/2-width/2, sh/2-height/2, width, height,
        NULL,NULL,wc.hInstance,NULL);
    if(!g_hwnd) {
        menu_log("create menu window", HRESULT_FROM_WIN32(GetLastError()));
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        CoUninitialize();
        return 1;
    }
    round_menu_window(g_hwnd);

    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", g_data_dir, _countof(g_data_dir));
    if (!length || length >= _countof(g_data_dir))
        length = GetTempPathW(_countof(g_data_dir), g_data_dir);
    if (!length || length >= _countof(g_data_dir) ||
        wcscat_s(g_data_dir, g_launcher_mode ? L"\\HexaLauncherWebView2" : L"\\RRToolPortWebView2") != 0) {
        g_data_dir[0] = 0;
        menu_failed("resolve browser profile directory", E_FAIL);
    }

    reset_browser_profile();

    InterlockedExchange(&g_wd_run, 1);
    g_wd_thread = CreateThread(NULL, 0, vis_watchdog, NULL, 0, NULL);

    for (int attempt = 0; attempt < 8 && !g_quit; ++attempt) {
        InterlockedExchange(&g_loop_abort, 0);
        if (run_loop() == 0) break;
        menu_log("restart menu loop", S_OK);
        Sleep(150);
    }

    InterlockedExchange(&g_wd_run, 0);
    if (g_wd_thread) {
        WaitForSingleObject(g_wd_thread, 1200);
        CloseHandle(g_wd_thread);
        g_wd_thread = NULL;
    }

    if(g_ctl){ g_ctl->Close(); g_ctl->Release(); g_ctl=nullptr; }
    if(g_wv){ g_wv->Release(); g_wv=nullptr; }
    if(g_env){ g_env->Release(); g_env=nullptr; }
    if (g_nav_file) delete_menu_file();
    DestroyWindow(g_hwnd);
    g_hwnd = NULL;
   UnregisterClassW(L"mrzvCoreWebMenu",GetModuleHandleW(NULL));
    if (g_bg_brush) { DeleteObject(g_bg_brush); g_bg_brush = NULL; }
    CoUninitialize();
    return 0;
}

/* Public menu bridge. */
static BR_Config g_br_inst;
static volatile LONG g_br_inited = 0;

BR_Config* br_get(void){
    if(InterlockedCompareExchange(&g_br_inited,1,0)==0){
        ZeroMemory(&g_br_inst,sizeof(g_br_inst));
        g_br_inst.magic=BR_MAGIC; g_br_inst.version=BR_VERSION;
#define BR_DEFAULT(field, initial, minimum, maximum) g_br_inst.field = initial;
        BR_SETTINGS(BR_DEFAULT)
#undef BR_DEFAULT
        g_br_inst.menu_open = 1;
        static const unsigned char pal[BR_COLOR_COUNT][3] = {
            { 86,168,255},{255, 86, 86},{120,255,140},{ 86,255,246},
            {158,158,158},{255,255,255},{255,255,255},{255,255,255},
            {255,255,255},{255,255,255},{255,255,255},{120,255,140},
            {255,176, 66},{139, 92,246},{255,255,255},
            { 90,170,255},{200,230,200},{255, 86, 86},
            {218,153,255},{ 86,255,246},
        };
        for(int i=0;i<BR_COLOR_COUNT;i++){
            g_br_inst.color[i].rgb[0]=pal[i][0];
            g_br_inst.color[i].rgb[1]=pal[i][1];
            g_br_inst.color[i].rgb[2]=pal[i][2];
        }
        InitializeCriticalSection(&g_q_cs);
        g_q_ready = true;
    }
    return &g_br_inst;
}

int br_start_menu(void){
    if(g_thread) return 0;
    g_quit=0;
    g_page_ready=false;
    g_start_error=S_OK;
    g_dragging=false;
    g_config_dirty=false;
g_ready_at=0; g_nudge_at=0; g_show_at=0; g_hide_at=0; g_nudge_step=false; g_nudge_done=true;
g_prime_left=0; g_prime_hiding=false; g_check_at=0;
    g_wv_started=false; g_nav_file=false; g_nav_at=0; g_nav_started=0; g_nav_tries=0; g_surface_shown=false;
    InterlockedExchange(&g_loop_abort, 0);
    InterlockedExchange(&g_ins_state, 0);
    InterlockedExchange(&g_esc_state, 0);
    g_thread=CreateThread(NULL,0,menu_thread,NULL,0,&g_thread_id);
    return g_thread?0:1;
}
int br_launcher_run(void){
    if (g_thread) return 0;
    InterlockedExchange(&g_launcher_mode, 1);
    InterlockedExchange(&g_launcher_result, 0);
    InterlockedExchange(&g_launcher_waiting, 0);
    InterlockedExchange(&g_launcher_unlocked, saved_admin_key_valid() ? 1 : 0);
    InterlockedExchange(&g_visible, 1);
    g_game_seen = 0;
    if (br_start_menu()) {
        InterlockedExchange(&g_launcher_mode, 0);
        return 0;
    }

// if (!rr_drv_ready() && InterlockedCompareExchange(&g_driver_busy, 1, 0) == 0) {
    //     HANDLE th = CreateThread(NULL, 0, driver_bootstrap, NULL, 0, NULL);
    //     if (th) CloseHandle(th);
    //     else InterlockedExchange(&g_driver_busy, 0);
    // }

    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread); g_thread=NULL;
    int result=(int)InterlockedCompareExchange(&g_launcher_result, 0, 0);
    InterlockedExchange(&g_launcher_mode, 0);
    return result;
}
void br_stop_menu(void){
    if(!g_thread) return;
    g_quit=1;
    InterlockedExchange(&g_loop_abort, 1);
    if(g_hwnd) PostMessageW(g_hwnd,WM_NULL,0,0);
    WaitForSingleObject(g_thread,3000);
    CloseHandle(g_thread); g_thread=NULL;
}

/* INS e' registrato anche da rr_esp: il debounce evita il doppio toggle. */
void br_request_toggle(void){
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 180) return;
    last = now;
    br_set_menu_visible(!InterlockedCompareExchange(&g_visible, 0, 0));
}

void br_set_menu_visible(int visible) {
    br_get()->menu_open = visible != 0;
    InterlockedExchange(&g_visible, visible != 0);
    if (g_hwnd) PostMessageW(g_hwnd, WM_NULL, 0, 0);
}

/* ---------------------------------------------------------------- */
/* Punto d'ingresso                                                  */
/* ---------------------------------------------------------------- */
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR command, int show)
{
    (void)instance; (void)previous; (void)command; (void)show;

    HANDLE single = CreateMutexW(NULL, TRUE, L"RobRunPortSingleInstance");
    if (single && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND h = FindWindowW(L"mrzvCoreWebMenu", NULL)) {
            ShowWindow(h, SW_SHOW);
            SetForegroundWindow(h);
        }
        CloseHandle(single);
        return 0;
    }

    br_get();

    if (!br_launcher_run()) {
        if (single) CloseHandle(single);
        return 0;
    }

    /* Launcher chiuso con esito positivo: si passa al menu in game,
     * nascosto finche' non premi INS. */
    InterlockedExchange(&g_visible, 0);
    if (br_start_menu()) {
        if (single) CloseHandle(single);
        return 1;
    }

    /* Il processo vive quanto il gioco: se ROB RUN esce, si esce. */
    while (!g_quit) {
        if (g_rr_pid) {
            HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, g_rr_pid);
            if (!p) { InterlockedExchange(&g_quit, 1); break; }
            if (WaitForSingleObject(p, 0) == WAIT_OBJECT_0) {
                CloseHandle(p);
                InterlockedExchange(&g_quit, 1);
                break;
            }
            CloseHandle(p);
        }
        Sleep(250);
    }

    br_stop_menu();
    if (single) { ReleaseMutex(single); CloseHandle(single); }
    return 0;
}