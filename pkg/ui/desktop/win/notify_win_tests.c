// Native tests for `win/notify_win.c`. Includes the implementation with a fake taskbar in place of
// `Shell_NotifyIconW`, so nothing is shown and every event, delay and failure is under test control.
// `--live` shows two real notifications instead and prints what Windows reports about them.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shtypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static int g_checks = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        g_checks++;                                                                \
        if (!(cond)) {                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);        \
            fflush(stdout);                                                        \
            _exit(1);                                                              \
        }                                                                          \
    } while (0)

// ---- Counted memory ----

static volatile LONG g_live_blocks = 0;
static volatile LONG g_fail_malloc_at = -1; // Fail the n-th allocation from now (0 = the next one).

static void *test_malloc(size_t size) {
    LONG at = g_fail_malloc_at;
    if (at >= 0) {
        g_fail_malloc_at = at - 1;
        if (at == 0) return NULL;
    }
    void *ptr = malloc(size);
    if (ptr != NULL) (void)InterlockedIncrement(&g_live_blocks);
    return ptr;
}

static void test_free(void *ptr) {
    if (ptr != NULL) (void)InterlockedDecrement(&g_live_blocks);
    free(ptr);
}

// ---- A fake taskbar ----

typedef struct {
    bool running;       // FALSE: every call fails, as without a taskbar.
    bool has_icon;
    bool lies_on_add;   // The add works and reports a failure.
    bool auto_click;    // Reports show and click at once, from inside the call.
    DWORD delay_ms;     // How long a call takes.
    HWND window;
    UINT message;
    UINT version;
    int adds;
    int deletes;
    int shows;          // Notes put on screen.
    int clears;         // Empty texts.
    int refused;        // Calls that found no taskbar.
    wchar_t title[64];
    wchar_t text[256];
    wchar_t tip[128];
    DWORD info_flags;
} taskbar_t;

static SRWLOCK g_bar_lock = SRWLOCK_INIT;
static taskbar_t g_bar;
static bool g_live = false;
static ULONG g_duration = 1u; // Seconds, as `SPI_GETMESSAGEDURATION` reports them.
static UINT g_grace_ms = 200u;
static volatile LONG g_activations = 0;
static volatile LONG g_in_call = 0;

static BOOL test_Shell_NotifyIconW(DWORD msg, NOTIFYICONDATAW *data) {
    if (g_live) return Shell_NotifyIconW(msg, data);
    CHECK(data->cbSize == sizeof(NOTIFYICONDATAW) && IsWindow(data->hWnd) && data->uID == 1u);
    CHECK(wmemchr(data->szInfo, L'\0', 256u) != NULL && wmemchr(data->szInfoTitle, L'\0', 64u) != NULL);
    BOOL ok = FALSE;
    bool click = false;
    AcquireSRWLockExclusive(&g_bar_lock);
    if (!g_bar.running) {
        g_bar.refused++;
    } else if (msg == NIM_ADD) {
        if (!g_bar.has_icon) {
            CHECK((data->uFlags & (NIF_MESSAGE | NIF_ICON | NIF_TIP)) == (NIF_MESSAGE | NIF_ICON | NIF_TIP));
            CHECK((data->uFlags & NIF_INFO) == 0u && data->hIcon != NULL && data->szTip[0] != L'\0');
            g_bar.has_icon = true;
            g_bar.adds++;
            g_bar.version = 0u;
            g_bar.window = data->hWnd;
            g_bar.message = data->uCallbackMessage;
            memcpy(g_bar.tip, data->szTip, sizeof(g_bar.tip));
            ok = g_bar.lies_on_add ? FALSE : TRUE;
        }
    } else if (!g_bar.has_icon) {
        // Every other message needs the icon.
    } else if (msg == NIM_SETVERSION) {
        g_bar.version = data->uVersion;
        ok = TRUE;
    } else if (msg == NIM_DELETE) {
        g_bar.has_icon = false;
        g_bar.deletes++;
        ok = TRUE;
    } else if (msg == NIM_MODIFY) {
        ok = TRUE;
        if ((data->uFlags & NIF_INFO) != 0u) {
            CHECK(g_bar.version == NOTIFYICON_VERSION_4);
            memcpy(g_bar.title, data->szInfoTitle, sizeof(g_bar.title));
            memcpy(g_bar.text, data->szInfo, sizeof(g_bar.text));
            g_bar.info_flags = data->dwInfoFlags;
            if (data->szInfo[0] == L'\0') {
                g_bar.clears++;
            } else {
                g_bar.shows++;
                click = g_bar.auto_click;
            }
        }
    }
    HWND window = g_bar.window;
    UINT message = g_bar.message;
    DWORD delay_ms = g_bar.delay_ms;
    ReleaseSRWLockExclusive(&g_bar_lock);
    if (delay_ms > 0u) {
        (void)InterlockedExchange(&g_in_call, 1);
        Sleep(delay_ms);
        (void)InterlockedExchange(&g_in_call, 0);
    }
    if (click) {
        // The real shell may call the window before this function returns.
        (void)SendMessageW(window, message, 0u, MAKELPARAM(NIN_BALLOONSHOW, 1));
        (void)SendMessageW(window, message, 0u, MAKELPARAM(NIN_BALLOONUSERCLICK, 1));
    }
    return ok;
}

static BOOL test_SystemParametersInfoW(UINT action, UINT param, void *out, UINT ini) {
    if (g_live) return SystemParametersInfoW(action, param, out, ini);
    if (action != 0x2016u) return FALSE;
    *(ULONG *)out = g_duration;
    return TRUE;
}

static BOOL test_SetForegroundWindow(HWND window) {
    (void)window;
    (void)InterlockedIncrement(&g_activations);
    return TRUE;
}

#define NOTE_GRACE_MS g_grace_ms
#define NOTE_RETRY_MS 25u
#define malloc test_malloc
#define free test_free
#define Shell_NotifyIconW test_Shell_NotifyIconW
#define SystemParametersInfoW test_SystemParametersInfoW
#define SetForegroundWindow test_SetForegroundWindow
#include "desktop_win.c"
#include "notify_win.c"
#undef malloc
#undef free
#undef Shell_NotifyIconW
#undef SystemParametersInfoW
#undef SetForegroundWindow

// ---- Helpers ----

static const uint8_t *bytes(const char *s) { return (const uint8_t *)s; }

static int32_t post(const char *title, const char *subtitle, const char *body, const char *id) {
    return blood_ui_desktop_notify(
        bytes(title), strlen(title), bytes(body), strlen(body),
        subtitle != NULL, bytes(subtitle), subtitle != NULL ? strlen(subtitle) : 0u,
        id != NULL, bytes(id), id != NULL ? strlen(id) : 0u
    );
}

static int32_t dismiss(const char *id) { return blood_ui_desktop_dismiss_notification(bytes(id), strlen(id)); }

#define TEST_MSG_FENCE (WM_APP + 100u)

static WNDPROC g_note_proc = NULL;

static LRESULT CALLBACK fenced_window_proc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == TEST_MSG_FENCE) {
        if (lparam != 0) (void)SetEvent((HANDLE)lparam);
        return 0;
    }
    return CallWindowProcW(g_note_proc, window, msg, wparam, lparam);
}

// Waits until the worker has handled everything sent or posted before this call.
static void settle(void) {
    if (g_note_proc == NULL) {
        g_note_proc = (WNDPROC)GetWindowLongPtrW(g_note_window, GWLP_WNDPROC);
        CHECK(SetWindowLongPtrW(g_note_window, GWLP_WNDPROC, (LONG_PTR)fenced_window_proc) != 0);
    }
    HANDLE passed = CreateEventW(NULL, FALSE, FALSE, NULL);
    CHECK(passed != NULL);
    // What the shell sends is posted again before it is acted on, so one fence is not enough.
    for (int i = 0; i < 2; i++) {
        DWORD_PTR unused = 0u;
        CHECK(SendMessageTimeoutW(g_note_window, TEST_MSG_FENCE, 0u, 0, SMTO_NORMAL, 30000u, &unused) != 0);
        CHECK(PostMessageW(g_note_window, TEST_MSG_FENCE, 0u, (LPARAM)passed));
        CHECK(WaitForSingleObject(passed, 30000u) == WAIT_OBJECT_0);
    }
    CloseHandle(passed);
}

static void report(UINT event) {
    AcquireSRWLockShared(&g_bar_lock);
    HWND window = g_bar.window;
    UINT message = g_bar.message;
    ReleaseSRWLockShared(&g_bar_lock);
    CHECK(SendNotifyMessageW(window, message, 0u, MAKELPARAM(event, 1)));
    settle();
}

static taskbar_t bar(void) {
    settle();
    AcquireSRWLockShared(&g_bar_lock);
    taskbar_t copy = g_bar;
    ReleaseSRWLockShared(&g_bar_lock);
    return copy;
}

static void set_bar(bool running, bool has_icon) {
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.running = running;
    g_bar.has_icon = has_icon;
    ReleaseSRWLockExclusive(&g_bar_lock);
}

static bool shows_text(const wchar_t *text) { return wcscmp(bar().text, text) == 0; }

static bool wait_for_shows(int count, DWORD timeout_ms) {
    ULONGLONG end = GetTickCount64() + timeout_ms;
    for (;;) {
        AcquireSRWLockShared(&g_bar_lock);
        int shows = g_bar.shows;
        ReleaseSRWLockShared(&g_bar_lock);
        if (shows >= count) return true;
        if (GetTickCount64() >= end) return false;
        Sleep(5u);
    }
}

// Pops one click. Returns its identifier, or "" when there is none.
static const char *click(void) {
    static char out[256];
    uint64_t token = 7u;
    uint64_t len = 7u;
    memset(out, 0, sizeof(out));
    CHECK(blood_ui_desktop_poll_notification_click(&token, &len) == BLOOD_DESKTOP_OK);
    if (len == 0u) {
        CHECK(token == 0u);
        return out;
    }
    CHECK(len < sizeof(out));
    CHECK(blood_ui_desktop_result_copy(token, (uint8_t *)out, len) == len);
    blood_ui_desktop_result_free(token);
    return out;
}

static bool clicked(const char *id) { return strcmp(click(), id) == 0; }

// Ends whatever is on screen or waiting, and forgets earlier clicks and notes.
static void reset(void) {
    set_bar(true, g_bar.has_icon);
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.lies_on_add = g_bar.auto_click = false;
    g_bar.delay_ms = 0u;
    ReleaseSRWLockExclusive(&g_bar_lock);
    CHECK(post("reset", NULL, "reset", "reset") == BLOOD_DESKTOP_OK);
    for (int i = 0; i < 200 && !shows_text(L"reset"); i++) {
        report(NIN_BALLOONSHOW);
        report(NIN_BALLOONTIMEOUT);
    }
    CHECK(shows_text(L"reset"));
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    CHECK(dismiss("reset") == BLOOD_DESKTOP_OK);
    settle();
    while (click()[0] != '\0') {}
    CHECK(g_queue_len == 0u && g_clicks_len == 0u && g_current == NULL && g_last == NULL);
    CHECK(g_live_blocks == 0);
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.adds = g_bar.deletes = g_bar.shows = g_bar.clears = g_bar.refused = 0;
    ReleaseSRWLockExclusive(&g_bar_lock);
    g_activations = 0;
}

// ---- Tests ----

static void test_before_first_note(void) {
    uint64_t token = 7u;
    uint64_t len = 7u;
    CHECK(blood_ui_desktop_poll_notification_click(&token, &len) == BLOOD_DESKTOP_OK && token == 0u && len == 0u);
    CHECK(blood_ui_desktop_poll_notification_click(NULL, &len) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    CHECK(blood_ui_desktop_poll_notification_click(&token, NULL) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    CHECK(blood_ui_desktop_poll_notification_click(&token, &token) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    CHECK(dismiss("nothing") == BLOOD_DESKTOP_OK);
    CHECK(g_note_window == NULL); // Neither of them starts the worker.
}

static void test_rejects_bad_input(void) {
    static const uint8_t bad_utf8[] = { 'a', 0xffu, 'b' };
    static const uint8_t with_nul[] = { 'a', 0u, 'b' };
    const uint64_t over = BLOOD_DESKTOP_MAX_INPUT_BYTES + 1u;
    uint8_t *big = (uint8_t *)malloc((size_t)over);
    CHECK(big != NULL);
    memset(big, 'x', (size_t)over);
    const struct { const uint8_t *ptr; uint64_t len; } bad[] = {
        { bad_utf8, sizeof(bad_utf8) }, { with_nul, sizeof(with_nul) }, { NULL, 3u }, { big, over },
    };
    for (size_t i = 0u; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const uint8_t *p = bad[i].ptr;
        uint64_t n = bad[i].len;
        const uint8_t *ok = bytes("ok");
        CHECK(blood_ui_desktop_notify(p, n, ok, 2u, 0u, NULL, 0u, 0u, NULL, 0u) == BLOOD_DESKTOP_ERR_INVALID_ARG);
        CHECK(blood_ui_desktop_notify(ok, 2u, p, n, 0u, NULL, 0u, 0u, NULL, 0u) == BLOOD_DESKTOP_ERR_INVALID_ARG);
        CHECK(blood_ui_desktop_notify(ok, 2u, ok, 2u, 1u, p, n, 0u, NULL, 0u) == BLOOD_DESKTOP_ERR_INVALID_ARG);
        CHECK(blood_ui_desktop_notify(ok, 2u, ok, 2u, 0u, NULL, 0u, 1u, p, n) == BLOOD_DESKTOP_ERR_INVALID_ARG);
        CHECK(blood_ui_desktop_dismiss_notification(p, n) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    }
    const uint8_t *ok = bytes("ok");
    CHECK(blood_ui_desktop_notify(ok, 2u, ok, 2u, 0u, ok, 2u, 0u, NULL, 0u) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    CHECK(blood_ui_desktop_notify(ok, 2u, ok, 2u, 0u, NULL, 0u, 0u, ok, 2u) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    CHECK(blood_ui_desktop_notify(ok, 2u, ok, 2u, 0u, NULL, 0u, 1u, ok, 0u) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    CHECK(blood_ui_desktop_dismiss_notification(ok, 0u) == BLOOD_DESKTOP_ERR_INVALID_ARG);
    free(big);
    CHECK(g_note_window == NULL && g_live_blocks == 0);
}

static void test_first_note(void) {
    CHECK(post("Build finished", "counter.exe", "No errors", "build") == BLOOD_DESKTOP_OK);
    CHECK(g_note_window != NULL && !IsWindowVisible(g_note_window));
    // Top-level, so it hears the broadcast that the taskbar restarted.
    CHECK(GetAncestor(g_note_window, GA_PARENT) == GetDesktopWindow());
    taskbar_t b = bar();
    CHECK(b.adds == 1 && b.shows == 1 && b.version == NOTIFYICON_VERSION_4);
    CHECK(wcscmp(b.title, L"Build finished") == 0 && wcscmp(b.text, L"counter.exe\nNo errors") == 0);
    wchar_t path[1024];
    CHECK(GetModuleFileNameW(NULL, path, 1024u) < 1024u && wcsrchr(path, L'\\') != NULL);
    const wchar_t *name = wcsrchr(path, L'\\') + 1;
    size_t stem = wcslen(name) - 4u; // Without `.exe`.
    CHECK(wcslen(b.tip) == stem && wcsncmp(b.tip, name, stem) == 0);
    CHECK(b.info_flags == NIIF_NONE); // This test program has no icon.
    report(NIN_BALLOONSHOW);
    CHECK(click()[0] == '\0');
    report(NIN_BALLOONUSERCLICK);
    CHECK(clicked("build") && click()[0] == '\0');
}

static void test_one_at_a_time(void) {
    CHECK(post("t", NULL, "one", "1") == 0 && post("t", NULL, "two", "2") == 0 && post("t", NULL, "three", "3") == 0);
    CHECK(bar().shows == 1 && shows_text(L"one"));
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    CHECK(bar().shows == 2 && shows_text(L"two"));
    // Until the second one is on screen, these are about the first.
    report(NIN_BALLOONHIDE);
    report(NIN_BALLOONTIMEOUT);
    CHECK(bar().shows == 2 && shows_text(L"two"));
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONHIDE);
    CHECK(bar().shows == 3 && shows_text(L"three"));
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    CHECK(bar().shows == 3 && bar().adds == 0 && click()[0] == '\0');
}

static void test_clicks_name_the_right_note(void) {
    CHECK(post("t", NULL, "one", "1") == 0 && post("t", NULL, "two", "2") == 0 && post("t", NULL, "three", "3") == 0);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    CHECK(shows_text(L"two"));
    report(NIN_BALLOONUSERCLICK); // Too early for the second: a late click on the first.
    CHECK(clicked("1") && shows_text(L"two"));
    report(NIN_BALLOONUSERCLICK); // Nothing left that it could mean.
    CHECK(click()[0] == '\0' && shows_text(L"two"));
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONUSERCLICK);
    CHECK(shows_text(L"three"));
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    report(NIN_BALLOONUSERCLICK); // From the notification center, after the last one ended.
    CHECK(clicked("2") && clicked("3") && click()[0] == '\0');
}

static void test_generated_identifiers(void) {
    char first[64];
    CHECK(post("t", NULL, "a", NULL) == 0);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONUSERCLICK);
    CHECK(post("t", NULL, "b", NULL) == 0);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONUSERCLICK);
    snprintf(first, sizeof(first), "%s", click());
    const char *second = click();
    CHECK(strlen(first) == 36u && strlen(second) == 36u && strcmp(first, second) != 0);
    CHECK(strspn(first, "0123456789ABCDEF-") == 36u);
    CHECK(first[8] == '-' && first[13] == '-' && first[18] == '-' && first[23] == '-');
}

static void test_moves_on_without_reports(void) {
    CHECK(post("t", NULL, "one", "1") == 0 && post("t", NULL, "two", "2") == 0);
    settle();
    ULONGLONG start = GetTickCount64();
    CHECK(wait_for_shows(2, 5000u));
    ULONGLONG took = GetTickCount64() - start;
    CHECK(took >= 900u && took <= 3000u); // 1 second on screen and 200 ms of grace.
    CHECK(shows_text(L"two"));
    CHECK(post("t", NULL, "three", "3") == 0);
    Sleep(800u); // Held back by the shell for a while, then shown: it gets its full time from there.
    report(NIN_BALLOONSHOW);
    start = GetTickCount64();
    CHECK(wait_for_shows(3, 5000u));
    took = GetTickCount64() - start;
    CHECK(took >= 900u && took <= 3000u && shows_text(L"three"));
    g_duration = 0u; // As on a shell without the setting: Windows' default of 5 seconds.
    CHECK(note_wait_ms() == 5000u + NOTE_GRACE_MS);
    g_duration = 300u;
    CHECK(note_wait_ms() == 300000u + NOTE_GRACE_MS);
    g_duration = ULONG_MAX;
    CHECK(note_wait_ms() == NOTE_MAX_SECONDS * 1000u + NOTE_GRACE_MS);
    g_duration = 1u;
}

static void test_dismiss(void) {
    CHECK(post("t", NULL, "one", "1") == 0 && post("t", NULL, "two", "2") == 0 && post("t", NULL, "three", "3") == 0);
    report(NIN_BALLOONSHOW);
    CHECK(dismiss("2") == 0 && dismiss("unknown") == 0);
    CHECK(shows_text(L"one") && bar().clears == 0);
    CHECK(dismiss("1") == 0);
    taskbar_t b = bar();
    CHECK(b.clears == 1 && b.shows == 2 && wcscmp(b.text, L"three") == 0);
    report(NIN_BALLOONHIDE); // The first one going away must not end the third.
    CHECK(g_current != NULL);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    CHECK(g_current == NULL && g_last != NULL);
    CHECK(dismiss("3") == 0); // Ended, and perhaps still listed in the notification center.
    CHECK(bar().clears == 2 && g_last == NULL);
    report(NIN_BALLOONUSERCLICK);
    CHECK(click()[0] == '\0');
}

static void test_same_identifier_replaces(void) {
    CHECK(post("t", NULL, "1 of 3", "job") == 0 && post("t", NULL, "other", "x") == 0);
    report(NIN_BALLOONSHOW);
    CHECK(post("t", NULL, "2 of 3", "job") == 0); // On screen: at once, before the other one.
    taskbar_t b = bar();
    CHECK(b.clears == 1 && b.shows == 2 && wcscmp(b.text, L"2 of 3") == 0);
    report(NIN_BALLOONHIDE);
    report(NIN_BALLOONSHOW);
    CHECK(post("t", NULL, "older", "x") == 0 && post("t", NULL, "newer", "x") == 0); // Waiting: in place.
    CHECK(g_queue_len == 1u);
    report(NIN_BALLOONTIMEOUT);
    CHECK(shows_text(L"newer") && bar().shows == 3);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    CHECK(post("t", NULL, "a", NULL) == 0 && post("t", NULL, "b", NULL) == 0 && post("t", NULL, "c", NULL) == 0);
    settle();
    CHECK(g_queue_len == 2u); // Without an identifier nothing is replaced.
}

static void test_full_lists_drop_the_oldest(void) {
    char id[16];
    CHECK(post("t", NULL, "current", "current") == 0);
    report(NIN_BALLOONSHOW);
    for (int i = 0; i < 70; i++) {
        snprintf(id, sizeof(id), "n%d", i);
        CHECK(post("t", NULL, id, id) == 0);
    }
    CHECK(g_queue_len == NOTE_QUEUE_CAP);
    report(NIN_BALLOONTIMEOUT);
    CHECK(shows_text(L"n6")); // `n0` to `n5` made room for the last six.
    // Click all of them without polling, plus six more.
    for (int i = 6; i < 76; i++) {
        if (i >= 70) {
            snprintf(id, sizeof(id), "n%d", i);
            CHECK(post("t", NULL, id, id) == 0);
        }
        report(NIN_BALLOONSHOW);
        report(NIN_BALLOONUSERCLICK);
    }
    CHECK(g_clicks_len == BLOOD_DESKTOP_NOTIF_CLICK_CAP);
    for (int i = 12; i < 76; i++) {
        snprintf(id, sizeof(id), "n%d", i);
        CHECK(clicked(id));
    }
    CHECK(click()[0] == '\0');
    // A full queue also takes a replacement for the note on screen.
    CHECK(post("t", NULL, "old", "same") == 0);
    report(NIN_BALLOONSHOW);
    for (int i = 0; i < 64; i++) CHECK(post("t", NULL, "filler", NULL) == 0);
    CHECK(post("t", NULL, "new", "same") == 0);
    CHECK(shows_text(L"new") && g_queue_len == NOTE_QUEUE_CAP - 1u);
}

static void test_taskbar_comes_and_goes(void) {
    // Not there yet, as for a program that starts with Windows.
    set_bar(false, false);
    CHECK(post("t", NULL, "early", "early") == 0);
    CHECK(bar().shows == 0 && g_queue_len == 1u && g_current == NULL);
    set_bar(true, false);
    CHECK(wait_for_shows(1, 3000u) && shows_text(L"early") && bar().adds == 1); // Tried again by itself.

    // It gives up after a while, and the message that the taskbar started wakes it.
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    set_bar(false, false);
    int refused = bar().refused;
    CHECK(post("t", NULL, "later", "later") == 0);
    // Each try is an add and a change. The first one starts by using the icon it had.
    int want = refused + 3 + 2 * (int)NOTE_MAX_RETRIES;
    for (int i = 0; i < 1000 && bar().refused < want; i++) Sleep(20u);
    Sleep(10u * NOTE_RETRY_MS);
    CHECK(bar().refused == want);
    set_bar(true, false);
    Sleep(10u * NOTE_RETRY_MS);
    CHECK(bar().shows == 1);
    CHECK(SendNotifyMessageW(g_note_window, RegisterWindowMessageW(L"TaskbarCreated"), 0u, 0));
    CHECK(wait_for_shows(2, 3000u) && shows_text(L"later") && bar().adds == 2);

    // It lost the icon without telling anyone.
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    set_bar(true, false);
    CHECK(post("t", NULL, "again", "again") == 0);
    CHECK(bar().shows == 3 && shows_text(L"again") && bar().adds == 3);

    // Its add works but reports a failure.
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    set_bar(true, false);
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.lies_on_add = true;
    ReleaseSRWLockExclusive(&g_bar_lock);
    CHECK(post("t", NULL, "busy", "busy") == 0);
    CHECK(bar().shows == 4 && shows_text(L"busy") && bar().adds == 4);
}

static void test_dismissed_while_there_is_no_taskbar(void) {
    set_bar(false, false);
    CHECK(post("t", NULL, "one", "1") == 0 && post("t", NULL, "two", "2") == 0);
    settle();
    CHECK(dismiss("1") == 0);
    set_bar(true, false);
    CHECK(wait_for_shows(1, 3000u) && shows_text(L"two"));
}

static void check_text(const char *title, const char *subtitle, const char *body, const wchar_t *want_title, const wchar_t *want_text) {
    CHECK(post(title, subtitle, body, "text") == 0);
    taskbar_t b = bar();
    CHECK(wcscmp(b.title, want_title) == 0 && wcscmp(b.text, want_text) == 0);
    report(NIN_BALLOONSHOW);
}

static void test_text(void) {
    check_text("Title", NULL, "Body", L"Title", L"Body");
    check_text("Title", "", "Body", L"Title", L"Body");
    check_text("Title", "Sub", "", L"Title", L"Sub");
    check_text("", NULL, "Body", L"", L"Body");
    check_text("Only a title", NULL, "", L"", L"Only a title");
    check_text("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85", NULL, "\xe2\x9c\x93", L"\u0633\u0644\u0627\u0645", L"\u2713");

    // 63 UTF-16 units fit in a title and 255 in a text. Longer ones end with an ellipsis.
    char in[2048];
    wchar_t want_title[64];
    wchar_t want_text[256];
    for (size_t len = 62u; len <= 66u; len++) {
        memset(in, 'x', len);
        in[len] = '\0';
        size_t shown = len < 63u ? len : 63u;
        for (size_t i = 0u; i < shown; i++) want_title[i] = L'x';
        want_title[shown] = L'\0';
        if (len > 63u) want_title[62] = L'\u2026';
        check_text(in, NULL, "b", want_title, L"b");
    }
    for (size_t len = 254u; len <= 258u; len++) {
        memset(in, 'y', len);
        in[len] = '\0';
        size_t shown = len < 255u ? len : 255u;
        for (size_t i = 0u; i < shown; i++) want_text[i] = L'y';
        want_text[shown] = L'\0';
        if (len > 255u) want_text[254] = L'\u2026';
        check_text("t", NULL, in, L"t", want_text);
    }

    // Emoji take two units each. The cut never leaves half of one.
    for (size_t lead = 0u; lead < 2u; lead++) {
        size_t at = 0u;
        for (size_t i = 0u; i < lead; i++) in[at++] = 'a';
        for (size_t i = 0u; i < 40u; i++) {
            memcpy(in + at, "\xf0\x9f\x98\x80", 4u);
            at += 4u;
        }
        in[at] = '\0';
        CHECK(post(in, NULL, "b", "text") == 0);
        taskbar_t b = bar();
        size_t n = wcslen(b.title);
        CHECK(n == (lead == 0u ? 63u : 62u));
        CHECK(b.title[n - 1u] == L'\u2026' && IS_LOW_SURROGATE(b.title[n - 2u]));
        for (size_t i = lead; i + 1u < n - 1u; i += 2u) {
            CHECK(IS_HIGH_SURROGATE(b.title[i]) && IS_LOW_SURROGATE(b.title[i + 1u]));
        }
        report(NIN_BALLOONSHOW);
    }

    // Nothing at all: accepted, and skipped.
    report(NIN_BALLOONTIMEOUT);
    int shows = bar().shows;
    CHECK(post("", NULL, "", NULL) == 0 && post("", "", "", "blank") == 0);
    CHECK(bar().shows == shows && g_current == NULL && g_queue_len == 0u);
    CHECK(post("t", NULL, "after", "after") == 0);
    CHECK(shows_text(L"after"));
}

static void test_click_survives_a_full_result_table(void) {
    CHECK(post("t", NULL, "one", "1") == 0);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONUSERCLICK);
    uint64_t held[DESKTOP_SLOT_CAP];
    uint64_t len = 0u;
    for (size_t i = 0u; i < DESKTOP_SLOT_CAP; i++) {
        uint8_t *one = (uint8_t *)test_malloc(1u);
        CHECK(one != NULL);
        one[0] = 1u;
        CHECK(blood_ui_desktop_win_store(one, 1u, 1u, &held[i], &len));
    }
    uint64_t token = 7u;
    CHECK(blood_ui_desktop_poll_notification_click(&token, &len) == BLOOD_DESKTOP_ERR_FAILED && token == 0u && len == 0u);
    for (size_t i = 0u; i < DESKTOP_SLOT_CAP; i++) blood_ui_desktop_result_free(held[i]);
    g_fail_malloc_at = 0;
    CHECK(blood_ui_desktop_poll_notification_click(&token, &len) == BLOOD_DESKTOP_ERR_FAILED && token == 0u);
    CHECK(clicked("1") && click()[0] == '\0');
}

static void test_out_of_memory(void) {
    LONG before = g_live_blocks;
    int refused = 0;
    for (LONG at = 0; at < 8; at++) {
        g_fail_malloc_at = at;
        int32_t rc = post("title", "subtitle", "body", "oom");
        bool failed = g_fail_malloc_at < 0;
        g_fail_malloc_at = -1;
        if (failed) {
            CHECK(rc == BLOOD_DESKTOP_ERR_FAILED);
            CHECK(g_live_blocks == before);
            refused++;
        } else {
            CHECK(rc == BLOOD_DESKTOP_OK);
            break;
        }
    }
    CHECK(refused == 5); // The identifier, three texts and the note itself.
}

static LRESULT CALLBACK plain_window_proc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(window, msg, wparam, lparam);
}

static void test_click_brings_the_program_forward(void) {
    CHECK(post("t", NULL, "one", "1") == 0);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONUSERCLICK);
    CHECK(clicked("1") && g_activations == 0); // No window to bring forward.
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = plain_window_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"NotifyTestWindow";
    CHECK(RegisterClassExW(&wc) != 0);
    HWND window = CreateWindowExW(
        0u, wc.lpszClassName, L"test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 10, 10, 200, 100, NULL, NULL, wc.hInstance, NULL
    );
    // In front of it: a floating tool window, and a dialog that belongs to it.
    HWND dialog = CreateWindowExW(
        0u, wc.lpszClassName, L"dialog", WS_POPUP | WS_VISIBLE, 20, 20, 50, 50, window, NULL, wc.hInstance, NULL
    );
    HWND tool = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST, wc.lpszClassName, L"tool", WS_POPUP | WS_VISIBLE, 30, 30, 50, 50, NULL, NULL,
        wc.hInstance, NULL
    );
    CHECK(window != NULL && dialog != NULL && tool != NULL);
    HWND found = NULL;
    (void)EnumWindows(note_find_window, (LPARAM)&found);
    CHECK(found == window);
    CHECK(post("t", NULL, "two", "2") == 0);
    report(NIN_BALLOONSHOW);
    report(NIN_BALLOONTIMEOUT);
    CHECK(g_activations == 0);
    report(NIN_SELECT);
    CHECK(g_activations == 1); // A click on the icon itself, which no note reports.
    CHECK(click()[0] == '\0');
    report(NIN_BALLOONUSERCLICK);
    CHECK(g_activations == 2 && clicked("2"));
    CHECK(DestroyWindow(tool) && DestroyWindow(window));
}

static void test_closing_the_hidden_window_changes_nothing(void) {
    CHECK(SendMessageW(g_note_window, WM_CLOSE, 0u, 0) == 0 && IsWindow(g_note_window));
    CHECK(post("t", NULL, "still here", "1") == 0);
    CHECK(shows_text(L"still here"));
}

static void test_shell_calls_back_at_once(void) {
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.auto_click = true;
    ReleaseSRWLockExclusive(&g_bar_lock);
    char id[16];
    for (int i = 0; i < 40; i++) {
        snprintf(id, sizeof(id), "c%d", i);
        CHECK(post("t", NULL, id, id) == 0);
    }
    CHECK(wait_for_shows(40, 10000u));
    settle();
    for (int i = 0; i < 40; i++) {
        snprintf(id, sizeof(id), "c%d", i);
        CHECK(clicked(id));
    }
    CHECK(click()[0] == '\0');
}

static void test_slow_taskbar_does_not_hold_up_the_program(void) {
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.delay_ms = 1500u;
    ReleaseSRWLockExclusive(&g_bar_lock);
    CHECK(post("t", NULL, "one", "1") == 0);
    for (int i = 0; i < 1000 && g_in_call == 0; i++) Sleep(1u);
    ULONGLONG start = GetTickCount64();
    CHECK(post("t", NULL, "two", "2") == 0 && dismiss("2") == 0 && click()[0] == '\0');
    CHECK(g_in_call != 0 && GetTickCount64() - start < 1000u); // The call is still running.
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.delay_ms = 0u;
    ReleaseSRWLockExclusive(&g_bar_lock);
    settle();
}

static volatile LONG g_polled = 0;

static DWORD WINAPI busy_thread(void *param) {
    int lane = (int)(INT_PTR)param;
    char id[32];
    for (int i = 0; i < 400; i++) {
        snprintf(id, sizeof(id), "t%d-%d", lane, i % 7);
        if (blood_ui_desktop_notify(
                bytes("t"), 1u, bytes(id), strlen(id), 0u, NULL, 0u, 1u, bytes(id), strlen(id)
            ) != BLOOD_DESKTOP_OK) return 1u;
        if (i % 5 == 0 && dismiss(id) != BLOOD_DESKTOP_OK) return 2u;
        uint64_t token = 0u;
        uint64_t len = 0u;
        if (blood_ui_desktop_poll_notification_click(&token, &len) != BLOOD_DESKTOP_OK) return 3u;
        if (len > 0u) {
            uint8_t out[64];
            if (len >= sizeof(out) || blood_ui_desktop_result_copy(token, out, len) != len || out[0] != (uint8_t)'t') return 4u;
            blood_ui_desktop_result_free(token);
            (void)InterlockedIncrement(&g_polled);
        }
    }
    return 0u;
}

static void test_many_threads(void) {
    AcquireSRWLockExclusive(&g_bar_lock);
    g_bar.auto_click = true;
    ReleaseSRWLockExclusive(&g_bar_lock);
    HANDLE threads[6];
    for (int i = 0; i < 6; i++) {
        threads[i] = CreateThread(NULL, 0u, busy_thread, (void *)(INT_PTR)i, 0u, NULL);
        CHECK(threads[i] != NULL);
    }
    CHECK(WaitForMultipleObjects(6u, threads, TRUE, 60000u) == WAIT_OBJECT_0);
    for (int i = 0; i < 6; i++) {
        DWORD code = 99u;
        CHECK(GetExitCodeThread(threads[i], &code) && code == 0u);
        CloseHandle(threads[i]);
    }
    settle();
    LONG seen = g_polled;
    while (click()[0] != '\0') seen++;
    CHECK(seen > 0 && seen <= bar().shows); // Each note shown was clicked once.
}

// ---- Leaving the program ----

static void WINAPIV child_last_exit_step(void) {
    // Registered before the worker started, so it runs after the worker's own exit step.
    _exit(g_bar.deletes == 1 && !g_bar.has_icon ? 42 : 43);
}

static int child_exit(void) {
    if (atexit(child_last_exit_step) != 0) return 1;
    set_bar(true, false);
    if (post("t", NULL, "one", "1") != BLOOD_DESKTOP_OK) return 1;
    settle();
    return (g_bar.has_icon && g_bar.shows == 1) ? 0 : 1; // `child_last_exit_step` decides.
}

static void test_icon_leaves_with_the_program(const char *self) {
    char command[1200];
    snprintf(command, sizeof(command), "\"%s\" --child-exit", self);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    CHECK(CreateProcessA(self, command, NULL, NULL, FALSE, 0u, NULL, NULL, &si, &pi));
    CHECK(WaitForSingleObject(pi.hProcess, 30000u) == WAIT_OBJECT_0);
    DWORD code = 0u;
    CHECK(GetExitCodeProcess(pi.hProcess, &code) && code == 42u);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
}

// ---- Real notifications ----

static ULONGLONG g_live_start = 0u;

static LRESULT CALLBACK live_window_proc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == NOTE_MSG_ICON && LOWORD(lparam) >= WM_USER) {
        const char *name = "other";
        switch (LOWORD(lparam)) {
        case NIN_BALLOONSHOW: name = "shown"; break;
        case NIN_BALLOONHIDE: name = "hidden"; break;
        case NIN_BALLOONTIMEOUT: name = "timed out"; break;
        case NIN_BALLOONUSERCLICK: name = "clicked"; break;
        case NIN_SELECT: name = "icon clicked"; break;
        default: break;
        }
        printf("%6llu ms  %s (%u)\n", GetTickCount64() - g_live_start, name, LOWORD(lparam));
        fflush(stdout);
    }
    return CallWindowProcW(g_note_proc, window, msg, wparam, lparam);
}

static int live(void) {
    g_live = true;
    g_grace_ms = 5000u; // As in a real program.
    g_live_start = GetTickCount64();
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    ULONG seconds = 0u;
    BOOL known = SystemParametersInfoW(0x2016u, 0u, &seconds, 0u);
    printf("taskbar: %s, notifications stay: %lu s%s\n", taskbar != NULL ? "yes" : "no", seconds, known ? "" : " (not reported)");
    CHECK(note_ensure_worker());
    g_note_proc = (WNDPROC)SetWindowLongPtrW(g_note_window, GWLP_WNDPROC, (LONG_PTR)live_window_proc);
    CHECK(post("Blood test 1", NULL, "First notification", "1") == 0);
    CHECK(post("Blood test 2", "Subtitle", "Second notification", "2") == 0);
    Sleep(25000u);
    printf("icon added: %s, left in the queue: %zu, shell reports 'shown': %s\n", g_icon_added ? "yes" : "no",
        g_queue_len, g_reports_show ? "yes" : "no");
    for (const char *id = click(); id[0] != '\0'; id = click()) printf("click on %s\n", id);
    return 0;
}

int main(int argc, char **argv) {
    char self[1024];
    ULONGLONG start = GetTickCount64();
    DWORD len = GetModuleFileNameA(NULL, self, sizeof(self));
    CHECK(len > 0u && len < sizeof(self));
    if (argc > 1 && strcmp(argv[1], "--live") == 0) return live();
    if (argc > 1 && strcmp(argv[1], "--child-exit") == 0) return child_exit();

    test_before_first_note();
    test_rejects_bad_input();
    set_bar(true, false);
    test_first_note();

    void (*const tests[])(void) = {
        test_one_at_a_time,
        test_clicks_name_the_right_note,
        test_generated_identifiers,
        test_moves_on_without_reports,
        test_dismiss,
        test_same_identifier_replaces,
        test_full_lists_drop_the_oldest,
        test_taskbar_comes_and_goes,
        test_dismissed_while_there_is_no_taskbar,
        test_text,
        test_click_survives_a_full_result_table,
        test_out_of_memory,
        test_click_brings_the_program_forward,
        test_closing_the_hidden_window_changes_nothing,
        test_shell_calls_back_at_once,
        test_slow_taskbar_does_not_hold_up_the_program,
        test_many_threads,
    };
    for (size_t i = 0u; i < sizeof(tests) / sizeof(tests[0]); i++) {
        reset();
        tests[i]();
    }
    reset();
    test_icon_leaves_with_the_program(self);
    printf("notify_win_tests=ok (%d checks, %llu ms)\n", g_checks, GetTickCount64() - start);
    return 0;
}
