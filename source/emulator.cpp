#include "emulator.h"
#include "path_utils.h"
#include "debug_log.h"
#include "platform_env.h"
#include "rominfo.h"
#include "remote_sync.h" // sysFolderForUpload(): stessa mappa sistema usata
                         // da receive/scan, qui NON se ne duplica una
#include <sys/stat.h>
#include <dirent.h>
#include <set>
#include <vector>
#include <switch.h>

#ifdef OH_LINUX
#include <unistd.h>
#include <stdlib.h>
#endif

namespace Emulator {
namespace {

// Taglia l'estensione (l'ultimo ".nome" dopo l'ultimo '/'), se c'e'.
std::string stripExt(const std::string& path) {
    size_t slash = path.find_last_of('/');
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return path; // nessuna estensione
    return path.substr(0, dot);
}

std::string toLowerLocal(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c += 32;
    return s;
}

// Cerca una ROM con base dato dentro dir: prima esatta (varianti di
// estensione gia' nel chiamante), poi scan case-insensitive dello stem
// (la SD e' quasi sempre case-preserving ma non sempre prevedibile, e
// save/ROM rinominati a mano posso differire solo per maiuscole).
std::string romInDir(const std::string& dir, const std::string& base,
                     const std::vector<std::string>& exts) {
    if (dir.empty()) return "";
    std::string d = dir;
    if (d.back() != '/') d += '/';
    for (const auto& e : exts) {
        std::string cand = d + base + e;
        if (fileExists(cand)) return cand;
    }
    DIR* dp = opendir(d.c_str());
    if (!dp) return "";
    std::string lowBase = toLowerLocal(base);
    struct dirent* ent;
    while ((ent = readdir(dp)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string stem = toLowerLocal(stemOf(ent->d_name));
        if (stem != lowBase) continue;
        std::string ext = toLowerLocal(fileName(ent->d_name).substr(stem.size()));
        for (const auto& e : exts)
            if (ext == toLowerLocal(e)) {
                std::string hit = d + ent->d_name;
                if (fileExists(hit)) { // regolare, non una dir omonima
                    closedir(dp);
                    return hit;
                }
            }
    }
    closedir(dp);
    return "";
}

} // namespace

std::string findMgba() {
#ifdef OH_LINUX
    // ZyperOS non ha RetroArch: i giochi li lancia il suo launcher (zyperos.elf
    // + diatom) e da un port non c'e' un modo documentato per chiedergli di
    // avviarne uno. Qui "nessun emulatore": l'app gestisce box/save/pokedex e
    // "Avvia gioco" resta spento (vedi UI::requestLaunchGame, che lo spiega).
    if (PlatformEnv::isZyperOS()) {
        DebugLog::line("emulator: ZyperOS, avvio giochi non supportato");
        return "";
    }
    // R36S / ArkOS: emulatore = RetroArch (installato di sistema).
    static const char* kCandidates[] = {
        "/usr/bin/retroarch",
        "/usr/local/bin/retroarch",
        "/opt/retroarch/retroarch",
    };
    for (auto* c : kCandidates)
        if (fileExists(c)) return c;
    return "";
#else
    static const char* kCandidates[] = {
        "sdmc:/switch/mGBA.nro",
        "sdmc:/switch/mgba.nro",
        "sdmc:/switch/mGBA/mGBA.nro",
        "sdmc:/switch/mgba/mgba.nro",
    };
    for (auto* c : kCandidates)
        if (fileExists(c)) return c;
    return "";
#endif
}

std::string findRomForSave(const std::string& savePath, GameType g) {
    if (savePath.empty()) return "";
    std::string base = stripExt(savePath);
    // Stesso nome del save (richiesto da mGBA per l'abbinamento), cambia
    // solo l'estensione. Provo minuscolo e MAIUSCOLO: la SD e' quasi
    // sempre case-insensitive ma non sempre case-preserving.
    std::vector<std::string> exts;
    if (isGen1File(g)) exts = {".gb", ".GB"};
    else if (isGen2File(g)) exts = {".gbc", ".GBC", ".gb", ".GB"};
    // isImportedFile() copre solo Ruby/Sapphire/Emerald (mai FR/LG, che
    // hanno anche un GameType nativo con titleId reale) -- stessa
    // combinazione isFRLG()||isImportedFile() gia' usata altrove nel
    // codebase per trattare in modo uniforme tutti i save Gen3 su file.
    // Senza isFRLG() qui, un FireRed/LeafGreen importato da file (l'unico
    // modo di averli su R36S, dove non esiste alcun titolo "installato")
    // non trovava mai la sua ROM: bottone "Avvia" sempre nascosto.
    else if (isImportedFile(g) || isFRLG(g)) exts = {".gba", ".GBA"};
    else return ""; // generazione non emulabile (es. Gen4 DS)
    for (auto& e : exts) {
        std::string cand = base + e;
        if (fileExists(cand)) return cand;
    }
    // ROM non accanto al save: cerca nelle directory ROM di sistema. Caso
    // tipico (bug copertine 2026-11-11): save nella dir canonica RetroArch
    // (saves/<sys>/) e ROM in /roms/<sys>/ — il vecchio codice guardava
    // SOLO accanto al save, quindi per quei giochi romPath restava vuoto e
    // la copertina non veniva MAI cercata (e "Avvia" spariva). La ROM
    // risolta e' la stessa del layout classico, quindi le chiavi cache
    // copertina (cache/covers/<sys>/<stem>.png) restano IDENTICHE: nessuna
    // copia di file, nessun percorso parallelo per il boxart.
    //
    // BUG (2026-11-11, trovato col log device): qui si passava a romInDir
    // il base come FULL PATH ("/home/ark/.../Nome"), ma romInDir si
    // aspetta il NOME FILE nudo — costruisce dir+base+ext e confronta lo
    // stem case-insensitive: candidato invalido e match mai vero. Il dir
    // scan non ha MAI risolto nulla su nessuna piattaforma (il caso
    // copertine RBY funzionava via fallback save-key, non qui). Fix: stem.
    std::string sys = sysFolderForUpload(g);
    std::string stem = fileName(base); // solo il nome, senza dir
    std::string hit;
#ifdef OH_LINUX
    if (!sys.empty()) hit = romInDir(PlatformEnv::romDirForSys(sys), stem, exts);
    // Layout non standard: ROM sparse direttamente in /roms/.
    if (hit.empty()) hit = romInDir(romsDir(), stem, exts);
#else
    // Switch: sdmc:/roms/ piatto.
    hit = romInDir(romsDir(), stem, exts);
#endif
#ifdef OH_LINUX
    // Gen1/Gen2 con nome save diverso dalla ROM (es. "Pokemon Crystal.srm" vs
    // "Pokemon Versione Cristallo.gbc"): abbina per GIOCO letto dai byte del
    // save e dall'header ROM, ma solo se in cartella c'e' UNA ROM di quel
    // gioco (se ce ne sono piu', meglio nessuna che quella sbagliata).
    if (hit.empty() && !sys.empty() && (isGen1File(g) || isGen2File(g))) {
        std::string gameKey;
        if (RomInfo::saveGameKey(savePath, gameKey) && !gameKey.empty()) {
            std::string rdir = PlatformEnv::romDirForSys(sys);
            std::string found;
            int n = 0;
            if (DIR* d = opendir(rdir.c_str())) {
                while (struct dirent* e = readdir(d)) {
                    std::string nm = e->d_name;
                    size_t dot = nm.find_last_of('.');
                    if (dot == std::string::npos) continue;
                    std::string ex = nm.substr(dot);
                    for (char& c : ex) c = (char)std::tolower((unsigned char)c);
                    if (ex != ".gb" && ex != ".gbc") continue;
                    RomInfo::Info ri;
                    if (RomInfo::detect(rdir + nm, ri) && ri.game == gameKey) {
                        found = rdir + nm;
                        n++;
                    }
                }
                closedir(d);
            }
            if (n == 1) hit = found;
        }
    }
#endif
    if (!hit.empty())
        DebugLog::line("findRomForSave: ROM '%s' trovata via dir scan (save %s)",
                       hit.c_str(), savePath.c_str());
    else {
        // Diagnostica miss, UNA volta per save: findRomForSave gira ad ogni
        // draw della barra di stato, un log per-frame sarebbe spam. Serve a
        // capire i casi reali tipo il save FR in ~/.config/retroarch/saves/
        // che non risolveva la ROM in /roms/gba (2026-11-11).
        static std::set<std::string> loggedMiss;
        if (loggedMiss.insert(savePath).second)
            DebugLog::line("findRomForSave: miss (save %s, sys '%s', romsDir '%s')",
                           savePath.c_str(), sys.c_str(), romsDir().c_str());
    }
    return hit;
}

// Sceglie il core RetroArch in base all'estensione della ROM.
// Su ArkOS/R36S GB, GBC e GBA usano tutti il core mGBA (come da
// es_systems.cfg), che gestisce tutte e tre le generazioni.
static std::string retroarchCoreFor(const std::string& romPath) {
    (void)romPath;
    return "mgba";
}

bool launchInMgba(const std::string& mgbaPath, const std::string& romPath) {
    if (mgbaPath.empty() || romPath.empty()) return false;
#ifdef OH_LINUX
    // R36S: l'app deve cedere il display (DRM master unico) a RetroArch.
    // fork(): il child exec RetroArch via un wrapper che, al termine,
    // rilanciera' OpenHomeNX (il parent ritorna true e l'app esce; lo
    // script di lancio /roms/ports gestisce la riapertura). RetroArch
    // salva i .sav accanto alla ROM (stesso nome), coerente con il
    // rilevamento di findRomForSave().
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        // Child: exec del comando retroarch. Dopo l'uscita di retroarch,
        // /roms/ports/OpenHomeNX.sh (formato port unico; fallback legacy
        // /roms/ports/OpenHomeNX/OpenHomeNX.sh) rilanciera' l'app (vedi lo
        // script di avvio). Qui basta lanciare retroarch e uscire.
        std::string core = retroarchCoreFor(romPath);
        // Path core di ArkOS (vedi es_systems.cfg). Fallback su path comuni.
        std::string corePath;
        const char* kCores[] = {
            "/home/ark/.config/retroarch/cores/mgba_libretro.so",
            "/home/ark/.config/retroarch/cores/gambatte_libretro.so",
            "/usr/lib/libretro/mgba_libretro.so",
        };
        for (const char* c : kCores)
            if (fileExists(c)) { corePath = c; break; }
        if (corePath.empty()) { corePath = "/home/ark/.config/retroarch/cores/" + core + "_libretro.so"; }
        std::string argv = std::string(mgbaPath) + " -L " + corePath + " \"" + romPath + "\"";
        execl("/bin/sh", "sh", "-c", argv.c_str(), (char*)nullptr);
        _exit(127); // execl fallito
    }
    // Parent: l'app esce (il chiamante fa running=false), il child tiene
    // il display per RetroArch.
    return true;
#else
    if (!envHasNextLoad()) return false; // non chainloadabile (es. da salto Album)
    // Argomenti tra virgolette: argv.c parsa il nextLoad splittando su spazi
    // ma rispetta le virgolette, quindi path con spazi/parentesi (comuni nei
    // nomi rom) restano un unico argomento.
    std::string argv = "\"" + mgbaPath + "\" \"" + romPath + "\"";
    envSetNextLoad(mgbaPath.c_str(), argv.c_str());
    return true;
#endif
}

} // namespace Emulator
