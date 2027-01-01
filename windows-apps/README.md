# Windows apps

Small Blood apps for Windows, and the workflow that builds them on a real Windows machine.

This branch starts at the Blood v0.0.28 release and adds to it. It does not change the compiler.

| Folder | What it is |
|---|---|
| [`counter/`](counter/) | The smallest window app, with a test that presses its buttons. Copy it to start your own. |
| [`desktop-check/`](desktop-check/) | Saves and reads one key, and shows a notification |

## Build without a Windows PC

[`windows-apps.yml`](../.github/workflows/windows-apps.yml) runs on every push to a branch whose name starts with `windows-apps`. It installs Blood v0.0.28 and LLVM 21, runs the tests, builds the counter, opens its window and presses a button. When it finishes, open the run on the repository's **Actions** page and download `counter-windows`. It holds `counter.exe` and a picture of the window.

## Build on a Windows PC

Use LLVM 21 or newer. With LLVM 19 or 20, an app that Blood v0.0.28 builds with `BLOOD_CPU=generic` can fail to link.

[Install Blood](../docs/windows-bootstrap.md#install-it), then copy the app's folder out of this repository, because Blood treats everything inside it as one workspace.

```powershell
Copy-Item -Recurse windows-apps\counter C:\code\counter
cd C:\code\counter
blood pkg lock
blood test
blood run
```

## An app that starts on any PC

Copy two things from the counter for an app that you give to other people:

- The `ffi` part of [`counter/package.blood`](counter/package.blood). Without it, an app that Blood v0.0.28 builds needs `VCRUNTIME140.dll`. Windows does not include that file, so the app does not start on a PC where no other program has installed it.
- `BLOOD_CPU=generic` when you build. Without it, the app needs a processor with AVX2.

Windows Update does not update the runtime inside your app. To get a newer one, update the C++ build tools and build the app again.

## Saved keys and notifications

An app that needs these takes `ui` and `ui.desktop` from this repository, at one commit. [`desktop-check/package.blood`](desktop-check/package.blood) shows the two lines, and [`desktop-check/main.blood`](desktop-check/main.blood) uses both features. [`ui.desktop`](../pkg/ui/desktop/README.md) describes them.

Any program running as the same Windows user can read a saved key. A notification goes away when the app exits.
