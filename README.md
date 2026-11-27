<p align="center">
  <img src="assets/usbtool.jpg" width="150" alt="USB Tool icon">
</p>

<h1 align="center">USB Tool for Nintendo Switch 2</h1>

<p align="center">
  A two-pane file manager for copying and moving files between microSD and a USB drive, right on the console.<br>
  Hot-plug, FAT32 and exFAT, and a SHA-256 check on every copy. Runs from hbmenu under kaiHEN.
</p>

<p align="center">
  <img alt="status" src="https://img.shields.io/badge/status-beta-yellow">
  <a href="https://github.com/ignotusbucius/usbtool-ns2/releases/latest"><img alt="release" src="https://img.shields.io/badge/release-5.3.7-informational"></a>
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

Tested on a retail, docked Switch 2 with disposable files.

| Area | What you get |
|---|---|
| Two panes | microSD on the left, USB on the right. Open folders, mark single files or whole folders, and see free space on both sides before you start. |
| Copy and move | Single files, batches and whole folder trees, in **both directions**. Copies skip files that already exist instead of overwriting them. |
| Checked copies | Every file is written under a temporary `.ucpart` name and hashed as it's written. It is then **read back and compared (SHA-256 and size)** before it gets its real name, so a half-finished copy never looks like a finished one. |
| Safe moves | A move deletes the original only after its copy has checked out and the drive has flushed its cache. If the drive can't confirm the flush, the move turns into a copy and the originals stay. Move checks can't be skipped. |
| Hot-plug | Start the app with no drive attached and plug one in whenever you like; it shows up without a restart. Press **+** to flush, unmount and exit before you pull it. |
| Drives | FAT12/16/32 and exFAT on whole-disk, MBR (logical partitions too) and GPT layouts, up to eight volumes per drive. |
| File management | Create folders and delete files or folders on either side. |
| No accidents | Copy, Move and Delete each need a **2-second hold** on a confirmation card, with a ring that fills as you hold. The console's own SD folders (`Nintendo`, `kaihen`, `hbmenu.nro` and a few others) can't be written to or deleted. |
| Progress | Separate writing and checking bars, overall progress, speed and time left. **B** stops once the current block is done. |
| Speed | Large files are read from one device while they're written to the other. The copy phase runs at **about 18–19 MB/s** in both directions on the test drive, not counting the check. |
| Skip a check | In a hurry? Hold **Y** for two seconds during a Copy to skip the read-back for the current file only. The size check still runs, and Move never skips. |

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

## Limitations

- **Switch 2 only**, and you need kaiHEN with hbmenu. USB Tool doesn't install either one.
- USB drives need **FAT32 or exFAT**. NTFS, ext4, HFS+ and APFS volumes are recognised but not mounted, and there's
  no formatting. Use exFAT for files of 4 GB or more.
- **One USB drive at a time.** Drives of 2 TB or more work, but only their first 2 TB can be reached.
- **Speed depends on the drive.** The check reads the copy back from wherever it landed, so checking a copy on USB
  takes longer than checking one on microSD. On the test drive, checking a 2 GB file took about 35 s on microSD and
  about 107 s on USB.
- Stop waits for the block that's being written. If the console crashes or the drive is pulled mid-copy, you may
  find a `.ucpart` file at the destination. It's an unfinished copy and safe to delete.
- A read-back proves the data reached the drive. It can't promise the data survives a sudden power cut.
- **Not tested yet**:
  - handheld mode and the touch screen;
  - USB hubs and multi-slot card readers;
  - most drive brands (the speed figures come from one 1 TB exFAT drive).

## Install

You need a Switch 2 running kaiHEN with hbmenu.

1. Download `usbtool-ns2-v5.3.7.zip` from [Releases](https://github.com/ignotusbucius/usbtool-ns2/releases/latest),
   or build it yourself (below).
2. Copy the `switch` folder from the zip to the root of the microSD card, merging it with the one already there:
   ```
   sdmc:/switch/usbtool.nro
   ```
3. Start *USB Tool* from hbmenu. Plug in a USB drive at any time.
4. Open the destination folder in one pane, mark what you want in the other, then press **X** (copy) or
   **ZL** (move) and hold **A**.

**Upgrading:** replace `usbtool.nro`. The log is at `sdmc:/switch/usbtool/usbtool.log`.

| Button | Action |
|---|---|
| Left / Right | Switch pane |
| Up / Down · L / R | Move · page up/down |
| A | Open a folder, or select a file |
| B | Go up a folder |
| ZR | Mark or unmark |
| X · ZL | Copy · move, then hold **A** on the card |
| − | Delete, then hold **Y** on the card |
| Y | New folder |
| B during a job | Stop |
| Hold Y during a Copy | Skip the read-back for this file |
| + | Flush, unmount and exit |

In handheld mode the touch screen maps onto the same buttons: tap a row to select it, tap it again to open it, and
tap outside a card to close it.

## Build

You need a Linux host with Podman or Docker. The build uses the
[ounce-devkit](https://github.com/ouncebrew/ounce-devkit) image (devkitPro, libounce).

```bash
# devkit image, once
git clone https://github.com/ouncebrew/ounce-devkit && podman build -t ounce-devkit ounce-devkit

git clone https://github.com/ignotusbucius/usbtool-ns2 && cd usbtool-ns2
podman run --rm --network=none -v "$PWD:/w:Z" -w /w ounce-devkit make all check   # -> usbtool.nro
python3 tools/package_release.py                                                    # optional: -> dist/usbtool-ns2-v5.3.7.zip
```

The build is reproducible. A clean checkout of `v5.3.7` gives a `usbtool.nro` with SHA-256
`65bf4202d5016dbef237eea273fa357a889b820915088b53f09f2075a5b1354c`. The release zip holds the same file with two
SDK source filenames shortened (devkitPro build paths); no code differs.

`make check` is a static safety check on the built objects. It fails if the app links anything that could touch
NAND, save data, system settings or the network. It also checks that every write goes through the path guard, and
that a move can only delete a source after a checked copy.

Host tests run against real FAT and exFAT images, with ASan and UBSan. Making the images needs dosfstools,
exfatprogs, mtools, util-linux, e2fsprogs and ntfs-3g; the NTFS and ext4 images check that those formats aren't mounted.

```bash
podman run --rm --network=none -v "$PWD:/w:Z" -w /w ounce-devkit make host-build
usbfs2rw/test/mkimages.sh && make host-check
make ui-preview    # optional: renders the app's screens to ui-preview/*.png
```

## How it works

The SDK has no USB mass-storage support, so USB Tool brings its own small stack, in `usbfs2rw/`:

| Layer | File | What it does |
|---|---|---|
| USB host | `usbhs2.c` | Talks to the console's `usb:hs` service directly. It finds a mass-storage interface, opens its two bulk endpoints, and notices when a drive is pulled or plugged in. |
| Transport | `bot.c` | USB Bulk-Only Transport: SCSI `READ(10)`, `WRITE(10)`, `TEST UNIT READY`, `SYNCHRONIZE CACHE` and friends, 16 KB per command. |
| Blocks | `blk.c` | A small sector cache, so filesystem updates don't turn into thousands of tiny USB commands. |
| Partitions | `part.c` | Whole-disk, MBR and GPT (CRC-checked). Read-only: the partition table is never written. |
| Filesystem | FatFs | ChaN's [FatFs](https://elm-chan.org/fsw/ff/) R0.16 for FAT and exFAT, mounted as `ums0:` … `ums7:` so the app can use plain `open`, `read` and `write`. |

On top of that, the app in `source/` does the copying:

1. **Plan.** Walk the selection, add up sizes, check free space, and skip anything that already exists.
2. **Write.** Create `<name>.ucpart` exclusively, never over an existing file, and hash the data on its way out.
   For large files a second thread reads ahead or writes behind, so microSD and USB work at the same time.
3. **Check.** Sync and close, then read the whole file back and compare its SHA-256 and size.
4. **Publish.** Rename `.ucpart` to the real name. For a move, the original is deleted only now, after the drive has
   confirmed its cache flush.

At startup the app tests SHA-256 on the console's hash engine and in software. If either fails, copy and move stay
off for that session.

## Credits and license

- USB Tool by [ignotusbucius](https://github.com/ignotusbucius).
- kaiHEN, libounce and ounce-devkit by [ouncebrew](https://github.com/ouncebrew). devkitPro and libnx.
- [FatFs](https://elm-chan.org/fsw/ff/) by ChaN, [Noto Sans](https://github.com/notofonts/latin-greek-cyrillic)
  (SIL OFL 1.1) and [stb_truetype](https://github.com/nothings/stb) by Sean Barrett.
- Third-party license texts are in `licenses/`, `fonts/OFL.txt` and `usbfs2rw/third_party/fatfs/LICENSE.txt`.
- The source is published so you can read it and reproduce the build. It has no open-source license yet.

Unofficial homebrew. Not affiliated with or endorsed by Nintendo.
