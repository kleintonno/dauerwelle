# Dauerwelle

Ein einfacher Musikplayer mit Wellenform für Linux-Handhelds mit PortMaster
(getestet auf einem R36S mit ArkOS). Gemacht für lange WAV-Dateien wie DJ-Mixe
und Mitschnitte: Die Datei wird beim Abspielen direkt von der Karte gelesen,
nicht vorher komplett in den Arbeitsspeicher. Deshalb laufen auch Dateien von
mehreren Stunden.

*A simple waveform music player for PortMaster handhelds (tested on an R36S
running ArkOS), built for very long WAV files. The interface is German.*

![Dauerwelle mit einfacher und farbiger Wellenform](docs/screenshot.png)

## Was es kann

- WAV (16/24/32 bit, bis 4 GB), AIFF, FLAC, MP3, OGG Vorbis
- Wellenform-Übersicht und Zoomansicht; die Wellenform wird einmal berechnet
  und gespeichert, auf Wunsch für den ganzen Ordner vorab im Hintergrund
- merkt sich die Stelle in jeder Datei und öffnet beim Start den zuletzt
  gehörten Titel (pausiert)
- Tracklisten aus CUE-Dateien (UTF-8 oder Windows-1252), Lesezeichen,
  lückenlose A-B-Schleife
- optional farbige Wellenform (Bass rot, Mitten grün, Höhen blau)
- Bildschirm geht beim Abspielen nach einstellbarer Zeit aus, Akku und Uhrzeit
  in der Kopfzeile
- optional Autostart beim Einschalten der Konsole (siehe unten)

Die Tasten und Einstellungen stehen in
[port/dauerwelle/LIESMICH.txt](port/dauerwelle/LIESMICH.txt).

## Installation

1. Das Paket `dauerwelle-<version>-PortMaster.zip` (unter Releases oder selbst
   gebaut, siehe unten) in den Ordner `ports` der Spielepartition entpacken:
   Es entstehen `ports/dauerwelle.sh` und `ports/dauerwelle/`.
2. Musik in den Ordner `music` neben den Spielen legen (Unterordner gehen).
3. Konsole neu starten oder das Spielemenü neu laden, dann unter
   *Ports → Dauerwelle* starten.

Beim Aktualisieren einfach neu entpacken. Einstellungen, gemerkte Stellen und
Wellenformen liegen in `ports/dauerwelle/data/` und bleiben erhalten.

### Autostart (ArkOS)

Damit Dauerwelle direkt nach dem Einschalten startet, braucht das Startskript
des Spielemenüs auf der Systempartition eine Zeile. In
`/usr/bin/emulationstation/emulationstation.sh` im `else`-Zweig direkt nach
`esdir="$(dirname $0)"` einfügen:

```sh
  [ -f /roms/ports/dauerwelle/autostart.sh ] && /bin/bash /roms/ports/dauerwelle/autostart.sh
```

[`autostart.sh`](port/dauerwelle/autostart.sh) startet Dauerwelle einmal pro
Einschalten genau so wie das Menü einen Port startet. Nach dem Beenden (oder
einem Absturz) geht es normal ins Spielemenü. Abschalten lässt es sich in
Dauerwelle unter *Einstellungen → Autostart beim Einschalten*. Vorher eine
Kopie des Startskripts anlegen. Ein ArkOS-Update oder die BaRT-Option
„Retroarch“ ersetzt das Skript und entfernt die Zeile wieder.

## Bauen

Ein C-Programm (C11) mit SDL2, ohne weitere Abhängigkeiten. Die Gerätefassung
wird mit `zig cc` für aarch64 gegen SDL 2.0.10 gebaut, die älteste SDL-Version
auf den Geräten, und läuft damit auch mit neueren.

```sh
tools/setup-cross.sh   # lädt zig, SDL 2.0.10 (Debian-Archiv) und Testbibliotheken nach cross/
make native            # Testfassung für den Rechner (braucht SDL2-Entwicklerdateien)
make port              # dist/dauerwelle-<version>-PortMaster.zip
```

`setup-cross.sh` braucht `uv`, `curl`, `ar`, `tar` und `make`. `make port`
nimmt die Schrift Noto Sans aus `/usr/share/fonts/noto/` (Paket `noto-fonts`
unter Arch, sonst Pfad im Makefile anpassen).

Am Rechner steuert die Tastatur: Pfeile, Enter/Leertaste = A, Esc = START,
m oder Rücktaste = SELECT, Bild↑/Bild↓ = L1/R1, Pos1/Ende = L2/R2, q beendet. Über Umgebungsvariablen lässt sich alles ohne Gerät
testen: `DW_MUSIC`, `DW_DATA`, `DW_WINDOW=640x480`, `DW_AUTOPLAY=datei`,
`DW_SEEK=s`, `DW_SCRIPT="30:DOWN,40:OK"`, `DW_SHOT=bild.bmp`,
`DW_EXIT_FRAME=n`. Mit `SDL_AUDIODRIVER=disk` schreibt SDL den Ton in eine
Datei; `tools/audiocheck.py` vergleicht sie mit einer Referenz aus ffmpeg.

## Lizenz

Dauerwelle steht unter der MIT-Lizenz, siehe [LICENSE](LICENSE). Mitgelieferte
Bibliotheken anderer Autoren und die Schrift: siehe
[THIRD_PARTY.md](THIRD_PARTY.md).
