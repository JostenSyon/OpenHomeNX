#include "boxart.h"
#include "platform_env.h"
#include "debug_log.h"
#include "emulator.h"
#include "rominfo.h"
#include "settings_cfg.h"
#include "update_net.h" // updateNetEnsureReady/updateNetDownload (rete reale anche su R36S)
#include "string_utils.h"
#include "path_utils.h"
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <vector>
#include "json.hpp"
#include <set>
#include <sys/stat.h>
#include <sys/types.h>
#include <ctime>

namespace Boxart {
namespace {

// ---- lookup locale (Skyscraper): gamelist.xml + images/ ----
// gamelist.xml: cerca <path>./romfile</path> e il primo <image> dopo di esso
// (entro un blocco <game>). Ritorna "" se assente o file inesistente.
std::string gamelistImage(const std::string& romDir, const std::string& romFile) {
    std::string xmlPath = romDir + "/gamelist.xml";
    std::ifstream f(xmlPath);
    if (!f.good()) return "";
    std::string xml((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    // Prova sia "./nome" che "nome" come <path>.
    for (const char* prefix : {"./", ""}) {
        std::string needle = std::string("<path>") + prefix + romFile + "</path>";
        size_t pos = xml.find(needle);
        if (pos == std::string::npos) continue;
        size_t img = xml.find("<image>", pos);
        size_t gameEnd = xml.find("</game>", pos);
        if (img == std::string::npos) continue;
        if (gameEnd != std::string::npos && img > gameEnd) continue; // image di un altro blocco
        size_t imgEnd = xml.find("</image>", img);
        if (imgEnd == std::string::npos || imgEnd - img > 1024) continue;
        std::string val = xml.substr(img + 7, imgEnd - (img + 7));
        // trim spazi
        size_t a = val.find_first_not_of(" \t\r\n");
        size_t b = val.find_last_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        val = val.substr(a, b - a + 1);
        std::string resolved;
        if (val.rfind("./", 0) == 0) resolved = romDir + "/" + val.substr(2);
        else if (!val.empty() && val[0] == '/') resolved = val;
        else resolved = romDir + "/" + val;
        if (fileExists(resolved)) return resolved;
    }
    return "";
}

// images/<base>[suffisso].png/.jpg (nomi Skyscraper reali visti su R36S).
// Solo suffissi da boxart ("", "-image"); le thumb stanno dopo il gamelist.
std::string imagesDirHit(const std::string& romDir, const std::string& base,
                         bool thumbs) {
    static const char* kBox[] = {"", "-image"};
    static const char* kThumb[] = {"-thumb"};
    static const char* kExt[] = {".png", ".jpg", ".jpeg"};
    const char** suf = thumbs ? kThumb : kBox;
    size_t n = thumbs ? 1 : 2;
    for (size_t i = 0; i < n; i++)
        for (const char* e : kExt) {
            std::string cand = romDir + "/images/" + base + suf[i] + e;
            if (fileExists(cand)) return cand;
        }
    return "";
}

bool isScreenshotPath(const std::string& p) {
    std::string low = toLowerStr(p);
    return low.find("screenshot") != std::string::npos;
}

// Normalizza per il match fuzzy: minuscole, solo alfanumerici separati da spazi.
// Condiviso (serve anche al fuzzy su images/ in locale).
std::string normName(const std::string& s) {
    std::string out;
    bool gap = true;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9')) {
            out += (char)tolower(c);
            gap = false;
        } else if (!gap) {
            out += ' ';
            gap = true;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::vector<std::string> splitWords(const std::string& s) {
    std::vector<std::string> w;
    std::istringstream ss(s);
    std::string t;
    while (ss >> t) w.push_back(t);
    return w;
}

// Punteggio match query (nome ROM) vs candidato (nome file repo, senza .png).
// 100 = uguale, 80 = query come parola intera nel candidato,
// 70 = tutte le parole della query nel candidato, 50 = substring, 0 = niente.
int fuzzyScore(const std::string& query, const std::string& cand) {
    std::string q = normName(query), c = normName(cand);
    if (q.empty() || c.empty()) return 0;
    if (q == c) return 100;
    auto qw = splitWords(q), cw = splitWords(c);
    for (const auto& w : cw)
        if (w == q) return 80;
    bool all = true;
    for (const auto& w : qw) {
        bool found = false;
        for (const auto& cw2 : cw)
            if (cw2 == w) { found = true; break; }
        if (!found) { all = false; break; }
    }
    if (all) return 70;
    if (c.find(q) != std::string::npos || q.find(c) != std::string::npos) return 50;
    return 0;
}

// Separa suffisso arte noto dallo stem ("Foo-image" -> {"Foo","-image"}).
// Suffisso "" se nessuno (es. "Foo").
std::pair<std::string, std::string> splitArtSuffix(const std::string& stem) {
    static const char* kSuf[] = {"-thumb", "-image", "-marquee", "-screenshot",
                                 "-boxart", "-cover", "-title", "-wheel", "-fanart", "-logo",
                                 "-box", "-3d", "-front", "-back", "-spine", "-snap"};
    std::string slow = toLowerStr(stem);
    for (const char* s : kSuf) {
        std::string ss = s;
        if (slow.size() > ss.size() &&
            slow.compare(slow.size() - ss.size(), ss.size(), ss) == 0)
            return {stem.substr(0, stem.size() - ss.size()), ss};
    }
    return {stem, ""};
}

// Suffissi mai usabili come copertina (banner, screenshot, loghi, dorsi...).
bool isJunkSuffix(const std::string& suf) {
    return suf == "-marquee" || suf == "-screenshot" || suf == "-logo" ||
           suf == "-fanart" || suf == "-wheel" || suf == "-title" ||
           suf == "-back" || suf == "-spine" || suf == "-snap";
}

// Suffissi con arte da copertina vera (frontali/box dello scraper ES).
bool isCoverSuffix(const std::string& suf) {
    return suf.empty() || suf == "-image" || suf == "-boxart" ||
           suf == "-cover" || suf == "-box" || suf == "-3d" || suf == "-front";
}

// Match fuzzy sui file in images/: toglie suffissi d'arte noti e confronta
// lo stem col base ROM (score>=70, es. "Pokemon Rosso Fuoco-thumb" vs
// "Pokemon - Versione Rosso Fuoco (Italy)"). Serve quando i nomi non
// coincidono alla lettera (Skyscraper inaffidabile sui nomi).
// I file con suffissi spazzatura (marquee/screenshot/...) sono esclusi.
std::string imagesFuzzy(const std::string& romDir, const std::string& base) {
    static const char* kExt[] = {".png", ".jpg", ".jpeg"};
    std::string imgDir = romDir + "/images";
    DIR* d = opendir(imgDir.c_str());
    if (!d) return "";
    std::string bestPath;
    int best = 0;
    size_t bestWords = 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        std::string low = toLowerStr(name);
        std::string ext;
        for (const char* x : kExt) {
            std::string xs = x;
            if (low.size() > xs.size() &&
                low.compare(low.size() - xs.size(), xs.size(), xs) == 0) {
                ext = name.substr(name.size() - xs.size());
                break;
            }
        }
        if (ext.empty()) continue;
        auto [stem, suf] = splitArtSuffix(name.substr(0, name.size() - ext.size()));
        if (isJunkSuffix(suf)) continue;
        int sc = fuzzyScore(stem, base);
        if (sc < 70 || sc < best) continue;
        size_t nw = splitWords(normName(stem)).size();
        if (sc == best && nw >= bestWords) continue;
        best = sc;
        bestWords = nw;
        bestPath = imgDir + "/" + name;
    }
    closedir(d);
    if (!bestPath.empty())
        DebugLog::line("boxart: %s fuzzy images '%s' (score %d)",
                       base.c_str(), bestPath.c_str(), best);
    return bestPath;
}

// Stile scelto in Sviluppatore (persistito in settings.cfg).
static Style curStyle() {
    int v = Settings::boxartStyle();
    if (v < 0 || v > 2) v = 0;
    return (Style)v;
}

// Come imagesFuzzy ma solo file con arte da copertina vera (niente thumb,
// marquee, screenshot...): e' da qui che lo scraper ES mette i box 3D
// (suffissi -image/-boxart/-cover/-box/-3d/-front o nessun suffisso).
std::string imagesFuzzyImage(const std::string& romDir, const std::string& base) {
    static const char* kExt[] = {".png", ".jpg", ".jpeg"};
    std::string imgDir = romDir + "/images";
    DIR* d = opendir(imgDir.c_str());
    if (!d) return "";
    std::string bestPath;
    int best = 0;
    size_t bestWords = 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        std::string low = toLowerStr(name);
        std::string ext;
        for (const char* x : kExt) {
            std::string xs = x;
            if (low.size() > xs.size() &&
                low.compare(low.size() - xs.size(), xs.size(), xs) == 0) {
                ext = name.substr(name.size() - xs.size());
                break;
            }
        }
        if (ext.empty()) continue;
        auto [stem, suf] = splitArtSuffix(name.substr(0, name.size() - ext.size()));
        if (!isCoverSuffix(suf)) continue;
        int sc = fuzzyScore(stem, base);
        if (sc < 70 || sc < best) continue;
        size_t nw = splitWords(normName(stem)).size();
        if (sc == best && nw >= bestWords) continue;
        best = sc;
        bestWords = nw;
        bestPath = imgDir + "/" + name;
    }
    closedir(d);
    if (!bestPath.empty())
        DebugLog::line("boxart: %s fuzzy-image images '%s' (score %d)",
                       base.c_str(), bestPath.c_str(), best);
    return bestPath;
}

// Priorita' (gamelist.xml di Skyscraper e' inaffidabile: perde giochi).
// Screenshot e loghi mai usati, su nessuno stile.
//  Locale: 1. images/<base>[-image] 2. gamelist (mai screenshot)
//           3. images/<base>-thumb 4. fuzzy su images/ (nomi diversi)
//  Box2d: niente locale (solo download) -> "" sempre qui.
//  Box3d: solo file con arte da copertina (lo scraper ES ci mette i box 3D):
//         exact "", "-image", poi gamelist (mai screenshot), poi fuzzy
//         ristretto ai suffissi cover. Niente thumb/marquee/screenshot.
std::string localCover(const std::string& romPath, Style style) {
    std::string dir = parentDir(romPath);
    std::string file = fileName(romPath);
    std::string base = stemOf(romPath);
    if (dir.empty() || file.empty()) return "";
    if (style == Style::Box2d) return ""; // solo download
    if (style == Style::Box3d) {
        std::string hit = imagesDirHit(dir, base, false);
        if (!hit.empty()) return hit;
        hit = gamelistImage(dir, file);
        if (!hit.empty() && !isScreenshotPath(hit)) return hit;
        hit = imagesFuzzyImage(dir, base);
        if (hit.empty())
            DebugLog::line("boxart: %s 3D non trovato in locale", base.c_str());
        return hit;
    }
    std::string hit = imagesDirHit(dir, base, false);
    if (!hit.empty()) return hit;
    hit = gamelistImage(dir, file);
    if (!hit.empty()) {
        if (isScreenshotPath(hit)) {
            DebugLog::line("boxart: %s gamelist punta a screenshot, salto (%s)",
                           base.c_str(), hit.c_str());
        } else {
            return hit;
        }
    }
    hit = imagesDirHit(dir, base, true);
    if (!hit.empty()) return hit;
    return imagesFuzzy(dir, base);
}

// ---- download (libretro-thumbnails, repo pubblico usato da RetroArch) ----
// Unica tabella sistema -> {repo libretro, systemeid ScreenScraper} sullo
// stesso dominio (gba/gbc/gb/nds). Prima erano due if-chain parallele
// (libretroRepo + ssSystemId): aggiungere un sistema richiedeva due edit
// e il disallineamento era gia' successo (NDS systemeid=15 mancante).
struct SysInfo { const char* dir; const char* repo; const char* ssId; };
static constexpr SysInfo kSysTable[] = {
    // Il repo ombrello ha solo submodule: i PNG stanno nei repo per-sistema.
    {"gba", "Nintendo_-_Game_Boy_Advance", "12"},
    {"gbc", "Nintendo_-_Game_Boy_Color", "10"},
    {"gb",  "Nintendo_-_Game_Boy", "9"},
    {"nds", "Nintendo_-_Nintendo_DS", "15"},
};
static const SysInfo* lookupSys(const std::string& sysdirLower) {
    for (const auto& e : kSysTable)
        if (sysdirLower == e.dir) return &e;
    return nullptr;
}
std::string libretroRepo(const std::string& sysdirLower) {
    if (const SysInfo* e = lookupSys(sysdirLower)) return e->repo;
    return "";
}
std::string ssSystemId(const std::string& sysdirLower); // avanti (definito sotto)

 // Risolve il sistema ("gba"/"gbc"/"gb"/"nds") da una ROM. Prima prova la
// cartella parent (es. /roms/gba/foo.gba -> "gba"); se non mappa (es.
// sdmc:/roms/*.gba piatto visto su Switch, log "sistema 'roms' non mappato"
// 2026-09-22) fa fallback su estensione/header. Evita che flat layout
// rompi lo scraper intero solo perche' l'utente non ha sottocartelle.
std::string sysFromRom(const std::string& romPath) {
    std::string d = toLowerStr(dirName(parentDir(romPath)));
    // ZyperOS: cartelle col nome esteso ("Game Boy Advance" -> gba).
    if (const char* z = PlatformEnv::sysFromZyperFolderLower(d); z[0]) d = z;
    if (!libretroRepo(d).empty() || !ssSystemId(d).empty()) return d;
    // Fallback: estensione file (header RomInfo e' piu' costoso e non serve
    // per distinguere gba/gbc/gb/nds qui).
    std::string low = toLowerStr(romPath);
    size_t dot = low.find_last_of('.');
    std::string ext = (dot == std::string::npos) ? "" : low.substr(dot);
    if (ext == ".gba") return "gba";
    if (ext == ".gbc") return "gbc";
    if (ext == ".gb")  return "gb";
    if (ext == ".nds") return "nds";
    // Ultimo tentativo: RomInfo (per ROM senza estensione standard)
    RomInfo::Info ri;
    if (RomInfo::detect(romPath, ri) && !ri.game.empty()) {
        // GBA: emerald/firered/leafgreen/ruby/sapphire -> gba; GB/GBC ->
        // red/blue/yellow/gold/silver/crystal -> guess via lang?
        // Approssimazione sicura: se game e' uno dei noti GBA, torna gba.
        if (ri.game == "emerald" || ri.game == "ruby" || ri.game == "sapphire" ||
            ri.game == "firered" || ri.game == "leafgreen")
            return "gba";
        if (ri.game == "red" || ri.game == "blue" || ri.game == "yellow")
            return "gb";
        if (ri.game == "gold" || ri.game == "silver" || ri.game == "crystal")
            return "gbc";
    }
    // Save senza ROM (es. Saves/Pokemon Crystal.srm su ZyperOS): il sistema
    // si ricava dal gioco letto nei byte del save.
    {
        std::string gk;
        if (RomInfo::saveGameKey(romPath, gk) && !gk.empty()) {
            if (gk == "emerald" || gk == "ruby" || gk == "sapphire" ||
                gk == "firered" || gk == "leafgreen") return "gba";
            if (gk == "red" || gk == "blue" || gk == "yellow") return "gb";
            if (gk == "gold" || gk == "silver" || gk == "crystal") return "gbc";
        }
    }
    return d; // lascia "roms" per il log, ma almeno ci abbiamo provato
}

std::string urlEncodePath(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '/') {
            out += (char)c;
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

// ---- download (ScreenScraper.fr: box-2D/box-3D veri, non i nomi No-Intro
// di libretro-thumbnails) ----
// devid/devpassword: credenziali applicazione registrate da JostenSyon sul
// forum ScreenScraper (richiesta developer, board "ScreenScraper WebAPI").
// Pubbliche nel binario per design -- identificano il software, non un
// utente -- stesso schema di SCREENSCRAPER_DEV_LOGIN che usano Skyscraper/
// ES-DE/dArkOS (la build di EmulationStation su cui gira ArkOS).
constexpr const char* kSsDevId = "JostenSyon";
constexpr const char* kSsDevPassword = "mpSGJYDntsO";
constexpr const char* kSsSoftName = "OpenHomeNX";

// systemeid ScreenScraper per i sistemi coperti (screenscraper.fr, elenco
// piattaforme). "" se non mappato -> scrape() salta SS e usa solo libretro.
std::string ssSystemId(const std::string& sysdirLower) {
    if (const SysInfo* e = lookupSys(sysdirLower)) return e->ssId;
    return "";
}

// Sceglie il media migliore per tipo (box-2D/box-3D) fra le regioni
// disponibili: priorita' a wor/eu/us (arte "pulita", meno testo regionale
// sulla confezione), poi le altre lingue, prima di arrendersi.
std::string ssPickMediaUrl(const nlohmann::json& medias, const std::string& wantType) {
    static const char* kPrio[] = {"wor", "eu", "us", "it", "fr", "de", "jp", "ss", "sp", nullptr};
    std::string best;
    int bestRank = 999;
    for (const auto& m : medias) {
        if (m.value("type", std::string()) != wantType) continue;
        std::string url = m.value("url", std::string());
        if (url.empty()) continue;
        std::string region = m.value("region", std::string());
        int rank = 100;
        for (int i = 0; kPrio[i]; i++)
            if (region == kPrio[i]) { rank = i; break; }
        if (rank < bestRank) { bestRank = rank; best = url; }
    }
    return best;
}

// Interroga jeuInfos.php per nome+dimensione ROM (match "exact file name
// based" di ScreenScraper, nessun checksum richiesto), scarica il media
// wantType nella regione migliore disponibile. Il .json intermedio va nella
// stessa cache/covers/ e viene rimosso subito dopo, come il listing libretro.
bool screenScraperFetch(const std::string& basePath, const std::string& rom,
                        const std::string& sysId, const std::string& wantType,
                        const std::string& dst, std::string& err,
                        const bool* cancel = nullptr,
                        const std::vector<std::string>& altNames = {}) {
    struct stat st;
    long long romSize = (stat(rom.c_str(), &st) == 0) ? (long long)st.st_size : 0;
    // romtaille solo per file che SONO una ROM: per i save usati come chiave
    // (Gen1/Gen2 senza ROM sul device) la dimensione del save non esiste nel
    // DB e puo' solo pregiudicare il match per nome.
    RomInfo::Info ri;
    bool isRealRom = RomInfo::detect(rom, ri);
    // Candidati romnom: nome file per primo, poi i nomi No-Intro del gioco
    // (tutte le lingue di kCanon, vedi tryDownload) quando il nome file non
    // matcha (es. save Gialla col nome "commerciale" invece del No-Intro).
    std::vector<std::string> names;
    names.push_back(fileName(rom));
    for (const auto& n : altNames)
        if (!n.empty() && n != names.front()) names.push_back(n);

    std::string jsonPath = basePath + "cache/covers/.ssinfo.json";
    for (const auto& nom : names) {
        std::string url = "https://api.screenscraper.fr/api2/jeuInfos.php"
                          "?devid=" + urlEncodePath(kSsDevId) +
                          "&devpassword=" + urlEncodePath(kSsDevPassword) +
                          "&softname=" + urlEncodePath(kSsSoftName) +
                          "&output=json&systemeid=" + sysId +
                          "&romtype=rom&romnom=" + urlEncodePath(nom);
        if (isRealRom && romSize > 0) url += "&romtaille=" + std::to_string(romSize);
        std::string localErr;
        if (!updateNetDownload(url, "", jsonPath, "", localErr, nullptr, cancel)) {
            // 404 = nome non nel DB: si prova il candidato dopo. Qualsiasi
            // altro errore (rete, server): inutile insistere sugli altri nomi.
            if (localErr.find("HTTP 404") != std::string::npos) continue;
            err = localErr;
            return false;
        }
        std::ifstream jf(jsonPath, std::ios::binary);
        std::string js((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
        std::remove(jsonPath.c_str());
        auto j = nlohmann::json::parse(js, nullptr, false);
        if (j.is_discarded() || !j.contains("response") || !j["response"].contains("jeu"))
            continue; // gioco non trovato con questo nome: candidato dopo
        const auto& jeu = j["response"]["jeu"];
        if (!jeu.contains("medias") || !jeu["medias"].is_array()) {
            err = "nessun media disponibile";
            return false;
        }
        std::string mediaUrl = ssPickMediaUrl(jeu["medias"], wantType);
        if (mediaUrl.empty()) {
            err = wantType + " non disponibile per questo gioco";
            return false;
        }
        return updateNetDownload(mediaUrl, "", dst, "", err, nullptr, cancel);
    }
    if (err.empty()) err = "jeu non trovato su ScreenScraper";
    return false;
}

// Cache separata per stile (<base>.locale/.2d/.3d): cambiare stile
// in Sviluppatore deve mostrare arte diversa, non il cache hit di un altro.
[[maybe_unused]] static std::string styleTag() {
    switch (curStyle()) {
        case Style::Box2d: return "2d";
        case Style::Box3d: return "3d";
        default: return "locale";
    }
    return "locale";
}

[[maybe_unused]] static std::string coverCachePathTag(const std::string& basePath, const std::string& romPath,
                                     const std::string& tag) {
    if (romPath.empty()) return "";
    std::string sys = sysFromRom(romPath);
    if (sys.empty()) sys = "rom";
    return basePath + "cache/covers/" + sys + "/" + stemOf(romPath) + "." + tag + ".png";
}

[[maybe_unused]] static std::string coverCachePath(const std::string& basePath, const std::string& romPath) {
    return coverCachePathTag(basePath, romPath, styleTag());
}

} // namespace

// Marker miss: "<base>.<tag>.miss" (stessa dir delle cover). Una ROM che ha
// fallito TUTTO (locale + rete tentata davvero) non ribrucia i timeout di
// rete a ogni Aggiorna: viene saltata finche' il marker e' fresco (1h,
// abbastanza per non spammare i 404 veri, poco per non nascondere i miss
// flaky tipo timeout SS poi rientrati). "Pulisci boxart" li rimuove insieme
// alle cover (ritenta tutto), cambiare stile usa un tag diverso (ritenta).
// Mai scritti se la rete non e' stata nemmeno tentata (off/non mappato):
// quelli restano economici da riprovare.
static constexpr long kMissTtlSec = 3600;
static std::string missMarkerPath(const std::string& basePath, const std::string& romPath,
                                  const std::string& tag) {
    std::string sys = sysFromRom(romPath);
    if (sys.empty()) sys = "rom";
    return basePath + "cache/covers/" + sys + "/" + stemOf(romPath) + "." + tag + ".miss";
}
static bool missFresh(const std::string& basePath, const std::string& romPath,
                      const std::string& tag) {
    struct stat st;
    if (stat(missMarkerPath(basePath, romPath, tag).c_str(), &st) != 0) return false;
    return (std::time(nullptr) - (long)st.st_mtime) < kMissTtlSec;
}
static void writeMissMarker(const std::string& basePath, const std::string& romPath,
                            const std::string& tag) {
    std::string p = missMarkerPath(basePath, romPath, tag);
    if (!ensureDir(parentDir(p))) return;
    if (FILE* f = std::fopen(p.c_str(), "w")) std::fclose(f);
}
// Cover presente per il tag (locale/2d/3d), qualunque estensione.
static bool tagHit(const std::string& basePath, const std::string& romPath,
                   const std::string& tag) {
    if (romPath.empty()) return false;
    std::string sys = sysFromRom(romPath);
    if (sys.empty()) sys = "rom";
    std::string stem = basePath + "cache/covers/" + sys + "/" + stemOf(romPath) + "." + tag;
    for (const char* e : {".png", ".jpg", ".jpeg"}) {
        if (fileExists(stem + e)) return true;
    }
    return false;
}

// Vero se `romPath` ha arte interna hardcoded in romfs:/boxart/ (solo
// Rubino/Zaffiro/Smeraldo/Rosso/Blu/Giallo -- vedi ui.cpp boxArtCache_,
// disegnata direttamente dalla UI, mai passa da questa cache).
static bool hasHardcodedArt(const std::string& romPath) {
    RomInfo::Info ri;
    if (!RomInfo::detect(romPath, ri)) return false;
    return ri.game == "emerald" || ri.game == "ruby" || ri.game == "sapphire" ||
           ri.game == "red" || ri.game == "blue" || ri.game == "yellow";
}

std::string findCachedCover(const std::string& basePath, const std::string& romPath) {
    if (romPath.empty()) return "";
    // ZyperOS: copertina dello scaffale in <cartella ROM>/.media/<nome ROM>.png
    // (scaricata dal suo scraper): e' gia' "locale", precede la cache nostra.
    if (PlatformEnv::isZyperOS()) {
        std::string dir = parentDir(romPath);
        while (!dir.empty() && dir.back() == '/') dir.pop_back();
        std::string z = dir + "/.media/" + stemOf(romPath);
        for (const char* e : {".png", ".jpg", ".jpeg"}) {
            if (fileExists(z + e)) return z + e;
        }
    }
    std::string sys = sysFromRom(romPath);
    if (sys.empty()) sys = "rom";
    std::string base = basePath + "cache/covers/" + sys + "/" + stemOf(romPath);
    std::string stem = base + "." + styleTag();
    for (const char* e : {".png", ".jpg", ".jpeg"}) {
        if (fileExists(stem + e)) return stem + e;
    }
    // Fallback su 2D scaricato: per Box3d (vero 3D mancante) e per Locale
    // senza arte locale/interna (es. Cristallo/Oro/Argento) -- mai un
    // riquadro vuoto quando un 2D e' comunque disponibile in cache. Il 2D
    // non finisce mai salvato sotto ".3d"/".locale" (vedi scrape()), quindi
    // qui non si maschera mai un futuro vero box-3D o un giro locale che
    // trova arte dopo. In stile Locale la UI (drawGameArt) sovrappone
    // comunque l'etichetta col nome su OGNI import, non solo su questo
    // fallback -- vedi il commento li'.
    if (curStyle() == Style::Box3d ||
        (curStyle() == Style::Locale && !hasHardcodedArt(romPath))) {
        std::string stem2d = base + ".2d";
        for (const char* e : {".png", ".jpg", ".jpeg"}) {
            if (fileExists(stem2d + e)) return stem2d + e;
        }
    }
    return "";
}

    ScrapeResult scrape(const std::string& basePath,
                    const std::vector<ImportedGame>& games,
                    ScrapeProgressFn progress,
                    const bool* cancel) {
    ScrapeResult r;
    // Un giro assicura TUTTI i tag (locale/2d/3d): cambiare stile dopo non
    // riscarica piu' nulla, legge solo la cache. I tag gia' presenti o con
    // miss fresca si saltano subito, quindi il costo resta quello dei soli
    // tag mancanti. Raccogli tutte le ROM da considerare: `games` include
    // gia' sia i save reali sia -- con Settings::showRomsWithoutSave() --
    // le ROM orfane (ImportedGame.hasSave=false, filePath e' gia' il path
    // della ROM, scanImportPaths() le ha risolte una sola volta). Evita
    // duplicati.
    std::vector<std::string> roms;
    std::set<std::string> seenRom;
    for (const auto& g : games) {
        std::string rom = g.hasSave ? Emulator::findRomForSave(g.filePath, g.type) : g.filePath;
        // Gen1/Gen2 senza ROM sul device (es. RBY: solo .srm in /roms/gb,
        // nessun .gb): il save diventa lui stesso la fonte — la chiave cache
        // e' lo stem del save e ScreenScraper cerca per romnom, che con i
        // nomi No-Intro dei save ("Pokemon - Versione Blu (Italy).srm")
        // matcha la ROM nel loro DB. Nessun asset interno usato.
        if (rom.empty() && g.hasSave && (isGen1File(g.type) || isGen2File(g.type)))
            rom = g.filePath;
        if (!rom.empty() && seenRom.insert(rom).second) roms.push_back(rom);
    }
    auto emitProgress = [&](size_t idx, const std::string& base) {
        if (!progress) return;
        int pct = roms.empty() ? 100 : (int)((idx * 100) / roms.size());
        char line[256];
        // showWorking() entra in modalita' barra solo se msg contiene '%'
        // (ui.cpp:927): prima riga stabile "(10%) 1/10" con contatore,
        // seconda riga titolo variabile -- cosi' la label % non balla
        // quando cambia il nome del gioco (richiesta utente).
        std::snprintf(line, sizeof(line), "(%d%%) %zu/%zu\n%s",
                      pct, idx + 1, roms.size(), base.c_str());
        progress(line);
    };
    for (size_t idx = 0; idx < roms.size(); idx++) {
        if (cancel && *cancel) {
            DebugLog::line("boxart: scrape annullato (%d/%d)", r.found, r.total);
            r.cancelled = true;
            break;
        }
        const std::string& rom = roms[idx];
        r.total++;
        std::string base = stemOf(rom);
        emitProgress(idx, base);
        // Vera solo se si tenta davvero la rete (non su sistema non
        // mappato / rete off: quelli restano economici da riprovare).
        bool netAttempted = false;

        std::string sys = sysFromRom(rom);
        std::string repo = libretroRepo(sys);
        std::string ssSysId = ssSystemId(sys);

        // Nomi No-Intro alternativi del gioco (tutte le lingue di kCanon):
        // il nome file non sempre matcha il DB (es. save Gen1/Gen2 col nome
        // "commerciale" utente invece del nome No-Intro con regione).
        // ROM reali: game/lang dall'header; save senza ROM leggibile:
        // game dai byte del save, lang dal match fuzzy del nome.
        std::vector<std::string> altNames;
        {
            RomInfo::Info ri;
            std::string gameKey;
            if (RomInfo::detect(rom, ri)) {
                gameKey = ri.game;
            } else {
                std::string lang;
                if (RomInfo::saveGameLang(rom, gameKey, lang)) {
                    // Lingua nota: il suo nome canonico va PRIMO (query
                    // piu' probabile), poi le altre lingue.
                    RomInfo::Info riL;
                    riL.valid = true;
                    riL.game = gameKey;
                    riL.lang = lang;
                    std::string own = RomInfo::canonicalName(riL);
                    if (!own.empty()) altNames.push_back(own);
                }
            }
            for (const auto& n : RomInfo::canonicalNamesForGame(gameKey)) {
                bool dup = false;
                for (const auto& a : altNames)
                    if (a == n) { dup = true; break; }
                if (!dup) altNames.push_back(n);
            }
        }

        // Copia l'arte locale (images/ dello scraper ES) sotto il tag dato.
        // Solo per "locale": il 2D/3D non hanno sorgente locale affidabile
        // (un 2D finito in images/ non deve mai incollarsi sotto ".3d").
        auto tryLocal = [&](const std::string& tag) -> bool {
            if (tag != "locale") return false;
            std::string local = localCover(rom, Style::Locale);
            if (local.empty()) return false;
            std::string dst = coverCachePathTag(basePath, rom, tag);
            if (ensureDir(parentDir(dst)) && copyFile(local, dst)) {
                DebugLog::line("boxart: %s local %s", base.c_str(), local.c_str());
                return true;
            }
            DebugLog::line("boxart: %s copia FALLITA (%s -> %s)",
                           base.c_str(), local.c_str(), dst.c_str());
            return false;
        };

        // Vero se l'utente ha premuto B durante lo scrape (flag cooperativo,
        // vedi cancel piu' sopra). Controllato fra una chiamata di rete
        // bloccante e la successiva dentro tryDownload() -- non puo'
        // interrompere una singola updateNetDownload() gia' in corso (fino
        // a 30s di timeout), ma evita di incatenarne altre 4-5 in fila per
        // la stessa ROM prima che B venga anche solo notato (prima veniva
        // controllato una volta sola per ROM, in cima al loop principale).
        auto cancelledNow = [&]() { return cancel && *cancel; };

        // Download vero sotto il tag dato: ScreenScraper (box-2D o box-3D
        // veri) per primo se il sistema e' coperto, poi libretro-thumbnails
        // 2D come fallback (solo per il tag "2d": e' sempre arte piatta,
        // mai un vero render 3D, e non deve mai finire sotto ".3d").
        auto tryDownload = [&](const std::string& tag, const std::string& wantType,
                               bool useLibretro) -> bool {
            if (cancelledNow()) return false;
            if (repo.empty() && ssSysId.empty()) {
                DebugLog::line("boxart: %s miss (sistema '%s' non mappato)",
                               base.c_str(), sys.c_str());
                return false;
            }
            if (!updateNetEnsureReady()) {
                DebugLog::line("boxart: %s miss (rete off)", base.c_str());
                return false;
            }
            netAttempted = true;
            std::string dst = coverCachePathTag(basePath, rom, tag);
            std::string err;
            bool ok = false;
            if (!ensureDir(parentDir(dst))) return false;
            // 0. ScreenScraper: box-2D/box-3D veri (non i nomi No-Intro di
            //    libretro-thumbnails sotto). Provato per primo se il sistema
            //    e' coperto; libretro-thumbnails resta fallback se il gioco
            //    non e' nel loro database o l'API non risponde.
            if (!ssSysId.empty()) {
                ok = screenScraperFetch(basePath, rom, ssSysId, wantType, dst, err, cancel,
                                        altNames);
                if (ok)
                    DebugLog::line("boxart: %s [%s] ScreenScraper %s ok",
                                   base.c_str(), tag.c_str(), wantType.c_str());
                else
                    DebugLog::line("boxart: %s [%s] ScreenScraper miss (%s)%s", base.c_str(),
                                   tag.c_str(), err.c_str(),
                                   (useLibretro && !repo.empty()) ? ", provo libretro-thumbnails" : "");
            }
            // 1+2. libretro-thumbnails: solo per il 2D, solo se ScreenScraper
            // non ha dato nulla sopra (miss/rete off/sistema non coperto da
            // SS) e il sistema e' comunque mappato qui (repo non vuoto).
            if (!ok && useLibretro && !repo.empty() && !cancelledNow()) {
                // Nomi canonici No-Intro del gioco (da header ROM per le
                // ROM, da byte del save per i save Gen1/Gen2 senza ROM) —
                // per il match cross-lingua: ROM italiana "Smeraldo" vs
                // repo file inglese "Emerald", o save con nome utente.
                std::vector<std::string> canons;
                {
                    RomInfo::Info ri;
                    std::string gameKey, lang;
                    if (RomInfo::detect(rom, ri))
                        gameKey = ri.game;
                    else
                        RomInfo::saveGameLang(rom, gameKey, lang);
                    canons = RomInfo::canonicalNamesForGame(gameKey);
                }
                // 1. Nomi esatti (veloce): convenzione RetroArch, poi i
                //    nomi No-Intro del gioco (tutte le lingue).
                std::string url = "https://raw.githubusercontent.com/libretro-thumbnails/"
                                  + repo + "/master/Named_Boxarts/" +
                                  urlEncodePath(base + ".png");
                ok = updateNetDownload(url, "", dst, "", err, nullptr, cancel);
                for (size_t ci = 0; !ok && ci < canons.size() && !cancelledNow(); ci++) {
                    std::string urlC = "https://raw.githubusercontent.com/libretro-thumbnails/"
                                       + repo + "/master/Named_Boxarts/" +
                                       urlEncodePath(canons[ci] + ".png");
                    ok = updateNetDownload(urlC, "", dst, "", err, nullptr, cancel);
                }
                if (!ok && !cancelledNow()) {
                    std::string url2 = "https://raw.githubusercontent.com/libretro-thumbnails/"
                                       + repo + "/master/Named_Boxarts/" +
                                       urlEncodePath(fileName(rom) + ".png");
                    ok = updateNetDownload(url2, "", dst, "", err, nullptr, cancel);
                }
                // 2. Match fuzzy via elenco repo (nomi No-Intro vs nome ROM).
                if (!ok && !cancelledNow()) {
                    std::string api = "https://api.github.com/repos/libretro-thumbnails/"
                                      + repo + "/contents/Named_Boxarts";
                    std::string listPath = basePath + "cache/covers/.listing_" + sys + ".json";
                    std::string apiErr;
                    if (updateNetDownload(api, "", listPath, "", apiErr, nullptr, cancel)) {
                        std::ifstream lf(listPath, std::ios::binary);
                        std::string js((std::istreambuf_iterator<char>(lf)),
                                       std::istreambuf_iterator<char>());
                        auto arr = nlohmann::json::parse(js, nullptr, false);
                        if (!arr.is_discarded() && arr.is_array()) {
                            int best = 0;
                            std::string bestUrl, bestName;
                            for (const auto& it : arr) {
                                std::string nm = it.value("name", std::string());
                                std::string dl = it.value("download_url", std::string());
                                if (nm.size() < 5 || dl.empty()) continue;
                                std::string stem = nm.substr(0, nm.size() - 4); // via .png
                                int s = fuzzyScore(base, stem);
                                for (const auto& cn : canons) {
                                    int s2 = fuzzyScore(cn, stem);
                                    if (s2 > s) s = s2;
                                }
                                if (s <= best) continue;
                                // Tiebreak: meno parole = nome piu' pulito.
                                if (s == best && !bestName.empty() &&
                                    splitWords(normName(stem)).size() >=
                                    splitWords(normName(bestName)).size())
                                    continue;
                                best = s;
                                bestUrl = dl;
                                bestName = stem;
                            }
                            if (best > 0) {
                                DebugLog::line("boxart: %s fuzzy '%s' (score %d)",
                                               base.c_str(), bestName.c_str(), best);
                                ok = updateNetDownload(bestUrl, "", dst, "", err, nullptr, cancel);
                            }
                        }
                        std::remove(listPath.c_str());
                    } else {
                        DebugLog::line("boxart: %s listing FAIL (%s)",
                                       base.c_str(), apiErr.c_str());
                    }
                }
            } // !ok && !repo.empty()
            // 3. Mai cache spazzatura: verifica firma PNG.
            if (ok) {
                std::ifstream vf(dst, std::ios::binary);
                unsigned char magic[8] = {0};
                vf.read((char*)magic, 8);
                static const unsigned char kPng[8] =
                    {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
                if (vf.gcount() != 8 || memcmp(magic, kPng, 8) != 0) {
                    DebugLog::line("boxart: %s scartato (non PNG)", base.c_str());
                    std::remove(dst.c_str());
                    ok = false;
                    err = "not a PNG";
                }
            }
            if (ok) DebugLog::line("boxart: %s download ok", base.c_str());
            else DebugLog::line("boxart: %s download FAIL (%s)", base.c_str(), err.c_str());
            return ok;
        };

        // Un giro assicura tutti i tag, ognuno con hit-skip e marker propri:
        // - locale: solo copia arte locale (mai rete; a display il fallback
        //   .2d copre comunque, stessa immagine che si scaricherebbe);
        // - 2d: ScreenScraper box-2D + libretro-thumbnails;
        // - 3d: solo ScreenScraper box-3D vero (mai 2D sotto ".3d").
        // Niente marker se l'utente ha annullato a meta' di QUESTA ROM:
        // e' un tentativo abbandonato, non un vero miss di rete.
        emitProgress(idx, base + " [locale]");
        tryLocal("locale");
        if (cancelledNow()) { DebugLog::line("boxart: scrape annullato (%d/%d)", r.found, r.total); r.cancelled = true; break; }
        emitProgress(idx, base + " [2d]");
        if (!tagHit(basePath, rom, "2d")) {
            if (missFresh(basePath, rom, "2d")) {
                DebugLog::line("boxart: %s [2d] miss recente, salto", base.c_str());
                r.skipped++;
            } else {
                netAttempted = false;
                if (!tryDownload("2d", "box-2D", true) && netAttempted && !cancelledNow())
                    writeMissMarker(basePath, rom, "2d");
            }
        }
        if (cancelledNow()) { DebugLog::line("boxart: scrape annullato (%d/%d)", r.found, r.total); r.cancelled = true; break; }
        emitProgress(idx, base + " [3d]");
        if (!tagHit(basePath, rom, "3d")) {
            if (missFresh(basePath, rom, "3d")) {
                DebugLog::line("boxart: %s [3d] miss recente, salto", base.c_str());
                r.skipped++;
            } else {
                netAttempted = false;
                if (!tryDownload("3d", "box-3D", false) && netAttempted && !cancelledNow())
                    writeMissMarker(basePath, rom, "3d");
            }
        }
        // Trovata = la tile mostra arte: cache per lo stile corrente OPPURE
        // interna hardcoded (RSE/RBY, mai in cache ma sempre visibili).
        if (!findCachedCover(basePath, rom).empty() || hasHardcodedArt(rom)) {
            r.found++;
        } else {
            DebugLog::line("boxart: %s niente cover per lo stile corrente", base.c_str());
        }
        if (cancelledNow()) { DebugLog::line("boxart: scrape annullato (%d/%d)", r.found, r.total); r.cancelled = true; break; }
    }
    DebugLog::line("boxart: scrape %d/%d", r.found, r.total);
    return r;
}

static int clearDirFiles(const std::string& dir) {
    int n = 0;
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        std::string full = dir + "/" + name;
        struct stat st;
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            n += clearDirFiles(full);
        } else if (std::remove(full.c_str()) == 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

int clearCache(const std::string& basePath) {
    int n = clearDirFiles(basePath + "cache/covers");
    DebugLog::line("boxart: clear %d file", n);
    return n;
}

static int clearMissFiles(const std::string& dir) {
    int n = 0;
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        std::string full = dir + "/" + name;
        struct stat st;
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            n += clearMissFiles(full);
        } else if (name.size() > 5 && name.compare(name.size() - 5, 5, ".miss") == 0 &&
                   std::remove(full.c_str()) == 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

int clearMissMarkers(const std::string& basePath) {
    int n = clearMissFiles(basePath + "cache/covers");
    DebugLog::line("boxart: clear %d marker miss", n);
    return n;
}

} // namespace Boxart
