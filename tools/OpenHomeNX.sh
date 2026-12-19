#!/bin/bash
# OpenHomeNX.sh — avvio OpenHomeNX su ArkOS/R36S (Port nativo).
#
# Su ArkOS, i port SDL2 non richiedono systemctl stop: EmulationStation
# si mette in pausa automaticamente quando lancia questo script e riprende
# il controllo non appena ./OpenHomeNX termina.
set -e

# Ambiente: dArkOS (default, invariato) oppure ZyperOS (/mnt/SDCARD/ZyperOS).
# Un solo pacchetto per entrambi: tutto cio' che cambia passa da $ZYPER.
ZYPER=0
if [ -d /mnt/SDCARD/ZyperOS ]; then ZYPER=1; fi

if [ "$ZYPER" = 1 ]; then
  # ZyperOS: HOME lo da' il suo launch.sh ($USERDATA_PATH); /home/ark non esiste.
  if [ -z "${HOME:-}" ]; then export HOME="${USERDATA_PATH:-/tmp}"; fi
  # Un trasferimento via Wi-Fi/USB non conserva il permesso di esecuzione.
  chmod 755 "$(dirname "$(readlink -f "$0")")/openhomenx/OpenHomeNX" 2>/dev/null || true
else
  export HOME=/home/ark
fi
# Dir dati location-aware: formato port unico (OpenHomeNX.sh in /roms/ports/
# con dati in openhomenx/ accanto) prima, installazione legacy poi. Risolvere
# rispetto alla posizione dello script copre anche SD2 (/roms2/ports).
HERE="$(dirname "$(readlink -f "$0")")"
if [ -x "$HERE/openhomenx/OpenHomeNX" ]; then
  cd "$HERE/openhomenx"
else
  cd /home/ark/OpenHomeNX
fi

# Env SDL
export SDL_VIDEODRIVER=kmsdrm
if [ "$ZYPER" = 1 ]; then
  # ZyperOS: il suo SDL e' patchato e vede gia' il pad, ma la mappatura dei
  # tasti sta in portmaster/device.txt (PM_SDL_LINE; A = BTN_EAST). Niente
  # PortMaster ne' gptokeyb: l'app usa SDL_GameController, basta la riga.
  # Riga vuota = vale la mappatura di default di SDL.
  L=""
  if [ -r /mnt/SDCARD/ZyperOS/portmaster/device.txt ]; then
    L=$( . /mnt/SDCARD/ZyperOS/portmaster/device.txt >/dev/null 2>&1; printf '%s' "${PM_SDL_LINE:-}" ) || L=""
  fi
  printf '%s\n' "$L" > /tmp/gamecontrollerdb.txt
  export SDL_GAMECONTROLLERCONFIG_FILE=/tmp/gamecontrollerdb.txt
  # Log leggibile da fuori (stderr dell'app: "ohnx: ..."), tenuto piccolo.
  if [ -f run.log ] && [ "$(wc -c < run.log)" -gt 262144 ]; then : > run.log; fi
else
  # Driver GPU Mali (R36S dArkOS)
  export SDL_VIDEO_EGL_DRIVER=libmali.so
fi

# Loop launcher: quando l'app esce, distingue i tre casi.
#  - l'app ha avviato un gioco (fork di RetroArch, poi esce): aspetta che
#    RetroArch finisca e RILANCIA l'app (si torna al menu dell'app, non a ES);
#  - l'app ha installato un aggiornamento (exit 42): rilancia UNA volta sola
#    (contatore anti-loop: se la nuova build riesce subito 42 di nuovo, non
#    si ripete all'infinito);
#  - l'utente ha chiuso l'app senza lanciare giochi: esce dal loop -> ES riprende.
relaunched=0
while true; do
  rc=0
  if [ "$ZYPER" = 1 ]; then
    ./OpenHomeNX >> run.log 2>&1 || rc=$?
  else
    ./OpenHomeNX || rc=$?
  fi

  if [ $rc -eq 42 ] && [ $relaunched -eq 0 ]; then
    relaunched=1
    sleep 2
    continue
  fi

  # ZyperOS: nessun RetroArch da attendere (i giochi li lancia il suo menu),
  # a fine app si torna direttamente al launcher di ZyperOS.
  if [ "$ZYPER" = 1 ]; then break; fi

  # RetroArch impiega qualche secondo a partire (sh + caricamento core
  # e rom da SD): un solo pgrep subito dopo l'uscita lo manca, ES riprende
  # e i due restano attivi insieme lottando per il display. Aspetta fino
  # a 10s prima di decidere che non parte.
  tries=0
  while ! pgrep -x retroarch >/dev/null 2>&1 && [ $tries -lt 10 ]; do
    sleep 1
    tries=$((tries + 1))
  done
  if pgrep -x retroarch >/dev/null 2>&1; then
    # Attesa SENZA timeout: una sessione di gioco dura ore, un cap (prima
    # 120s) faceva rilanciare l'app mentre l'emulatore girava ancora.
    while pgrep -x retroarch >/dev/null 2>&1; do sleep 1; done
    sleep 2
    continue
  fi
  break
done; exit 0  # stessa riga: se un aggiornamento interno riscrive questo script mentre gira, la shell non legge altro
