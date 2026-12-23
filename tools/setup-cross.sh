#!/bin/sh
# Richtet cross/ ein: aarch64-Compiler (zig cc) und SDL 2.0.10 zum Linken,
# dazu glibc + ein SDL ohne Grafik/Ton-Hardware für Tests unter qemu-aarch64.
# Braucht: uv, curl, ar (binutils), tar, make. Aufruf aus dem Projektordner.
set -eu
cd "$(dirname "$0")/.."
C="$PWD/cross"
mkdir -p "$C/debs" "$C/sdl" "$C/qemu-root" "$C/sdlsrc"

# 1) zig als Python-Paket in eigener Umgebung
[ -x "$C/zigenv/bin/python" ] || uv venv -q "$C/zigenv"
uv pip install -q --python "$C/zigenv/bin/python" "ziglang==0.17.1"
cat > "$C/zcc" <<'EOF'
#!/bin/sh
# aarch64-Cross-Compiler (zig cc), Ziel glibc 2.27 wie auf ArkOS/Ubuntu 19.10 ausreichend
exec "$(dirname "$0")/zigenv/bin/python" -m ziglang cc -target aarch64-linux-gnu.2.27 "$@"
EOF
cat > "$C/zar" <<'EOF'
#!/bin/sh
exec "$(dirname "$0")/zigenv/bin/python" -m ziglang ar "$@"
EOF
chmod +x "$C/zcc" "$C/zar"

# 2) SDL 2.0.10 (älteste SDL-Version auf den Geräten) aus dem Debian-Archiv
SNAP=https://snapshot.debian.org/archive/debian/20190920T025536Z/pool/main/libs/libsdl2
for p in libsdl2-2.0-0 libsdl2-dev; do
  [ -f "$C/debs/$p.deb" ] || curl -fsSL -o "$C/debs/$p.deb" "$SNAP/${p}_2.0.10%2Bdfsg1-1_arm64.deb"
done
for p in libsdl2-2.0-0 libsdl2-dev; do
  ar p "$C/debs/$p.deb" data.tar.xz | tar -xJ -C "$C/sdl"
done

# 3) Nur für Tests: glibc arm64 für qemu-aarch64 -L
[ -f "$C/debs/libc6.deb" ] || curl -fsSL -o "$C/debs/libc6.deb" \
  https://deb.debian.org/debian/pool/main/g/glibc/libc6_2.31-13+deb11u11_arm64.deb
ar p "$C/debs/libc6.deb" data.tar.xz | tar -xJ -C "$C/qemu-root"

# 4) Nur für Tests: SDL 2.0.10 mit Dummy-Bild und Disk-Ton (SDL_AUDIODRIVER=disk)
[ -f "$C/debs/SDL2-2.0.10.tar.gz" ] || curl -fsSL -o "$C/debs/SDL2-2.0.10.tar.gz" \
  https://www.libsdl.org/release/SDL2-2.0.10.tar.gz
tar -xzf "$C/debs/SDL2-2.0.10.tar.gz" -C "$C/sdlsrc"
cd "$C/sdlsrc/SDL2-2.0.10"
./configure --host=aarch64-linux-gnu CC="$C/zcc" AR="$C/zar" RANLIB=true \
  --prefix="$C/qemu-sdl" --disable-static --enable-shared \
  --disable-video-x11 --disable-video-wayland --disable-video-kmsdrm --disable-video-opengl \
  --disable-video-opengles --disable-video-opengles1 --disable-video-opengles2 --disable-video-vulkan \
  --disable-alsa --disable-pulseaudio --disable-jack --disable-esd --disable-arts --disable-nas \
  --disable-sndio --disable-libsamplerate --disable-dbus --disable-ime --disable-ibus --disable-fcitx \
  --disable-libudev --disable-video-rpi --disable-video-directfb --disable-fusionsound --disable-oss \
  > "$C/sdlsrc/configure.log"
make -j"$(nproc)" > "$C/sdlsrc/make.log"

echo "Fertig. Bauen: make port   Testen unter qemu:"
echo "  qemu-aarch64-static -L cross/qemu-root -E LD_LIBRARY_PATH=$C/sdlsrc/SDL2-2.0.10/build/.libs build/dauerwelle.aarch64"
