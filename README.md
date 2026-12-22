<p align="center"><img src="assets/branding/wsm-icon.png" width="128" alt="WSM icon"></p>
<h1 align="center">WSM</h1>
<p align="center"><strong>Windows Subsystem for macOS</strong><br>Like WSL — but for macOS apps.</p>
<p align="center"><img src="assets/branding/release-badge.svg" alt="Release 0.2.9"> <img src="assets/branding/platform-badge.svg" alt="Windows x64 and Windows on ARM64"> <img src="assets/branding/runtime-badge.svg" alt="macOS Tahoe"></p>

WSM brings Mac applications directly to your Windows desktop. Inspired by the app-focused workflow of WSL, it handles macOS setup, startup and background services for you. Open supported Mac apps from WSM, the Start menu or their shortcuts, and use them in individual windows alongside your Windows applications.

After setup, add an app through the WSM library or open a supported Mac installer from File Explorer. WSM integrates app windows with the Windows taskbar, offers Start menu and desktop shortcuts, and provides shared clipboard and Windows drive access. The runtime can pause when idle and resume when needed.

> **Ready for everyday use:** WSM with macOS Tahoe (26) is generally stable for daily use, including supported Mac apps, Xcode and iOS Simulator. App and hardware compatibility can still vary. **macOS 27 remains experimental** and is still being refined; some workflows, menus and scrolling can be slower.

Please search existing [issues](https://github.com/mxhm11cr/WSM/issues) before opening a report. If one matches your problem, add your details there. Include the WSM diagnostic report and, for setup problems, the matching logs and screen capture so we can reproduce and investigate it.

[Download 0.2.9](https://github.com/mxhm11cr/WSM/releases/download/v0.2.9/WSM-Setup-0.2.9.exe) · [Getting started](#getting-started) · [Discord](https://discord.gg/xYSAg4SfAJ) · [Features](#features) · [Screenshots](#screenshots) · [Performance](#performance) · [How it works](#how-it-works) · [FAQ](#faq)

> **Official downloads only:** get WSM from [this repository's Releases page](https://github.com/mxhm11cr/WSM/releases). Do not download WSM installers or repackaged builds from other websites or mirrors.

## See it running

### iOS Simulator on Windows

https://github.com/user-attachments/assets/9007e6b3-848b-4b0f-9528-843d5ef581c4

[Watch the full iOS Simulator video](docs/media/ios.mp4)

iOS Simulator is now a supported feature, rather than experimental. For the best experience, use a PC with **at least 16 GB RAM**, and allocate **at least 8 GB RAM and preferably 6 or more vCPUs** to the macOS runtime in WSM Settings.

### Xcode on Windows

https://github.com/user-attachments/assets/7b23a0ef-dd69-4a2f-863e-96a033fb521e

[Watch the full Xcode video](docs/media/xcode.mp4)

### GarageBand on Windows

https://github.com/user-attachments/assets/bd40b507-60a3-48b9-a1b2-0593067ff6a4

[Watch the full GarageBand video](docs/media/garage.mp4)

### Logic Pro — community screenshot

![Logic Pro running in WSM — screenshot contributed by a user](docs/media/logicpro.webp)

Logic Pro screenshot contributed by a WSM user. Individual app results and workflows may vary.

### Safari on Windows

https://github.com/user-attachments/assets/e5e10dcc-f928-4ec8-910c-68377bc18349

[Watch the full Safari video](assets/videos/safari.mp4)

### WSM App Library

https://github.com/user-attachments/assets/dc418428-faef-4d71-acfd-998a7267f0c0

[Watch the full library video](assets/videos/library.mp4)



## New in 0.2.9

- **Mac mode:** open the complete macOS desktop in one window from **Settings > Mac mode**, or keep using separate Mac app windows.
- **More reliable setup:** handle Recovery's language picker, retry an installation that returns to Recovery, and explain blocked programs or broken runtime entries.
- **Better desktop integration:** improved title-bar dragging, resizing, rounded corners, menus and non-US keyboard input.
- **Clearer diagnostics:** one main **logs/wsm.log** with system details, setup stages and errors, plus diagnostic export from **Settings > Help**.
- **13 interface languages**, including Turkish, and switching between macOS 27 and Tahoe from Settings.

See the [0.2.9 release notes](docs/RELEASE-0.2.9.md) for the changes, update instructions and known issues.

## Features

- **Individual app windows** — macOS applications appear alongside Windows applications, with their own taskbar icons.
- **Mac mode** — optional (Settings > Mac mode): the whole macOS desktop, with its menu bar, Dock and every app, in one resizable window; F11 makes it fullscreen, and **Open** next to it in Settings brings it back after you close it.
- **Native-style sizing and menus** — resize app windows from their edges; app scaling follows Windows display scaling, and the app's real File, Edit and View menus appear on hover.
- **Fullscreen apps** — use the green window button, F11 or Alt+Enter; press Esc to return to the previous window size.
- **App library and installation** — manage apps from WSM or open supported `.dmg`, `.pkg`, and `.app` files.
- **System Apps folder** — 38 built-in macOS apps, including Finder, System Settings, Terminal, Activity Monitor, Console, Disk Utility, Calculator, Notes and Preview.
- **Xcode workflows** — automated first-launch component setup and license handling, including after Xcode updates.
- **iOS Simulator** — run simulator devices alongside Windows applications, with a lighter device profile and regular support in 0.2.6.
- **Responsive streaming and input** — approximately 60 fps app windows, lower key/click latency and preserved macOS animations in new installations.
- **GPU acceleration on supported hosts** — a virtual GPU exposes Metal support; graphics-driver and hardware compatibility still apply.
- **One installer for x64 and ARM64 PCs** — hardware virtualization on supported Intel/AMD systems, and a slower software-emulated runtime on Windows on ARM64.
- **Desktop integration** — shortcuts, clipboard sharing, AltGr input, file drag and drop, and Windows folders in Finder.
- **Runtime settings and updates** — choose CPU and memory allocations, reclaim memory when idle, change the runtime password and check for WSM updates.

## Getting started

### Requirements

- Windows 10 (21H2 or newer) or Windows 11 on Intel/AMD x64; Windows 11 on ARM64 with x64 emulation uses the same installer.
- For x64 hardware acceleration: virtualization enabled in firmware and Windows Hypervisor Platform available and running.
- 6 GB RAM minimum; more memory is recommended for multitasking.
- A Vulkan-capable GPU; an SSD and sufficient free disk space for macOS are recommended.
- An internet connection for initial setup.

### Xcode and iOS Simulator resources

| Workload | Minimum RAM in the Windows PC | RAM allocated to macOS | CPU allocation |
| --- | --- | --- | --- |
| Xcode without iOS Simulator | 8 GB | About 4 GB | Allocate according to the workload and available cores |
| iOS Simulator | 16 GB | At least 8 GB | 6 or more vCPUs recommended for the best experience |

These allocations are configured in WSM Settings. Leave enough memory and CPU resources for Windows and other applications. Large projects and multiple simulator devices can need more resources.

### Windows on ARM64

`WSM-Setup-0.2.9.exe` also installs on Windows on ARM64, including Snapdragon PCs. WSM runs through Windows' x64 emulation, while the x86-64 macOS guest uses QEMU's TCG software CPU emulation. Setup, first boot and CPU-heavy apps can take several times longer than on an x64 PC using WHPX. Graphics-driver availability remains relevant, and the x86-64 guest retains its app-architecture limitations.

The AMD/ARM support changes were developer-tested on an Intel PC; real AMD and ARM64 hardware coverage is still being expanded. Include a WSM diagnostic report when reporting a platform-specific failure.

### Installation

1. Download [WSM-Setup-0.2.9.exe](https://github.com/mxhm11cr/WSM/releases/download/v0.2.9/WSM-Setup-0.2.9.exe).
2. Run the installer and choose where to install WSM.
3. Open WSM and follow the setup wizard to prepare the macOS runtime.
4. Add a supported app or choose a built-in app from the library, then launch it from WSM or its shortcut.

The WSM package does not include a macOS disk image; setup downloads macOS from Apple. The first launch after a full shutdown takes longer than launching an app when the runtime is already running.

Allow approximately **40–60 minutes for the complete initial macOS Tahoe (26) setup on an SSD on a hardware-accelerated x64 PC**, including the macOS download and installation. This is an estimate: internet speed, storage, hardware and background load affect the total, and slower drives or ARM64 software emulation can take substantially longer. Setup identifies the drive type and warns before using a slow drive. An initial clean runtime uses around 20 GB after setup in development testing; downloads and installation need additional temporary space, and installed apps increase usage.

To update an existing installation, save your Mac documents, quit WSM from the system tray and run the new installer over the same WSM installation. Keep the existing runtime disk; an ordinary WSM update does not require downloading or installing macOS again.

### Uninstalling

Save your Mac documents, then uninstall WSM from **Settings > Apps > Installed apps** in Windows. The uninstaller:

- stops the macOS runtime and closes WSM;
- removes WSM's program files, its Start menu and Desktop shortcuts, the shortcut of every Mac app, taskbar pins of WSM and of Mac apps, its `.dmg`, `.pkg` and `.app` file associations and its startup entry;
- removes what WSM keeps outside its folder: the copy of the runtime's SSH key in `%LOCALAPPDATA%\WSM`, and its streamed frame, update downloads and diagnostic reports in `%TEMP%`, as well as its logs and the WSM window's browser cache;
- asks whether to delete the macOS runtime as well (macOS, the Mac apps in it, their documents and the downloaded installer). Choose **No** to keep it for a later installation in the same folder; a silent uninstall always keeps it.

WSM installs no Windows service, scheduled task or driver, and writes only to your user account (`HKCU`). Windows Hypervisor Platform stays on; turn it off in **Turn Windows features on or off** if nothing else uses it.

If you kept the runtime, it stays in the WSM folder (`%LOCALAPPDATA%\Programs\WSM` by default): `runtime` holds macOS and its settings, `cache` the downloads and tools. If you moved the runtime with **Choose storage location**, its disk and installer are in the folder named in `runtime\config\storage-path.txt`. Delete those folders to remove everything.

## Linux

The Linux host is new. macOS 26.7.3 has been installed and used with it on **one PC so far** (CachyOS, kernel 7.3, Hyprland, Intel i5-12450HX, NVIDIA RTX 4050 Laptop): unattended setup, app windows, keyboard and mouse, clipboard text, sound, the shared folder, and the full-screen GPU desktop. AMD and Intel GPUs, KDE, GNOME, X11 and USB devices are untested, and the Windows build has not been compiled since the port. Details are in [docs/LINUX.md](docs/LINUX.md).

WSM ships no macOS and doesn't download it on Linux. You supply a macOS offline installer image, and Apple's software licence applies to it: check that your use and your hardware are covered.

### Requirements

- x86-64 PC with virtualization enabled, Linux kernel 7.2 or newer, `/dev/kvm` (your user in the `kvm` group) and `/dev/udmabuf`.
- A Wayland session, or X11/XWayland; a Vulkan-capable GPU; GTK 4, WebKitGTK 6, PipeWire.
- About 60 GB free during setup.

### Install

Build a package from the checkout (none are published yet):

- Arch and CachyOS: `cd packaging/linux && makepkg -si`
- Debian family: after building, `cpack --config build/linux/CPackConfig.cmake -G DEB`, then `sudo apt install ./wsm_*.deb`
- Fedora: the same with `-G RPM`, then `sudo dnf install ./wsm-*.rpm`
- AppImage: `packaging/linux/build-appimage.sh build/linux` (see the script for what it needs)

### Build from source

You need CMake 3.25, Ninja, a C++20 compiler, wayland-protocols 1.39 or newer (Ubuntu 24.04 has an older one) and the development packages of the libraries above.

```sh
cmake -S . -B build/linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build/linux
sudo cmake --install build/linux
scripts/build-reims-vgpu.sh   # the macOS runtime's programs (about 630 MB of sources)
```

For an installed package give the script WSM's folder: `--root ~/.local/share/wsm`.

### First start

Open **WSM** from the app menu (or run `WsmManager`), choose **Use an installer I already have**, and wait for setup to finish. Then add Mac apps in the app library.

### Known limitations

- Verified with a real macOS on one PC only (above).
- The X11 backend has no file drag-and-drop and no window icons.

## Screenshots

**Xcode on the Windows desktop**

![Xcode on the full Windows desktop](docs/media/s4.png)

**GarageBand on the Windows desktop**

![GarageBand on the full Windows desktop](docs/media/s3.png)

**Mac App Store on the Windows desktop**

![Mac App Store on the full Windows desktop](assets/screenshots/s2.png)

**Safari on the Windows desktop**

![Safari on the full Windows desktop](assets/screenshots/s1.png)

## Performance

In **0.2.8**, the experimental macOS 27 runtime reached its desktop in about **100 seconds** on the tested SSD-equipped PC, compared with **577 seconds** on 0.2.7. SSH and app access became available in about 50 seconds. These are observed results, not guarantees for every PC. The macOS 27 build itself can still take several hours; large-page scrolling remains around 10–15 fps in the measured Safari workload, and some menus can take 2–4 seconds to open. See the [0.2.8 release notes](docs/RELEASE-0.2.8.md) for the measurements and limitations.

The following 0.2.6 development measurements describe the tested rendering/input path, not guaranteed timings for every host or application:

| Measurement | Previous tested path | 0.2.6 |
| --- | --- | --- |
| App window streaming | About 30 fps | About 60 fps |
| Key press to visible pixels | About 200 ms | 31 ms median |
| Click to visible pixels | — | About 29 ms |
| Full-screen content change | About 218 ms | About 57 ms |

Frames are read when macOS presents them, avoiding the earlier wait across display refreshes. Keyboard polling is now 1 ms rather than 8 ms. New installs retain macOS animations; existing installations keep their current Reduce Motion preference. The lighter iOS Simulator device profile reached about 57% runtime idle CPU with a device open in development testing; idle CPU use outside that workload was unchanged.

Initial macOS Tahoe (26) setup on an SSD-equipped, hardware-accelerated x64 PC is estimated at **40–60 minutes in total**. The experimental macOS 27 build is separate and can take several hours. For context, the following earlier **0.2.5 setup comparison on the same slower test PC** is retained; it is separate from the 0.2.6 input measurements:

| Measurement | Before | 0.2.5 |
| --- | --- | --- |
| Complete setup on the slower test PC | 139 min | 82 min |
| Installer preparation/copy phase | About 16 min | Under 4 min |
| Disk preparation | 94 s | 30 s |
| Disk selection | 65 s | 20 s |
| Offline setup | 4.5 min | About 3 min |

The installer normally runs directly from its installer disk, avoiding a roughly 17 GB copy and reducing peak setup disk usage by about the same amount. A copy-based fallback remains available if the direct path cannot be used.

Results depend on hardware, storage, app, and configuration. See [performance notes](docs/PERFORMANCE.md) for more context.

These are example measurements, not guaranteed timings or end-to-end latency for every app. Cold starts and first app launches can be much slower on a hard disk, and occasional input or display delays remain under investigation.

## How it works

WSM prepares and starts macOS in the background, then connects its applications to the Windows desktop. The background service tracks Mac windows and delivers their contents and input to individual Windows windows. WSM Manager provides setup, the app library and settings; services inside macOS handle application integration and shared resources. QEMU and the graphics stack provide the underlying runtime, with Windows Hypervisor Platform acceleration on supported x64 PCs and software CPU emulation on Windows on ARM.

```text
Windows desktop & WSM Manager
        ↓
Host service & window compositor
        ↓
Managed macOS runtime & integration services
        ↓
macOS applications
```

## Project structure

- `src/wsm-core` — host checks and runtime management.
- `src/wsm-runtime` — background service, app management, setup and streaming.
- `src/wsm-compositor` — Windows window composition.
- `src/wsm-manager` — setup wizard and app library interface.
- `src/wsm-guest` and `src/wsm-guest-agent` — guest-side scripts and integration.
- `src/wsm-services` and `src/wsm-proto` — services and shared protocol definitions.
- `tests` — core tests; `packaging` — release packaging.

## FAQ

### How do Mac apps fit into Windows?

WSM manages macOS behind the app windows: setup, startup, background services and desktop integration are handled through WSM. Launch apps from the library, Start menu or shortcuts, use their individual taskbar buttons, and work with Windows files through the shared folders. The WSL-inspired comparison describes this integrated workflow; compatibility still depends on each app and the selected macOS runtime.

### Will every Mac app work?

Compatibility varies with the app, its architecture, and its requirements. Some applications or integrations may not work yet.

### Can I access Windows files?

WSM exposes Windows drives inside macOS through `~/Windows`. An application may ask for permission to access a shared volume.

### Why is the first launch slower?

The macOS runtime needs to start after a full shutdown. Opening an app while it is already running or resuming from idle is generally faster. An SSD is recommended.

### What is the macOS password?

WSM creates the macOS user `wsm` with a random password and signs in automatically. When a Mac app asks for an administrator password, open WSM's **Settings > Runtime password** and select **Show**; you can change it there too.

### Does it run on Windows 10?

Yes, Windows 10 21H2 or newer (and Windows 11), with Windows Hypervisor Platform turned on.

### Windows Defender warns about WSM

WSM's installer and programs are not code-signed yet, so SmartScreen and some antivirus products flag them as unknown. Download WSM only from this repository's Releases page.

### My GPU is refused, or setup stops at 42 %

macOS's GPU acceleration (reims-vgpu) needs a Vulkan 1.3 driver with a few features older integrated GPUs lack (Intel UHD 6xx, some Iris Xe drivers). WSM then switches to compatible graphics (VMware SVGA, no acceleration) by itself; Settings > Graphics shows which one is in use and switches back.

If macOS Recovery asks for its language before setup can continue, setup answers it in English by itself; leave English selected. If setup still stops at 42 % with "WSM couldn't take control of the macOS installer", report it with `logs/provision.log` and `cache/tmp/prov_screen.ppm` (zipped) from the WSM folder: the picture shows what Recovery was waiting for.

### Setup stays at 58–63 %

macOS can restart into Recovery in the middle of the installation. Setup notices that after about 2 minutes and starts the installation again on the same disk, without downloading macOS again. If it ends in Recovery three times, setup stops with a message; report it with `logs/provision.log` and `logs/last-installer-screen.ppm` (zipped) from the WSM folder.

### App windows stay black on AMD integrated graphics

Ryzen integrated GPUs often get only 512 MB of dedicated memory, and the driver resets the GPU when macOS composites its first windows. WSM switches to compatible graphics after that happens twice. To keep GPU acceleration, raise the integrated GPU's memory in BIOS/UEFI (often **UMA Frame Buffer Size**, under AMD CBS > NBIO > GFX Configuration) to 2–4 GB, then select GPU acceleration again in Settings > Graphics.

### Setup can't reach Apple or GitHub

Setup downloads macOS from Apple (`swscan.apple.com`) and OpenCore from GitHub. On networks that block them, connect through a VPN, or select **Use an installer I already have…** in setup and pick a `macOS-…-offline-installer.img` that WSM downloaded before (on this or another PC).

### Can I run other macOS versions?

WSM installs macOS Tahoe (26). **macOS 27** is experimental: on a working Tahoe runtime with GPU acceleration, **Settings > macOS 27 > Build macOS 27** builds it next to 26 with [Liberator](https://github.com/nullmoth/liberator) (nullmoth, PolyForm Noncommercial 1.0.0; WSM downloads it from its official release and checks it). It needs about **100 GB free**, and building and installing it can take **several hours**, substantially longer than the ordinary Tahoe setup. Start it when the PC is not needed for demanding work so the CPU and storage load does not interrupt your work; leave the PC powered on and connected to the internet. Settings shows the build progress, and the process resumes from its saved stage after WSM closes or Windows restarts. After completion, macOS 27 starts by default. **Remove macOS 26** can then reclaim Tahoe's space; Recovery is retained for repairs. This experimental workflow has been fully tested on one NVIDIA-equipped PC.

## Roadmap

- Continue improving input latency, scrolling, app loading and setup reliability.
- Broaden Xcode workflows and application compatibility across different hardware.
- Investigate additional macOS integrations such as iMessage and AirDrop; a bundled application alone does not guarantee that its online services work.
- Improve application compatibility and desktop integration.
- Explore a lighter runtime mode.

## Building from source

The native components use C++20, CMake, MSVC and WebView2. Extract the Microsoft.Web.WebView2 SDK into `third_party/webview2`, or configure `-DWSM_WEBVIEW2_DIR=<SDK directory>`. The Windows CI workflow documents a pinned SDK version and builds the native targets with selected headless tests. Release packaging additionally needs the prepared runtime binaries and firmware; CI does not prove that real macOS installation or app/device workflows work.

What you need:

- Visual Studio 2022 or later (or its Build Tools) with **Desktop development with C++** (MSVC v143 or later and a Windows 10/11 SDK);
- CMake 3.25 or later;
- the Microsoft.Web.WebView2 NuGet package, at the version `.github/workflows/ci.yml` pins, extracted into `third_party/webview2`.

```powershell
cmake -S . -B build/native -G "Visual Studio 17 2022" -A x64
cmake --build build/native --config Release --parallel
ctest --test-dir build/native -C Release --output-on-failure -E wsm_runtime_storage_tests
```

The tests use `%TEMP%`, so they run from any folder and drive. `wsm_runtime_storage_tests` makes junctions on other drives and is left out above. `scripts/build-reims-vgpu.ps1` builds the GPU runtime in `<WSM folder>\upstream\reims-vgpu` with the portable MSYS2 toolchain in `<WSM folder>\toolchains\msys64`; it takes the WSM folder from its own location, or from `%WSM_ROOT%`.

## Contributing, support and security

Read [CONTRIBUTING.md](CONTRIBUTING.md) before opening a PR. Behavioral changes require real WSM testing before merging; untested work should remain a draft until a maintainer or trusted tester verifies it. Use the [issue forms](https://github.com/mxhm11cr/WSM/issues/new/choose) and [diagnostic instructions](SUPPORT.md) for setup and runtime problems. Please follow the [community conduct guidelines](CODE_OF_CONDUCT.md).

Join the [WSM Discord community](https://discord.gg/xYSAg4SfAJ) for discussion, community help and testing feedback. Reproducible bug reports should still use GitHub's issue forms so logs and progress stay together.

Report vulnerabilities privately following [SECURITY.md](SECURITY.md), rather than posting exploit details in public issues.

## License and attribution

Original WSM code and documentation are licensed under [Apache-2.0](LICENSE), unless otherwise stated. Preserve applicable copyright, license and attribution notices, including [NOTICE](NOTICE), and identify modifications as required by the license. Third-party components retain their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Media, third-party application interfaces and trademarks are not relicensed as WSM source code.

## Acknowledgments

WSM builds on work from QEMU, reims-vgpu, OpenCore, EDK2 and other upstream projects. macOS and related marks belong to Apple Inc.; Windows belongs to Microsoft Corporation. WSM is an independent project and is not affiliated with either company.


## Star history

<a href="https://gitstars.io/repo/github/mxhm11cr/WSM">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://gitstars.io/api/embed/gitstars.svg?provider=github&repo=mxhm11cr%2FWSM&theme=dark&range=90d&metric=stars">
    <img alt="GitHub star history for mxhm11cr/WSM" src="https://gitstars.io/api/embed/gitstars.svg?provider=github&repo=mxhm11cr%2FWSM&theme=light&range=90d&metric=stars">
  </picture>
</a>
