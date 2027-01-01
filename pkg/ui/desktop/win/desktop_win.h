// Helpers of `desktop_win.c` that `notify_win.c` uses too.
#ifndef BLOOD_UI_DESKTOP_WIN_H
#define BLOOD_UI_DESKTOP_WIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Converts UTF-8 to a new NUL-terminated UTF-16 string, for the caller to free. `len == 0` gives
// NULL and succeeds. Fails with `BLOOD_DESKTOP_ERR_INVALID_ARG` on invalid UTF-8, an embedded NUL
// or more than `max_len` bytes.
int32_t blood_ui_desktop_win_widen(
    const uint8_t *ptr, uint64_t len, uint64_t max_len, wchar_t **out_wide, size_t *out_wlen
);

// Hands `data` to the result table behind `blood_ui_desktop_result_copy`. Always takes ownership,
// and frees it when the table is full.
bool blood_ui_desktop_win_store(
    uint8_t *data, size_t len, uint64_t max_len, uint64_t *out_token, uint64_t *out_len
);

#endif
