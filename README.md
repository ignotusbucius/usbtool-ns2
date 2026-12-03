<p align="center">
  <img src="assets/usbtool.jpg" width="150" alt="USB Tool icon">
</p>

<h1 align="center">USB Tool for Nintendo Switch 2</h1>

<p align="center">
  Copy and move files between microSD and a USB drive, right on the console.<br>
  No Wi-Fi, FTP or fake DNS needed. Runs from hbmenu under kaiHEN.
</p>

<p align="center">
  <img alt="status" src="https://img.shields.io/badge/status-beta-yellow">
  <a href="https://github.com/ignotusbucius/usbtool-ns2/releases/latest"><img alt="release" src="https://img.shields.io/badge/release-5.4.0-informational"></a>
  <img alt="platform" src="https://img.shields.io/badge/platform-Switch%202%20(kaiHEN)-e60012">
  <img alt="usb" src="https://img.shields.io/badge/USB-FAT32%20%7C%20exFAT-087f68">
  <img alt="check" src="https://img.shields.io/badge/copies-SHA--256%20read--back-success">
</p>

<p align="center">
  <img src="docs/img/usb-tool-hbmenu.png" width="49%" alt="USB Tool selected in hbmenu on a Switch 2">
  <img src="docs/img/usb-tool-file-browser.png" width="49%" alt="USB Tool with microSD on the left and a USB drive on the right">
</p>

<p align="center"><sub>USB Tool 5.3.7 in hbmenu on a Switch 2 · The two panes (sample files)</sub></p>

## Features

| Feature | Details |
|---|---|
| Copy and move | Files or whole folders, both ways. Files that already exist are skipped, not overwritten. |
| Folders | Y makes a new folder or renames, with the console's keyboard. Move can also put things in another folder on the same drive; that's a rename, so it's instant. |
| Checked copies | Each file is written as `<name>.ucpart`, read back and compared by SHA-256 and size, then renamed. A move deletes the original only after that check and a drive flush. |
| Hot-plug | Plug in or pull a drive while the app is running. Pulling it mid-copy fails that copy and the app waits for a drive again. Press + to flush and exit before unplugging. |
| Drives | FAT12/16/32 and exFAT; whole-disk, MBR and GPT; up to eight volumes per drive. |
| Speed | About 18–19 MB/s in either direction on my drive, plus the check. Hold Y during a copy to skip the check for that file. |
| Safety | Copy, move to the other drive and delete need a 2-second hold of A. The delete dialog opens on "Keep it". System folders on the SD (`Nintendo`, `kaihen`, `hbmenu.nro` and a few others) are protected. |
| Controls | Buttons, or touch in handheld mode. In a dialog, left and right pick a button, A presses it and B backs out. Progress shows speed and time left; B stops after the current block. |

<p align="center">
  <img src="docs/img/usb-tool-hold-to-copy.png" width="49%" alt="Hold A to confirm a copy; a ring shows hold progress">
  <img src="docs/img/usb-tool-move-progress.png" width="49%" alt="A move to USB in progress on a Switch 2">
</p>

<p align="center"><sub>Hold A to copy · A move to USB on the console</sub></p>

<p align="center">
  <img src="docs/img/usb-tool-no-drive.png" width="49%" alt="The USB pane waiting for a drive">
  <img src="docs/img/usb-tool-hot-plug.png" width="49%" alt="A USB drive plugged in while the app is open">
</p>

<p align="center"><sub>No drive yet · The same screen a moment after plugging one in (sample files)</sub></p>

<p align="center">
  <img src="docs/img/usb-tool-move-card.png" width="49%" alt="The move card: hold A to move to USB, or Y for another folder on the microSD">
  <img src="docs/img/usb-tool-move-within.png" width="49%" alt="Moving a folder into another folder on the microSD: the Put here card">
</p>

<p align="center"><sub>Move to USB, or to another folder · Putting Photos into Movies (sample files)</sub></p>

## Limitations

- Switch 2 only.
- FAT32 or exFAT only (exFAT for files of 4 GB or more). NTFS, ext4, HFS+ and APFS aren't mounted, and there's no formatting.
- One USB drive at a time. Drives over 2 TB work, but only the first 2 TB is usable.
- Checking is slower on USB than on microSD: a 2 GB file took about 35 s to check on microSD and about 107 s on USB.
- A stopped or interrupted copy can leave a `.ucpart` file behind. It's safe to delete.
- Tested on one retail Switch 2 (docked and handheld) with one 1 TB exFAT drive. USB hubs and card readers haven't been tried.

## Install

1. Download `usbtool-ns2-v5.4.0.zip` from [Releases](https://github.com/ignotusbucius/usbtool-ns2/releases/latest).
2. Copy its `switch` folder to the root of the microSD card, so you get `sdmc:/switch/usbtool.nro`.
3. Start USB Tool from hbmenu.

To upgrade, replace `usbtool.nro`. The log is at `sdmc:/switch/usbtool/usbtool.log`.

| Button | Action |
|---|---|
| Left / Right | Switch pane |
| Up / Down · L / R | Scroll · page up/down |
| A | Open a folder |
| ZR | Select or unselect a file or folder |
| B | Go up a folder |
| X · ZL | Copy · move to the other side, then hold A |
| ZL, then "Another folder" | Move within the same drive: open the folder it goes to, then ZL |
| − | Delete: move to Delete, then hold A |
| Y | New folder or rename |
| B during a job | Stop |
| Hold Y during a copy | Skip the check for this file |
| + | Flush, unmount and exit |

## Build

Needs Podman or Docker and the [ounce-devkit](https://github.com/ouncebrew/ounce-devkit) image.

```bash
git clone https://github.com/ouncebrew/ounce-devkit && podman build -t ounce-devkit ounce-devkit

git clone https://github.com/ignotusbucius/usbtool-ns2 && cd usbtool-ns2
podman run --rm --network=none -v "$PWD:/w:Z" -w /w ounce-devkit make all check   # -> usbtool.nro
python3 tools/package_release.py                                                    # optional: release zip
```

The build is reproducible: `v5.4.0` gives a `usbtool.nro` with SHA-256
`8167409d6cc31f88f19c3ea0c6e150b7555f91a899631413995f2888ef1f48b3`. (The release zip's copy differs only in two
shortened SDK build paths.)

`make check` fails the build if the app links anything that could touch NAND, save data, system settings or the
network, or if any write or delete can bypass the path guard and copy check.

Host tests run against real FAT and exFAT images with ASan and UBSan (needs dosfstools, exfatprogs, mtools,
util-linux, e2fsprogs and ntfs-3g):

```bash
podman run --rm --network=none -v "$PWD:/w:Z" -w /w ounce-devkit make host-build
usbfs2rw/test/mkimages.sh && make host-check
make ui-preview    # optional: renders the screens to ui-preview/*.png
```

## How it works

The SDK has no USB mass-storage support, so the app has its own small stack in `usbfs2rw/`:

| Layer | File | What it does |
|---|---|---|
| USB host | `usbhs2.c` | Talks to `usb:hs`, finds a mass-storage interface, watches for plug and unplug. |
| Transport | `bot.c` | Bulk-Only Transport and SCSI commands, 16 KB per command. |
| Blocks | `blk.c` | Sector cache, so filesystem updates don't become thousands of tiny USB commands. |
| Partitions | `part.c` | Whole-disk, MBR and GPT. Read-only. |
| Filesystem | FatFs | ChaN's [FatFs](https://elm-chan.org/fsw/ff/) R0.16, mounted as `ums0:` … `ums7:`. |

A copy is planned (sizes, free space, existing files), written to `.ucpart` while hashing, read back and compared,
then renamed. Large files are read on one thread and written on another, so microSD and USB work at the same time.

## Credits and license

- USB Tool by [ignotusbucius](https://github.com/ignotusbucius).
- kaiHEN, libounce and ounce-devkit by [ouncebrew](https://github.com/ouncebrew). devkitPro and libnx.
- [FatFs](https://elm-chan.org/fsw/ff/) by ChaN, [Noto Sans](https://github.com/notofonts/latin-greek-cyrillic)
  (SIL OFL 1.1) and [stb_truetype](https://github.com/nothings/stb) by Sean Barrett.
- Third-party license texts are in `licenses/`, `fonts/OFL.txt` and `usbfs2rw/third_party/fatfs/LICENSE.txt`.
- The source is public so you can read it and reproduce the build. It has no open-source license yet.

Unofficial homebrew. Not affiliated with or endorsed by Nintendo.
