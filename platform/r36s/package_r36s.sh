#!/bin/bash
# package_r36s.sh — genera lo zip di distribuzione per R36S/ArkOS.
#
# A differenza di deploy_r36s.sh (che aggiorna il TUO dispositivo via SSH),
# questo script produce l'archivio da distribuire agli utenti finali: uno
# zip che rispecchia la root della SD card, pronto per essere estratto li'
# sopra (via lettore SD/PC o rete) — niente terminale, niente SSH richiesti
# lato utente. Contiene SEMPRE romfs/ aggiornato (niente staleness per chi
# scarica una release nuova, a differenza dei deploy incrementali via SSH).
#
# Uso: ./package_r36s.sh          -> layout legacy (home/ + roms/tools + roms/ports)
#      ./package_r36s.sh --port   -> pacchetto unico formato port
#                         (roms/ports/OpenHomeNX.sh + roms/ports/openhomenx/):
#                         una sola cartella dati, migrazione automatica dal
#                         layout legacy al primo avvio (vedi main.cpp).
# Output: dist/OpenHomeNX-r36s-vX.Y.Z.zip | dist/OpenHomeNX-port-vX.Y.Z.zip
set -e
cd "$(dirname "$0")"

PORT=0
if [ "$1" = "--port" ]; then PORT=1; shift; fi

TOPDIR="$(pwd)"
PROJ="$(cd ../.. && pwd)"
PKG="$TOPDIR/build/pkg"

echo "==> clean build R36S"
rm -rf "$TOPDIR/build-r36s" "$TOPDIR/OpenHomeNX"
make r36s

BIN="$TOPDIR/OpenHomeNX.stripped"
[ -f "$BIN" ] || BIN="$TOPDIR/OpenHomeNX" # fallback: mai fallire per lo strip
[ -f "$BIN" ] || { echo "Build fallita: $BIN non trovato"; exit 1; }

VERSION="$(grep -m1 '^APP_VERSION' "$PROJ/Makefile" | sed -E 's/^APP_VERSION[[:space:]]*:=[[:space:]]*//')"
[ -n "$VERSION" ] || { echo "APP_VERSION non trovata in $PROJ/Makefile"; exit 1; }

echo "==> stage layout SD (v$VERSION)"
rm -rf "$PKG"
OUT_DIR="$PROJ/dist"
if [ "$PORT" = "1" ]; then
  # Pacchetto unico: tutto sotto roms/ports/openhomenx, launcher .sh accanto.
  mkdir -p "$PKG/roms/ports/openhomenx"
  cp "$BIN" "$PKG/roms/ports/openhomenx/OpenHomeNX"
  cp -R "$PROJ/romfs" "$PKG/roms/ports/openhomenx/romfs"
  cp "$PROJ/tools/OpenHomeNX.sh" "$PKG/roms/ports/OpenHomeNX.sh"
  cp "$TOPDIR/port-meta/port.json" "$TOPDIR/port-meta/README.md" "$PKG/roms/ports/openhomenx/"
  cp "$PROJ/romfs/splash.png" "$PKG/roms/ports/openhomenx/screenshot.png"
  # Copertina verticale (512x656) per lo scaffale Ports di ZyperOS: la legge da
  # roms/ports/.media/<nome script>.png. Cartella nascosta: dArkOS la ignora.
  mkdir -p "$PKG/roms/ports/.media"
  cp "$TOPDIR/port-meta/zyperos-cover.png" "$PKG/roms/ports/.media/OpenHomeNX.png"
  # Versione installata: la legge R36S Store (anche se l'app si aggiorna da sola
  # con unzip -o, il file viaggia nello stesso zip e si aggiorna con lei).
  printf '%s\n' "$VERSION" > "$PKG/roms/ports/openhomenx/version.txt"
  chmod +x "$PKG/roms/ports/openhomenx/OpenHomeNX" "$PKG/roms/ports/OpenHomeNX.sh"
  OUT_ZIP="$OUT_DIR/OpenHomeNX-port-v$VERSION.zip"
else
  mkdir -p "$PKG/home/ark/OpenHomeNX" "$PKG/roms/tools" "$PKG/roms/ports/OpenHomeNX"
  cp "$BIN" "$PKG/home/ark/OpenHomeNX/OpenHomeNX"
  cp -R "$PROJ/romfs" "$PKG/home/ark/OpenHomeNX/romfs"
  cp "$PROJ/tools/OpenHomeNX.sh" "$PKG/roms/tools/OpenHomeNX.sh"
  cp "$PROJ/tools/OpenHomeNX.sh" "$PKG/roms/ports/OpenHomeNX/OpenHomeNX.sh"
  chmod +x "$PKG/home/ark/OpenHomeNX/OpenHomeNX" "$PKG/roms/tools/OpenHomeNX.sh" "$PKG/roms/ports/OpenHomeNX/OpenHomeNX.sh"
  OUT_ZIP="$OUT_DIR/OpenHomeNX-r36s-v$VERSION.zip"
fi
mkdir -p "$OUT_DIR"
rm -f "$OUT_ZIP"

echo "==> zip -> $OUT_ZIP"
if [ "$PORT" = "1" ]; then
  (cd "$PKG" && zip -rq "$OUT_ZIP" roms)
else
  (cd "$PKG" && zip -rq "$OUT_ZIP" home roms)
fi

rm -rf "$PKG"
echo "==> fatto: $OUT_ZIP ($(du -h "$OUT_ZIP" | cut -f1))"
echo "Estrarre sulla root della SD card ArkOS (unisce le cartelle esistenti)."
