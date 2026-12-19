#pragma once
// Ambiente R36S: dArkOS (default, invariato) oppure ZyperOS.
//
// Un solo pacchetto gira su entrambi; l'ambiente si riconosce a runtime.
// Tutti i percorsi che dipendono dal sistema (ROM, salvataggi, emulatore)
// passano da qui: mai letterali "/roms/..." sparsi nel codice.
//
//   dArkOS   ROM  /roms/<gba|gbc|gb|nds>/        save RetroArch (retroarch.cfg)
//   ZyperOS  ROM  /mnt/SDCARD/Roms/<Nome esteso>/  save piatti in /mnt/SDCARD/Saves/
//            (<nome ROM>.srm, tutti i sistemi nella stessa cartella)
//
// Fuori da OH_LINUX (Switch) isZyperOS() e' sempre false.
//
// Per provare l'altro ramo senza la console: OHNX_ENV=zyperos|darkos.
#include <string>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

namespace PlatformEnv {

constexpr const char* kZyperRoot = "/mnt/SDCARD/";

inline bool isZyperOS() {
#ifdef OH_LINUX
    static const int cached = []() {
        const char* ov = std::getenv("OHNX_ENV");
        if (ov && ov[0] != '\0') return std::strcmp(ov, "zyperos") == 0 ? 1 : 0;
        struct stat st;
        return (stat("/mnt/SDCARD/ZyperOS", &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
    }();
    return cached == 1;
#else
    return false;
#endif
}

// Nome della cartella ROM del sistema ("gba"/"gbc"/"gb"/"nds") su ZyperOS.
// "" se il sistema non e' mappato.
inline const char* zyperRomFolder(const std::string& sys) {
    if (sys == "gba") return "Game Boy Advance";
    if (sys == "gbc") return "Game Boy Color";
    if (sys == "gb")  return "Game Boy";
    if (sys == "nds") return "Nintendo DS";
    return "";
}

// Inverso, su nome cartella gia' in minuscolo: "game boy advance" -> "gba".
// "" se non e' una cartella ROM ZyperOS. Innocuo su dArkOS (nessuna cartella
// la' si chiama cosi').
inline const char* sysFromZyperFolderLower(const std::string& dirLower) {
    if (dirLower == "game boy advance") return "gba";
    if (dirLower == "game boy color")   return "gbc";
    if (dirLower == "game boy")         return "gb";
    if (dirLower == "nintendo ds")      return "nds";
    return "";
}

// Radice delle ROM, con '/' finale. Su Switch (non OH_LINUX) la SD: sdmc:/roms/.
inline std::string romsRoot() {
#ifdef OH_LINUX
    return isZyperOS() ? std::string(kZyperRoot) + "Roms/" : std::string("/roms/");
#else
    return "sdmc:/roms/";
#endif
}

// Cartella ROM di un sistema, con '/' finale. Sistema sconosciuto = radice.
inline std::string romDirForSys(const std::string& sys) {
    if (sys.empty()) return romsRoot();
    if (isZyperOS()) {
        const char* f = zyperRomFolder(sys);
        return f[0] ? std::string(kZyperRoot) + "Roms/" + f + "/" : romsRoot();
    }
    return romsRoot() + sys + "/";
}

// Cartella salvataggi di ZyperOS: piatta, un <nome ROM>.srm per gioco.
inline std::string zyperSavesDir() { return std::string(kZyperRoot) + "Saves/"; }

} // namespace PlatformEnv
