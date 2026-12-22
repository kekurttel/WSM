<p align="center"><img src="assets/branding/wsm-icon.png" width="128" alt="WSM icon"></p>
<h1 align="center">WSM for Linux</h1>
<p align="center"><strong>Mac apps on your Linux desktop.</strong><br>Each in its own window, or the whole macOS desktop in full screen.</p>
<p align="center"><img src="assets/branding/platform-badge-linux.svg" alt="Linux x86-64, KVM, Wayland"> <img src="assets/branding/runtime-badge.svg" alt="macOS Tahoe"></p>

WSM for Linux runs macOS in a KVM virtual machine with GPU acceleration and brings its apps to your desktop. Safari, Finder or TextEdit open as ordinary Wayland windows beside your Linux programs. When you want all of macOS, one switch shows its full desktop, drawn directly by your graphics card.

It is a Linux port of [mxhm11cr/WSM](https://github.com/mxhm11cr/WSM), which does the same on Windows. **For Windows, use the original project.**

[Requirements](#requirements) · [Install](#install) · [First start](#first-start) · [Everyday use](#everyday-use) · [What is tested](#what-is-tested) · [FAQ](#faq) · [How it works](#how-it-works)

> **Early days.** This port has run a real macOS on one PC so far. Expect rough edges on other hardware, and keep backups of anything you put in the virtual Mac.

> **No macOS included.** This repository ships no Apple software, and WSM doesn't download any on Linux. You supply the installer. Apple's [software licence](https://www.apple.com/legal/sla/) allows macOS in a virtual machine on Apple-branded computers only; whether your use is covered is for you to check.

## Features

- **App windows:** every Mac app gets a window of its own, with its icon, title bar, menus and popovers. They tile, float and go full screen like any other window.
- **GPU desktop:** all of macOS in one window or full screen, presented by your GPU at your monitor's refresh rate.
- **Metal on Vulkan:** macOS sees your graphics card through [reims-vgpu](https://github.com/steelbrain/reims-vgpu) and reports Metal 3.
- **Mac installers just work:** drop a `.dmg` or `.pkg` on the Mac, or open it in the app library. If the app is for Apple silicon only, WSM looks up its Intel version in Homebrew's catalogue, downloads it from the maker and installs that instead.
- **Unattended setup:** choose the installer image and wait. WSM prepares the disk, installs macOS and creates the account.
- **Shared clipboard**, both ways.
- **Your files in macOS:** your home folder is at `~/Linux`. SSH and GnuPG keys, keyrings and WSM's own folder are left out.
- **macOS's files in Linux:** `mac.sh files` shows the Mac's home folder at `~/Mac`.
- **Drag and drop:** drop files on the Mac's window; they arrive in `~/FromLinux`, and apps are installed.
- **Sound** through PipeWire.
- **Touchpad:** two-finger scrolling, and pinch to zoom.
- **Restore points:** keep macOS as it is now and go back to it later.
- **Desktop integration:** app menu entries, a tray icon and a systemd user service.
- **VNC:** view the Mac from this PC, or from another device if you turn that on.

## Requirements

| | |
| --- | --- |
| CPU | x86-64 with virtualization (VT-x or AMD-V) turned on; AVX2 recommended |
| Kernel | Linux 7.2 or newer, with `/dev/kvm` and `/dev/udmabuf` |
| GPU | A Vulkan driver. Tested on NVIDIA only |
| Memory | 16 GB or more recommended; macOS gets about a third |
| Disk | About 60 GB free during setup, about 25 GB used afterwards. An SSD matters |
| Desktop | Wayland. X11 works with fewer features |

Your user needs access to KVM:

```sh
sudo usermod -aG kvm "$USER"   # then log out and in again
```

## Install

No packages are published yet, so you build it. Three steps: dependencies, WSM, and the engine that runs macOS.

**1. Dependencies**

<details open>
<summary>Arch, CachyOS</summary>

```sh
sudo pacman -S --needed base-devel git cmake ninja pkgconf wayland-protocols gtk4 webkitgtk-6.0 libpipewire \
  libsecret curl openssl dbus libpng zlib vulkan-headers vulkan-icd-loader wayland libxkbcommon libxkbcommon-x11 \
  libxcb openssh 7zip rustup
```
</details>

<details>
<summary>Fedora</summary>

```sh
sudo dnf install cmake ninja-build gcc-c++ pkgconf-pkg-config git gtk4-devel webkitgtk6.0-devel pipewire-devel \
  libsecret-devel libcurl-devel openssl-devel dbus-devel glib2-devel libpng-devel zlib-devel vulkan-headers \
  vulkan-loader-devel wayland-devel wayland-protocols-devel libxkbcommon-devel libxkbcommon-x11-devel libxcb-devel \
  openssh-clients 7zip
```
</details>

<details>
<summary>Debian, Ubuntu</summary>

```sh
sudo apt install cmake ninja-build g++ pkg-config git libgtk-4-dev libwebkitgtk-6.0-dev libpipewire-0.3-dev \
  libsecret-1-dev libcurl4-openssl-dev libssl-dev libdbus-1-dev libglib2.0-dev libpng-dev zlib1g-dev libvulkan-dev \
  libwayland-dev wayland-protocols libxkbcommon-dev libxkbcommon-x11-dev libxcb1-dev libxcb-randr0-dev \
  libxcb-render0-dev libxcb-shm0-dev libxcb-xfixes0-dev libxcb-xkb-dev openssh-client p7zip-full
```

Ubuntu 24.04's wayland-protocols is too old: WSM needs 1.39 or newer. Its kernel is older than 7.2 as well.
</details>

**2. WSM**

```sh
git clone -b linux-port https://github.com/kekurttel/WSM.git
cd WSM
cmake -S . -B build/main -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/main
```

**3. The engine** (reims-vgpu and its QEMU, with WSM's patches)

```sh
scripts/build-reims-vgpu.sh --clean
```

It asks before it downloads about 630 MB of sources, needs Rust through rustup, and takes around 20 minutes. `--clean` removes the build folders afterwards.

Then see whether anything is missing:

```sh
build/main/bin/wsm doctor
```

Running from the checkout is the tested way. Files for an Arch package, `.deb`, `.rpm` and AppImage are in [packaging/linux](packaging/linux), but none of those has been installed and tried yet.

## First start

**1. Get the installer.** This is your own download from Apple, about 18 GB. If it stops, run the same command again and it goes on where it was.

```sh
cache/cargo/bin/reims-util offline-installer 26.7.3 -o "$PWD/runtime/reims-ctl/installers"
```

**2. Install macOS.** WSM asks for your agreement to Apple's licence, then works on its own. It took 30 minutes on the test PC.

```sh
build/main/bin/wsmd &
build/main/bin/wsm setup
```

Or run `build/main/bin/WsmManager` and follow the pages. When setup is finished, WSM deletes the installer image from its own folder. One you chose from somewhere else stays.

## Everyday use

`scripts/mac.sh` starts and stops everything. Its messages are in Turkish for now.

| Command | What it does |
| --- | --- |
| `scripts/mac.sh start` | The macOS desktop in full screen |
| `scripts/mac.sh shortcut` | Adds a "macOS" entry to your app menu that opens it |
| `scripts/mac.sh window` | The same in a window |
| `scripts/mac.sh apps com.apple.Safari` | A Mac app in a window of its own |
| `scripts/mac.sh stop` | Shuts macOS down properly, then WSM |
| `scripts/mac.sh ui` | The app library and settings |
| `scripts/mac.sh install <file or name>` | Installs a `.dmg`, `.pkg` or `.zip`, or an app by name: `install spotify` |
| `scripts/mac.sh files` | The Mac's home folder at `~/Mac` (needs rclone); `files off` removes it |
| `scripts/mac.sh vnc` | The Mac's screen over VNC, on this PC |
| `scripts/mac.sh vnc-lan on sifreli` | VNC for other devices, with a password |
| `scripts/mac-shrink.sh` | Makes the Mac's disk file smaller |

**Keys**

- In the GPU desktop the keyboard belongs to macOS and `Super` is ⌘. **`Ctrl+Alt+G`** gives it back to Linux, and takes it again.
- In app windows `Ctrl` works as ⌘, so `Ctrl+C` and `Ctrl+V` do what you expect.
- macOS starts with a US layout. Add yours in System Settings > Keyboard > Input Sources.

> [!WARNING]
> `vnc-lan on` without `sifreli` opens the Mac to **everyone on your network with no password**, and your home folder with it. VNC isn't encrypted either way. Turn it off with `vnc-lan off` and restart macOS.

## What is tested

One PC: CachyOS, kernel 7.3, Hyprland, Intel i5-12450HX, NVIDIA RTX 4050 Laptop, macOS 26.7.3.

| Works there | Not tried yet |
| --- | --- |
| Setup from start to finish, 30 minutes | AMD and Intel GPUs |
| Safari, TextEdit and Finder in their own windows | KDE, GNOME and other desktops |
| Mouse, scrolling, typing with a Turkish layout | X11 sessions |
| Clipboard text both ways | Images and files through the clipboard |
| Shared folder, sound | iPhone, iPad and Bluetooth over USB |
| GPU desktop, full screen at 144 Hz | Going back to a restore point |
| Taking restore points, shrinking the disk | Xcode, iOS Simulator, pro audio and video apps |
| VNC with and without a password | macOS 27 |

In app windows, input reached the screen in 23 ms in one measurement. The 26 automated tests pass; most use stand-ins for macOS.

**Known limitations**

- App windows show macOS's screen cut into pieces. A part that another Mac window covers stays blank until its window comes to the front.
- X11 has no file drag-and-drop and no window icons.
- Three-finger gestures don't reach macOS. Pinch is sent as ⌘+ and ⌘−.
- On GNOME, clipboard sharing goes through XWayland and can lag, and the tray icon needs an extension.
- Closing the GPU desktop's window cuts the Mac's power. Shut down from the Apple menu or with `mac.sh stop`.

## FAQ

**Is this a real Mac?** No. It is macOS in a virtual machine. Services that check the hardware, such as iMessage or FaceTime, may refuse to work.

**An app says it isn't supported on this Mac.** This is an Intel Mac. WSM fetches the Intel version by itself where the maker offers one. Apps that exist for Apple silicon only can't run here.

**Desktop, Documents and Downloads are missing in `~/Mac`.** macOS protects them. In the Mac, open System Settings > General > Sharing, click ⓘ next to Remote Login and turn on **Allow full disk access for remote users**.

**Are games fast?** Metal apps run on your GPU, but this isn't measured yet. Use the GPU desktop for them: app windows copy each picture once more.

**What is the Mac's password?** The user is `wsm`. WSM makes a password during setup; see and change it in WsmManager under Settings.

**Something is wrong. What now?** Run `wsm doctor`, then look at `logs/wsm.log`. [docs/LINUX.md](docs/LINUX.md) has file locations, settings and troubleshooting. Report problems with the Linux port [here](https://github.com/kekurttel/WSM/issues), not to the original project.

**How do I remove it?** Delete the checkout. macOS and all its data are in its `runtime` folder.

## How it works

```
Mac apps ── macOS 26 in QEMU/KVM ── reims-vgpu (Metal to Vulkan) ── your GPU
                      │
                    wsmd ── app windows (Wayland/X11), clipboard, PipeWire, WebDAV, tray
                      │
           wsm, WsmManager, app menu entries
```

| Folder | What is in it |
| --- | --- |
| `src/wsm-platform` | Processes, sockets, dialogs, tray, keyring for Linux |
| `src/wsm-core` | Virtual machine control, KVM and Vulkan checks |
| `src/wsm-compositor` | App windows on Wayland and X11 |
| `src/wsm-services` | Clipboard, sound, shared folders |
| `src/wsm-runtime` | The `wsmd` service, setup, window streaming, the `wsm` command |
| `src/wsm-manager` | The app library and settings pages |
| `packaging/patches` | WSM's changes to reims-vgpu and QEMU |

The Windows code is still in the tree, but this port hasn't been compiled on Windows.

## Contributing

Reports from other hardware help most: your distribution, kernel, GPU, desktop, what worked and what didn't. Run the tests before a pull request:

```sh
ctest --test-dir build/main --output-on-failure
```

## Credits and licence

- **[WSM](https://github.com/mxhm11cr/WSM)** by mxhm11cr and contributors: the original project, and most of what this port is built on.
- **[reims-vgpu](https://github.com/steelbrain/reims-vgpu)** by steelbrain: the virtual GPU, its QEMU and the tools that run macOS.
- **QEMU, OpenCore, EDK2** and the projects in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The Linux port was written by kekurttel with AI assistance. WSM's code is under [Apache-2.0](LICENSE); keep the [NOTICE](NOTICE) when you pass it on. Third-party parts keep their own licences.

This is an independent project, not affiliated with Apple, Microsoft or the original WSM. macOS, Safari, Finder and Metal are trademarks of Apple Inc. Linux is a trademark of Linus Torvalds.
