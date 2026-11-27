# Fonts embedded in usbcopy.nro (5.0.0+)

| file | font | version | licence |
|---|---|---|---|
| `NotoSans-Regular.ttf` | Noto Sans Regular | 2.015 | SIL Open Font License 1.1 (`OFL.txt`) |
| `NotoSans-SemiBold.ttf` | Noto Sans SemiBold | 2.015 | SIL Open Font License 1.1 (`OFL.txt`) |

Unmodified copies of the Fedora `google-noto-sans-fonts` 20251201 files (upstream: notofonts/latin-greek-cyrillic).
They are linked into the NRO byte for byte (`source/font.c`, `.incbin`) and rasterised at run time by
`third_party/stb/stb_truetype.h` (v1.22, public domain / MIT, licence text at the end of that file).
