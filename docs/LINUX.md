# WSM on Linux

Verified with macOS 26.7.3 on **one PC so far** (CachyOS, Hyprland, NVIDIA RTX 4050 Laptop); see the README for what is untested. WSM ships no macOS and doesn't download it: you supply the installer, under Apple's software licence.

## Getting a macOS installer

Run `scripts/build-reims-vgpu.sh` once (it builds the runtime's tools; a package user adds `--root ~/.local/share/wsm`). Setup then shows the command for your WSM folder, with a **Copy** button. In a checkout it is:

```sh
"$PWD/cache/cargo/bin/reims-util" offline-installer 26.7.3 -o "$PWD/runtime/reims-ctl/installers"
```

For a WSM folder elsewhere (`~/.local/share/wsm` for a package), replace both `$PWD` with it. This is your own download from Apple (13 to 20 GB). If it stops, run the same command again: it goes on where it stopped. WSM never starts it. Setup notices the finished `macOS-Tahoe-26.7.3-...-offline-installer.img` by itself.

## Walkthrough

1. **Install** WSM (see the README) and check `ls -l /dev/kvm /dev/udmabuf`. To join the group: `sudo usermod -aG kvm "$USER"`, then log in again.
2. **First start:** open WSM. Setup lists what this PC is missing, with the command for each (`wsm doctor` prints the same), and goes on once the installer is there; **Use an installer I already have** picks an image from anywhere else. Keep about 60 GB free and the PC awake.
3. **App library:** add a `.dmg`, `.pkg` or `.app`. Each Mac app appears in the app menu and opens in its own window. Your files are in macOS under `~/Linux`.

After a finished setup, installer images inside WSM's own `runtime/reims-ctl/installers` folder are deleted. An image you picked from anywhere else stays.

## GPU desktop

**Mac mode > GPU desktop** shows the whole macOS desktop in the engine's own window, drawn by the graphics card, instead of one window per Mac app. It needs GPU acceleration and a desktop session, and changing it restarts macOS. Shut macOS down from its Apple menu or from WSM: closing the engine's window asks "Turn off the VM?", which is a power cut. Ctrl+Alt+G releases the keyboard. macOS isn't paused when idle in this mode.

## Restore points

**macOS > Restore points** keeps macOS as it is now, to go back to later. macOS has to be shut down for it. "Free up space" is refused while there are any: rewriting the disk would lose them.

## Files

| What | Where |
| --- | --- |
| WSM folder (macOS, logs) | `$XDG_DATA_HOME/wsm` (`~/.local/share/wsm`), or the folder chosen in Setup |
| Chosen folder | `~/.config/wsm/root.txt` |
| Cache | `~/.cache/wsm` |
| Sockets | `$XDG_RUNTIME_DIR/wsm` |
| Shipped UI and guest scripts | `/usr/share/wsm` |
| User service | `/usr/lib/systemd/user/wsm.service` |
| USB rules | `/usr/lib/udev/rules.d/70-wsm-usb.rules` |

### Choosing which folders macOS sees

By default macOS gets your home folder and the drives mounted under `/run/media`, `/media` and `/mnt`, with write access. To share only some folders, list them in `runtime/config/share-folders.txt` in the WSM folder, one a line:

```
~/Documents
~/Downloads
/mnt/data/Projects
```

Each appears in `~/Linux` under its own name. The list applies at once; an empty one shares nothing. An empty file `runtime/config/share-off` turns sharing off.

### Opening files in Mac apps

Mac apps are in the file manager's **Open With** (under "Other application" for types a program here opens already), and files can be dropped on their windows. A file macOS sees through the shared folders opens in place: saving writes your file. Any other opens as a locked copy in `~/FromLinux`.

The first time, macOS asks whether "sshd-keygen-wrapper", which is how WSM talks to it, may access files on a network volume: that is your shared folders. Choose **Allow**. To change it later, open System Settings > Privacy & Security > Files & Folders in the Mac.

## Environment variables

| Variable | Effect |
| --- | --- |
| `WSM_ROOT` | WSM folder to use (WSM then starts `wsmd` itself, not the user service) |
| `WSM_SHARE_DIR` | Where shipped files are looked up |
| `WSM_PORT` | Local port of the WSM service (default 17421) |
| `WSM_DISPLAY_BACKEND` | `wayland` or `x11` |
| `WSM_CLIPBOARD` | `x11` uses the X11 clipboard |
| `WSM_SHARE_LOG` | Set to log each file-share request |
| `REIMS_ACCEL` | `tcg` runs without KVM (very slow) |

## Troubleshooting

- **KVM is not available:** enable virtualization in the firmware, check `/dev/kvm` and the `kvm` group.
- **No picture or setup fails on graphics:** the kernel must be 7.2 or newer and `/dev/udmabuf` must exist and be accessible.
- **USB device can't be opened:** the device list says why. Source installs need `70-wsm-usb.rules` in `/etc/udev/rules.d`; plug the device in again. An iPhone held by `usbmuxd` can't be taken over.
- **The service doesn't start:** `systemctl --user status wsm.service` and `journalctl --user -u wsm.service`. For start with the session: `systemctl --user enable wsm.service`.
- **X11:** there is no file drag-and-drop and no window icons.
- **Logs:** `wsm.log`, `runtime.log`, `provision.log` and `qemu.log` in `logs` inside the WSM folder.
- **Free space used by the build:** `scripts/build-reims-vgpu.sh --clean-only`.
