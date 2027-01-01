// Windows notifications for `pkg/ui/desktop` (pure C23 Win32).
//
// Windows shows a notification for an icon in the taskbar's notification area. The first
// `notify` therefore starts one worker thread, which owns a hidden window and that icon until
// the program exits. A program that ends right after `notify` takes its notification with it.
//
// One at a time. The icon reports clicks and timeouts without naming the notification, so the
// worker shows one, waits for its end, then shows the next. The end is a click, a timeout or a
// removal. Windows can also hold a notification back (Do Not Disturb), so a timer ends the wait
// when no report comes.
//
// Threads. `g_note_lock` guards the lists, and is never held across a shell call: the shell may
// call back into the window while `Shell_NotifyIconW` is still running. For the same reason the
// window only queues what the shell sends, and acts on it from the message loop.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
// Omit <wchar.h> (pulls in Clang <intrin.h> __asm__ on MSVC x86).

#include "../desktop_abi.h"
#include "desktop_win.h"

#ifndef SPI_GETMESSAGEDURATION
#define SPI_GETMESSAGEDURATION 0x2016
#endif

// Sizes of `NOTIFYICONDATAW.szInfoTitle`, `szInfo` and `szTip`, each with its NUL.
#define NOTE_TITLE_CAP 64u
#define NOTE_TEXT_CAP 256u
#define NOTE_TIP_CAP 128u
#define NOTE_QUEUE_CAP 64u

#define NOTE_ICON_ID 1u
#define NOTE_TIMER_ID 1u
#define NOTE_MSG_WAKE (WM_APP + 1u)    // Another thread changed the lists.
#define NOTE_MSG_ICON (WM_APP + 2u)    // From the shell, about the icon.
#define NOTE_MSG_EVENT (WM_APP + 3u)   // The same, once this thread is free to act on it.
#define NOTE_MSG_TASKBAR (WM_APP + 4u) // The taskbar started again and lost the icon.
#define NOTE_MSG_QUIT (WM_APP + 5u)    // The program is exiting.

#define NOTE_DEFAULT_SECONDS 5u // Windows' own default for how long a notification stays.
#define NOTE_MAX_SECONDS 600u
#ifndef NOTE_GRACE_MS
#define NOTE_GRACE_MS 5000u // Added to that time before a silent notification counts as over.
#endif
#ifndef NOTE_RETRY_MS
#define NOTE_RETRY_MS 2000u
#endif
#define NOTE_MAX_RETRIES 30u
#define NOTE_EXIT_WAIT_MS 1000u

typedef struct {
    wchar_t title[NOTE_TITLE_CAP];
    wchar_t text[NOTE_TEXT_CAP];
    bool withdrawn; // Dismissed, or replaced by one with the same identifier.
    size_t id_len;
    uint8_t id[]; // UTF-8, no NUL.
} note_t;

// ---- Shared state, guarded by `g_note_lock` ----

static SRWLOCK g_note_lock = SRWLOCK_INIT;
static note_t *g_queue[NOTE_QUEUE_CAP]; // Waiting, oldest first.
static size_t g_queue_len = 0u;
static note_t *g_clicks[BLOOD_DESKTOP_NOTIF_CLICK_CAP]; // Clicked and not polled yet.
static size_t g_clicks_len = 0u;
static note_t *g_current = NULL; // Handed to the shell. Only the worker sets or frees it.
static note_t *g_last = NULL;    // The one before it: a late click still means this one.
static HWND g_note_window = NULL;

// ---- Worker state, used by the worker thread alone ----

static UINT g_taskbar_created = 0u;
static HICON g_icon_small = NULL;
static HICON g_icon_large = NULL; // NULL when the program has no icon of its own.
static wchar_t g_icon_tip[NOTE_TIP_CAP];
static bool g_icon_added = false;
static bool g_reports_show = false; // This shell has sent `NIN_BALLOONSHOW` before.
static bool g_on_screen = false;    // It sent one for `g_current`.
static uint32_t g_retries = 0u;
static bool g_quit = false;

// ---- Lists ----

static note_t *note_take(note_t **list, size_t *len, size_t at) {
    note_t *note = list[at];
    *len -= 1u;
    memmove(&list[at], &list[at + 1u], (*len - at) * sizeof(note_t *));
    return note;
}

// Adds `note` at `at`. A full list first gives up its oldest entry, which the caller frees.
static note_t *note_insert(note_t **list, size_t *len, size_t cap, size_t at, note_t *note) {
    note_t *dropped = NULL;
    if (*len == cap) {
        dropped = note_take(list, len, 0u);
        if (at > 0u) at--;
    }
    memmove(&list[at + 1u], &list[at], (*len - at) * sizeof(note_t *));
    list[at] = note;
    *len += 1u;
    return dropped;
}

static bool note_has_id(const note_t *note, const uint8_t *id, size_t id_len) {
    return note != NULL && note->id_len == id_len && memcmp(note->id, id, id_len) == 0;
}

// Queues `note`. One with the same identifier is replaced, as on macOS: in place while it waits,
// at once when it is on screen. Returns a note for the caller to free, or NULL.
static note_t *note_enqueue(note_t *note) {
    for (size_t i = 0u; i < g_queue_len; i++) {
        if (note_has_id(g_queue[i], note->id, note->id_len)) {
            note_t *old = g_queue[i];
            g_queue[i] = note;
            return old;
        }
    }
    size_t at = g_queue_len;
    if (note_has_id(g_current, note->id, note->id_len) && !g_current->withdrawn) {
        g_current->withdrawn = true;
        at = 0u;
    }
    return note_insert(g_queue, &g_queue_len, NOTE_QUEUE_CAP, at, note);
}

// ---- Building a note from the caller's text ----

typedef struct {
    wchar_t *dst;
    size_t cap; // With room for the NUL.
    size_t len;
    bool cut;
} note_text_t;

static void note_append(note_text_t *out, const wchar_t *src, size_t len) {
    size_t room = out->cap - 1u - out->len;
    size_t n = len < room ? len : room;
    if (n > 0u) memcpy(out->dst + out->len, src, n * sizeof(wchar_t));
    out->len += n;
    if (len > room) out->cut = true;
}

static void note_end_text(note_text_t *out) {
    if (out->cut) {
        // Make room for an ellipsis, without leaving half of a surrogate pair in front of it.
        out->len = out->cap - 2u;
        if (IS_HIGH_SURROGATE(out->dst[out->len - 1u])) out->len--;
        out->dst[out->len++] = L'\u2026';
    }
    out->dst[out->len] = L'\0';
}

// Writes a random identifier such as `3F2504E0-4F89-41D3-9A0C-0305E82C3301`.
static bool note_random_id(uint8_t out[36]) {
    static const char hex[] = "0123456789ABCDEF";
    GUID guid;
    if (FAILED(CoCreateGuid(&guid))) return false;
    uint8_t raw[16];
    memcpy(raw, &guid, sizeof(raw));
    size_t at = 0u;
    for (size_t i = 0u; i < sizeof(raw); i++) {
        if (i == 4u || i == 6u || i == 8u || i == 10u) out[at++] = (uint8_t)'-';
        out[at++] = (uint8_t)hex[raw[i] >> 4u];
        out[at++] = (uint8_t)hex[raw[i] & 15u];
    }
    return true;
}

static int32_t note_widen(const uint8_t *ptr, uint64_t len, wchar_t **out, size_t *out_len) {
    return blood_ui_desktop_win_widen(ptr, len, BLOOD_DESKTOP_MAX_INPUT_BYTES, out, out_len);
}

static int32_t note_check_id(const uint8_t *id, uint64_t id_len) {
    if (id_len == 0u) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    wchar_t *wide = NULL;
    size_t wide_len = 0u;
    int32_t rc = note_widen(id, id_len, &wide, &wide_len);
    free(wide);
    return rc;
}

static note_t *note_new(const uint8_t *id, size_t id_len) {
    size_t want = (id_len > 0u) ? id_len : 36u;
    note_t *note = (note_t *)malloc(sizeof(note_t) + want);
    if (note == NULL) return NULL;
    memset(note, 0, sizeof(*note));
    note->id_len = want;
    if (id_len > 0u) {
        memcpy(note->id, id, id_len);
    } else if (!note_random_id(note->id)) {
        free(note);
        return NULL;
    }
    return note;
}

static void note_set_text(
    note_t *note,
    const wchar_t *title, size_t title_len,
    const wchar_t *subtitle, size_t subtitle_len,
    const wchar_t *body, size_t body_len
) {
    note_text_t head = { note->title, NOTE_TITLE_CAP, 0u, false };
    note_text_t text = { note->text, NOTE_TEXT_CAP, 0u, false };
    if (subtitle_len == 0u && body_len == 0u) {
        // Windows takes an empty text as "remove the notification", so a title alone goes there.
        note_append(&text, title, title_len);
    } else {
        note_append(&head, title, title_len);
        note_append(&text, subtitle, subtitle_len);
        if (subtitle_len > 0u && body_len > 0u) note_append(&text, L"\n", 1u);
        note_append(&text, body, body_len);
    }
    note_end_text(&head);
    note_end_text(&text);
}

// ---- The icon (worker thread) ----

static NOTIFYICONDATAW note_icon_data(HWND window, UINT flags) {
    NOTIFYICONDATAW data;
    memset(&data, 0, sizeof(data));
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = NOTE_ICON_ID;
    data.uFlags = flags;
    return data;
}

static bool note_add_icon(HWND window) {
    NOTIFYICONDATAW data = note_icon_data(window, NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP);
    data.uCallbackMessage = NOTE_MSG_ICON;
    data.hIcon = g_icon_small;
    memcpy(data.szTip, g_icon_tip, sizeof(g_icon_tip));
    // A busy taskbar can report a failed add that did work. The icon then exists and can be changed.
    if (!Shell_NotifyIconW(NIM_ADD, &data) && !Shell_NotifyIconW(NIM_MODIFY, &data)) return false;
    data.uVersion = NOTIFYICON_VERSION_4;
    (void)Shell_NotifyIconW(NIM_SETVERSION, &data);
    g_icon_added = true;
    return true;
}

static bool note_put_on_screen(HWND window, const note_t *note) {
    for (int attempt = 0; attempt < 2 && !g_quit; attempt++) {
        if (!g_icon_added && !note_add_icon(window)) return false;
        NOTIFYICONDATAW data = note_icon_data(window, NIF_INFO);
        memcpy(data.szInfoTitle, note->title, sizeof(note->title));
        memcpy(data.szInfo, note->text, sizeof(note->text));
        data.dwInfoFlags = (g_icon_large != NULL) ? (NIIF_USER | NIIF_LARGE_ICON) : NIIF_NONE;
        data.hBalloonIcon = g_icon_large;
        if (Shell_NotifyIconW(NIM_MODIFY, &data)) return true;
        g_icon_added = false; // The taskbar no longer knows the icon: add it again.
    }
    return false;
}

static void note_clear_screen(HWND window) {
    if (!g_icon_added) return;
    NOTIFYICONDATAW data = note_icon_data(window, NIF_INFO); // An empty text removes it.
    (void)Shell_NotifyIconW(NIM_MODIFY, &data);
}

static void note_load_icon(void) {
    HINSTANCE exe = GetModuleHandleW(NULL);
    // Blood stores the program's icon as group 1 (`win_res.blood`).
    g_icon_large = (HICON)LoadImageW(
        exe, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0u
    );
    g_icon_small = (HICON)LoadImageW(
        exe, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0u
    );
    if (g_icon_small == NULL) g_icon_small = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);

    // The tooltip is the program's file name without `.exe`.
    wchar_t path[1024];
    DWORD len = GetModuleFileNameW(NULL, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    if (len == 0u || len >= sizeof(path) / sizeof(path[0])) return;
    size_t start = (size_t)len;
    while (start > 0u && path[start - 1u] != L'\\' && path[start - 1u] != L'/') start--;
    size_t end = (size_t)len;
    if (end - start > 4u && CompareStringOrdinal(&path[end - 4u], 4, L".exe", 4, TRUE) == CSTR_EQUAL) end -= 4u;
    note_text_t tip = { g_icon_tip, NOTE_TIP_CAP, 0u, false };
    note_append(&tip, &path[start], end - start);
    note_end_text(&tip);
}

// ---- Showing notes one at a time (worker thread) ----

static UINT note_wait_ms(void) {
    ULONG seconds = 0u;
    if (!SystemParametersInfoW(SPI_GETMESSAGEDURATION, 0u, &seconds, 0u) || seconds == 0u) {
        seconds = NOTE_DEFAULT_SECONDS;
    }
    if (seconds > NOTE_MAX_SECONDS) seconds = NOTE_MAX_SECONDS;
    return (UINT)seconds * 1000u + NOTE_GRACE_MS;
}

static void note_show_next(HWND window) {
    (void)KillTimer(window, NOTE_TIMER_ID);
    g_on_screen = false;
    while (!g_quit) {
        note_t *note = NULL;
        AcquireSRWLockExclusive(&g_note_lock);
        if (g_current == NULL && g_queue_len > 0u) {
            note = note_take(g_queue, &g_queue_len, 0u);
            g_current = note;
        }
        ReleaseSRWLockExclusive(&g_note_lock);
        if (note == NULL) return;

        bool blank = note->text[0] == L'\0'; // No title, subtitle or body: nothing to show.
        if (!blank && note_put_on_screen(window, note)) {
            g_retries = 0u;
            (void)SetTimer(window, NOTE_TIMER_ID, note_wait_ms(), NULL);
            return;
        }

        AcquireSRWLockExclusive(&g_note_lock);
        g_current = NULL;
        if (!blank && !note->withdrawn && g_queue_len < NOTE_QUEUE_CAP) {
            (void)note_insert(g_queue, &g_queue_len, NOTE_QUEUE_CAP, 0u, note);
            note = NULL;
        }
        ReleaseSRWLockExclusive(&g_note_lock);
        free(note);
        if (blank) continue;

        // There is no taskbar yet, or it is starting again. It may also be busy, so try again.
        if (g_retries < NOTE_MAX_RETRIES) {
            g_retries++;
            (void)SetTimer(window, NOTE_TIMER_ID, NOTE_RETRY_MS, NULL);
        }
        return;
    }
}

// Ends the note on screen, if there is one, and shows the next.
static void note_finish(HWND window) {
    note_t *drop = NULL;
    AcquireSRWLockExclusive(&g_note_lock);
    if (g_current != NULL) {
        drop = g_last;
        g_last = g_current;
        g_current = NULL;
    }
    ReleaseSRWLockExclusive(&g_note_lock);
    free(drop);
    note_show_next(window);
}

static BOOL CALLBACK note_find_window(HWND window, LPARAM param) {
    DWORD process = 0u;
    (void)GetWindowThreadProcessId(window, &process);
    if (process != GetCurrentProcessId() || !IsWindowVisible(window) || GetWindow(window, GW_OWNER) != NULL ||
        (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) {
        return TRUE;
    }
    *(HWND *)param = window;
    return FALSE;
}

// Brings the program's front window forward, as macOS does for a clicked notification.
static void note_activate_program(void) {
    HWND window = NULL;
    (void)EnumWindows(note_find_window, (LPARAM)&window);
    if (window == NULL) return;
    if (IsIconic(window)) (void)ShowWindowAsync(window, SW_RESTORE);
    (void)SetForegroundWindow(window);
}

static void note_on_click(HWND window) {
    note_t *older = NULL;
    note_t *evicted = NULL;
    AcquireSRWLockExclusive(&g_note_lock);
    // Until the shell says the current note is on screen, a click is still about the last one.
    bool about_current = g_current != NULL && (g_on_screen || !g_reports_show);
    note_t *clicked = about_current ? g_current : g_last;
    if (about_current) {
        older = g_last;
        g_current = NULL;
    }
    g_last = NULL;
    if (clicked != NULL) {
        evicted = note_insert(g_clicks, &g_clicks_len, BLOOD_DESKTOP_NOTIF_CLICK_CAP, g_clicks_len, clicked);
    }
    ReleaseSRWLockExclusive(&g_note_lock);
    free(older);
    free(evicted);
    // The click is already there to poll when the program notices that it came forward.
    note_activate_program();
    if (about_current) note_show_next(window);
}

static void note_on_event(HWND window, UINT event) {
    switch (event) {
    case NIN_BALLOONSHOW:
        g_reports_show = true;
        if (g_current != NULL) {
            g_on_screen = true;
            (void)SetTimer(window, NOTE_TIMER_ID, note_wait_ms(), NULL);
        }
        break;
    case NIN_BALLOONHIDE:
    case NIN_BALLOONTIMEOUT:
        // Before `NIN_BALLOONSHOW` this is about the previous note, which has already ended.
        if (g_on_screen || !g_reports_show) note_finish(window);
        break;
    case NIN_BALLOONUSERCLICK:
        note_on_click(window);
        break;
    case NIN_SELECT:
    case NIN_KEYSELECT:
        note_activate_program();
        break;
    default:
        break;
    }
}

static void note_on_wake(HWND window) {
    note_t *gone = NULL;
    note_t *old = NULL;
    AcquireSRWLockExclusive(&g_note_lock);
    if (g_current != NULL && g_current->withdrawn) {
        gone = g_current;
        g_current = NULL;
    }
    if (g_last != NULL && g_last->withdrawn) {
        old = g_last;
        g_last = NULL;
    }
    bool busy = g_current != NULL;
    ReleaseSRWLockExclusive(&g_note_lock);
    // `old` may still be listed in the notification center, and goes unless a newer one took over.
    if (gone != NULL || (old != NULL && !busy)) note_clear_screen(window);
    free(gone);
    free(old);
    g_retries = 0u;
    if (!busy) note_show_next(window);
}

static void note_on_timer(HWND window) {
    // Either the current note had its time, or the taskbar was missing and this is a new try.
    if (g_current != NULL) {
        note_finish(window);
    } else {
        note_show_next(window);
    }
}

static LRESULT CALLBACK note_window_proc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == g_taskbar_created && msg != 0u) {
        (void)PostMessageW(window, NOTE_MSG_TASKBAR, 0u, 0);
        return 0;
    }
    switch (msg) {
    case NOTE_MSG_ICON:
        (void)PostMessageW(window, NOTE_MSG_EVENT, (WPARAM)LOWORD(lparam), 0);
        return 0;
    case NOTE_MSG_EVENT:
        note_on_event(window, (UINT)wparam);
        return 0;
    case NOTE_MSG_WAKE:
        note_on_wake(window);
        return 0;
    case NOTE_MSG_TASKBAR:
        g_icon_added = false;
        g_retries = 0u;
        note_finish(window); // It went away with the old taskbar.
        return 0;
    case NOTE_MSG_QUIT:
        // Sent, so it can arrive inside a shell call that is still adding the icon. The taskbar
        // handles the two in order, and `g_quit` stops the worker from adding it again.
        g_quit = true;
        {
            NOTIFYICONDATAW data = note_icon_data(window, 0u);
            (void)Shell_NotifyIconW(NIM_DELETE, &data);
        }
        return 0;
    case WM_CLOSE:
        return 0; // Tools such as `taskkill` close every window of a program. This one has no say in that.
    case WM_TIMER:
        if (wparam == NOTE_TIMER_ID) {
            note_on_timer(window);
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(window, msg, wparam, lparam);
}

// ---- Starting and stopping the worker ----

static const wchar_t g_note_class[] = L"BloodDesktopNotifications";

typedef struct {
    HANDLE ready;
    HWND window;
} note_start_t;

// A top-level window, never shown: message-only windows do not hear that the taskbar restarted.
static HWND note_create_window(void) {
    HMODULE self = NULL;
    // The thread runs until the program exits, so a DLL with this code must stay loaded as well.
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, g_note_class, &self
        )) {
        return NULL;
    }
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = note_window_proc;
    wc.hInstance = self;
    wc.lpszClassName = g_note_class;
    // The class is this module's own, so it can only exist from an earlier try that failed later.
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return NULL;
    HWND window = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, g_note_class, L"", WS_POPUP, 0, 0, 0, 0, NULL, NULL, self, NULL
    );
    if (window == NULL) return NULL;
    // A program run as administrator would otherwise not hear from the taskbar.
    (void)ChangeWindowMessageFilterEx(window, NOTE_MSG_ICON, MSGFLT_ALLOW, NULL);
    if (g_taskbar_created != 0u) (void)ChangeWindowMessageFilterEx(window, g_taskbar_created, MSGFLT_ALLOW, NULL);
    return window;
}

static DWORD WINAPI note_worker(void *param) {
    note_start_t *start = (note_start_t *)param;
    g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    HWND window = note_create_window();
    if (window != NULL) note_load_icon();
    start->window = window;
    (void)SetEvent(start->ready); // `start` is gone from here on.
    if (window == NULL) return 1u;
    MSG msg;
    while (GetMessageW(&msg, NULL, 0u, 0u) > 0) (void)DispatchMessageW(&msg);
    return 0u;
}

// Without this the icon stays in the taskbar until the pointer passes over it.
static void note_at_exit(void) {
    DWORD_PTR unused = 0u;
    (void)SendMessageTimeoutW(
        g_note_window, NOTE_MSG_QUIT, 0u, 0, SMTO_BLOCK | SMTO_ABORTIFHUNG, NOTE_EXIT_WAIT_MS, &unused
    );
}

static BOOL CALLBACK note_start_worker(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    note_start_t start = { CreateEventW(NULL, TRUE, FALSE, NULL), NULL };
    if (start.ready == NULL) return FALSE;
    HANDLE thread = CreateThread(NULL, 0u, note_worker, &start, 0u, NULL);
    if (thread != NULL) {
        (void)WaitForSingleObject(start.ready, INFINITE);
        CloseHandle(thread);
    }
    CloseHandle(start.ready);
    if (start.window == NULL) return FALSE;
    AcquireSRWLockExclusive(&g_note_lock);
    g_note_window = start.window;
    ReleaseSRWLockExclusive(&g_note_lock);
    (void)atexit(note_at_exit);
    return TRUE;
}

static bool note_ensure_worker(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    return InitOnceExecuteOnce(&once, note_start_worker, NULL, NULL) != FALSE; // A failed start is tried again.
}

// ---- C ABI (`desktop_abi.h`) ----

int32_t blood_ui_desktop_notify(
    const uint8_t *title, uint64_t title_len,
    const uint8_t *body, uint64_t body_len,
    uint32_t has_subtitle, const uint8_t *subtitle, uint64_t subtitle_len,
    uint32_t has_identifier, const uint8_t *identifier, uint64_t identifier_len
) {
    if (has_subtitle == 0u && subtitle_len != 0u) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    if (has_identifier == 0u && identifier_len != 0u) return BLOOD_DESKTOP_ERR_INVALID_ARG;
    if (has_identifier != 0u) {
        int32_t id_rc = note_check_id(identifier, identifier_len);
        if (id_rc != BLOOD_DESKTOP_OK) return id_rc;
    }

    wchar_t *wtitle = NULL;
    wchar_t *wsubtitle = NULL;
    wchar_t *wbody = NULL;
    size_t wtitle_len = 0u;
    size_t wsubtitle_len = 0u;
    size_t wbody_len = 0u;
    note_t *note = NULL;
    int32_t rc = note_widen(title, title_len, &wtitle, &wtitle_len);
    if (rc == BLOOD_DESKTOP_OK) rc = note_widen(subtitle, subtitle_len, &wsubtitle, &wsubtitle_len);
    if (rc == BLOOD_DESKTOP_OK) rc = note_widen(body, body_len, &wbody, &wbody_len);
    if (rc == BLOOD_DESKTOP_OK) {
        note = note_new(identifier, (size_t)identifier_len);
        if (note == NULL) {
            rc = BLOOD_DESKTOP_ERR_FAILED;
        } else {
            note_set_text(note, wtitle, wtitle_len, wsubtitle, wsubtitle_len, wbody, wbody_len);
        }
    }
    free(wbody);
    free(wsubtitle);
    free(wtitle);
    if (rc != BLOOD_DESKTOP_OK) return rc;

    if (!note_ensure_worker()) {
        free(note);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    AcquireSRWLockExclusive(&g_note_lock);
    note_t *dropped = note_enqueue(note);
    HWND window = g_note_window;
    ReleaseSRWLockExclusive(&g_note_lock);
    free(dropped);
    (void)PostMessageW(window, NOTE_MSG_WAKE, 0u, 0);
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_dismiss_notification(const uint8_t *identifier, uint64_t identifier_len) {
    int32_t rc = note_check_id(identifier, identifier_len);
    if (rc != BLOOD_DESKTOP_OK) return rc;
    size_t id_len = (size_t)identifier_len;

    note_t *waiting = NULL;
    HWND window = NULL;
    AcquireSRWLockExclusive(&g_note_lock);
    for (size_t i = 0u; i < g_queue_len; i++) { // At most one waits under an identifier.
        if (note_has_id(g_queue[i], identifier, id_len)) {
            waiting = note_take(g_queue, &g_queue_len, i);
            break;
        }
    }
    if (note_has_id(g_current, identifier, id_len)) {
        g_current->withdrawn = true;
        window = g_note_window;
    }
    if (note_has_id(g_last, identifier, id_len)) {
        g_last->withdrawn = true;
        window = g_note_window;
    }
    ReleaseSRWLockExclusive(&g_note_lock);
    free(waiting);
    if (window != NULL) (void)PostMessageW(window, NOTE_MSG_WAKE, 0u, 0);
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_poll_notification_click(uint64_t *out_token, uint64_t *out_len) {
    if (out_token == NULL || out_len == NULL || out_token == out_len) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    *out_token = 0u;
    *out_len = 0u;
    int32_t rc = BLOOD_DESKTOP_OK;
    note_t *click = NULL;
    // Holding the lock while storing keeps the clicks in order when the store is full.
    AcquireSRWLockExclusive(&g_note_lock);
    if (g_clicks_len > 0u) {
        size_t id_len = g_clicks[0]->id_len;
        uint8_t *id = (uint8_t *)malloc(id_len);
        if (id != NULL) memcpy(id, g_clicks[0]->id, id_len);
        if (id != NULL && blood_ui_desktop_win_store(id, id_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, out_token, out_len)) {
            click = note_take(g_clicks, &g_clicks_len, 0u);
        } else {
            rc = BLOOD_DESKTOP_ERR_FAILED;
        }
    }
    ReleaseSRWLockExclusive(&g_note_lock);
    free(click);
    return rc;
}
