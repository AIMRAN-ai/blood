# ui.desktop

Optional desktop integration sibling package (`namespace ui.desktop`; `caps: []`) providing native file dialogs, dock badge updates, scheme-validated external URL opening, file-manager reveal, bundle-guarded user notifications (with dismissal), clipboard file-URL/PNG access, and the pure-Blood `CredentialHost` credential-storage service. Kept separate from `pkg/ui` so web, mobile, headless, and overlay callers do not pull in desktop frameworks.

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
- `win/` — Windows C23 Win32/COM implementation (`desktop_win.c`; dock badges and notifications return `Unsupported`), Credential Manager backend (`cred_win.c`) and its native tests (`cred_win_tests.c`)
- `desktop_tests.blood`, `cred_tests.blood`, `cred_live_tests.blood` — unit tests

## Stored credentials

`CredentialHost.Live` keeps secrets of up to 64 KiB. On Windows, one Credential Manager entry holds at most 2560 bytes, so a longer secret is stored as several entries and joined again when read. A write that fails or is interrupted leaves the previous secret readable.

Windows entries appear in Credential Manager as `blood:<service_name>/<account>`. They stay on that PC, and any program running as the same Windows user can read them.

## Check & test

```sh
blood check pkg/ui/desktop/
blood test pkg/ui/desktop/
```
