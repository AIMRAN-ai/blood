# ui.desktop

Optional desktop integration sibling package (`namespace ui.desktop`; `caps: []`) providing native file dialogs, dock badge updates, scheme-validated external URL opening, file-manager reveal, user notifications (with dismissal and clicks), clipboard file-URL/PNG access, and the pure-Blood `CredentialHost` credential-storage service. Kept separate from `pkg/ui` so web, mobile, headless, and overlay callers do not pull in desktop frameworks.

## Key files

- `package.blood` — package manifest and per-OS FFI link rules
- `desktop.blood` — public desktop integration API
- `system.blood` — native `Host.Live` layer over `desktop_abi.h` (short-circuits to `Unsupported` on WebAssembly)
- `memory.blood` — deterministic in-memory `Host.Memory` test double and `MemoryDesktopCtrl`
- `cred.blood` — pure-Blood `CredentialHost` service and deterministic in-memory `CredentialHost.Memory` / `MemoryCredentialCtrl` test double
- `cred_live.blood` — native `CredentialHost.Live` layer over `KeychainSys`: the Keychain on Darwin, Credential Manager on Windows (fails `CredentialError.Unsupported` on other targets)
- `cred_abi.h` — C ABI shared by both credential backends
- `darwin/` — Darwin Keychain shim (`keychain_darwin.m`; linked on macOS with `Foundation` and `Security`)
- `desktop_abi.h`, `desktop_stub.c` — C ABI header and `Unsupported` stub linked on Linux
- `mac/` — macOS implementation (`desktop_mac.m`) and native test files (`desktop_mac_test_hooks.h`, `desktop_mac_tests.m`)
- `win/` — Windows C23 Win32/COM implementation (`desktop_win.c`; dock badges return `Unsupported`), notifications (`notify_win.c`), Credential Manager backend (`cred_win.c`), and native tests (`notify_win_tests.c`, `cred_win_tests.c`)
- `desktop_tests.blood`, `cred_tests.blood`, `cred_live_tests.blood` — unit tests

## Stored credentials

`CredentialHost.Live` keeps secrets of up to 64 KiB. On Windows, one Credential Manager entry holds at most 2560 bytes, so a longer secret is stored as several entries and joined again when read. A write that fails or is interrupted leaves the previous secret readable.

Windows entries appear in Credential Manager as `blood:<service_name>/<account>`. They stay on that PC, and any program running as the same Windows user can read them.

## Notifications

`notify` needs a bundled `.app` on macOS and nothing on Windows. Give a notification an `identifier` to find out that it was clicked, to dismiss it, or to replace it with a newer one.

```blood
provide { ui.desktop.DesktopSys, ui.desktop.Host.Live } {
    ui.desktop.notify(ui.desktop.Notification {
        title: "Export finished",
        body: "report.pdf is ready",
        identifier: .Some("export"),
    })?
}
```

Call `poll_notification_click` from time to time, for example on a timer. It returns the identifier of each clicked notification once.

On Windows:

- Notifications appear one after the other. Up to 64 wait, and then the oldest waiting one is dropped.
- A title holds 63 characters, and the subtitle and body together 255. Longer text ends with `…`.
- From the first notification on, the app has an icon in the taskbar's notification area. Clicking the icon or a notification brings the app's window forward.
- A notification goes away when the app exits, so an app that exits right after `notify` shows nothing.
- `notify` succeeds when the notification is queued. Windows may still hold it back, for example in Do Not Disturb.

## Check & test

```sh
blood check pkg/ui/desktop/
blood test pkg/ui/desktop/
```
