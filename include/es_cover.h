#pragma once
#include <string>

// Copertina della port in EmulationStation (R36S/ArkOS).
//
// ES mostra i port leggendo /roms/ports/gamelist.xml: il file e' UNICO e
// condiviso fra tutte le port (ES ci tiene playcount/lastplayed di ognuna),
// quindi mai sovrascritture totali: solo merge chirurgico della nostra voce
// (<path>./OpenHomeNX.sh</path>), che preleva <image> SOLO se manca — un
// eventuale <image> gia' presente (scraper o scelta utente) vince.
//
// L'immagine e' lo splash di boot (romfs/splash.png): un solo asset, zero
// copie nel repo. Copiata in images/ SOLO se assente (custom utente vince).
//
// Idempotente ed economico: pensato per girare a OGNI avvio (auto-riparante
// se uno scrape ES riscrive la gamelist), no-op immediato se tutto c'e'.
// Scrive in modo atomico (tmp -> rename) con backup .bak pre-overwrite.
//
// Solo OH_LINUX: altrove questa unit e' un no-op vuoto (header senza corpo).
#ifdef OH_LINUX

void esCoverEnsure(const std::string& basePath);

#endif
