# Dauerwelle – Musikplayer mit Wellenform für PortMaster-Handhelds
VERSION  := 0.2.1
SRC      := src/dauerwelle.c src/libs.c
CFLAGS   := -std=c11 -O2 -Wall -Wextra -Wno-unused-function -Wno-format-truncation -Ithird_party
SDLROOT  := cross/sdl/usr
ZCC      := cross/zcc
STAGE    := build/stage-dauerwelle-$(VERSION)

.PHONY: all native aarch64 port
all: native aarch64

# Testversion für den Rechner (gleicher Code, Tastatur statt Gamepad)
native: build/dauerwelle.x86_64
build/dauerwelle.x86_64: $(SRC) third_party/*.h
	@mkdir -p build
	gcc $(CFLAGS) $$(sdl2-config --cflags) $(SRC) -o $@ $$(sdl2-config --libs) -lm -pthread

# Gerätefassung: aarch64, gegen SDL 2.0.10 gelinkt (ältestes SDL auf den Geräten)
aarch64: build/dauerwelle.aarch64
build/dauerwelle.aarch64: $(SRC) third_party/*.h
	@mkdir -p build
	$(ZCC) $(CFLAGS) -mcpu=cortex_a35 -pthread -I$(SDLROOT)/include/SDL2 -D_REENTRANT $(SRC) -o $@ \
	  -L$(SDLROOT)/lib/aarch64-linux-gnu -lSDL2 -lm -Wl,--allow-shlib-undefined -s

# PortMaster-Paket: dist/dauerwelle-<version>-PortMaster.zip (Inhalt nach roms/ports/)
port: aarch64
	mkdir -p $(STAGE)/dauerwelle dist
	cp port/dauerwelle.sh $(STAGE)/
	cp port/dauerwelle/* $(STAGE)/dauerwelle/
	cp build/dauerwelle.aarch64 $(STAGE)/dauerwelle/
	cp /usr/share/fonts/noto/NotoSans-Regular.ttf /usr/share/fonts/noto/NotoSans-Bold.ttf $(STAGE)/dauerwelle/
	cp /usr/share/licenses/noto-fonts/LICENSE $(STAGE)/dauerwelle/LICENSE.NotoSans.txt
	cd $(STAGE) && zip -qr -FS ../../dist/dauerwelle-$(VERSION)-PortMaster.zip .
