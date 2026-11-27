# Testing

## On Switch 2

The v5.3.7 build was tested on a retail, docked Switch 2 using disposable files. The release bundle uses that build with two SDK diagnostic filenames shortened to remove build-machine paths. No executable code changed. This is not a compatibility claim for every USB drive or a power-loss durability guarantee.

| Test | Result |
|---|---|
| USB starts empty | A supported drive appeared after plugging it in, without restarting the app. |
| Large file, USB → microSD | The overlapped path introduced in 5.3.6 copied a 2 GiB file at **18.5 MiB/s** vs **13.0 MiB/s** for the serial control. Both outputs were verified and compared byte for byte independently. |
| Large file, microSD → USB | 5.3.7 copied the same size at **18.8 MiB/s** vs **14.8 MiB/s** for the serial control. Both passed a full console read-back against the expected SHA-256. |
| Stop and Move | Stop during writing left no finished file or partial in the test folder. A disposable Move verified before removing its source; the result matched the original on a round trip. |
| Skip check | Normal Copy and a brief Y tap verified the file. Holding Y skipped only the current Copy file. The Move check could not be skipped. |

Rates above measure the copy phase, not the whole job. A typical 2 GiB verification run took about **34–35 s** when the copy was on microSD and **107–108 s** when it was on USB. Those are different destinations, not different verification settings.

The hbmenu screenshot is a full console capture of the release build; the Move screenshot is a cropped console capture. The file browser, empty USB pane, hot-plug notice and copy confirmation use the real 5.3.7 renderer with synthetic files on the host (`make ui-preview`).

## On Linux

From the root of the checkout, with the `ounce-devkit` image built as described in the [README](README.md):

```sh
podman run --rm --network=none -v "$PWD:/w:Z" -w /w ounce-devkit make host-build
usbfs2rw/test/mkimages.sh
make host-check
make ui-preview  # optional, writes local PNGs under ui-preview/
```

Fixture creation needs GCC, Python 3, dosfstools, exfatprogs, mtools, util-linux (`sfdisk`), e2fsprogs and `mkntfs` (usually provided by ntfs-3g). NTFS and ext4 fixtures are there to check that unsupported formats are not mounted. The script creates ordinary image files in the checkout, not physical drives. The test executables use ASan and UBSan; `host-check` runs the filesystem verifiers on the disposable images.

`make check` checks the app and USB library for unexpected imports and enforces the file-path, verification, and Move guards. It is not a substitute for testing on hardware.
