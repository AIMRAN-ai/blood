// Native tests for `win/cred_win.c`. Includes the implementation so `CredWriteW`, `CredDeleteW`
// and `CredReadW` can be counted and failed on demand; every other call reaches the real
// Credential Manager. Keys carry this process's ID, and the run removes everything it stored.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincred.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail_write_at = -1; // Fail the n-th write from now (0 = the next one).
static bool g_dead = false;      // Fail every call, as if the process had died.
static size_t g_max_blob = 0u;

static BOOL test_dead(void) {
    SetLastError(ERROR_GEN_FAILURE);
    return FALSE;
}

static BOOL test_CredWriteW(PCREDENTIALW cred, DWORD flags) {
    if (g_dead) return test_dead();
    if (cred->CredentialBlobSize > g_max_blob) g_max_blob = cred->CredentialBlobSize;
    if (g_fail_write_at == 0) {
        g_fail_write_at = -1;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    if (g_fail_write_at > 0) g_fail_write_at--;
    return CredWriteW(cred, flags);
}

static BOOL test_CredDeleteW(LPCWSTR target, DWORD type, DWORD flags) {
    return g_dead ? test_dead() : CredDeleteW(target, type, flags);
}

static BOOL test_CredReadW(LPCWSTR target, DWORD type, DWORD flags, PCREDENTIALW *out) {
    return g_dead ? test_dead() : CredReadW(target, type, flags, out);
}

#define CredWriteW test_CredWriteW
#define CredDeleteW test_CredDeleteW
#define CredReadW test_CredReadW
#include "cred_win.c"
#undef CredWriteW
#undef CredDeleteW
#undef CredReadW

static int g_checks = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        g_checks++;                                                                \
        if (!(cond)) {                                                             \
            printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);        \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

static char g_service[64];
static uint8_t g_buf[BLOOD_UI_CRED_MAX_SECRET_BYTES];
static uint8_t g_secret[BLOOD_UI_CRED_MAX_SECRET_BYTES];

static const uint8_t *bytes(const char *s) { return (const uint8_t *)s; }

static void fill(uint8_t *out, size_t len, uint8_t seed) {
    for (size_t i = 0u; i < len; i++) out[i] = (uint8_t)(seed + i * 7u + (i >> 8u));
}

static int32_t set_as(const char *svc, const char *acct, const uint8_t *secret, size_t len) {
    return blood_ui_desktop_cred_set(bytes(svc), strlen(svc), bytes(acct), strlen(acct), secret, len);
}

static int32_t set_pattern(const char *acct, size_t len, uint8_t seed) {
    fill(g_secret, len, seed);
    return set_as(g_service, acct, g_secret, len);
}

static int32_t del_as(const char *svc, const char *acct) {
    return blood_ui_desktop_cred_delete(bytes(svc), strlen(svc), bytes(acct), strlen(acct));
}

static int32_t get_as(const char *svc, const char *acct, uint64_t *len) {
    memset(g_buf, 0xeeu, sizeof(g_buf));
    return blood_ui_desktop_cred_get(bytes(svc), strlen(svc), bytes(acct), strlen(acct), g_buf, sizeof(g_buf), len);
}

static bool holds_pattern(const char *acct, size_t len, uint8_t seed) {
    static uint8_t want[BLOOD_UI_CRED_MAX_SECRET_BYTES];
    fill(want, len, seed);
    uint64_t got = 0u;
    return get_as(g_service, acct, &got) == BLOOD_UI_CRED_OK && got == len && memcmp(g_buf, want, len) == 0;
}

// Credentials whose target starts with the one for `(svc, acct)`: the secret and its parts.
static DWORD stored_entries(const char *svc, const char *acct) {
    cred_key_t key;
    CHECK(cred_key_init(&key, bytes(svc), strlen(svc), bytes(acct), strlen(acct)));
    wchar_t filter[CRED_TARGET_CAP + 1u];
    memcpy(filter, key.target, key.target_len * sizeof(wchar_t));
    memcpy(filter + key.target_len, L"*", 2u * sizeof(wchar_t));
    DWORD count = 0u;
    PCREDENTIALW *found = NULL;
    if (!CredEnumerateW(filter, 0u, &count, &found)) {
        CHECK(GetLastError() == ERROR_NOT_FOUND);
        return 0u;
    }
    CredFree(found);
    return count;
}

// Counted without `cred_part_count`, so a mistake there shows.
static DWORD entries_for(size_t len) {
    return len <= CRED_PART_BYTES ? 1u : 2u + (DWORD)((len - 1u) / CRED_PART_BYTES);
}

static void test_rejects_bad_input(void) {
    uint8_t over_key[BLOOD_UI_CRED_MAX_KEY_BYTES + 1u];
    memset(over_key, 'a', sizeof(over_key));
    const uint8_t bad_utf8[2] = { 0xffu, 0xfeu };
    const uint8_t with_nul[3] = { 'a', 0u, 'b' };
    const uint8_t ok[1] = { 'k' };
    const struct { const uint8_t *ptr; uint64_t len; } bad[] = {
        { ok, 0u }, { NULL, 1u }, { bad_utf8, 2u }, { with_nul, 3u }, { over_key, sizeof(over_key) },
    };
    for (size_t i = 0u; i < ARRAYSIZE(bad); i++) {
        uint8_t out[4];
        uint64_t n = 99u;
        CHECK(blood_ui_desktop_cred_get(bad[i].ptr, bad[i].len, ok, 1u, out, 4u, &n) == BLOOD_UI_CRED_ERR_INVALID_KEY && n == 0u);
        n = 99u;
        CHECK(blood_ui_desktop_cred_get(ok, 1u, bad[i].ptr, bad[i].len, out, 4u, &n) == BLOOD_UI_CRED_ERR_INVALID_KEY && n == 0u);
        CHECK(blood_ui_desktop_cred_set(bad[i].ptr, bad[i].len, ok, 1u, ok, 1u) == BLOOD_UI_CRED_ERR_INVALID_KEY);
        CHECK(blood_ui_desktop_cred_set(ok, 1u, bad[i].ptr, bad[i].len, ok, 1u) == BLOOD_UI_CRED_ERR_INVALID_KEY);
        CHECK(blood_ui_desktop_cred_delete(bad[i].ptr, bad[i].len, ok, 1u) == BLOOD_UI_CRED_ERR_INVALID_KEY);
        CHECK(blood_ui_desktop_cred_delete(ok, 1u, bad[i].ptr, bad[i].len) == BLOOD_UI_CRED_ERR_INVALID_KEY);
    }
    CHECK(blood_ui_desktop_cred_get(ok, 1u, ok, 1u, NULL, 0u, NULL) == BLOOD_UI_CRED_ERR_FAILED);
    CHECK(set_as(g_service, "bad", NULL, 1u) == BLOOD_UI_CRED_ERR_INVALID_SECRET);
    CHECK(set_as(g_service, "bad", ok, 0u) == BLOOD_UI_CRED_ERR_INVALID_SECRET);
    CHECK(set_as(g_service, "bad", g_secret, (size_t)BLOOD_UI_CRED_MAX_SECRET_BYTES + 1u) == BLOOD_UI_CRED_ERR_INVALID_SECRET);
    CHECK(stored_entries(g_service, "bad") == 0u);
}

static void store_and_check(const char *acct, size_t len, uint8_t seed) {
    CHECK(set_pattern(acct, len, seed) == BLOOD_UI_CRED_OK);
    CHECK(holds_pattern(acct, len, seed));
    CHECK(stored_entries(g_service, acct) == entries_for(len));
}

static void test_round_trips_every_size_class(void) {
    const size_t sizes[] = { 1u, 36u, 2559u, 2560u, 2561u, 5120u, 5121u, BLOOD_UI_CRED_MAX_SECRET_BYTES };
    uint64_t n = 0u;
    CHECK(get_as(g_service, "sizes", &n) == BLOOD_UI_CRED_ERR_NOT_FOUND && n == 0u);
    CHECK(del_as(g_service, "sizes") == BLOOD_UI_CRED_ERR_NOT_FOUND);
    // Every size over itself and over every other, so each kind replaces each kind. Windows writes
    // each part to disk, so this stores as few secrets as that takes.
    uint8_t seed = 0u;
    for (size_t a = 0u; a < ARRAYSIZE(sizes); a++) {
        store_and_check("sizes", sizes[a], seed++);
        store_and_check("sizes", sizes[a], seed++);
        for (size_t b = a + 1u; b < ARRAYSIZE(sizes); b++) {
            store_and_check("sizes", sizes[b], seed++);
            store_and_check("sizes", sizes[a], seed++);
        }
    }
    CHECK(g_max_blob == CRED_PART_BYTES);
    CHECK(del_as(g_service, "sizes") == BLOOD_UI_CRED_OK);
    CHECK(stored_entries(g_service, "sizes") == 0u);
    CHECK(get_as(g_service, "sizes", &n) == BLOOD_UI_CRED_ERR_NOT_FOUND && n == 0u);
}

static void test_reports_the_length_a_short_buffer_needs(void) {
    const size_t sizes[] = { 100u, 6000u };
    for (size_t i = 0u; i < ARRAYSIZE(sizes); i++) {
        CHECK(set_pattern("short", sizes[i], 3u) == BLOOD_UI_CRED_OK);
        uint64_t n = 0u;
        const uint8_t *svc = bytes(g_service);
        CHECK(blood_ui_desktop_cred_get(svc, strlen(g_service), bytes("short"), 5u, NULL, 0u, &n) == BLOOD_UI_CRED_ERR_BUFFER_TOO_SMALL);
        CHECK(n == sizes[i]);
        memset(g_buf, 0xeeu, sizeof(g_buf));
        CHECK(blood_ui_desktop_cred_get(svc, strlen(g_service), bytes("short"), 5u, g_buf, sizes[i] - 1u, &n) == BLOOD_UI_CRED_ERR_BUFFER_TOO_SMALL);
        CHECK(n == sizes[i] && g_buf[0] == 0xeeu);
        CHECK(blood_ui_desktop_cred_get(svc, strlen(g_service), bytes("short"), 5u, g_buf, sizes[i], &n) == BLOOD_UI_CRED_OK);
        CHECK(n == sizes[i] && g_buf[sizes[i]] == 0xeeu);
    }
    CHECK(del_as(g_service, "short") == BLOOD_UI_CRED_OK);
}

static void test_keeps_similar_keys_apart(void) {
    char upper[80], slash[80];
    snprintf(upper, sizeof(upper), "%s-Mail", g_service);
    char lower[80];
    snprintf(lower, sizeof(lower), "%s-mail", g_service);
    snprintf(slash, sizeof(slash), "%s-mail/a", g_service);
    const struct { const char *svc; const char *acct; } keys[] = {
        { upper, "me" }, { lower, "me" }, { lower, "ME" }, { lower, "a/b" }, { slash, "b" },
        { lower, "me#0.00" }, { lower, "me*" }, { lower, "%4de" },
        { lower, "\xd8\xb9\xd8\xa8\xd8\xaf\xd8\xa7\xd9\x84\xd9\x84\xdb\x81" }, { lower, "\xf0\x9f\x94\x91" },
        { lower, "\xc3\xa9" }, { lower, "\xc3\x89" }, // U+00E9 and U+00C9 differ only in case.
    };
    for (size_t i = 0u; i < ARRAYSIZE(keys); i++) {
        uint8_t v[2] = { 'v', (uint8_t)i };
        CHECK(set_as(keys[i].svc, keys[i].acct, v, 2u) == BLOOD_UI_CRED_OK);
    }
    for (size_t i = 0u; i < ARRAYSIZE(keys); i++) {
        uint64_t n = 0u;
        CHECK(get_as(keys[i].svc, keys[i].acct, &n) == BLOOD_UI_CRED_OK && n == 2u && g_buf[1] == i);
    }
    // Deleting one key, or splitting its secret, leaves every other key alone.
    CHECK(set_as(lower, "me", g_secret, 9000u) == BLOOD_UI_CRED_OK);
    CHECK(del_as(lower, "me") == BLOOD_UI_CRED_OK);
    for (size_t i = 0u; i < ARRAYSIZE(keys); i++) {
        uint64_t n = 0u;
        int32_t want = i == 1u ? BLOOD_UI_CRED_ERR_NOT_FOUND : BLOOD_UI_CRED_OK;
        CHECK(get_as(keys[i].svc, keys[i].acct, &n) == want);
        if (i != 1u) CHECK(n == 2u && g_buf[1] == i && del_as(keys[i].svc, keys[i].acct) == BLOOD_UI_CRED_OK);
    }
}

// Wine keeps each credential in a registry key, whose name stops at 255 characters. Windows
// allows 32767, more than the longest target here.
static bool on_wine(void) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll != NULL && GetProcAddress(ntdll, "wine_get_version") != NULL;
}

static void test_stores_the_longest_keys(void) {
    char wide[BLOOD_UI_CRED_MAX_KEY_BYTES + 1u];
    memset(wide, 'Z', BLOOD_UI_CRED_MAX_KEY_BYTES);
    wide[BLOOD_UI_CRED_MAX_KEY_BYTES] = '\0';
    memcpy(wide, g_service, strlen(g_service));
    cred_key_t key;
    CHECK(cred_key_init(&key, bytes(wide), strlen(wide), bytes(wide), strlen(wide)));
    CHECK(wcslen(key.target) == key.target_len && key.target_len + 6u <= CRED_TARGET_CAP);
    if (on_wine()) {
        printf("skipped: longest keys (Wine limit)\n");
        return;
    }
    CHECK(set_as(wide, wide, g_secret, 5000u) == BLOOD_UI_CRED_OK);
    CHECK(stored_entries(wide, wide) == 3u);
    CHECK(del_as(wide, wide) == BLOOD_UI_CRED_OK && stored_entries(wide, wide) == 0u);
}

static void test_a_secret_may_look_like_a_manifest(void) {
    uint8_t secret[CRED_MANIFEST_BYTES];
    cred_manifest_encode((cred_split_t){ .slot = 1u, .len = 4000u }, secret);
    for (size_t len = CRED_MAGIC_BYTES; len <= sizeof(secret); len++) {
        CHECK(set_as(g_service, "magic", secret, len) == BLOOD_UI_CRED_OK);
        uint64_t n = 0u;
        CHECK(get_as(g_service, "magic", &n) == BLOOD_UI_CRED_OK && n == len && memcmp(g_buf, secret, len) == 0);
    }
    CHECK(del_as(g_service, "magic") == BLOOD_UI_CRED_OK && stored_entries(g_service, "magic") == 0u);
}

static void test_a_failed_write_keeps_the_old_secret(void) {
    const size_t old_sizes[] = { 0u, 40u, 6000u };
    const size_t new_sizes[] = { 50u, 9000u };
    for (size_t o = 0u; o < ARRAYSIZE(old_sizes); o++) {
        for (size_t w = 0u; w < ARRAYSIZE(new_sizes); w++) {
            // A split secret writes its parts and then the manifest.
            for (int at = 0; at < (int)entries_for(new_sizes[w]); at++) {
                (void)del_as(g_service, "fail");
                if (old_sizes[o] > 0u) CHECK(set_pattern("fail", old_sizes[o], 1u) == BLOOD_UI_CRED_OK);
                DWORD before = stored_entries(g_service, "fail");
                g_fail_write_at = at;
                CHECK(set_pattern("fail", new_sizes[w], 2u) == BLOOD_UI_CRED_ERR_FAILED);
                CHECK(g_fail_write_at == -1);
                CHECK(stored_entries(g_service, "fail") == before);
                uint64_t n = 0u;
                if (old_sizes[o] > 0u) CHECK(holds_pattern("fail", old_sizes[o], 1u));
                else CHECK(get_as(g_service, "fail", &n) == BLOOD_UI_CRED_ERR_NOT_FOUND);
            }
        }
    }
    CHECK(del_as(g_service, "fail") != BLOOD_UI_CRED_ERR_FAILED);
}

// Runs the split write up to its `at`-th `CredWriteW`, then stops as a killed process would.
static void die_during_split_write(size_t len, int at) {
    cred_key_t key;
    CHECK(cred_key_init(&key, bytes(g_service), strlen(g_service), bytes("die"), 3u));
    cred_split_t split = { .len = (uint32_t)len };
    CHECK(cred_free_slot(&key, &split.slot) == BLOOD_UI_CRED_OK);
    fill(g_secret, len, 9u);
    for (int i = 0; i < at; i++) {
        wchar_t target[CRED_TARGET_CAP];
        cred_part_target(&key, split.slot, (uint32_t)i, target);
        size_t off = (size_t)i * CRED_PART_BYTES;
        size_t left = len - off;
        CHECK(cred_write(&key, target, g_secret + off, left < CRED_PART_BYTES ? left : CRED_PART_BYTES) == BLOOD_UI_CRED_OK);
    }
}

static void test_a_killed_write_is_cleaned_up_later(void) {
    const size_t old_sizes[] = { 40u, 6000u };
    const size_t next_sizes[] = { 30u, 3000u, 12000u };
    for (size_t o = 0u; o < ARRAYSIZE(old_sizes); o++) {
        for (size_t x = 0u; x < ARRAYSIZE(next_sizes); x++) {
            CHECK(set_pattern("die", old_sizes[o], 1u) == BLOOD_UI_CRED_OK);
            die_during_split_write(20000u, 7);
            CHECK(holds_pattern("die", old_sizes[o], 1u));
            CHECK(stored_entries(g_service, "die") == entries_for(old_sizes[o]) + 7u);
            CHECK(set_pattern("die", next_sizes[x], 4u) == BLOOD_UI_CRED_OK);
            CHECK(holds_pattern("die", next_sizes[x], 4u));
            CHECK(stored_entries(g_service, "die") == entries_for(next_sizes[x]));
        }
    }
    die_during_split_write(20000u, 7);
    CHECK(del_as(g_service, "die") == BLOOD_UI_CRED_OK && stored_entries(g_service, "die") == 0u);
    // Parts with no secret at all still go, and the caller still hears NotFound.
    die_during_split_write(20000u, 7);
    CHECK(del_as(g_service, "die") == BLOOD_UI_CRED_ERR_NOT_FOUND && stored_entries(g_service, "die") == 0u);
}

static void test_damage_and_outages_are_failures(void) {
    CHECK(set_pattern("broken", 6000u, 1u) == BLOOD_UI_CRED_OK);
    g_dead = true;
    uint64_t n = 77u;
    CHECK(get_as(g_service, "broken", &n) == BLOOD_UI_CRED_ERR_FAILED && n == 0u);
    CHECK(set_as(g_service, "broken", g_secret, 10u) == BLOOD_UI_CRED_ERR_FAILED);
    CHECK(set_as(g_service, "broken", g_secret, 9000u) == BLOOD_UI_CRED_ERR_FAILED);
    CHECK(del_as(g_service, "broken") == BLOOD_UI_CRED_ERR_FAILED);
    g_dead = false;
    CHECK(holds_pattern("broken", 6000u, 1u));

    // Someone removed or cut one part by hand: fail, return no partial secret, and accept a new one.
    cred_key_t key;
    CHECK(cred_key_init(&key, bytes(g_service), strlen(g_service), bytes("broken"), 6u));
    for (int cut = 0; cut <= 1; cut++) {
        for (uint32_t slot = 0u; slot <= 1u; slot++) {
            wchar_t target[CRED_TARGET_CAP];
            cred_part_target(&key, slot, 1u, target);
            (void)CredDeleteW(target, CRED_TYPE_GENERIC, 0u);
            if (cut) CHECK(cred_write(&key, target, g_secret, 10u) == BLOOD_UI_CRED_OK);
        }
        CHECK(get_as(g_service, "broken", &n) == BLOOD_UI_CRED_ERR_FAILED && n == 0u && g_buf[0] == 0u);
        CHECK(set_pattern("broken", 6000u, 8u) == BLOOD_UI_CRED_OK && holds_pattern("broken", 6000u, 8u));
    }
    CHECK(del_as(g_service, "broken") == BLOOD_UI_CRED_OK && stored_entries(g_service, "broken") == 0u);

    CHECK(cred_status(ERROR_NOT_FOUND) == BLOOD_UI_CRED_ERR_NOT_FOUND);
    CHECK(cred_status(ERROR_ACCESS_DENIED) == BLOOD_UI_CRED_ERR_ACCESS_DENIED);
    CHECK(cred_status(ERROR_NO_SUCH_LOGON_SESSION) == BLOOD_UI_CRED_ERR_ACCESS_DENIED);
    CHECK(cred_status(ERROR_INVALID_PARAMETER) == BLOOD_UI_CRED_ERR_FAILED);
}

// Child process: rewrites one split secret with whole-secret patterns that name their own length.
static int run_writer(const char *service, int seed) {
    snprintf(g_service, sizeof(g_service), "%s", service);
    for (int i = 0; i < 12; i++) {
        size_t len = 3000u + (size_t)((seed * 37 + i * 911) % 9000);
        if (set_pattern("race", len, (uint8_t)(len % 251u)) != BLOOD_UI_CRED_OK) return 2;
    }
    return 0;
}

static void test_processes_never_mix_secrets(void) {
    char exe[MAX_PATH];
    CHECK(GetModuleFileNameA(NULL, exe, MAX_PATH) > 0u);
    CHECK(set_pattern("race", 3000u, (uint8_t)(3000u % 251u)) == BLOOD_UI_CRED_OK);
    HANDLE child[3];
    for (int i = 0; i < 3; i++) {
        char cmd[MAX_PATH + 128];
        snprintf(cmd, sizeof(cmd), "\"%s\" writer %s %d", exe, g_service, i + 1);
        STARTUPINFOA si = { .cb = sizeof(si) };
        PROCESS_INFORMATION pi = { 0 };
        CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0u, NULL, NULL, &si, &pi));
        CloseHandle(pi.hThread);
        child[i] = pi.hProcess;
    }
    int reads = 0;
    while (WaitForMultipleObjects(3u, child, TRUE, 0u) == WAIT_TIMEOUT) {
        uint64_t n = 0u;
        CHECK(get_as(g_service, "race", &n) == BLOOD_UI_CRED_OK);
        fill(g_secret, (size_t)n, (uint8_t)(n % 251u));
        CHECK(memcmp(g_buf, g_secret, (size_t)n) == 0);
        reads++;
    }
    for (int i = 0; i < 3; i++) {
        DWORD code = 99u;
        CHECK(GetExitCodeProcess(child[i], &code) && code == 0u);
        CloseHandle(child[i]);
    }
    CHECK(reads > 0);
    CHECK(del_as(g_service, "race") == BLOOD_UI_CRED_OK && stored_entries(g_service, "race") == 0u);
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "writer") == 0) return run_writer(argv[2], atoi(argv[3]));
    ULONGLONG start = GetTickCount64();
    snprintf(g_service, sizeof(g_service), "blood-test-%lu-%llu", GetCurrentProcessId(), start);

    test_rejects_bad_input();
    test_round_trips_every_size_class();
    test_reports_the_length_a_short_buffer_needs();
    test_keeps_similar_keys_apart();
    test_stores_the_longest_keys();
    test_a_secret_may_look_like_a_manifest();
    test_a_failed_write_keeps_the_old_secret();
    test_a_killed_write_is_cleaned_up_later();
    test_damage_and_outages_are_failures();
    test_processes_never_mix_secrets();

    DWORD left = 0u;
    PCREDENTIALW *found = NULL;
    wchar_t filter[80];
    CHECK(swprintf(filter, ARRAYSIZE(filter), L"blood:%hs*", g_service) > 0);
    if (CredEnumerateW(filter, 0u, &left, &found)) CredFree(found);
    CHECK(left == 0u);
    printf("cred_win_tests=ok (%d checks, %llu ms)\n", g_checks, GetTickCount64() - start);
    return 0;
}
