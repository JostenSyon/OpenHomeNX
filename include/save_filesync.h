#pragma once
// Save accanto alle ROM <-> cartella savefile di RetroArch (R36S/ArkOS).
//
// Problema: alcune versioni R36S lanciano l'emulatore interno con
// savefile_directory impostata in retroarch.cfg (es. ~/.config/retroarch/saves,
// sort_savefiles_by_core_name="true" -> subcartella per sistema, layout
// verificato su .33: saves/gba/<ROM>.srm). I save vecchi restano accanto alle
// ROM (/roms/gba/*.srm|.sav) e l'emulatore non li vede piu'.
//
// Per ora (fase osservazione): SOLO COPIA bidirezionale stile sync cartelle,
// vince il piu' recente (mtime), mai cancellazione, sempre log. Niente
// modifica ai save, niente rimozione, niente UI.
//
// Solo OH_LINUX: altrove questa unit e' un no-op vuoto (header senza corpo).
#ifdef OH_LINUX

void syncRomsSavesToRetroarch();

#endif
