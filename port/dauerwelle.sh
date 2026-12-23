#!/bin/bash
# PORTMASTER: dauerwelle.zip, dauerwelle.sh
# Dauerwelle – Musikplayer mit Wellenform für lange WAV-Dateien.

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}
if [ -d "/opt/system/Tools/PortMaster/" ]; then controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then controlfolder="$XDG_DATA_HOME/PortMaster"
else controlfolder="/roms/ports/PortMaster"; fi

source "$controlfolder/control.txt"
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR="/$directory/ports/dauerwelle"
BINARY="dauerwelle.aarch64"
cd "$GAMEDIR" || exit 1
> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1
echo "== Dauerwelle == $(date)"
echo "CFW=${CFW_NAME} ${CFW_VERSION} Gerät=${DEVICE_NAME} Bild=${DISPLAY_WIDTH}x${DISPLAY_HEIGHT} Arch=${DEVICE_ARCH}"

# Eigene Einstellungen (Musikordner, Tastenbelegung, Fehlersuche)
[ -f "$GAMEDIR/pad.conf" ] && { set -a; . "$GAMEDIR/pad.conf"; set +a; }

export DW_MUSIC="${DW_MUSIC:-/$directory/music}"
export DW_DATA="$GAMEDIR/data"
export DW_FONT_DIR="$GAMEDIR"
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
mkdir -p "$DW_DATA" "$DW_MUSIC"
[ -n "$LD_PRELOAD" ] && echo "LD_PRELOAD=$LD_PRELOAD"

$ESUDO chmod +x "$GAMEDIR/$BINARY"

# gptokeyb nur als Notaus (SELECT+START); alle Tasten sind darin unbelegt.
if [ -n "$GPTOKEYB" ]; then
  $GPTOKEYB "$BINARY" -c "$GAMEDIR/dauerwelle.gptk" > /dev/null 2>&1 &
fi
type pm_platform_helper > /dev/null 2>&1 && pm_platform_helper "$GAMEDIR/$BINARY"

./"$BINARY"
echo "Dauerwelle beendet mit Code $?"

$ESUDO kill -9 $(pidof gptokeyb) > /dev/null 2>&1
type pm_finish > /dev/null 2>&1 && pm_finish
printf "\033c" > /dev/tty0 2> /dev/null
