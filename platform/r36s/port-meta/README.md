# OpenHomeNX (port R36S)

Gestore box/save/pokedex per i giochi Pokemon GB, GBC, GBA e NDS —
con cover 2D, backup automatici, galleria e sync di rete con Switch/PC.

## Installazione (pacchetto unico)

1. Estrai il contenuto dello zip sulla **root della SD** (unisce le
   cartelle esistenti, niente terminale/SSH).
2. Su EmulationStation vai in **Ports → OpenHomeNX**.

Tutto vive in `/roms/ports/openhomenx/` (binario, `romfs/`, banche,
`settings.cfg`): una sola cartella da copiare o cancellare.

## Aggiornamento da installazione precedente

Se avevi la versione vecchia (`/home/ark/OpenHomeNX`), al primo avvio
banche e impostazioni migrano da sole nella nuova cartella; i launcher
vecchi vengono rimossi. La cartella vecchia resta come backup, la puoi
cancellare a mano quando vuoi.

## Note

- Serve il Wi-Fi (dongle USB) solo per cover art, sync e aggiornamenti.
- I save restano accanto alle ROM, mai toccati senza conferma.

Grazie a: pkHouse, PKHeX, OpenHome, PortMaster.
Licenza: GPL-2.0-or-later (vedi LICENSE in repo).
