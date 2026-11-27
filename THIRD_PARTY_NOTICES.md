# Third-party notices

| Component | Source and terms |
|---|---|
| FatFs | ChaN's FatFs R0.16, patch 3, from the [versioned release mirror](https://github.com/abbrev/fatfs/tree/ab992fcf2926b8a1ee3f0a8f9cefb6584174100d). The source notices and [FatFs license](usbfs2rw/third_party/fatfs/LICENSE.txt) accompany the vendored files. |
| Noto Sans | Unmodified font files from the [Noto Project](https://github.com/notofonts/latin-greek-cyrillic), [SIL Open Font License 1.1](fonts/OFL.txt). The fonts are embedded in the NRO. |
| stb_truetype | Sean Barrett and contributors, v1.22, [MIT or public domain terms](third_party/stb/stb_truetype.h); the [MIT notice](licenses/stb-MIT.txt) is also included. |
| libounce and libnx | [libounce](https://github.com/ouncebrew/libounce) provides the Switch 2 runtime. [libounce ISC](licenses/libounce-ISC.txt) and [libnx ISC](licenses/libnx-ISC.txt) notices. |
| mimalloc | Bundled with the linked libounce runtime. [MIT notice](licenses/mimalloc-MIT.txt). |
| Newlib | The devkitA64 C library and libm come from [devkitPro Newlib](https://github.com/devkitPro/newlib). [Newlib notices](licenses/newlib.txt). |
| GCC support runtime | GCC 15.2.0 runtime support under [GPLv3](licenses/GCC-GPL-3.0.txt) with the [GCC Runtime Library Exception](licenses/GCC-Runtime-Exception.txt). |

The build tools and SDK are not distributed in this repository or the release archive. These notices cover their linked runtime libraries, not the license of USB Tool itself.
