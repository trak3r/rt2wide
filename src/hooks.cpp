#include "common.h"
#include <stdint.h>
#include <string.h>

// The game reads the mouse and window geometry through these user32 calls. Its import
// table is redirected here so it sees a window of the logical size at the screen origin.

typedef BOOL(WINAPI* GetCursorPosFn)(LPPOINT);
typedef BOOL(WINAPI* PointFn)(HWND, LPPOINT);
typedef BOOL(WINAPI* RectFn)(HWND, LPRECT);
typedef int(WINAPI* GetDeviceCapsFn)(HDC, int);
typedef ATOM(WINAPI* RegisterClassAFn)(const WNDCLASSA*);
typedef uint32_t(WINAPI* SmackDoFrameFn)(void*);

static GetCursorPosFn o_GetCursorPos;
static PointFn o_ScreenToClient, o_ClientToScreen;
static RectFn o_GetClientRect, o_GetWindowRect;
static GetDeviceCapsFn o_GetDeviceCaps;
static RegisterClassAFn o_RegisterClassA;
static SmackDoFrameFn o_SmackDoFrame;

static volatile LONG g_cursor_override;
static POINT g_cursor;

void hooks_override_cursor(const POINT* pt) {
    if (pt) g_cursor = *pt;
    InterlockedExchange(&g_cursor_override, pt ? 1 : 0);
}

static BOOL WINAPI h_GetCursorPos(LPPOINT pt) {
    if (g_cursor_override && pt) { *pt = g_cursor; return TRUE; }
    BOOL r = o_GetCursorPos(pt);
    if (r && pt) presenter_map_screen(pt);
    return r;
}

static BOOL WINAPI h_ScreenToClient(HWND hwnd, LPPOINT pt) {
    if (presenter_owns(hwnd, nullptr, nullptr)) return TRUE;
    return o_ScreenToClient(hwnd, pt);
}

static BOOL WINAPI h_ClientToScreen(HWND hwnd, LPPOINT pt) {
    if (presenter_owns(hwnd, nullptr, nullptr)) return TRUE;
    return o_ClientToScreen(hwnd, pt);
}

static BOOL WINAPI h_GetClientRect(HWND hwnd, LPRECT rc) {
    int lw, lh;
    if (rc && presenter_owns(hwnd, &lw, &lh)) { SetRect(rc, 0, 0, lw, lh); return TRUE; }
    return o_GetClientRect(hwnd, rc);
}

static BOOL WINAPI h_GetWindowRect(HWND hwnd, LPRECT rc) {
    int lw, lh;
    if (rc && presenter_owns(hwnd, &lw, &lh)) { SetRect(rc, 0, 0, lw, lh); return TRUE; }
    return o_GetWindowRect(hwnd, rc);
}

// The game only offers its windowed mode on a 16-bit desktop; our surfaces are 16-bit
// whatever the real desktop depth is.
static int WINAPI h_GetDeviceCaps(HDC hdc, int index) {
    int r = o_GetDeviceCaps(hdc, index);
    int reported = r;
    if (index == BITSPIXEL && g_cfg.wide && game_verified()) {
        reported = 16;
        game_on_display_probe();
    }
    TRACE("GDI GetDeviceCaps", "index=%d -> %d (reported %d)", index, r, reported);
    return reported;
}

// The game's window has a white background, which would show until the first frame is drawn.
static ATOM WINAPI h_RegisterClassA(const WNDCLASSA* wc) {
    if (!wc) return o_RegisterClassA(wc);
    WNDCLASSA black = *wc;
    black.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    return o_RegisterClassA(&black);
}

static uint32_t WINAPI h_SmackDoFrame(void* smk) {
    uint32_t r = o_SmackDoFrame(smk);
    game_movie_frame(smk);
    return r;
}

// The Steam exe is packed. Its PE header lists only the imports of the unpacker, which rebuilds
// the game's own import table here before it loads ddraw.dll. The GOG exe has the same code at
// the same addresses.
static const DWORD kGameImportsRva = 0x184000;

static bool patch_import_table(uint8_t* base, DWORD image_size, DWORD table, const char* dll, const char* name,
                               void* repl, void** orig) {
    void* target = (void*)GetProcAddress(GetModuleHandleA(dll), name);
    // An unpacker may leave anything in these tables, so no offset is followed out of the image.
    auto inside = [&](DWORD rva, DWORD size) { return rva && rva < image_size && size <= image_size - rva; };

    for (DWORD at = table; inside(at, sizeof(IMAGE_IMPORT_DESCRIPTOR)); at += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + at);
        if (!inside(d->Name, (DWORD)strlen(dll) + 1)) return false;  // also the end of the table
        if (_strnicmp((const char*)(base + d->Name), dll, strlen(dll) + 1) != 0) continue;
        for (DWORD i = 0; d->FirstThunk && inside(d->FirstThunk + i * 4, 4); i++) {
            IMAGE_THUNK_DATA* addr = (IMAGE_THUNK_DATA*)(base + d->FirstThunk) + i;
            void* current = (void*)addr->u1.Function;
            if (!current) break;
            if (current == repl) return true;
            bool match = target && current == target;
            // The unpacker overwrites the names with addresses, which lie outside the image.
            if (!match && d->OriginalFirstThunk && inside(d->OriginalFirstThunk + i * 4, 4)) {
                DWORD entry = ((IMAGE_THUNK_DATA*)(base + d->OriginalFirstThunk) + i)->u1.AddressOfData;
                DWORD len = (DWORD)strlen(name) + 1;
                match = inside(entry, 2 + len) && memcmp(base + entry + 2, name, len) == 0;
            }
            if (!match) continue;
            DWORD old;
            if (!VirtualProtect(addr, sizeof(*addr), PAGE_READWRITE, &old)) return false;
            *orig = current;
            addr->u1.Function = (ULONG_PTR)repl;
            VirtualProtect(addr, sizeof(*addr), old, &old);
            return true;
        }
    }
    return false;
}

static bool patch_import(HMODULE mod, const char* dll, const char* name, void* repl, void** orig) {
    uint8_t* base = (uint8_t*)mod;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    DWORD size = nt->OptionalHeader.SizeOfImage;
    DWORD listed = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    return patch_import_table(base, size, listed, dll, name, repl, orig) ||
           patch_import_table(base, size, kGameImportsRva, dll, name, repl, orig);
}

void hooks_install() {
    HMODULE exe = GetModuleHandleA(nullptr);
    struct { const char* dll; const char* name; void* repl; void** orig; } hooks[] = {
        {"USER32.dll", "GetCursorPos", (void*)h_GetCursorPos, (void**)&o_GetCursorPos},
        {"USER32.dll", "ScreenToClient", (void*)h_ScreenToClient, (void**)&o_ScreenToClient},
        {"USER32.dll", "ClientToScreen", (void*)h_ClientToScreen, (void**)&o_ClientToScreen},
        {"USER32.dll", "GetClientRect", (void*)h_GetClientRect, (void**)&o_GetClientRect},
        {"USER32.dll", "GetWindowRect", (void*)h_GetWindowRect, (void**)&o_GetWindowRect},
        {"USER32.dll", "RegisterClassA", (void*)h_RegisterClassA, (void**)&o_RegisterClassA},
        {"GDI32.dll", "GetDeviceCaps", (void*)h_GetDeviceCaps, (void**)&o_GetDeviceCaps},
        {"smackw32.dll", "_SmackDoFrame@4", (void*)h_SmackDoFrame, (void**)&o_SmackDoFrame},
    };
    for (auto& h : hooks) {
        void* before = *h.orig;
        bool ok = patch_import(exe, h.dll, h.name, h.repl, h.orig);
        if (!ok || *h.orig != before) log_line("Hook %s!%s: %s", h.dll, h.name, ok ? "ok" : "NOT FOUND");
    }
}
