// Windows Credential Manager backend for `pkg/ui/desktop` (pure C23 Win32, `advapi32` only).
//
// Naming. Each `(service_name, account)` pair is one generic credential named
// `blood:<service_name>/<account>`. Windows compares target names without case, so every byte
// outside `[a-z0-9._~@-]` is percent-escaped (`Mail` becomes `%4dail`). Two different pairs
// therefore never share a target, and `/` and `#` stay free as separators.
//
// Size. Windows caps one credential at 2560 bytes, below the 64 KiB `cred_abi.h` promises. A
// secret that fits is stored as is. A longer one is cut into parts named `<target>#<slot>.<nn>`,
// and the target itself holds a manifest naming the slot and the total length. A write puts its
// parts in the slot the current manifest does not use, then replaces the target: that one
// `CredWriteW` is the commit, so a failed or interrupted write leaves the old secret readable.
// Every write and delete then sweeps parts the target no longer names.
//
// Access. Like Keychain items without an access list, entries are private to the Windows user,
// not to the program: anything running as the same user can read them.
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
#include <sddl.h>
#include <wincred.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
// Omit <wchar.h> (pulls in Clang <intrin.h> __asm__ on MSVC x86); UCRT <string.h> has wcscmp.

#include "../cred_abi.h"

// `CRED_MAX_CREDENTIAL_BLOB_SIZE` in the Windows SDK (MinGW headers still say 512).
#define CRED_PART_BYTES 2560u
#ifdef _MSC_VER
static_assert(CRED_PART_BYTES <= CRED_MAX_CREDENTIAL_BLOB_SIZE, "one credential holds one part");
#endif
#define CRED_MAX_PARTS ((BLOOD_UI_CRED_MAX_SECRET_BYTES + CRED_PART_BYTES - 1u) / CRED_PART_BYTES)
static_assert(CRED_MAX_PARTS <= 99u, "part numbers have two digits");

#define CRED_LOCK_WAIT_MS 10000u
#define CRED_PREFIX L"blood:"
#define CRED_PREFIX_LEN 6u
// Longest target (every key byte escaped) plus `#s.nn` and a NUL.
#define CRED_TARGET_CAP (CRED_PREFIX_LEN + 3u * BLOOD_UI_CRED_MAX_KEY_BYTES + 1u + \
                         3u * BLOOD_UI_CRED_MAX_KEY_BYTES + 5u + 1u)

// ---- Keys ----

typedef struct {
    wchar_t target[CRED_TARGET_CAP];
    size_t target_len;
    wchar_t user[BLOOD_UI_CRED_MAX_KEY_BYTES + 1u];
} cred_key_t;

static bool cred_key_part_to_wide(const uint8_t *ptr, uint64_t len, wchar_t *out, size_t out_cap) {
    if (ptr == NULL || len == 0u || len > (uint64_t)BLOOD_UI_CRED_MAX_KEY_BYTES) return false;
    if (memchr(ptr, 0, (size_t)len) != NULL) return false;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)ptr, (int)len, out, (int)out_cap - 1);
    if (n <= 0) return false;
    out[n] = L'\0';
    return true;
}

static size_t cred_append_escaped(wchar_t *dst, size_t at, const uint8_t *src, size_t len) {
    static const wchar_t hex[] = L"0123456789abcdef";
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = src[i];
        bool plain = (b >= (uint8_t)'a' && b <= (uint8_t)'z') || (b >= (uint8_t)'0' && b <= (uint8_t)'9') ||
                     b == (uint8_t)'-' || b == (uint8_t)'.' || b == (uint8_t)'_' || b == (uint8_t)'~' ||
                     b == (uint8_t)'@';
        if (plain) {
            dst[at++] = (wchar_t)b;
        } else {
            dst[at++] = L'%';
            dst[at++] = hex[b >> 4u];
            dst[at++] = hex[b & 15u];
        }
    }
    return at;
}

static bool cred_key_init(
    cred_key_t *key,
    const uint8_t *svc, uint64_t svc_len,
    const uint8_t *acct, uint64_t acct_len
) {
    wchar_t scratch[BLOOD_UI_CRED_MAX_KEY_BYTES + 1u];
    if (!cred_key_part_to_wide(svc, svc_len, scratch, ARRAYSIZE(scratch))) return false;
    if (!cred_key_part_to_wide(acct, acct_len, key->user, ARRAYSIZE(key->user))) return false;
    memcpy(key->target, CRED_PREFIX, CRED_PREFIX_LEN * sizeof(wchar_t));
    size_t at = cred_append_escaped(key->target, CRED_PREFIX_LEN, svc, (size_t)svc_len);
    key->target[at++] = L'/';
    at = cred_append_escaped(key->target, at, acct, (size_t)acct_len);
    key->target[at] = L'\0';
    key->target_len = at;
    return true;
}

// ---- Split secrets ----

#define CRED_MAGIC_BYTES 16u
#define CRED_MANIFEST_BYTES (CRED_MAGIC_BYTES + 8u)

// Marks a manifest. A secret that happens to start with these bytes is always stored in parts, so
// reading never mistakes it for one.
static const uint8_t cred_magic[CRED_MAGIC_BYTES] = {
    0xb1u, 0x00u, 0xdcu, 0x2eu, 0x5du, 0x9au, 0x4fu, 0x17u, 0x8eu, 0x63u, 0x0bu, 0xf4u, 0xa2u, 0x71u, 0xc8u, 0x3du,
};

typedef struct {
    uint32_t slot; // 0 or 1
    uint32_t len;  // whole secret, in bytes
} cred_split_t;

typedef enum { CRED_KIND_PLAIN, CRED_KIND_SPLIT, CRED_KIND_BROKEN } cred_kind_t;

static bool cred_has_magic(const uint8_t *ptr, size_t len) {
    return len >= CRED_MAGIC_BYTES && memcmp(ptr, cred_magic, CRED_MAGIC_BYTES) == 0;
}

static void cred_manifest_encode(cred_split_t split, uint8_t out[CRED_MANIFEST_BYTES]) {
    memcpy(out, cred_magic, CRED_MAGIC_BYTES);
    memcpy(out + CRED_MAGIC_BYTES, &split.slot, 4u);
    memcpy(out + CRED_MAGIC_BYTES + 4u, &split.len, 4u);
}

static cred_kind_t cred_classify(const CREDENTIALW *cred, cred_split_t *out) {
    const uint8_t *blob = cred->CredentialBlob;
    size_t len = cred->CredentialBlobSize;
    if (blob == NULL || len == 0u) return CRED_KIND_BROKEN;
    if (!cred_has_magic(blob, len)) return CRED_KIND_PLAIN;
    if (len != CRED_MANIFEST_BYTES) return CRED_KIND_BROKEN;
    memcpy(&out->slot, blob + CRED_MAGIC_BYTES, 4u);
    memcpy(&out->len, blob + CRED_MAGIC_BYTES + 4u, 4u);
    bool ok = out->slot <= 1u && out->len > 0u && out->len <= BLOOD_UI_CRED_MAX_SECRET_BYTES;
    return ok ? CRED_KIND_SPLIT : CRED_KIND_BROKEN;
}

static uint32_t cred_part_count(uint32_t len) {
    return (len + CRED_PART_BYTES - 1u) / CRED_PART_BYTES;
}

static void cred_part_target(const cred_key_t *key, uint32_t slot, uint32_t part, wchar_t out[CRED_TARGET_CAP]) {
    memcpy(out, key->target, key->target_len * sizeof(wchar_t));
    wchar_t *tail = out + key->target_len;
    tail[0] = L'#';
    tail[1] = (wchar_t)(L'0' + slot);
    tail[2] = L'.';
    tail[3] = (wchar_t)(L'0' + part / 10u);
    tail[4] = (wchar_t)(L'0' + part % 10u);
    tail[5] = L'\0';
}

// Whether `name` (a target starting with `key`'s) is one of the parts `split` still reads.
static bool cred_part_in_use(const cred_key_t *key, const wchar_t *name, cred_split_t split) {
    for (uint32_t i = 0u; i < cred_part_count(split.len); i++) {
        wchar_t part[CRED_TARGET_CAP];
        cred_part_target(key, split.slot, i, part);
        if (wcscmp(part, name) == 0) return true;
    }
    return false;
}

// ---- Credential Manager calls ----

static int32_t cred_status(DWORD err) {
    switch (err) {
        case ERROR_NOT_FOUND:
            return BLOOD_UI_CRED_ERR_NOT_FOUND;
        case ERROR_ACCESS_DENIED:
        case ERROR_NO_SUCH_LOGON_SESSION: // This logon has no credential set (a network logon, for example).
            return BLOOD_UI_CRED_ERR_ACCESS_DENIED;
        default:
            return BLOOD_UI_CRED_ERR_FAILED;
    }
}

static void cred_wipe(const CREDENTIALW *cred) {
    if (cred->CredentialBlob != NULL) SecureZeroMemory(cred->CredentialBlob, cred->CredentialBlobSize);
}

static int32_t cred_write(const cred_key_t *key, const wchar_t *target, const uint8_t *data, size_t len) {
    CREDENTIALW cred = {
        .Type = CRED_TYPE_GENERIC,
        .TargetName = (LPWSTR)(uintptr_t)target,
        .CredentialBlobSize = (DWORD)len,
        .CredentialBlob = (LPBYTE)(uintptr_t)data,
        .Persist = CRED_PERSIST_LOCAL_MACHINE, // This PC only; never roams with the profile.
        .UserName = (LPWSTR)(uintptr_t)key->user,
    };
    return CredWriteW(&cred, 0u) ? BLOOD_UI_CRED_OK : cred_status(GetLastError());
}

static int32_t cred_remove(const wchar_t *target) {
    return CredDeleteW(target, CRED_TYPE_GENERIC, 0u) ? BLOOD_UI_CRED_OK : cred_status(GetLastError());
}

// Deletes every part stored for `key` except those `keep` names.
static int32_t cred_sweep(const cred_key_t *key, const cred_split_t *keep) {
    wchar_t filter[CRED_TARGET_CAP];
    memcpy(filter, key->target, key->target_len * sizeof(wchar_t));
    memcpy(filter + key->target_len, L"#*", 3u * sizeof(wchar_t));

    DWORD count = 0u;
    PCREDENTIALW *found = NULL;
    if (!CredEnumerateW(filter, 0u, &count, &found)) {
        DWORD err = GetLastError();
        return err == ERROR_NOT_FOUND ? BLOOD_UI_CRED_OK : cred_status(err);
    }
    int32_t rc = BLOOD_UI_CRED_OK;
    for (DWORD i = 0u; i < count; i++) {
        cred_wipe(found[i]);
        if (found[i]->Type != CRED_TYPE_GENERIC) continue;
        if (keep != NULL && cred_part_in_use(key, found[i]->TargetName, *keep)) continue;
        int32_t gone = cred_remove(found[i]->TargetName);
        if (gone != BLOOD_UI_CRED_OK && gone != BLOOD_UI_CRED_ERR_NOT_FOUND) rc = gone;
    }
    CredFree(found);
    return rc;
}

// Serializes every operation across this logon session's processes, so no reader or writer sees
// another's half-finished split secret. The DACL lets an elevated and a normal copy of an app
// share the mutex. Returns NULL if it stays taken for `CRED_LOCK_WAIT_MS`.
static HANDLE cred_lock(void) {
    PSECURITY_DESCRIPTOR sd = NULL;
    // SYNCHRONIZE | MUTEX_MODIFY_STATE for authenticated users.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;0x00100001;;;AU)", SDDL_REVISION_1, &sd, NULL)) {
        return NULL;
    }
    SECURITY_ATTRIBUTES sa = { .nLength = sizeof(sa), .lpSecurityDescriptor = sd, .bInheritHandle = FALSE };
    HANDLE mutex = CreateMutexExW(&sa, L"Local\\blood-ui-credentials", 0u, SYNCHRONIZE | MUTEX_MODIFY_STATE);
    LocalFree(sd);
    if (mutex == NULL) return NULL;
    DWORD got = WaitForSingleObject(mutex, CRED_LOCK_WAIT_MS);
    // An abandoned mutex means a process died mid-write; the commit order above already covers that.
    if (got != WAIT_OBJECT_0 && got != WAIT_ABANDONED) {
        CloseHandle(mutex);
        return NULL;
    }
    return mutex;
}

static void cred_unlock(HANDLE mutex) {
    ReleaseMutex(mutex);
    CloseHandle(mutex);
}

// ---- Operations under the lock ----

static int32_t cred_get_part(const cred_key_t *key, uint32_t slot, uint32_t part, uint8_t *out, size_t want) {
    wchar_t target[CRED_TARGET_CAP];
    cred_part_target(key, slot, part, target);
    PCREDENTIALW cred = NULL;
    if (!CredReadW(target, CRED_TYPE_GENERIC, 0u, &cred)) {
        int32_t rc = cred_status(GetLastError());
        return rc == BLOOD_UI_CRED_ERR_NOT_FOUND ? BLOOD_UI_CRED_ERR_FAILED : rc;
    }
    bool ok = cred->CredentialBlob != NULL && cred->CredentialBlobSize == want;
    if (ok) memcpy(out, cred->CredentialBlob, want);
    cred_wipe(cred);
    CredFree(cred);
    return ok ? BLOOD_UI_CRED_OK : BLOOD_UI_CRED_ERR_FAILED;
}

static int32_t cred_get_split(const cred_key_t *key, cred_split_t split, uint8_t *out) {
    for (uint32_t i = 0u; i < cred_part_count(split.len); i++) {
        size_t off = (size_t)i * CRED_PART_BYTES;
        size_t left = split.len - off;
        size_t want = left < CRED_PART_BYTES ? left : CRED_PART_BYTES;
        int32_t rc = cred_get_part(key, split.slot, i, out + off, want);
        if (rc != BLOOD_UI_CRED_OK) {
            SecureZeroMemory(out, split.len);
            return rc;
        }
    }
    return BLOOD_UI_CRED_OK;
}

static int32_t cred_get(const cred_key_t *key, uint8_t *out, uint64_t out_cap, uint64_t *out_len) {
    PCREDENTIALW cred = NULL;
    if (!CredReadW(key->target, CRED_TYPE_GENERIC, 0u, &cred)) return cred_status(GetLastError());

    cred_split_t split = { 0 };
    cred_kind_t kind = cred_classify(cred, &split);
    uint64_t len = kind == CRED_KIND_PLAIN ? cred->CredentialBlobSize : split.len;
    bool fits = out != NULL && out_cap >= len;
    if (kind == CRED_KIND_PLAIN && fits) memcpy(out, cred->CredentialBlob, (size_t)len);
    cred_wipe(cred);
    CredFree(cred);

    if (kind == CRED_KIND_BROKEN) return BLOOD_UI_CRED_ERR_FAILED;
    if (!fits) {
        *out_len = len;
        return BLOOD_UI_CRED_ERR_BUFFER_TOO_SMALL;
    }
    int32_t rc = kind == CRED_KIND_SPLIT ? cred_get_split(key, split, out) : BLOOD_UI_CRED_OK;
    if (rc == BLOOD_UI_CRED_OK) *out_len = len;
    return rc;
}

// Reports in `*slot` a slot the stored secret does not use.
static int32_t cred_free_slot(const cred_key_t *key, uint32_t *slot) {
    *slot = 0u;
    PCREDENTIALW cred = NULL;
    if (!CredReadW(key->target, CRED_TYPE_GENERIC, 0u, &cred)) {
        int32_t rc = cred_status(GetLastError());
        return rc == BLOOD_UI_CRED_ERR_NOT_FOUND ? BLOOD_UI_CRED_OK : rc;
    }
    cred_split_t split = { 0 };
    if (cred_classify(cred, &split) == CRED_KIND_SPLIT) *slot = 1u - split.slot;
    cred_wipe(cred);
    CredFree(cred);
    return BLOOD_UI_CRED_OK;
}

static int32_t cred_set_split(const cred_key_t *key, const uint8_t *secret, uint32_t len) {
    cred_split_t split = { .len = len };
    int32_t rc = cred_free_slot(key, &split.slot);
    uint32_t written = 0u;
    while (rc == BLOOD_UI_CRED_OK && written < cred_part_count(len)) {
        size_t off = (size_t)written * CRED_PART_BYTES;
        size_t left = len - off;
        wchar_t target[CRED_TARGET_CAP];
        cred_part_target(key, split.slot, written, target);
        rc = cred_write(key, target, secret + off, left < CRED_PART_BYTES ? left : CRED_PART_BYTES);
        if (rc == BLOOD_UI_CRED_OK) written++;
    }
    if (rc == BLOOD_UI_CRED_OK) {
        uint8_t manifest[CRED_MANIFEST_BYTES];
        cred_manifest_encode(split, manifest);
        rc = cred_write(key, key->target, manifest, sizeof(manifest));
    }
    if (rc != BLOOD_UI_CRED_OK) {
        for (uint32_t i = 0u; i < written; i++) {
            wchar_t target[CRED_TARGET_CAP];
            cred_part_target(key, split.slot, i, target);
            (void)cred_remove(target);
        }
        return rc;
    }
    // The secret is stored; a stale part left by a failed sweep goes on the next write or delete.
    (void)cred_sweep(key, &split);
    return BLOOD_UI_CRED_OK;
}

static int32_t cred_set(const cred_key_t *key, const uint8_t *secret, size_t len) {
    if (len > CRED_PART_BYTES || cred_has_magic(secret, len)) {
        return cred_set_split(key, secret, (uint32_t)len);
    }
    int32_t rc = cred_write(key, key->target, secret, len);
    if (rc == BLOOD_UI_CRED_OK) (void)cred_sweep(key, NULL);
    return rc;
}

static int32_t cred_delete(const cred_key_t *key) {
    int32_t rc = cred_remove(key->target);
    if (rc != BLOOD_UI_CRED_OK && rc != BLOOD_UI_CRED_ERR_NOT_FOUND) return rc;
    int32_t swept = cred_sweep(key, NULL);
    return rc == BLOOD_UI_CRED_OK ? swept : rc;
}

// ---- C ABI ----

int32_t blood_ui_desktop_cred_get(
    const uint8_t *svc, uint64_t svc_len,
    const uint8_t *acct, uint64_t acct_len,
    uint8_t *out, uint64_t out_cap,
    uint64_t *out_len
) {
    if (out_len == NULL) return BLOOD_UI_CRED_ERR_FAILED;
    *out_len = 0u;
    cred_key_t key;
    if (!cred_key_init(&key, svc, svc_len, acct, acct_len)) return BLOOD_UI_CRED_ERR_INVALID_KEY;
    HANDLE lock = cred_lock();
    if (lock == NULL) return BLOOD_UI_CRED_ERR_FAILED;
    int32_t rc = cred_get(&key, out, out_cap, out_len);
    cred_unlock(lock);
    return rc;
}

int32_t blood_ui_desktop_cred_set(
    const uint8_t *svc, uint64_t svc_len,
    const uint8_t *acct, uint64_t acct_len,
    const uint8_t *secret, uint64_t secret_len
) {
    cred_key_t key;
    if (!cred_key_init(&key, svc, svc_len, acct, acct_len)) return BLOOD_UI_CRED_ERR_INVALID_KEY;
    if (secret == NULL || secret_len == 0u || secret_len > (uint64_t)BLOOD_UI_CRED_MAX_SECRET_BYTES) {
        return BLOOD_UI_CRED_ERR_INVALID_SECRET;
    }
    HANDLE lock = cred_lock();
    if (lock == NULL) return BLOOD_UI_CRED_ERR_FAILED;
    int32_t rc = cred_set(&key, secret, (size_t)secret_len);
    cred_unlock(lock);
    return rc;
}

int32_t blood_ui_desktop_cred_delete(
    const uint8_t *svc, uint64_t svc_len,
    const uint8_t *acct, uint64_t acct_len
) {
    cred_key_t key;
    if (!cred_key_init(&key, svc, svc_len, acct, acct_len)) return BLOOD_UI_CRED_ERR_INVALID_KEY;
    HANDLE lock = cred_lock();
    if (lock == NULL) return BLOOD_UI_CRED_ERR_FAILED;
    int32_t rc = cred_delete(&key);
    cred_unlock(lock);
    return rc;
}
