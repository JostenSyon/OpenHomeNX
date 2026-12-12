#!/bin/bash
# publish.sh — pubblica su GitHub la versione gia' costruita in dist/, con
# TUTTI i formati che ci servono in un colpo solo:
#
#   OpenHomeNX.nro                  autoupdater Switch   (latest.json)
#   OpenHomeNX-port-v<ver>.zip      autoupdater R36S     (latest-r36s.json)
#   manifest.json                   R36S Store
#   latest.json / latest-r36s.json  manifest dei due autoupdater
#
# Prima di toccare GitHub controlla che dist/ sia coerente (nessuna riedizione
# di versione/hash: quelli si scrivono solo dalle build, vedi release*.sh) e
# fa girare il validatore dello Store sullo zip vero.
#
# Uso:
#   ./publish.sh                 -> dry-run: stampa cosa caricherebbe e esce
#   ./publish.sh --prerelease    -> pubblica come pre-release (canale beta)
#   ./publish.sh --stable        -> pubblica come release stabile (Latest)
#   ./publish.sh ... --allow-debug   -> consente anche una build debug (sconsigliato)
#   ./publish.sh ... --notes FILE    -> note scritte a mano invece del log git
#   ./publish.sh ... --store DIR     -> copia anche il manifest nel repo dello Store
#                                       (DIR/apps/openhomenx/manifest.json)
#
# Niente push di git: si crea solo la Release (che crea il tag sul remoto).
set -e
cd "$(dirname "$0")"

die() { echo "ERRORE: $*"; exit 1; }

MODE=""
ALLOW_DEBUG=0
STORE_DIR=""
NOTES_FILE=""
while [ $# -gt 0 ]; do
  case "$1" in
    --prerelease) MODE="prerelease"; shift ;;
    --stable)     MODE="stable"; shift ;;
    --allow-debug) ALLOW_DEBUG=1; shift ;;
    --store)      STORE_DIR="${2:-}"; [ -n "$STORE_DIR" ] || die "--store vuole una directory"; shift 2 ;;
    --notes)      NOTES_FILE="${2:-}"; [ -f "$NOTES_FILE" ] || die "--notes: file non trovato: $NOTES_FILE"; shift 2 ;;
    -h|--help)    sed -n '2,28p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "opzione sconosciuta: $1 (vedi --help)"; exit 2 ;;
  esac
done

VERSION="$(grep -m1 '^APP_VERSION' Makefile | sed -E 's/^APP_VERSION[[:space:]]*:=[[:space:]]*//')"
[ -n "$VERSION" ] || { echo "APP_VERSION non trovata nel Makefile"; exit 1; }
TAG="v$VERSION"
NRO="dist/OpenHomeNX.nro"
ZIP="dist/OpenHomeNX-port-$TAG.zip"
MAN="dist/manifest.json"
LATEST_SW="dist/latest.json"
LATEST_R36S="dist/latest-r36s.json"

# --- 1) file presenti -------------------------------------------------------
for f in "$NRO" "$ZIP" "$MAN" "$LATEST_SW" "$LATEST_R36S"; do
  [ -f "$f" ] || die "manca $f (lancia ./release.sh release && ./release_r36s.sh)"
done

# --- 2) variante + coerenza versione/hash ------------------------------------
VARIANT="$(cat dist/variant.txt 2>/dev/null || echo sconosciuta)"
if [ "$VARIANT" != "release" ] && [ "$ALLOW_DEBUG" -ne 1 ]; then
  die "dist/variant.txt = '$VARIANT': si pubblica solo la variante release (override: --allow-debug)"
fi

json_str() { # json_str <file> <chiave>
  python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$1" "$2"
}

for f in "$LATEST_SW" "$LATEST_R36S" "$MAN"; do
  v="$(json_str "$f" version)"
  [ "$v" = "$VERSION" ] || die "$f ha version=$v, il Makefile dice $VERSION (rifai le build)"
done

SHA_NRO="$(shasum -a 256 "$NRO" | cut -d' ' -f1)"
SHA_ZIP="$(shasum -a 256 "$ZIP" | cut -d' ' -f1)"
[ "$SHA_NRO" = "$(json_str "$LATEST_SW" sha256)" ] || die "latest.json non corrisponde al .nro in dist/"
[ "$SHA_ZIP" = "$(json_str "$LATEST_R36S" sha256)" ] || die "latest-r36s.json non corrisponde allo zip"
[ "$SHA_ZIP" = "$(json_str "$MAN" sha256)" ] || die "manifest.json non corrisponde allo zip"

# Il manifest dello zip port deve puntare alla release di QUESTA versione.
URL="$(json_str "$MAN" url)"
[ "$URL" = "https://github.com/JostenSyon/OpenHomeNX/releases/download/$TAG/OpenHomeNX-port-$TAG.zip" ] \
  || die "manifest.json punta a $URL invece che a $TAG"

# --- 3) validatore dello Store sullo zip vero -------------------------------
# Il validatore vuole l'URL http://127.0.0.1 e una cartella col nome dell'id:
# si serve dist/ su una porta libera, si valida un manifest temporaneo, si chiude.
PORT="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')"
TMPD="$(mktemp -d)"
trap 'if [ -n "${SRV_PID:-}" ]; then kill "$SRV_PID" 2>/dev/null || true; wait "$SRV_PID" 2>/dev/null || true; fi; rm -rf "$TMPD"' EXIT
mkdir -p "$TMPD/openhomenx"
python3 -c 'import json,sys; m=json.load(open(sys.argv[1])); m["url"]=sys.argv[3]; json.dump(m,open(sys.argv[2],"w"),indent=2)' \
  "$MAN" "$TMPD/openhomenx/manifest.json" "http://127.0.0.1:$PORT/OpenHomeNX-port-$TAG.zip"
( cd dist && python3 -m http.server "$PORT" --bind 127.0.0.1 > /dev/null 2>&1 ) &
SRV_PID=$!
for _ in $(seq 1 40); do
  python3 -c 'import urllib.request,sys; urllib.request.urlopen(sys.argv[1], timeout=1).read(1)' \
    "http://127.0.0.1:$PORT/latest.json" 2>/dev/null && break
  sleep 0.25
done
R36S_ALLOW_LOCAL=1 python3 r36s-store/validate.py "$TMPD/openhomenx/manifest.json" \
  || die "validatore Store fallito: non pubblico"
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
SRV_PID=""

# --- 4) gia' pubblicata? ----------------------------------------------------
if gh release view "$TAG" > /dev/null 2>&1; then
  die "la release $TAG esiste gia' su GitHub (una versione pubblicata non si riscrive: bump APP_VERSION)"
fi

NOTES="$TMPD/notes.md"
if [ -n "$NOTES_FILE" ]; then
  cp "$NOTES_FILE" "$NOTES"
else
  PREV="$(git describe --tags --abbrev=0 2>/dev/null || true)"
  {
    echo "OpenHomeNX $VERSION"
    echo
    if [ -n "$PREV" ]; then
      git log --no-merges --pretty='- %s' "$PREV"..HEAD
    else
      git log --no-merges --pretty='- %s' -20
    fi
  } > "$NOTES"
fi

echo ""
echo "==> $TAG  ($([ -n "$MODE" ] && [ "$MODE" = stable ] && echo "release stabile" || echo "pre-release"))"
echo "    nro    $NRO   $SHA_NRO"
echo "    zip    $ZIP   $SHA_ZIP"
echo "    store  $MAN"
[ -n "$STORE_DIR" ] && echo "    store repo: $STORE_DIR/apps/openhomenx/manifest.json"
echo "    note:"; sed 's/^/      /' "$NOTES"
echo ""

if [ -z "$MODE" ]; then
  echo "dry-run: niente pubblicato. Usa --prerelease o --stable."
  exit 0
fi

# --target HEAD: senza, gh tagga il branch di default e la release finirebbe
# su un commit che non contiene nemmeno il codice dei binari allegati.
ARGS=(--title "OpenHomeNX $TAG" --notes-file "$NOTES" --target "$(git rev-parse HEAD)")
if [ "$MODE" = "prerelease" ]; then ARGS+=(--prerelease); fi

gh release create "$TAG" "${ARGS[@]}" \
  "$NRO" "$ZIP" "$LATEST_SW" "$LATEST_R36S" "$MAN"

if [ -n "$STORE_DIR" ]; then
  DEST="$STORE_DIR/apps/openhomenx"
  mkdir -p "$DEST"
  cp "$MAN" "$DEST/manifest.json"
  echo "manifest Store aggiornato in $DEST/manifest.json (commit/push a te)"
fi

echo ""
gh release view "$TAG" --json tagName,isPrerelease,assets \
  -q '"pubblicata \(.tagName) prerelease=\(.isPrerelease)", (.assets[] | "  \(.name) \(.size)")'
