#pragma once
// Legge dove RetroArch mette i save (*.srm) su R36S/ArkOS.
//
// Regola ufficiale (retroarch.cfg skeleton + man): `savefile_directory`
// valorizzato = quella cartella (nome file = basename ROM + .srm);
// vuoto/commentato = stessa cartella della ROM. Vale l'ULTIMA occorrenza
// non commentata (RetroArch riscrive il file duplicando le righe).
// Su Switch (e ovunque non-Linux) ritorna sempre "".
#include <string>

// Dir assoluta con trailing '/' se impostata, "" se default (dir ROM).
// Una sola lettura per sessione (cache), mai fatale: se il cfg manca o non
// si parse, "" e tutto resta come prima. Logga sempre l'esito.
std::string retroarchSaveDir();

// Cartella dove l'emulatore tiene il save di un sistema ("gba"/"gbc"/"gb"/"nds"),
// con '/' finale; "" se i save stanno accanto alle ROM.
//  - dArkOS: retroarchSaveDir() + <sys>/ (sort_savefiles_by_core_name).
//  - ZyperOS: /mnt/SDCARD/Saves/ piatta, uguale per tutti i sistemi.
// Unica fonte: non comporre mai "raDir + sys" a mano.
std::string retroarchSaveDirForSys(const std::string& sys);
