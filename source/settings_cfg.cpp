#include "settings_cfg.h"
#include "path_utils.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <unordered_map>
#include <vector>

namespace Settings {
namespace {

std::string g_base;
bool g_inited = false;
std::unordered_map<std::string, std::string> g_kv;

std::string path() { return g_base + "settings.cfg"; }

void save() {
    std::ofstream o(path(), std::ios::trunc);
    if (!o.good()) return;
    for (const auto& kv : g_kv) o << kv.first << "=" << kv.second << "\n";
}

int getInt(const char* k, int def) {
    auto it = g_kv.find(k);
    if (it == g_kv.end() || it->second.empty()) return def;
    return std::atoi(it->second.c_str());
}
void setInt(const char* k, int v) {
    g_kv[k] = std::to_string(v);
    save();
}

std::string readLine(const std::string& p) {
    std::ifstream f(p);
    std::string s;
    if (f.good() && std::getline(f, s)) {
        if (!s.empty() && s.back() == '\r') s.pop_back();
        return s;
    }
    return "";
}
int readByte(const std::string& p, int def) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return def;
    uint8_t v = (uint8_t)def;
    if (std::fread(&v, 1, 1, f) != 1) v = (uint8_t)def;
    std::fclose(f);
    return v;
}

// Importa un legacy file in chiave key (solo se settings.cfg non esisteva).
// convert: 0 = esistenza->"1", 1 = byte grezzo, 2 = prima riga testo.
// Non cancella subito il file: lo aggiunge a toRemove, cancellato solo a
// migrazione completa e settings.cfg scritto (vedi migrate()).
void importLegacy(const std::string& file, const char* key, int convert,
                   std::vector<std::string>& toRemove) {
    std::string p = g_base + file;
    if (!fileExists(p)) return;
    if (convert == 0) {
        g_kv[key] = "1";
    } else if (convert == 1) {
        g_kv[key] = std::to_string(readByte(p, 0));
    } else {
        std::string v = readLine(p);
        if (!v.empty() || std::string(key) == "defaultuser") g_kv[key] = v;
    }
    toRemove.push_back(p);
}

void migrate() {
    std::vector<std::string> toRemove;
    importLegacy("theme.cfg", "theme", 1, toRemove);
    importLegacy("zoom.cfg", "zoom", 1, toRemove);
    importLegacy("gallery.cfg", "gallery_layout", 1, toRemove);
    importLegacy("crypto.cfg", "crypto", 1, toRemove);
    importLegacy("autocheck_usb.cfg", "autocheck_usb", 1, toRemove);
    importLegacy("launcher_prompt_seen.cfg", "launcher_seen", 0, toRemove);
    importLegacy("noled.cfg", "noled", 0, toRemove);
    importLegacy("language.txt", "language", 2, toRemove);
    importLegacy("defaultuser.txt", "defaultuser", 2, toRemove);
    importLegacy("quickmenu.txt", "quickmenu", 2, toRemove); // "1" o assente
    // quickmenu.txt contiene "1" quando on: normalizza a 0/1
    auto it = g_kv.find("quickmenu");
    if (it != g_kv.end()) it->second = (it->second == "1") ? "1" : "0";
    save();
    // Cancella i legacy SOLO dopo che settings.cfg e' stato scritto: se si
    // perde corrente a meta' migrazione, al prossimo boot i file non ancora
    // cancellati vengono semplicemente re-importati (idempotente) invece di
    // sparire in silenzio prima che il loro valore sia al sicuro altrove.
    for (const auto& p : toRemove) std::remove(p.c_str());
}

void parse() {
    g_kv.clear();
    std::ifstream f(path());
    if (!f.good()) return;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        g_kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
}

} // namespace

void init(const std::string& basePath) {
    if (g_inited && g_base == basePath) return;
    g_base = basePath;
    g_inited = true;
    g_kv.clear();
    if (!fileExists(path())) {
        migrate(); // importa legacy + scrive settings.cfg
    } else {
        parse();
    }
}

int themeIndex() { return getInt("theme", 0); }
void setThemeIndex(int v) { setInt("theme", v); }
int zoomGrow() { return getInt("zoom", 12); }
void setZoomGrow(int v) { setInt("zoom", v); }
int galleryLayout() { return getInt("gallery_layout", 1); }
void setGalleryLayout(int v) { setInt("gallery_layout", v); }
int cryptoEngine() { return getInt("crypto", 1); }
void setCryptoEngine(int v) { setInt("crypto", v); }
bool autoCheckUsb() { return getInt("autocheck_usb", 0) != 0; }
void setAutoCheckUsb(bool v) { setInt("autocheck_usb", v ? 1 : 0); }
bool launcherSeen() { return getInt("launcher_seen", 0) != 0; }
void setLauncherSeen() { setInt("launcher_seen", 1); }
bool noLed() { return getInt("noled", 0) != 0; }
std::string language() {
    auto it = g_kv.find("language");
    return (it == g_kv.end()) ? "" : it->second; // "" = mai scelta -> sistema
}
void setLanguage(const std::string& v) {
    g_kv["language"] = v;
    save();
}
std::string defaultUser() {
    auto it = g_kv.find("defaultuser");
    return (it == g_kv.end()) ? "" : it->second;
}
void setDefaultUser(const std::string& v) {
    g_kv["defaultuser"] = v;
    save();
}
bool quickMenu() { return getInt("quickmenu", 0) != 0; }
void setQuickMenu(bool v) { setInt("quickmenu", v ? 1 : 0); }
bool radialMenu() { return getInt("radial_menu", 0) != 0; }
void setRadialMenu(bool v) { setInt("radial_menu", v ? 1 : 0); }
bool tradeAnim() { return getInt("trade_anim", 1) != 0; }
void setTradeAnim(bool v) { setInt("trade_anim", v ? 1 : 0); }
std::string dockOrder() {
    auto it = g_kv.find("dock_order");
    return (it == g_kv.end()) ? "Backpack,Banks,SaveMenu,Trade,Eject" : it->second;
}
void setDockOrder(const std::string& v) {
    g_kv["dock_order"] = v;
    save();
}
bool dockVisible() { return getInt("dock_visible", 1) != 0; }
void setDockVisible(bool v) { setInt("dock_visible", v ? 1 : 0); }
int boxartStyle() {
    int v = getInt("boxart_style", 0);
    if (v < 0 || v > 2) v = 0;
    return v;
}
void setBoxartStyle(int v) {
    if (v < 0) v = 0;
    if (v > 2) v = 2;
    setInt("boxart_style", v);
}
int boxStyle() {
    int v = getInt("box_style", 1);
    if (v == 3) v = 1; // vecchio "Home" -> nuovo "Retro"
    if (v < 0 || v > 2) v = 1;
    return v;
}
void setBoxStyle(int v) {
    if (v < 0) v = 0;
    if (v > 2) v = 2;
    if (v == 3) v = 1;
    setInt("box_style", v);
}
bool showRomsWithoutSave() { return getInt("show_roms_without_save", 0) != 0; }
void setShowRomsWithoutSave(bool v) { setInt("show_roms_without_save", v ? 1 : 0); }
bool searchOtherLocalBanks() { return getInt("search_other_local_banks", 0) != 0; }
void setSearchOtherLocalBanks(bool v) { setInt("search_other_local_banks", v ? 1 : 0); }
// Storico URL update funzionanti ("http://ip:porta|...", max 5, recente
// prima): se mDNS perde colpi, si riprovano questi senza digitare niente
// (su R36S non c'e' tastiera). Mai spazio: niente URL con spazi.
std::string updateUrlHist() {
    auto it = g_kv.find("update_url_hist");
    return (it == g_kv.end()) ? "" : it->second;
}
void noteUpdateUrlOk(const std::string& url) {
    if (url.empty() || url.find(' ') != std::string::npos) return;
    std::vector<std::string> keep;
    keep.push_back(url);
    std::string cur = updateUrlHist();
    size_t at = 0;
    while (at < cur.size() && keep.size() < 5) {
        size_t bar = cur.find('|', at);
        std::string one = (bar == std::string::npos) ? cur.substr(at) : cur.substr(at, bar - at);
        if (!one.empty() && one != url) keep.push_back(one);
        if (bar == std::string::npos) break;
        at = bar + 1;
    }
    std::string joined;
    for (size_t i = 0; i < keep.size(); i++) {
        if (i) joined += '|';
        joined += keep[i];
    }
    if (joined != cur) {
        g_kv["update_url_hist"] = joined;
        save();
    }
}
// Banche external scrivibili (RUBA davvero: depositi/salvataggi vanno sul
// file dell'altra app). Default OFF = sola lettura (prendi pure, l'originale
// non si tocca mai).
bool extBankWrite() { return getInt("ext_banks_writable", 0) != 0; }
void setExtBankWrite(bool v) { setInt("ext_banks_writable", v ? 1 : 0); }
bool showFrlgRoms() { return getInt("show_frlg_roms", 0) != 0; }
void setShowFrlgRoms(bool v) { setInt("show_frlg_roms", v ? 1 : 0); }
bool frlgAutoSync() { return getInt("frlg_auto_sync", 0) != 0; }
void setFrlgAutoSync(bool v) { setInt("frlg_auto_sync", v ? 1 : 0); }
bool confirmExit() { return getInt("confirm_exit", 0) != 0; }
void setConfirmExit(bool v) { setInt("confirm_exit", v ? 1 : 0); }
std::string remoteSyncHost() {
    auto it = g_kv.find("remotesync_host");
    return (it == g_kv.end()) ? "" : it->second;
}
void setRemoteSyncHost(const std::string& v) {
    g_kv["remotesync_host"] = v;
    save();
}
std::string remoteSyncUser() {
    auto it = g_kv.find("remotesync_user");
    return (it == g_kv.end()) ? "ark" : it->second;
}
void setRemoteSyncUser(const std::string& v) {
    g_kv["remotesync_user"] = v;
    save();
}
std::string remoteSyncPass() {
    auto it = g_kv.find("remotesync_pass");
    return (it == g_kv.end()) ? "ark" : it->second;
}
void setRemoteSyncPass(const std::string& v) {
    g_kv["remotesync_pass"] = v;
    save();
}
int remoteSyncProbeMs() {
    int v = getInt("remotesync_probe_ms", 150);
    if (v < 50) v = 50;
    if (v > 800) v = 800;
    return v;
}
void setRemoteSyncProbeMs(int v) {
    if (v < 50) v = 50;
    if (v > 800) v = 800;
    setInt("remotesync_probe_ms", v);
}
int syncMode() {
    int v = getInt("sync_mode", 0);
    if (v < 0 || v > 2) v = 0;
    return v;
}
void setSyncMode(int v) {
    if (v < 0) v = 0;
    if (v > 2) v = 2;
    setInt("sync_mode", v);
}
std::string profileName() {
    auto it = g_kv.find("profile_name");
    return (it == g_kv.end()) ? "" : it->second;
}
void setProfileName(const std::string& v) {
    g_kv["profile_name"] = v;
    save();
}
std::string syncServerInstance() {
    auto it = g_kv.find("sync_instance");
    return (it == g_kv.end()) ? "" : it->second;
}
void setSyncServerInstance(const std::string& v) {
    g_kv["sync_instance"] = v;
    save();
}
bool syncAutoBoot() { return getInt("sync_auto_boot", 0) != 0; }
void setSyncAutoBoot(bool v) { setInt("sync_auto_boot", v ? 1 : 0); }
bool syncConnAuto() { return getInt("sync_conn_auto", 1) != 0; }
void setSyncConnAuto(bool v) { setInt("sync_conn_auto", v ? 1 : 0); }
std::string syncLoginUser() {
    if (syncConnAuto()) return "ark";
    return remoteSyncUser();
}
std::string syncLoginPass() {
    if (syncConnAuto()) return "ark";
    return remoteSyncPass();
}
bool syncFirstAsked() { return getInt("sync_first_asked", 0) != 0; }
void setSyncFirstAsked(bool v) { setInt("sync_first_asked", v ? 1 : 0); }

} // namespace Settings
