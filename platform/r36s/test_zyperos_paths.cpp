// Test dei percorsi per ambiente (dArkOS / ZyperOS). Si compila coi .o della
// build R36S (tutto tranne main.o) e gira in qualunque Linux aarch64:
//   OHNX_ENV=zyperos ./test_zyperos_paths   (oppure darkos)
// Non serve schermo. Stampa PASS/FAIL per riga, exit 1 se qualcuna fallisce.
#include "platform_env.h"
#include "path_utils.h"
#include "retroarch_cfg.h"
#include "emulator.h"
#include "import_paths.h"
#include "save_filesync.h"
#include "game_type.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static int g_fail = 0;
static void check(const char* what, const std::string& got, const std::string& want) {
    bool ok = (got == want);
    std::printf("%s %-46s got='%s'%s\n", ok ? "PASS" : "FAIL", what, got.c_str(),
                ok ? "" : (" want='" + want + "'").c_str());
    if (!ok) g_fail++;
}

int main(int argc, char** argv) {
    bool z = PlatformEnv::isZyperOS();
    std::printf("ambiente: %s\n", z ? "zyperos" : "darkos");
    const std::string romRoot  = z ? "/mnt/SDCARD/Roms/" : "/roms/";
    const std::string gbaDir   = z ? "/mnt/SDCARD/Roms/Game Boy Advance/" : "/roms/gba/";
    const std::string gbcDir   = z ? "/mnt/SDCARD/Roms/Game Boy Color/" : "/roms/gbc/";
    const std::string gbDir    = z ? "/mnt/SDCARD/Roms/Game Boy/" : "/roms/gb/";

    check("romsDir()", romsDir(), romRoot);
    check("romDirForSys(gba)", PlatformEnv::romDirForSys("gba"), gbaDir);
    check("romDirForSys(gbc)", PlatformEnv::romDirForSys("gbc"), gbcDir);
    check("romDirForSys(gb)",  PlatformEnv::romDirForSys("gb"),  gbDir);
    check("romDirForSys(\"\")", PlatformEnv::romDirForSys(""), romRoot);
    if (z) {
        check("retroarchSaveDir()", retroarchSaveDir(), "/mnt/SDCARD/Saves/");
        check("retroarchSaveDirForSys(gba)", retroarchSaveDirForSys("gba"), "/mnt/SDCARD/Saves/");
        check("retroarchSaveDirForSys(gb)", retroarchSaveDirForSys("gb"), "/mnt/SDCARD/Saves/");
        check("findMgba() (nessun emulatore)", Emulator::findMgba(), "");
    } else {
        std::string ra = retroarchSaveDir();
        check("retroarchSaveDirForSys(gba)", retroarchSaveDirForSys("gba"), ra.empty() ? "" : ra + "gba/");
        check("retroarchSaveDirForSys(\"\")", retroarchSaveDirForSys(""), ra);
    }
    check("sysFromZyperFolderLower(game boy advance)",
          PlatformEnv::sysFromZyperFolderLower("game boy advance"), "gba");
    check("sysFromZyperFolderLower(roms)", PlatformEnv::sysFromZyperFolderLower("roms"), "");

    // Import paths: devono contenere le tre cartelle ROM dell'ambiente.
    std::string base = argc > 1 ? argv[1] : "/tmp/ohnx_test_base/";
    ensureDir(base);
    auto paths = loadImportPaths(base);
    for (const std::string& d : { gbaDir, gbcDir, gbDir }) {
        std::string noSlash = d.substr(0, d.size() - 1);
        bool found = false;
        for (auto& e : paths) if (e.path == noSlash) found = true;
        check(("import path " + noSlash).c_str(), found ? "presente" : "ASSENTE", "presente");
    }
    if (z) {
        bool leak = false;
        for (auto& e : paths) if (e.path.rfind("/roms", 0) == 0) leak = true;
        check("nessun path /roms su ZyperOS", leak ? "c'e'" : "nessuno", "nessuno");
    }

    // ROM accanto/sotto: save "Pokemon Test.srm" in dir save, ROM nella dir ROM.
    std::string saveDir = z ? "/mnt/SDCARD/Saves/" : (retroarchSaveDirForSys("gba").empty() ? gbaDir : retroarchSaveDirForSys("gba"));
    ensureDir(gbaDir); ensureDir(saveDir);
    std::string rom = gbaDir + "Pokemon Test.gba", sav = saveDir + "Pokemon Test.srm";
    { FILE* f = fopen(rom.c_str(), "wb"); fputs("x", f); fclose(f); }
    { FILE* f = fopen(sav.c_str(), "wb"); fputs("y", f); fclose(f); }
    check("findRomForSave(FR, save in dir save)", Emulator::findRomForSave(sav, GameType::FR), rom);
    check("findRomForSave(RUBY, save in dir save)", Emulator::findRomForSave(sav, GameType::RUBY), rom);
    std::remove(rom.c_str()); std::remove(sav.c_str());
    check("findRomForSave senza ROM", Emulator::findRomForSave(sav, GameType::FR), "");

    // Il sync non deve fare danni (su Zyper e' un no-op).
    syncRomsSavesToRetroarch();
    std::printf("%s\n", g_fail ? "RISULTATO: FALLITO" : "RISULTATO: tutto ok");
    return g_fail ? 1 : 0;
}
