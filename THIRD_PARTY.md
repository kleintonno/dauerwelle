# Fremde Bestandteile

| Was | Wo | Autor | Lizenz |
|-----|----|-------|--------|
| dr_wav, dr_mp3, dr_flac | `third_party/dr_*.h` | David Reid ([dr_libs](https://github.com/mackron/dr_libs)) | gemeinfrei (Unlicense) oder MIT-0, nach Wahl |
| stb_truetype v1.28, stb_vorbis v1.25 | `third_party/stb_*` | Sean Barrett ([stb](https://github.com/nothings/stb)) | gemeinfrei (Unlicense) oder MIT, nach Wahl |
| Noto Sans (Regular, Bold) | nur im Paket, aus `/usr/share/fonts/noto/` | Google / Noto-Projekt | SIL Open Font License 1.1, liegt als `LICENSE.NotoSans.txt` bei |
| SDL2 | nicht enthalten; auf dem Gerät vorhanden, zum Bauen lädt `tools/setup-cross.sh` SDL 2.0.10 | Sam Lantinga u. a. | zlib |

Die vollständigen Lizenztexte stehen jeweils am Ende der Dateien in
`third_party/`.
