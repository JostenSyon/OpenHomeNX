#!/bin/bash
# OpenHomeNX.sh — avvio OpenHomeNX su ArkOS/R36S (Port nativo).
#
# Su ArkOS, i port SDL2 non richiedono systemctl stop: EmulationStation
# si mette in pausa automaticamente quando lancia questo script e riprende
# il controllo non appena ./OpenHomeNX termina.
set -e

export HOME=/home/ark
# Dir dati location-aware: formato port unico (OpenHomeNX.sh in /roms/ports/
# con dati in openhomenx/ accanto) prima, installazione legacy poi. Risolvere
# rispetto alla posizione dello script copre anche SD2 (/roms2/ports).
HERE="$(dirname "$(readlink -f "$0")")"
if [ -x "$HERE/openhomenx/OpenHomeNX" ]; then
  cd "$HERE/openhomenx"
else
  cd /home/ark/OpenHomeNX
fi

# Env SDL per il driver GPU Mali (R36S)
export SDL_VIDEODRIVER=kmsdrm
export SDL_VIDEO_EGL_DRIVER=libmali.so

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
  ./OpenHomeNX || rc=$?

  if [ $rc -eq 42 ] && [ $relaunched -eq 0 ]; then
    relaunched=1
    sleep 2
    continue
  fi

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
done