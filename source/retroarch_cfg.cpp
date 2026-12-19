// Vedi retroarch_cfg.h. Solo standard C++, niente SDL/libnx: compila
// identico su Switch, Linux e host (fuori Linux ritorna subito "").
#include "retroarch_cfg.h"
#include "platform_env.h"

#include <cstdio>
#include <cstdlib>

#ifdef OH_LINUX
#include "debug_log.h"

namespace {

// "$XDG_CONFIG_HOME sennò ~/.config", come fa RetroArch stesso.
std::string retroarchCfgPath() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0] != '\0')
        return std::string(xdg) + "/retroarch/retroarch.cfg";
    const char* home = std::getenv("HOME");
    if (!home || home[0] == '\0') home = "/home/ark";
    return std::string(home) + "/.config/retroarch/retroarch.cfg";
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

} // namespace
#endif

std::string retroarchSaveDir() {
#ifdef OH_LINUX
    // ZyperOS non ha RetroArch ne' retroarch.cfg: i save (<ROM>.srm) stanno
    // tutti in /mnt/SDCARD/Saves/ (verificato su launch.sh: --save $SAVES_PATH).
    if (PlatformEnv::isZyperOS()) return PlatformEnv::zyperSavesDir();
    // Cache di sessione: il cfg non cambia mentre giriamo (e se l'utente lo
    // tocca, basta riavviare l'app — come fa RetroArch stesso).
    static bool done = false;
    static std::string cached;
    if (done) return cached;
    done = true;

    std::string cfgPath = retroarchCfgPath();
    FILE* f = std::fopen(cfgPath.c_str(), "rb");
    if (!f) {
        DebugLog::line("retroarch: cfg assente (%s), save accanto alle ROM", cfgPath.c_str());
        return cached;
    }
    std::string found;
    char line[1024];
    while (std::fgets(line, sizeof(line), f)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        if (trim(s.substr(0, eq)) != "savefile_directory") continue;
        std::string v = trim(s.substr(eq + 1));
        // Togli una coppia di virgolette corrispondenti; "default" e vuoto
        // = dir ROM (documentato da libretro).
        if (v.size() >= 2 && v.front() == v.back() &&
            (v.front() == '"' || v.front() == '\'')) {
            v = v.substr(1, v.size() - 2);
        }
        if (!v.empty() && v != "default") found = v;
        else found.clear();
    }
    std::fclose(f);
    if (!found.empty()) {
        // Espandi ~ e rendi assoluto; trailing '/' per confronto diretto.
        if (found[0] == '~') {
            const char* home = std::getenv("HOME");
            found = std::string(home && home[0] ? home : "/home/ark") + found.substr(1);
        }
        if (found.back() != '/') found += '/';
        cached = found;
        DebugLog::line("retroarch: savefile_directory=%s (da %s)", cached.c_str(), cfgPath.c_str());
    } else {
        DebugLog::line("retroarch: savefile_directory vuoto/default (%s), save accanto alle ROM",
                       cfgPath.c_str());
    }
    return cached;
#else
    return "";
#endif
}

std::string retroarchSaveDirForSys(const std::string& sys) {
#ifdef OH_LINUX
    std::string raDir = retroarchSaveDir();
    if (raDir.empty()) return "";
    if (PlatformEnv::isZyperOS() || sys.empty()) return raDir; // piatta
    return raDir + sys + "/";
#else
    (void)sys;
    return "";
#endif
}
