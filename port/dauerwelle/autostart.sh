#!/bin/bash
# Dauerwelle-Autostart – wird beim Einschalten vom Startskript der Konsole
# (/usr/bin/emulationstation/emulationstation.sh) aufgerufen, bevor das
# Spielemenü startet. Nach dem Beenden von Dauerwelle geht es ganz normal
# ins Menü weiter, auch wenn Dauerwelle abstürzt.
#
# Abschalten: in Dauerwelle unter Einstellungen „Autostart beim Einschalten“
# auf „aus“ stellen (schreibt autostart=0 in data/einstellungen.txt).

DIR="/roms/ports/dauerwelle"
CFG="$DIR/data/einstellungen.txt"
MARK="/tmp/dauerwelle-autostart"   # /tmp wird bei jedem Start geleert

[ -f /roms/ports/dauerwelle.sh ] && [ -f "$DIR/dauerwelle.aarch64" ] || exit 0
grep -q '^autostart=0' "$CFG" 2> /dev/null && exit 0
# Nur einmal pro Einschalten: startet das Menü nach einem Absturz neu,
# kommt Dauerwelle nicht noch einmal.
[ -e "$MARK" ] && exit 0
touch "$MARK"

# Startvideo/Startbild wie vor dem Menü beenden, damit der Bildschirm frei ist.
[ -x /usr/local/bin/boot_video_delay.sh ] && /usr/local/bin/boot_video_delay.sh
sudo /bin/plymouth quit > /dev/null 2>&1

# Genau so starten wie das Menü einen Port startet (Ports-Eintrag in es_systems.cfg).
cd /roms/ports
sudo perfmax performance /roms/ports/dauerwelle.sh
nice -n -19 /usr/local/bin/AltSDL.sh /bin/bash /roms/ports/dauerwelle.sh
sudo perfnorm
exit 0
