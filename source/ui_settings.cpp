#include "ui.h"
#include "platform_env.h"
#include "ui_util.h"
#include "i18n.h"
#include "crypto_engine.h"
#include "debug_log.h"
#include "nro_version.h"
#include "app_version.h"
#include "update_net.h"
#include "remote_sync.h"
#include "mdns.h"
#include "forwarder.h"
#include "settings_cfg.h"
#include "emulator.h"
#include "trade_evo.h"
#include "boxart.h"
#include "job.h"
#include "rominfo.h"
#include "pokedex.h"

#include <algorithm>
#include <map>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <sys/stat.h>
#ifdef OH_USB_UPDATE
#include <usbhsfs.h>
#endif


// removeRecursive(): definita in ui_backups.cpp (usata anche da openSettings()), non piu' static.
bool removeRecursive(const std::string& p);
// updateCfgPaths/fileHasKey/updateCfgHome/parseUpdateCfgFile: definite in ui_update.cpp
// (usate anche qui per le righe update.cfg custom in Sviluppatore), non piu' static.
// UpdateCfg (il tipo) e' in include/ui.h, condivisa.
void updateCfgPaths(const std::string& basePath, std::string& cfg, std::string& off);
bool fileHasKey(const std::string& path, const std::string& want);
std::string updateCfgHome(const std::string& basePath);
void parseUpdateCfgFile(const std::string& path, UpdateCfg& out, bool channelOnly);
bool readUpdateCfg(const std::string& basePath, UpdateCfg& out);
// entryDiskSize: definita in ui_backups.cpp (usata anche da openSettings() qui), non piu' static.
uint64_t entryDiskSize(const std::string& p);
// readQuickMenu: definita piu' sotto in questo stesso file, ma usata anche prima (settingsRowValue).
bool readQuickMenu(const std::string& basePath);

static std::string normalizeRowLabel() { return i18n::get(StrKey::SetNormalizeSave); }
static std::string boxartStyleLabel(int v) {
    if (v == 1) return i18n::get(StrKey::ScraperBoxartStyle2d);
    if (v == 2) return i18n::get(StrKey::ScraperBoxartStyle3d);
    return i18n::get(StrKey::ScraperBoxartStyleLocale);
}

static std::string boxStyleLabel(int v) {
    if (v == 1) return i18n::get(StrKey::BoxStyleRetro);
    if (v == 2) return i18n::get(StrKey::BoxStyleGallery);
    return i18n::get(StrKey::BoxStyleClassic);
}

static std::string readDefaultUser(const std::string& basePath);
int UI::defaultUserIndex() const {
    std::string want = readDefaultUser(basePath_);
    if (want.empty()) return -1;
    const auto& users = account_.profiles();
    for (int i = 0; i < (int)users.size(); i++)
        if (users[i].nickname == want) return i;
    return -1;
}

static std::vector<DevRow> devRowList(bool debugOn, bool sendOn);
static std::vector<int> syncRowList(bool manual, bool paired);
static std::vector<int> appearanceRowList(bool gallery);
void UI::openSettings() {
    // Se si apre Impostazioni da dentro il Box Remoto (es. dal gear, non
    // dalla B sulla griglia) senza chiuderlo prima, importedGames_/
    // availableGames_ restano scambiati con la lista remota (1-2 save) per
    // il resto della sessione -- "Aggiorna BoxArt" vede solo quei pochi
    // giochi invece di tutti gli import locali (bug reale, causa di
    // "trova 0 copertine" con un box remoto aperto e mai chiuso). L'unico
    // altro punto che ripristina lo stato locale era il B sulla griglia
    // (ui_selectors.cpp) -- stessa guardia qui, unico punto d'ingresso.
    if (remoteBoxActive_) closeRemoteBox();
    showSettings_ = true;
    setCat_ = 0;
    setRow_ = 0;
    setFocusLeft_ = true;
    // Tendine: niente animazione fantasma alla prima apertura -- le molle
    // partono solo se qualcosa cambia mentre le impostazioni sono aperte.
    apG_.reset(appearanceRowList(gameSelectorLayout_ == GameSelectorLayout::Gallery));
    emuAnim_.reset(mgbaPath_.empty() ? 1.0f : 0.0f);
    modUrlAnim_.reset(sendAvailable() ? 0.0f : 1.0f);
    devG_.reset(devRowList(DebugLog::enabled(), sendAvailable()));
    syncG_.reset(syncRowList(!Settings::syncConnAuto(), !Settings::syncServerInstance().empty()));
    showGameSelMenu_ = false;
    if (langList_.empty()) langList_ = i18n::availableLangs();
    // Rilevamento emulatore (v1: solo mGBA): idempotente, gia' fatto al
    // boot (vedi ui.cpp) -- qui e' solo un fallback difensivo.
    ensureMgbaChecked();
    markDirty();
}

// Potatura cumulativa per pool (titoli o SD): dal piu vecchio finche il
// totale supera il tetto unico. Mai i manuali, mai sotto 1 voce.
uint64_t UI::prunePoolToCap(bool fileBacked) {
    long mb = backupCapMb(fileBacked);
    if (mb <= 0) return 0;
    uint64_t cap = (uint64_t)mb * 1024 * 1024;
    std::vector<std::string> all;
    for (GameType g : availableGames_) {
        bool title = titleIdOf(g) >= 0x0100000000010000ULL;
        if (title == !fileBacked) {
            auto e = autoBackupEntries(g);
            all.insert(all.end(), e.begin(), e.end());
        }
    }
    std::sort(all.begin(), all.end()); // nomi timestamp: oldest first
    uint64_t total = 0;
    for (auto& e : all) total += entryDiskSize(e);
    uint64_t freed = 0;
    while (total > cap && all.size() > 1) {
        std::string oldest = all.front();
        all.erase(all.begin());
        uint64_t sz = entryDiskSize(oldest);
        if (removeRecursive(oldest)) {
            total -= (sz < total) ? sz : total;
            freed += sz;
            DebugLog::line("backup prune pool: %s (-%llu B)", oldest.c_str(), (unsigned long long)sz);
        } else {
            DebugLog::line("backup prune pool FAILED: %s", oldest.c_str());
            break;
        }
    }
    return freed;
}

bool UI::sendAvailable() const {
    if (!DebugLog::enabled()) return false;
    UpdateCfg cfg;
    readUpdateCfg(basePath_, cfg);
    return !cfg.url.empty();
}

// update.cfg (attivo) o update.cfg.off (spento): basta che esista uno dei
// due (in basePath_ o nel percorso fisso) per mostrare toggle ed edit.
bool UI::hasCustomUrlFile(const std::string& basePath) {
    const std::string dirs[] = { basePath, "sdmc:/switch/OpenHomeNX/" };
    for (auto& d : dirs) {
        struct stat st;
        if (stat((d + "update.cfg").c_str(), &st) == 0) return true;
        if (stat((d + "update.cfg.off").c_str(), &st) == 0) return true;
    }
    return false;
}

// Trova update.cfg attivo (suo path) ed eventuale .off. "" se assenti.
void UI::findUpdateCfgFiles(const std::string& basePath, std::string& cfg, std::string& off) {
    updateCfgPaths(basePath, cfg, off); // unica implementazione (vedi sopra)
}

// URL custom da update.cfg o .off (per precompilare l'edit).
std::string UI::customUrlAny(const std::string& basePath) {
    std::string cfg, off;
    findUpdateCfgFiles(basePath, cfg, off);
    for (auto& p : {cfg, off}) {
        if (p.empty()) continue;
        std::ifstream f(p);
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("url=", 0) == 0) return line.substr(4);
        }
    }
    return "";
}

// Scrive key= a path esplicito preservando le altre righe.
static bool setKeyInFile(const std::string& dst, const std::string& key,
                         const std::string& value) {
    std::vector<std::string> lines;
    std::string line;
    bool found = false;
    {
        // Lo stream di lettura va CHIUSO prima di aprire in scrittura:
        // su FatFs tenere entrambi aperti sullo stesso file esistente
        // fa fallire l'open in truncate (bug 2026-09-12: 46 scritture
        // .off fallite, solo creazioni riuscite).
        std::ifstream f(dst);
        if (f.good()) {
            while (std::getline(f, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                auto eq = line.find('=');
                std::string k = (eq == std::string::npos) ? line : line.substr(0, eq);
                if (k == key) { line = key + "=" + value; found = true; }
                lines.push_back(line);
            }
        }
    }
    if (!found) lines.push_back(key + "=" + value);
    std::ofstream o(dst, std::ios::trunc);
    if (!o.good()) {
        DebugLog::line("updatecfg: scrittura %s fallita", dst.c_str());
        return false;
    }
    for (auto& l : lines) o << l << "\n";
    return true;
}

// Dopo ogni scrittura: se esiste un secondo file senza url, è un'esca
// di un write passato — ripiega il channel nella home (se manca) e
// rimuovila, così lo split-brain si autoripara al primo toggle.
static void updateCfgFoldDecoys(const std::string& basePath, const std::string& home) {
    std::string cfg, off;
    updateCfgPaths(basePath, cfg, off);
    for (const auto& other : {cfg, off}) {
        if (other.empty() || other == home) continue;
        if (fileHasKey(other, "url")) continue; // vero config, non esca
        if (!fileHasKey(home, "channel")) {
            UpdateCfg tmp;
            parseUpdateCfgFile(other, tmp, true);
            if (!tmp.channel.empty()) setKeyInFile(home, "channel", tmp.channel);
        }
        std::remove(other.c_str());
        DebugLog::line("updatecfg: esca %s ripiegata", other.c_str());
    }
}

// Scrive una chiave key= nel file home (mai esche, vedi REGOLA HOME).
bool UI::writeUpdateCfgKey(const std::string& basePath, const std::string& key,
                            const std::string& value) {
    std::string home = updateCfgHome(basePath);
    if (!setKeyInFile(home, key, value)) return false;
    updateCfgFoldDecoys(basePath, home);
    return true;
}

// Scrive url= in update.cfg preservando le altre chiavi; attiva (toglie .off).
bool UI::writeUpdateCfgUrl(const std::string& basePath, const std::string& url) {
    std::string cfg, off;
    findUpdateCfgFiles(basePath, cfg, off);
    std::string dst = cfg.empty() ? basePath + "update.cfg" : cfg;
    std::vector<std::string> lines;
    std::string line;
    bool found = false;
    {
        // Vedi setKeyInFile: chiudere la lettura prima del truncate,
        // altrimenti su FatFs l'open fallisce a file esistente.
        std::ifstream f(dst);
        if (f.good()) {
            while (std::getline(f, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("url=", 0) == 0) { line = "url=" + url; found = true; }
                lines.push_back(line);
            }
        }
    }
    if (!found) lines.push_back("url=" + url);
    std::ofstream o(dst, std::ios::trunc);
    if (!o.good()) return false;
    for (auto& l : lines) o << l << "\n";
    if (!off.empty() && off != dst) std::remove(off.c_str());
    std::string baseOff = basePath + "update.cfg.off";
    if (baseOff != off) std::remove(baseOff.c_str());
    return true;
}

// Righe categoria 5 (Sviluppatore) in ordine di visualizzazione.
// UNICA fonte di verita' per count/label/value/activate di cat.5:
// aggiungere una voce = un enumeratore in ui.h + un push_back sotto + un
// case nelle tre funzioni. Niente piu' aritmetica settingsRowCount(5)-N
// sparsa (era fragile: 11 siti da tenere in sync a mano).
static std::vector<DevRow> devRowList(bool debugOn, bool sendOn) {
    std::vector<DevRow> v = { DevRow::DbgToggle, DevRow::QuickMenu };
    if (debugOn) { v.push_back(DevRow::ClearBp); v.push_back(DevRow::Normalize); v.push_back(DevRow::ClearGal); }
    if (sendOn) { v.push_back(DevRow::SendLog); v.push_back(DevRow::Crash); }
    // Promosse in Aspetto/Dati: qui restano solo debug vero + DevSync ultimo.
    v.push_back(DevRow::ProbeTimeout);
    // Dimentica dispositivo solo se c'e' un host salvato (altrimenti la
    // scansione parte gia' da zero e la voce non serve).
    if (!Settings::remoteSyncHost().empty()) v.push_back(DevRow::DevForget);
    v.push_back(DevRow::ExtractWp); // sempre: installa sfondi veri dalle ROM
    v.push_back(DevRow::DevSync);
    return v;
}
static DevRow devRowAt(const std::vector<DevRow>& v, int row) {
    if (v.empty()) return DevRow::DevSync; // non succede mai, difensivo
    if (row < 0) return v.front();
    if (row >= (int)v.size()) return v.back();
    return v[(size_t)row];
}

std::vector<int> UI::apShownList() const {
    if (!apG_.drawn.empty()) return apG_.drawn;
    return appearanceRowList(gameSelectorLayout_ == GameSelectorLayout::Gallery); // pre-apertura
}

std::vector<DevRow> UI::devShownList() const {
    if (!devG_.drawn.empty()) return devG_.drawn;
    return devRowList(DebugLog::enabled(), sendAvailable()); // pre-apertura
}

std::vector<int> UI::syncShownList() const {
    if (!syncG_.drawn.empty()) return syncG_.drawn;
    // Pre-apertura: come sopra, lista live.
    return syncRowList(!Settings::syncConnAuto(), !Settings::syncServerInstance().empty());
}

int UI::sysEmuRow() const {
#ifdef OH_LINUX
    // Niente riga "Installa launcher" (forwarder Switch, senza senso qui):
    // Emulatore sale a 1.
    if (!mgbaPath_.empty()) return 1;
    if (!emuAnim_.settled(1.0f)) return 1; // ghost in chiusura
    return -1;
#else
    if (!mgbaPath_.empty()) return 2;
    if (!emuAnim_.settled(1.0f)) return 2; // ghost in chiusura
    return -1;
#endif
}
int UI::sysConfirmRow() const {
#ifdef OH_LINUX
    return sysEmuRow() >= 0 ? 2 : 1;
#else
    return sysEmuRow() >= 0 ? 3 : 2;
#endif
}

// Ordine visivo dei tab (Sincronizzazione prima di Sviluppatore,
// Sviluppatore ultima): i numeri cat restano quelli storici, solo i tab si
// mostrano in quest'ordine. Unica fonte di verita' per draw + nav (D-pad
// usava %7 e non raggiungeva mai l'ottavo tab: ora passa da qui).
static int settingsTabOrder(int pos) {
    static const int kOrder[8] = {0, 1, 2, 3, 4, 6, 7, 5};
    if (pos < 0) pos = 0;
    if (pos > 7) pos = 7;
    return kOrder[pos];
}
static int settingsTabPos(int cat) {
    for (int i = 0; i < 8; i++)
        if (settingsTabOrder(i) == cat) return i;
    return 0;
}
static int settingsTabMove(int cat, int d) {
    return settingsTabOrder((settingsTabPos(cat) + d + 8) % 8);
}

// Cat 3 (Dati): righe VISIBILI -> id logico. Unica fonte per count/label/
// value/activate/slider. Su R36S "Banche esterne"/"Cerca altre banche locali"
// (8,9) non servono; su ZyperOS le cartelle (0) sono fisse.
static std::vector<int> dataRowList() {
    std::vector<int> v;
#ifdef OH_LINUX
    const int total = 8; // 0..7 (8 e 9 nascoste)
#else
    const int total = 13;
#endif
    for (int i = 0; i < total; i++) {
#ifdef OH_LINUX
        if (PlatformEnv::isZyperOS() && i == 0) continue;
#endif
        v.push_back(i);
    }
    return v;
}
static int dataRowAt(int row) {
    std::vector<int> v = dataRowList();
    if (row < 0 || row >= (int)v.size()) return v.empty() ? 1 : v.back();
    return v[(size_t)row];
}
int UI::settingsRowCount(int cat) const {
    switch (cat) {
        case 0: return 1; // Utente predefinito
        case 1: return (int)apShownList().size(); // vedi appearanceRowList: unica fonte di verita'
        case 2: return sysConfirmRow() + 1; // Core [+ Launcher solo Switch] [+ Emulatore] + Conferma uscita
        case 3: return (int)dataRowList().size(); // vedi dataRowList()
        case 4: {
            // Sorgente/edit custom solo con debug: l'utente normale resta su GitHub.
            // Modifica compare solo a sorgente custom ATTIVA (sendAvailable):
            // hasCustomUrlFile era vera anche col solo .off residuo dopo il
            // passaggio a GitHub, e la riga restava visibile a vuoto.
            // Ghost tendina: resta finche' la molla non si e' chiusa.
            int n = 4;
            if (sendAvailable() || !modUrlAnim_.settled(1.0f)) n = 5;
            return n; // Boot, Check, Sorgente, Canale [, Modifica]
        }
        case 5: // vedi devRowList() sopra: unica fonte di verita'
            return (int)devShownList().size();
        case 6: // vedi syncRowList(): unica fonte di verita'
            return (int)syncShownList().size();
        default: return 2; // Versione, Crediti
    }
}

// Lista righe logiche cat 6 (live, non in transizione): 0 AutoBoot,
// 1 Connessione, 2 Tipo [, 3 Server, 4 Utente, 5 Password, 6 Connetti solo
// in Manuale], 7 Dispositivo [, 8 Dissocia se associato]. Unica fonte di
// verita' per syncG_ (GhostList) come devRowList per cat 5.
static std::vector<int> syncRowList(bool manual, bool paired) {
    // Modello B (niente riga modo): 0 AutoBoot, 1 Connessione
    // [, 2 Server, 3 Utente, 4 Password solo in Manuale],
    // 5 Dispositivo [, 6 Dissocia se associato]. Il ruolo (server/device)
    // si auto-rileva alla connessione; associato ⟺ server (il pair filtra
    // hub). Legacy R36S: sweep + login diretto invariati (device).
    std::vector<int> v = {0, 1};
    if (manual) v.insert(v.end(), {2, 3, 4});
    v.push_back(5);
    if (paired) v.push_back(6);
    return v;
}
// Tag visualizzato -> logico con guardia (come devRowAt): la lista
// disegnata puo' essere quella congelata in transizione.
static int syncRowAt(const std::vector<int>& v, int row) {
    if (v.empty()) return 5; // difensivo: Dispositivo
    if (row < 0) return v.front();
    if (row >= (int)v.size()) return v.back();
    return v[(size_t)row];
}

// Righe categoria 1 (Aspetto) in ordine di visualizzazione — stessa
// disciplina di devRowList/syncRowList: UNICA fonte di verita' per
// count/label/value/activate/disegno, mai piu' un ciclo di disegno separato
// con indici propri (era la causa di un bug reale: una riga nuova aggiunta
// alle tre funzioni canoniche ma mai al vecchio ciclo hardcoded in
// drawSettingsPopup, 2026-09-30). Zoom (3) e Menu radiale (4) sono voci
// morte in layout Galleria — via appearanceRowList, non piu' un
// row+2 aritmetico.
static std::vector<int> appearanceRowList(bool gallery) {
    std::vector<int> v = {0, 1, 2}; // Tema, Lingua, Layout
    if (!gallery) { v.push_back(3); v.push_back(4); } // Zoom, Menu radiale
    v.push_back(5); v.push_back(6); v.push_back(7); // Stile boxart, Animazione scambio, Dock
    v.push_back(8); // Stile box
    v.push_back(9); // Reset dock
    return v;
}
static int appearanceRowAt(const std::vector<int>& v, int row) {
    if (v.empty()) return 9; // difensivo: Reset dock
    if (row < 0) return v.front();
    if (row >= (int)v.size()) return v.back();
    return v[(size_t)row];
}

// Frame tendina UNICO (era duplicato tra Aspetto e loop generico): stessa
// Frame tendina condiviso: vedi collapse* in ui.h (usati qui, nei popup
// generici e nel menu rapido).
static std::string readDefaultUser(const std::string& basePath);
std::string UI::settingsRowLabel(int cat, int row) const {
    if (cat == 0) return i18n::get(StrKey::SetDefaultUser);
    if (cat == 1) {
        int r = appearanceRowAt(apShownList(), row);
        if (r == 0) return i18n::get(StrKey::SetTheme);
        if (r == 1) return i18n::get(StrKey::SetLanguage);
        if (r == 2) return i18n::get(StrKey::SetGalleryLayout);
        if (r == 3) return i18n::get(StrKey::SetZoom);
        if (r == 4) return i18n::get(StrKey::SetRadialMenu);
        if (r == 5) return i18n::get(StrKey::ScraperBoxartStyle);
        if (r == 6) return i18n::get(StrKey::SetTradeAnim);
        if (r == 7) return i18n::get(StrKey::SetDockVisible);
        if (r == 8) return i18n::get(StrKey::SetBoxStyle);
        return i18n::get(StrKey::SetDockReset);
    }
    if (cat == 2) {
        if (row == 0) return i18n::get(StrKey::SetCore);
#ifdef OH_LINUX
        // Su Linux niente "Installa launcher" (forwarder solo Switch):
        // la riga 1 e' gia' l'emulatore (vedi sysEmuRow).
#else
        if (row == 1) return i18n::get(StrKey::SetInstallLauncher);
#endif
        if (row == sysConfirmRow()) return i18n::get(StrKey::SetConfirmExit);
        return i18n::get(StrKey::SetDefaultEmulator);
    }
    if (cat == 3) {
        row = dataRowAt(row);
        if (row == 0) return i18n::get(StrKey::SetSavePaths);
        if (row == 1) return i18n::get(StrKey::SetScan);
        if (row == 2) return i18n::get(StrKey::SetBackupMax);
        if (row == 3) return i18n::get(StrKey::SetBackupClean);
        if (row == 4) return i18n::get(StrKey::ScraperRenameTitle);
        if (row == 5) return i18n::get(StrKey::ScraperBoxartTitle);
        if (row == 6) return i18n::get(StrKey::ScraperBoxartClear);
        if (row == 7) return i18n::get(StrKey::ShowRomsNoSaveTitle);
#ifdef OH_LINUX
        if (row == 8) return i18n::get(StrKey::SearchOtherBanksTitle);
        if (row == 9) return i18n::get(StrKey::ExtBanksWriteTitle);
#else
        if (row == 8) return i18n::get(StrKey::ShowFrlgRomsTitle);
        if (row == 9) return i18n::get(StrKey::SyncFrlgTitle);
        if (row == 10) return i18n::get(StrKey::AutoSyncFrlgTitle);
        if (row == 11) return i18n::get(StrKey::SearchOtherBanksTitle);
        if (row == 12) return i18n::get(StrKey::ExtBanksWriteTitle);
#endif
        return i18n::get(StrKey::SearchOtherBanksTitle); // irraggiungibile, difensivo
    }
    if (cat == 4) {
        if (row == 0) return i18n::get(StrKey::SetCheckUpdate);
        if (row == 1) return i18n::get(StrKey::SetUpdateBoot);
        if (row == 2) return i18n::get(StrKey::SetSource);
        if (row == 3) return i18n::get(StrKey::SetChannel);
        return i18n::get(StrKey::SetEditUrl);
    }
    if (cat == 5) {
        // Dispatch per tag (devRowList): robusto a debug on/off e rete on/off,
        // niente piu' collisioni tra indici di testa e settingsRowCount(5)-N.
        switch (devRowAt(devShownList(), row)) {
            case DevRow::DevSync: return i18n::get(StrKey::DevSyncTitle);
            case DevRow::ExtractWp: return i18n::get(StrKey::ExtractWpTitle);
            case DevRow::DevForget: return i18n::get(StrKey::DevForgetTitle);
            case DevRow::ProbeTimeout: return i18n::get(StrKey::ProbeTimeoutTitle);
            case DevRow::DbgToggle: return i18n::get(StrKey::SetDebugToggle);
            case DevRow::QuickMenu: return i18n::get(StrKey::SetDbgMenu);
            case DevRow::ClearBp: return i18n::get(StrKey::ClearBpHistTitle);
            case DevRow::Normalize: return normalizeRowLabel();
            case DevRow::ClearGal: return i18n::get(StrKey::ClearGalCacheTitle);
            case DevRow::SendLog: return i18n::get(StrKey::SendLogTitle);
            case DevRow::Crash: return i18n::get(StrKey::CrashReportTitle);
        }
        return i18n::get(StrKey::CrashReportTitle); // irraggiungibile, difensivo
    }
    if (cat == 6) {
        // Sincronizzazione save: dispatch per tag (syncShownList, come
        // devRowList per cat 5). Robusto al toggle Auto/Manuale in
        // transizione: la lista disegnata e' quella congelata.
        int l = syncRowAt(syncShownList(), row);
        if (l == 0) return i18n::get(StrKey::SyncAutoBoot);
        if (l == 1) return i18n::get(StrKey::SyncConn);
        if (l == 2) return i18n::get(StrKey::SyncServer);
        if (l == 3) return i18n::get(StrKey::SyncUser);
        if (l == 4) return i18n::get(StrKey::SyncPass);
        if (l == 5) {
            if (Settings::syncServerInstance().empty())
                return i18n::get(StrKey::SyncSearch);
            return i18n::get(StrKey::SyncDevice);
        }
        return i18n::get(StrKey::SyncUnpair);
    }
    if (row == 0) return i18n::get(StrKey::SetVersion);
    return i18n::get(StrKey::SetCredits);
}
std::string UI::settingsRowValue(int cat, int row) {
    if (cat == 0) {
#ifdef OH_LINUX
        // R36S/ZyperOS: il "profilo" e' il nome giocatore del sync.
        std::string pn = Settings::profileName();
        return pn.empty() ? i18n::get(StrKey::SetUserAsk) : pn;
#endif
        std::string want = readDefaultUser(basePath_);
        if (want.empty()) return i18n::get(StrKey::SetUserAsk);
        return want;
    }
    if (cat == 1) {
        int r = appearanceRowAt(apShownList(), row);
        if (r == 0) return getThemeName(themeIndex_);
        if (r == 1) return langDisplayName(i18n::currentLang());
        if (r == 2)
            return (gameSelectorLayout_ == GameSelectorLayout::Gallery)
                 ? i18n::get(StrKey::LayoutGallery) : i18n::get(StrKey::LayoutClassic);
        if (r == 3) return std::to_string(zoomGrow_) + "px";
        if (r == 4) return Settings::radialMenu() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        if (r == 5) return boxartStyleLabel(Settings::boxartStyle());
        if (r == 6) return Settings::tradeAnim() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        if (r == 7) {
            if (!dockLoaded_) dockStateLoad();
            return dockState_.visible ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        }
        if (r == 8) return boxStyleLabel(Settings::boxStyle());
        return ""; // Reset dock: riga azione, niente valore
    }
    if (cat == 2) {
        if (row == 0)
            return useOpenHome() ? i18n::get(StrKey::SetCoreOh) : i18n::get(StrKey::SetCorePk);
#ifndef OH_LINUX
        if (row == 1) return ""; // riga azione, come "Scansiona": niente valore a destra
#endif
        if (row == sysConfirmRow())
            return Settings::confirmExit() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
#ifdef OH_LINUX
        // La riga compare solo se rilevato: su R36S findMgba() trova
        // retroarch (lanciato poi col core mgba), quindi si mostra
        // RetroArch e non mGBA per non confondere.
        if (PlatformEnv::isZyperOS()) return i18n::get(StrKey::SetEmuZyper);
        return "RetroArch (mgba)"; // riga info: emulatore rilevato, nessuna azione
#else
        return "mGBA"; // riga info: unico emulatore supportato per ora
#endif
    }
    if (cat == 3) {
        row = dataRowAt(row);
        if (row == 0) {
            int on = 0;
            for (auto& e : importPaths_)
                if (e.enabled) on++;
            // "N (M ON)": la riga toggle USB della lista non e un percorso.
            return std::to_string((int)importPaths_.size()) + " (" +
                   std::to_string(on) + " " + i18n::get(StrKey::SetOn) + ")";
        }
        if (row == 1) return "";
        if (row == 2)
            return std::to_string(backupCapMb(false)) + " MB";
        if (row == 3 || row == 4 || row == 5 || row == 6) return ""; // righe azione
        if (row == 7) return Settings::showRomsWithoutSave() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
#ifdef OH_LINUX
        if (row == 8) return Settings::searchOtherLocalBanks() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        if (row == 9) return Settings::extBankWrite() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
#else
        if (row == 8) return Settings::showFrlgRoms() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        if (row == 9) return ""; // bottone sync: niente valore
        if (row == 10) return Settings::frlgAutoSync() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        if (row == 11) return Settings::searchOtherLocalBanks() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        if (row == 12) return Settings::extBankWrite() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
#endif
        return "";
    }
    if (cat == 4) {
        if (row == 0) return ""; // riga azione manuale, niente valore a destra
        if (row == 1) {
            // Check al boot: default ON se l'utente non ha espresso preferenza.
            // Coerente con readUpdateAutoCfg() che tratta la chiave mancante come ON.
            UpdateCfg cfg;
            readUpdateCfg(basePath_, cfg);
            return cfg.autoOn ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        }
        if (row == 2) {
            // Solo GitHub/Custom, mai l'IP (quello sta sotto).
            UpdateCfg cfg;
            readUpdateCfg(basePath_, cfg);
            return cfg.url.empty() ? "GitHub" : "Custom";
        }
        if (row == 3) {
            UpdateCfg cfg;
            readUpdateCfg(basePath_, cfg);
            return cfg.channel == "beta" ? i18n::get(StrKey::ChannelBeta)
                                         : i18n::get(StrKey::ChannelStable);
        }
        // Modifica: mostra l'indirizzo custom a destra (come un tempo).
        std::string cu = customUrlAny(basePath_);
        if (cu.empty()) return "";
        auto proto = cu.find("://");
        std::string h = (proto == std::string::npos) ? cu : cu.substr(proto + 3);
        auto slash = h.find('/');
        if (slash != std::string::npos) h = h.substr(0, slash);
        return h;
    }
    if (cat == 5) {
        switch (devRowAt(devShownList(), row)) {
            case DevRow::DbgToggle:
                return DebugLog::enabled() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
            case DevRow::QuickMenu:
                return readQuickMenu(basePath_) ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
            case DevRow::ProbeTimeout:
                return std::to_string(Settings::remoteSyncProbeMs()) + "ms";
            default:
                return ""; // righe azione, niente valore a destra
        }
    }
    if (cat == 6) {
        int l = syncRowAt(syncShownList(), row);
        if (l == 0)
            return Settings::syncAutoBoot() ? i18n::get(StrKey::SetOn) : i18n::get(StrKey::SetOff);
        if (l == 1)
            return Settings::syncConnAuto() ? i18n::get(StrKey::SyncConnAuto)
                                            : i18n::get(StrKey::SyncConnManual);
        if (l == 2) {
            std::string h = Settings::remoteSyncHost();
            return h.empty() ? i18n::get(StrKey::SyncNone) : h;
        }
        if (l == 3) return Settings::remoteSyncUser();
        if (l == 4) return Settings::remoteSyncPass().empty() ? i18n::get(StrKey::SyncNone) : "***";
        if (l == 5) {
            std::string inst = Settings::syncServerInstance();
            return inst.empty() ? i18n::get(StrKey::SyncNone) : inst;
        }
        return ""; // Dissocia: label fissa, niente valore
    }
    if (row == 0) {
#ifdef BUILD_SHA
        return std::string("v") + APP_VERSION + " (" + BUILD_SHA + ")";
#else
        return "v" APP_VERSION;
#endif
    }
    return "";
}

static std::string readDefaultUser(const std::string& basePath) {
    (void)basePath;
    return Settings::defaultUser();
}

// Menu debug rapido: ON = il gear apre il menu + classico, OFF = le impostazioni.
// Non piu' static: usata anche da handleGameSelectorInput() in ui_selectors.cpp.
bool readQuickMenu(const std::string& basePath) {
    (void)basePath;
    return Settings::quickMenu();
}

static void writeQuickMenu(const std::string& basePath, bool on) {
    (void)basePath;
    Settings::setQuickMenu(on);
}

static bool writeBackupMb(const std::string& basePath, long mb) {    std::string path = updateCfgHome(basePath);
    std::vector<std::string> lines;
    std::string line;
    bool found = false;
    {
        // Vedi setKeyInFile: chiudere la lettura prima del truncate.
        std::ifstream f(path);
        if (f.good()) {
            while (std::getline(f, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                auto eq = line.find('=');
                std::string k = (eq == std::string::npos) ? line : line.substr(0, eq);
                if (k == "backup_mb") { line = "backup_mb=" + std::to_string(mb); found = true; }
                lines.push_back(line);
            }
        }
    }
    if (!found) lines.push_back("backup_mb=" + std::to_string(mb));
    std::ofstream o(path, std::ios::trunc);
    if (!o.good()) {
        DebugLog::line("updatecfg: scrittura %s fallita", path.c_str());
        return false;
    }
    for (auto& l : lines) o << l << "\n";
    updateCfgFoldDecoys(basePath, path);
    return true;
}

// URL update.cfg via mDNS invece di digitarla a mano (feedback diretto: su
// R36S non c'e' tastiera virtuale, beginTextInput(EditUpdateUrl) era un
// no-op silenzioso — l'unico modo era editare update.cfg a mano). Cerca
// _ohnx-sync._tcp come il pairing sync, ma filtra role=="update" (pubblicato
// da tools/serve_upload.py / release.sh serve, mai dall'hub vero). Stesso
// schema TXT, stessa funzione C mdnsQueryOhnx — nessun nuovo servizio mDNS.
void UI::editUpdateUrlSmart() {
    MdnsOhnxResult found[MDNS_MAX_RESULTS];
    int nFound = -1;
    bool cancel = false;
    BackgroundJob job;
    auto worker = [&](BackgroundJob& j) {
        (void)j;
        nFound = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2000, &cancel);
    };
    if (!job.start(worker)) {
        nFound = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2000, nullptr);
    } else {
        pumpJobCancel(job, cancel, i18n::get(StrKey::SetEditUrlHdr));
    }
    DebugLog::line("settings: editUpdateUrlSmart mdns nFound=%d cancel=%d", nFound, (int)cancel);
    if (cancel) return;

    std::vector<MdnsOhnxResult> servers;
    if (nFound > 0) {
        for (int i = 0; i < nFound; i++)
            if (std::string(found[i].role).find("update") != std::string::npos)
                servers.push_back(found[i]);
    }
    DebugLog::line("settings: editUpdateUrlSmart server role=update trovati=%d", (int)servers.size());

    if (!servers.empty()) {
        int pick = 0;
        if (servers.size() > 1) {
            pick = pickSyncHub(servers);
            if (pick < 0) return; // annullato
        }
        std::string url = "http://" + std::string(servers[(size_t)pick].ip) +
                          ":" + std::to_string(servers[(size_t)pick].port);
        if (writeUpdateCfgUrl(basePath_, url)) {
            Settings::noteUpdateUrlOk(url);
            DebugLog::line("settings: update url da mDNS -> %s", url.c_str());
            showMessageAndWait(i18n::get(StrKey::SetEditUrlHdr), url);
        } else {
            DebugLog::line("settings: update url, SCRITTURA FALLITA: %supdate.cfg", basePath_.c_str());
            showMessageAndWait(i18n::get(StrKey::SetEditUrlHdr),
                               std::string("SCRITTURA FALLITA:\n") + basePath_ + "update.cfg");
        }
        return;
    }

    // Nessun server mDNS trovato (o multicast perso: su wifi instabile
    // capita): prima di arrenderti prova lo storico URL che hanno gia'
    // funzionato (probe TCP breve, niente download). Su R36S non c'e'
    // tastiera, quindi senza questo non c'e' modo manuale di metterne uno.
    {
        std::vector<MdnsOhnxResult> known;
        std::string hist = Settings::updateUrlHist();
        size_t at = 0;
        while (at < hist.size()) {
            size_t bar = hist.find('|', at);
            std::string url = (bar == std::string::npos) ? hist.substr(at) : hist.substr(at, bar - at);
            if (bar == std::string::npos) at = hist.size();
            else at = bar + 1;
            if (url.empty()) continue;
            // "http://ip:porta" -> ip + porta (default 8000).
            std::string hp = url;
            const std::string proto = "http://";
            if (hp.rfind(proto, 0) == 0) hp = hp.substr(proto.size());
            size_t slash = hp.find('/');
            if (slash != std::string::npos) hp = hp.substr(0, slash);
            std::string ip = hp;
            int port = 8000;
            size_t colon = hp.rfind(':');
            if (colon != std::string::npos) {
                ip = hp.substr(0, colon);
                port = std::atoi(hp.substr(colon + 1).c_str());
                if (port <= 0) port = 8000;
            }
            if (ip.empty() || !probeTcpOpen(ip, port, Settings::remoteSyncProbeMs())) continue;
            MdnsOhnxResult e{};
            std::snprintf(e.instance, sizeof(e.instance), "%s", url.c_str());
            std::snprintf(e.ip, sizeof(e.ip), "%s", ip.c_str());
            e.port = port;
            known.push_back(e);
        }
        DebugLog::line("settings: editUpdateUrlSmart storico con porta aperta=%d",
                       (int)known.size());
        if (!known.empty()) {
            int pick = 0;
            if (known.size() > 1) {
                pick = pickSyncHub(known);
                if (pick < 0) return; // annullato
            }
            std::string url = "http://" + std::string(known[(size_t)pick].ip) +
                              ":" + std::to_string(known[(size_t)pick].port);
            if (writeUpdateCfgUrl(basePath_, url)) {
                Settings::noteUpdateUrlOk(url);
                DebugLog::line("settings: update url da storico -> %s", url.c_str());
                showMessageAndWait(i18n::get(StrKey::SetEditUrlHdr), url);
            }
            return;
        }
    }

    // Nessun server mDNS trovato: su Switch ripiega su swkbd (comunque
    // disponibile), su R36S editor IP/porta col D-pad (niente tastiera).
    DebugLog::line("settings: editUpdateUrlSmart, nessun server mDNS, fallback tastiera");
    showMessageAndWait(i18n::get(StrKey::SetEditUrlHdr), i18n::get(StrKey::UpdateNoMdns));
#ifdef OH_LINUX
    {
        std::string def = customUrlAny(basePath_);
        if (def.empty()) {
            // Ultima spiaggia: storico URL che hanno funzionato.
            std::string hist = Settings::updateUrlHist();
            size_t bar = hist.find('|');
            def = (bar == std::string::npos) ? hist : hist.substr(0, bar);
        }
        std::string ip;
        int port = 8000;
        if (promptIpPort(def, port, ip, port) && !ip.empty()) {
            std::string url = "http://" + ip + ":" + std::to_string(port);
            if (writeUpdateCfgUrl(basePath_, url)) {
                Settings::noteUpdateUrlOk(url);
                DebugLog::line("settings: update url da pad -> %s", url.c_str());
                showMessageAndWait(i18n::get(StrKey::SetEditUrlHdr), url);
            } else {
                DebugLog::line("settings: update url, SCRITTURA FALLITA: %supdate.cfg", basePath_.c_str());
                showMessageAndWait(i18n::get(StrKey::SetEditUrlHdr),
                                   std::string("SCRITTURA FALLITA:\n") + basePath_ + "update.cfg");
            }
        }
    }
    return;
#endif
    beginTextInput(TextInputPurpose::EditUpdateUrl);
}

// Editor IP/porta col D-pad per R36S (niente tastiera virtuale): 4 ottetti
// + porta. Su/giù = valore (con repeat e wrap 0-255, porta clamp 1-65535),
// sinistra/destra = campo, L/R = +/-10 (porta +/-100), A = conferma,
// B = annulla. Ritorna false se annullato (out invariati).
bool UI::promptIpPort(const std::string& defIp, int defPort,
                      std::string& outIp, int& outPort) {
    if (!renderer_) return false;
    markDirty();
    int v[5] = {192, 168, 4, 1, 8000};
    {
        std::string ip = defIp;
        int dp = defPort;
        // Accetta anche URL completi ("http://ip:porta/...", da update.cfg).
        const std::string proto = "http://";
        if (ip.rfind(proto, 0) == 0) ip = ip.substr(proto.size());
        size_t slash = ip.find('/');
        if (slash != std::string::npos) ip = ip.substr(0, slash);
        size_t colon = ip.rfind(':');
        // "ip:porta" solo se dopo i ':' c'e' un numero (occhio agli IPv6, mai
        // usati qui ma non si sa mai: prendi l'ultimo ':' solo se numerico).
        if (colon != std::string::npos) {
            int p = std::atoi(ip.c_str() + colon + 1);
            if (p > 0) {
                dp = p;
                ip = ip.substr(0, colon);
            }
        }
        int a, b, c, d;
        if (std::sscanf(ip.c_str(), "%d.%d.%d.%d", &a, &b, &c, &d) == 4) {
            auto cl = [](int x) { return x < 0 ? 0 : (x > 255 ? 255 : x); };
            v[0] = cl(a);
            v[1] = cl(b);
            v[2] = cl(c);
            v[3] = cl(d);
        }
        if (dp >= 1 && dp <= 65535) v[4] = dp;
    }
    const int POP_W = 560, POP_H = 250;
    int popX, popY;
    int field = 0;
    int result = -2; // -1 annulla, 1 conferma
    int heldDir = 0; // -1 giù, +1 su, 0 fermo
    uint32_t lastTick = 0;
    bool firstRepeat = true;
    auto applyStep = [&](int dir, int big) {
        if (field < 4) {
            int step = big ? 10 : 1;
            v[field] = (v[field] + dir * step + 256 * 10) % 256;
        } else {
            int step = big ? 100 : 1;
            v[field] += dir * step;
            if (v[field] < 1) v[field] = 1;
            if (v[field] > 65535) v[field] = 65535;
        }
        markDirty();
    };
    while (result == -2) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = -1;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                markDirty();
                switch (event.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                        applyStep(1, false);
                        heldDir = 1;
                        firstRepeat = true;
                        lastTick = SDL_GetTicks();
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                        applyStep(-1, false);
                        heldDir = -1;
                        firstRepeat = true;
                        lastTick = SDL_GetTicks();
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                        field = (field + 5 - 1) % 5;
                        heldDir = 0;
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                        field = (field + 1) % 5;
                        heldDir = 0;
                        break;
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                        applyStep(-1, true);
                        break;
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                        applyStep(1, true);
                        break;
                    case SDL_CONTROLLER_BUTTON_B: // Switch A = conferma
                        result = 1;
                        break;
                    case SDL_CONTROLLER_BUTTON_A: // Switch B = annulla
                        result = -1;
                        break;
                }
            } else if (event.type == SDL_CONTROLLERBUTTONUP) {
                if ((event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP && heldDir > 0) ||
                    (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN && heldDir < 0))
                    heldDir = 0;
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    if (event.caxis.value < -12000 && heldDir == 0) {
                        applyStep(1, false);
                        heldDir = 1;
                        firstRepeat = true;
                        lastTick = SDL_GetTicks();
                    } else if (event.caxis.value > 12000 && heldDir == 0) {
                        applyStep(-1, false);
                        heldDir = -1;
                        firstRepeat = true;
                        lastTick = SDL_GetTicks();
                    } else if (event.caxis.value > -8000 && event.caxis.value < 8000) {
                        heldDir = 0;
                    }
                } else if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) {
                    static uint32_t lastStickX = 0;
                    uint32_t now = SDL_GetTicks();
                    if (now - lastStickX > 180) {
                        if (event.caxis.value < -12000) {
                            field = (field + 5 - 1) % 5;
                            lastStickX = now;
                            markDirty();
                        } else if (event.caxis.value > 12000) {
                            field = (field + 1) % 5;
                            lastStickX = now;
                            markDirty();
                        }
                    }
                }
            }
        }
        // Repeat su/giù tenuto premuto.
        if (heldDir != 0) {
            uint32_t now = SDL_GetTicks();
            uint32_t delay = firstRepeat ? 400 : 70;
            if (now - lastTick >= delay) {
                applyStep(heldDir, false);
                lastTick = now;
                firstRepeat = false;
            }
        }

        dimScreen();
        popupFrame(POP_W, POP_H, i18n::get(StrKey::IpEditorTitle), popX, popY);
        const int boxH = 56;
        const int rowY = popY + 92;
        int widths[5] = {64, 64, 64, 64, 104};
        int totalW = widths[0] + widths[1] + widths[2] + widths[3] + widths[4] + 3 * 22 + 28;
        int x = popX + (POP_W - totalW) / 2;
        for (int i = 0; i < 5; i++) {
            if (i == field) {
                drawRoundRect(x, rowY, widths[i], boxH, 8, T().menuHighlight);
                drawRoundRectOutline(x, rowY, widths[i], boxH, 8, T().cursor, 2);
            } else {
                drawRoundRect(x, rowY, widths[i], boxH, 8, T().panelBg);
                drawRoundRectOutline(x, rowY, widths[i], boxH, 8, T().textDim, 1);
            }
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%d", v[i]);
            drawTextCentered(buf, x + widths[i] / 2, rowY + (boxH - 4) / 2,
                             i == field ? T().text : T().textDim, font_);
            x += widths[i];
            if (i < 3) {
                drawText(".", x + 4, rowY + 10, T().textDim, font_);
                x += 22;
            } else if (i == 3) {
                drawText(":", x + 6, rowY + 10, T().textDim, font_);
                x += 28;
            }
        }
        drawHintLineCentered(i18n::get(StrKey::IpEditorHint), popX + POP_W / 2,
                             popY + POP_H - 20, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    markDirty();
    if (result != 1) return false;
    char ip[32];
    std::snprintf(ip, sizeof(ip), "%d.%d.%d.%d", v[0], v[1], v[2], v[3]);
    outIp = ip;
    outPort = v[4];
    DebugLog::line("settings: ip editor -> %s:%d", outIp.c_str(), outPort);
    return true;
}

// Impostazioni -> Sviluppatore -> Ricerca dispositivi (stage 1): prova
// login + lista della cartella radice sul Filebrowser web di ArkOS/JELOS/
// ROCKNIX (vedi remote_sync.h). Flusso a blocchi (come lo swkbd stesso):
// primo l'IP salvato (chiesto una sola volta, poi riusato da Settings::),
// poi le credenziali di default ArkOS "ark"/"ark", chieste a mano solo se
// il login con quelle fallisce. Nessun browser di cartelle qui (quello e'
// lo stage 2): questo test conferma solo che si riesce a raggiungere il
// device e autenticarsi, utile anche per debug quando qualcosa non va.
// Sincronizzazione save -> Dispositivo: associa l'hub mDNS (pairing su
// instance name, stabile oltre il DHCP). Solo role=hub (o legacy senza
// role): i role=device sono peer, non server. Un hub -> auto-pair; piu' di
// uno -> chooser (pickSyncHub).
void UI::remoteSyncPairRow() {
    MdnsOhnxResult found[MDNS_MAX_RESULTS];
    int nFound = -1;
    bool pairCancel = false;
    BackgroundJob job;
    auto pairWorker = [&](BackgroundJob& j) {
        (void)j;
        nFound = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2500, &pairCancel);
    };
    if (!job.start(pairWorker)) {
        DebugLog::line("remote sync: pair, job.start fallita, query sincrona");
        nFound = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2500, nullptr);
    } else {
        pumpJobCancel(job, pairCancel, i18n::get(StrKey::SyncDevice));
    }
    if (pairCancel) return;
    MdnsOhnxResult hubs[MDNS_MAX_RESULTS];
    int nHubs = 0;
    if (nFound > 0) {
        for (int i = 0; i < nFound && nHubs < MDNS_MAX_RESULTS; i++) {
            std::string role = found[i].role;
            if (role.empty() || role.find("hub") != std::string::npos) hubs[nHubs++] = found[i];
        }
    }
    if (nHubs <= 0) {
        DebugLog::line("remote sync: pair, nessun hub mDNS");
        showMessageAndWait(i18n::get(StrKey::SyncDevice), i18n::get(StrKey::SyncNoHub));
        return;
    }
    int pick = 0;
    if (nHubs > 1) {
        std::vector<MdnsOhnxResult> hv(hubs, hubs + nHubs);
        pick = pickSyncHub(hv);
        if (pick < 0) return;
    }
    const MdnsOhnxResult& hub = hubs[pick];
    Settings::setSyncServerInstance(hub.instance);
    DebugLog::line("remote sync: associato '%s' (%s:%d)", hub.instance, hub.ip, hub.port);
    // Cerca = associa E connette (come Connetti, ma da discovery invece che
    // da IP digitato): login immediato + ruolo + mount, cosi' l'icona appare
    // subito senza aspettare il worker di presenza.
    std::string token, err;
    std::string hh = rsHostPort(hub.ip, hub.port);
    if (remoteSyncLogin(hh, Settings::syncLoginUser(), Settings::syncLoginPass(),
                        token, err)) {
        std::string role = hub.role;
        if (role.empty()) role = "hub";
        remoteSyncNoteRole(hh, role);
        remoteDeviceAvailable_ = true;
        remoteDeviceHost_ = hh;
        remoteDeviceToken_ = token;
        updateRemoteRole(hh);
        updateRemoteRole(hh);
        markDirty();
        showMessageAndWait(i18n::get(StrKey::SyncDevice), hub.instance);
    } else {
        DebugLog::line("remote sync: pair, login fallito su %s: %s", hh.c_str(), err.c_str());
        showMessageAndWait(i18n::get(StrKey::SyncDevice),
                           i18n::fmt(StrKey::DevSyncLoginFailed, err));
    }
}

bool UI::anyPopupOpen() const {
    return showAbout_ || showSettings_ || showGameSelMenu_ || showGamePick_ ||
           showRadialMenu_ || showSaveMenu_ || showBackpack_ || showBackupList_ ||
           showCrashList_ || showTradeList_ || showWondercardList_ ||
           showPkImportList_ || showGenMonList_ || showLearnset_ ||
           showSearchFilter_ || showThemeSelector_ || showLanguageSelector_ ||
           showImportSettings_ || showFolderBrowser_;
}

// Prima config server a boot (vedi piano sync): scan mDNS silenzioso;
// 0 hub -> nulla (riprova al prossimo boot); 1 -> popup diretto;
// >1 -> chooser solo server. YES: istanza + modo Server + autoboot ON +
// login immediato (icona subito). NO o chooser annullato: asked=1 / resta 0.
void UI::remoteSyncFirstConfig() {
    MdnsOhnxResult found[MDNS_MAX_RESULTS];
    int nFound = -1;
    bool fcCancel = false;
    BackgroundJob job;
    auto fcWorker = [&](BackgroundJob& j) {
        (void)j;
        nFound = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2500, &fcCancel);
    };
    if (!job.start(fcWorker)) {
        nFound = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2500, nullptr);
    } else {
        pumpJobCancel(job, fcCancel, i18n::get(StrKey::FirstCfgTitle));
    }
    if (fcCancel) return;
    std::vector<MdnsOhnxResult> hubs;
    if (nFound > 0) {
        for (int i = 0; i < nFound && (int)hubs.size() < MDNS_MAX_RESULTS; i++) {
            std::string role = found[i].role;
            if (role.empty() || role.find("hub") != std::string::npos) hubs.push_back(found[i]);
        }
    }
    if (hubs.empty()) {
        DebugLog::line("remote sync: firstcfg, nessun hub");
        return; // asked resta 0: ripropone al prossimo boot con rete
    }
    int pick = 0;
    if (hubs.size() > 1) {
        pick = pickSyncHub(hubs);
        if (pick < 0) {
            DebugLog::line("remote sync: firstcfg, chooser annullato");
            return; // asked resta 0
        }
    }
    const MdnsOhnxResult& hub = hubs[(size_t)pick];
    char body[192];
    std::snprintf(body, sizeof(body), i18n::get(StrKey::FirstCfgFound).c_str(), hub.instance);
    if (!showConfirmDialog(i18n::get(StrKey::FirstCfgTitle), body)) {
        Settings::setSyncFirstAsked(true);
        DebugLog::line("remote sync: firstcfg, rifiutato (mai piu')");
        return;
    }
    Settings::setSyncServerInstance(hub.instance);
    Settings::setSyncAutoBoot(true);
    Settings::setSyncFirstAsked(true);
    DebugLog::line("remote sync: firstcfg, associato '%s' + autoboot",
                   hub.instance);
    // Login immediato cosi' icona/dock si accendono subito, senza aspettare
    // il prossimo worker di presenza.
    std::string token, err;
    std::string hh = rsHostPort(hub.ip, hub.port);
    if (remoteSyncLogin(hh, Settings::syncLoginUser(), Settings::syncLoginPass(),
                        token, err)) {
        std::string role = hub.role;
        if (role.empty()) role = "hub";
        remoteSyncNoteRole(hh, role);
        remoteDeviceAvailable_ = true;
        remoteDeviceHost_ = hh;
        remoteDeviceToken_ = token;
        updateRemoteRole(hh);
        markDirty();
    } else {
        DebugLog::line("remote sync: firstcfg, login fallito su %s: %s", hh.c_str(), err.c_str());
        showMessageAndWait(i18n::get(StrKey::FirstCfgTitle),
                           i18n::get(StrKey::FirstCfgLoginFail));
    }
}

std::string UI::promptTextBlocking(const std::string& header, const std::string& initial, int maxLen) {
    SwkbdConfig kbd;
    swkbdCreate(&kbd, 0);
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetStringLenMax(&kbd, maxLen);
    swkbdConfigSetHeaderText(&kbd, header.c_str());
    if (!initial.empty()) swkbdConfigSetInitialText(&kbd, initial.c_str());
    char result[160] = {};
    Result rc = swkbdShow(&kbd, result, sizeof(result));
    swkbdClose(&kbd);
    if (R_SUCCEEDED(rc)) return std::string(result);
    return std::string(); // annullato dall'utente
}

// Azioni boxart/ROM condivise fra Dati (cat 3) e le vecchie voci
// Sviluppatore (ora promosse): corpi spostati qui tali e quali.
void UI::runBoxartRename() {
    // Rinomina ROM: passa a setaccio TUTTE le ROM nei path import
    // abilitati (anche senza save), rileva lingua dall'header e
    // propone nomi No-Intro; salta quelle gia' corrette; conferma
    // prima di toccare i file (ROM + save/stati + gamelist).
    std::vector<RomInfo::RenamePlan> plans;
    {
        std::vector<std::string> dirs;
        for (const auto& e : importPaths_)
            if (e.enabled && !e.path.empty()) dirs.push_back(e.path);
        size_t scanned = 0;
        for (const auto& rom : RomInfo::scanRoms(dirs)) {
            scanned++;
            RomInfo::RenamePlan p;
            if (RomInfo::planRename(rom, p)) plans.push_back(p);
        }
        DebugLog::line("rominfo: rename scan %zu ROM -> %zu da rinominare",
                       scanned, plans.size());
        // Orfani: save senza ROM omonima (es. "FRLG.srm" accanto alla ROM
        // col nome lungo). Si agganciano all'UNICA ROM dello stesso gioco
        // nella cartella, usando il base nuovo se anche la ROM si rinomina.
        // Indici una tantum: dir -> ROM, path ROM -> base nuovo, save coperti.
        std::map<std::string, std::vector<std::string>> romsByDir;
        for (const auto& r : RomInfo::scanRoms(dirs)) {
            size_t rslash = r.find_last_of('/');
            std::string rdir = (rslash == std::string::npos) ? "" : r.substr(0, rslash);
            romsByDir[rdir].push_back(r);
        }
        std::map<std::string, std::string> renamedBase; // path ROM -> base nuovo
        for (const auto& rp : plans) {
            if (rp.moves.empty()) continue;
            renamedBase[rp.moves.front().first] = rp.newBase;
        }
        for (const auto& save : RomInfo::scanSaves(dirs)) {
            size_t slash = save.find_last_of('/');
            std::string sdir = (slash == std::string::npos) ? "" : save.substr(0, slash);
            bool covered = false; // gia' associato di un piano ROM?
            for (const auto& rp : plans) {
                for (const auto& m : rp.moves) {
                    if (m.first == save) { covered = true; break; }
                }
                if (covered) break;
            }
            if (covered) continue;
            RomInfo::RenamePlan p;
            if (RomInfo::planOrphanSave(save, romsByDir[sdir], renamedBase, p))
                plans.push_back(p);
        }
        DebugLog::line("rominfo: rename scan con orfani -> %zu piani", plans.size());
    }
    std::string rtitle = i18n::get(StrKey::ScraperRenameTitle);
    if (plans.empty()) {
        showMessageAndWait(rtitle,
            i18n::fmt(StrKey::ScraperRenameDone, "0", "0"));
    } else {
        // Niente piu' cap righe: il dialog scrolla (D-pad/analogico).
        std::string body;
        for (size_t i = 0; i < plans.size(); i++)
            body += plans[i].oldBase + plans[i].ext + " -> " +
                    plans[i].newBase + plans[i].ext + "\n";
        if (showConfirmDialog(rtitle, body)) {
            int ok = 0;
            for (const auto& p : plans) {
                std::string err;
                if (RomInfo::applyRename(p, err)) ok++;
            }
            showMessageAndWait(rtitle,
                i18n::fmt(StrKey::ScraperRenameDone,
                    std::to_string(ok), std::to_string(plans.size())));
            rescanImportedGames();
            loadGameIcons();
        }
    }
}

void UI::runBoxartUpdate() {
    // Aggiorna boxart (ROM): cache hit, poi locale (stile), poi
    // download 2D se la rete e' pronta (entrambe le piattaforme).
    bool netOk = true;
#ifndef OH_LINUX
    netOk = updateNetEnsureReady();
#endif
    if (!netOk) {
        // Senza rete il download e' impossibile: dirlo subito
        // invece di un generico 0/N che non spiega nulla.
        showMessageAndWait(i18n::get(StrKey::ScraperBoxartTitle),
            i18n::get(StrKey::ScraperBoxartOffline));
        return;
    }
    // Barra di progresso per-ROM su entrambe le piattaforme: lo
    // scrape puo' metterci diversi secondi per gioco (rete +
    // fuzzy/GitHub), senza feedback sembra bloccato. Stesso
    // pattern del download update (showWorking con "%" -> barra).
    showWorking(i18n::get(StrKey::ScraperBoxartTitle));
    // Scrape su worker (job.h): il main resta libero per barra
    // e B in tempo reale. scrape() e' invariato (progress +
    // cancel cooperativo a granularita' singola ROM). Il pump
    // modale e' quello condiviso (UI::pumpJobCancel, stesso
    // dell'updater): niente copia locale.
    std::string barTitle = i18n::get(StrKey::ScraperBoxartTitle);
    auto doScrape = [&]() -> Boxart::ScrapeResult {
        bool scrapeCancel = false;
        Boxart::ScrapeResult res;
        BackgroundJob job;
        auto scrapeWorker = [&](BackgroundJob& j) {
            res = Boxart::scrape(basePath_, importedGames_,
                [&](const std::string& s){ j.report(s); }, &scrapeCancel);
        };
        if (!job.start(scrapeWorker)) {
            // Thread non partito: fallback sincrono senza cancel
            // (esplicito, mai hang).
            DebugLog::line("boxart: job.start fallita, scrape sincrono");
            res = Boxart::scrape(basePath_, importedGames_,
                [this](const std::string& s){ showWorking(s); });
            return res;
        }
        pumpJobCancel(job, scrapeCancel, barTitle);
        return res;
    };
    auto doneMsg = [&](const Boxart::ScrapeResult& r) {
        return i18n::fmt(StrKey::ScraperBoxartDone,
            std::to_string(r.found), std::to_string(r.total),
            std::to_string(r.skipped));
    };
    Boxart::ScrapeResult res = doScrape();
    // Saltate da miss flaky (es. timeout SS poi rientrato):
    // offri il retry SENZA buttare le cover buone (Pulisci
    // riscaricherebbe tutto, spreco di API). A = riprova, B = chiudi.
    if (!res.cancelled && res.skipped > 0 &&
        showConfirmDialog(barTitle,
            doneMsg(res) + "\n" + i18n::get(StrKey::ScraperBoxartRetry))) {
        Boxart::clearMissMarkers(basePath_);
        res = doScrape();
    }
    showMessageAndWait(barTitle, doneMsg(res));
    loadGameIcons(); // le nuove cover in cache appaiono subito
}

void UI::clearBoxartCache() {
    // Pulisci boxart: cancella cache/covers/ cosi' tornano le tile
    // composte logo+sfondo+label da romfs.
    if (showConfirmDialog(i18n::get(StrKey::ScraperBoxartClear),
            i18n::get(StrKey::ScraperBoxartClearBody))) {
        int n = Boxart::clearCache(basePath_);
        showMessageAndWait(i18n::get(StrKey::ScraperBoxartClear),
            i18n::fmt(StrKey::ScraperBoxartCleared, std::to_string(n)));
        loadGameIcons(); // le tile composte riappaiono subito
    }
}

void UI::settingsRowActivate(int cat, int row, int dir, bool& running) {
    if (dir == 0) dir = 1;
    int n = settingsRowCount(cat);
    if (row < 0) row = 0;
    if (row >= n) row = n - 1; // cursore stale dopo cambio conteggio (es. debug off)
    if (cat == 0) {
#ifdef OH_LINUX
        editProfile(); // tastiera a schermo
        return;
#endif
        // Utente predefinito: [Chiedi, ...profili]. Salva nickname, vuoto = chiedi.
        std::vector<std::string> opts = {""};
        for (auto& p : account_.profiles()) opts.push_back(p.nickname);
        std::string cur = readDefaultUser(basePath_);
        int i = 0;
        for (; i < (int)opts.size(); i++)
            if (opts[i] == cur) break;
        if (i >= (int)opts.size()) i = 0;
        std::string next = opts[(i + dir + (int)opts.size()) % (int)opts.size()];
        Settings::setDefaultUser(next); // "" = chiedi
    } else if (cat == 1) {
        int r = appearanceRowAt(apShownList(), row);
        if (r == 0) {
            themeIndex_ = (themeIndex_ + dir + THEME_COUNT) % THEME_COUNT;
            theme_ = &getTheme(themeIndex_);
            saveThemeIndex(basePath_, themeIndex_);
            clearTextCache();
        } else if (r == 1) {
            int n = (int)langList_.size();
            if (n > 0) {
                int cur = 0;
                for (int i = 0; i < n; i++)
                    if (langList_[i] == i18n::currentLang()) cur = i;
                std::string nl = langList_[(cur + dir + n) % n];
                i18n::init(nl);
                clearTextCache();
                Settings::setLanguage(nl);
            }
        } else if (r == 2) {
            // Layout selettore giochi: solo 2 valori, qualunque dir alterna.
            gameSelectorLayout_ = (gameSelectorLayout_ == GameSelectorLayout::Classic)
                ? GameSelectorLayout::Gallery : GameSelectorLayout::Classic;
            saveGameSelectorLayout(basePath_, (int)gameSelectorLayout_);
            // GAMES_PER_PAGE cambia con il layout: azzera pagina/slide per
            // evitare un pageStart stale (pagina vuota) al prossimo draw.
            gameSelPage_ = 0;
            selPageShown_ = 0;
            selSlide_ = 0.0f;
            gsSetFocus(GSFocus::Grid); // cambio layout: focus in griglia
            // Stessa ragione per l'anteprima Galleria: senza reset, al
            // prossimo ingresso in Galleria galSelShown_ punterebbe a un
            // indice della sessione precedente e farebbe partire uno slide
            // enorme dal nulla verso la selezione corrente.
            galSelShown_ = -1;
            galSlide_ = 0.0f;
            // Zoom/Menu radiale spariscono in Galleria: se il cursore era lì
            // riportalo sull'ultima riga visibile (il clamp in testa serve al
            // prossimo giro, qui setRow_ va corretto subito per il draw).
            int newCount = settingsRowCount(cat);
            if (setRow_ >= newCount) setRow_ = newCount - 1;
        } else if (r == 3) {
            static const int STEPS[] = {0, 4, 8, 12, 16};
            int i = 0;
            for (; i < 5; i++)
                if (STEPS[i] >= zoomGrow_) break;
            if (i > 4) i = 4;
            int ni = i + dir;
            if (ni < 0) ni = 0;
            if (ni > 4) ni = 4;
            zoomGrow_ = STEPS[ni];
            saveZoomGrow(basePath_, zoomGrow_);
        } else if (r == 4) {
            // Menu radiale: solo 2 valori, qualunque dir alterna (come Layout).
            Settings::setRadialMenu(!Settings::radialMenu());
        } else if (r == 5) {
            // Stile boxart: cicla Locale/2D/3D e ricarica subito le tile
            // (stesso corpo della vecchia voce Sviluppatore).
            int v = (Settings::boxartStyle() + dir + 3) % 3;
            Settings::setBoxartStyle(v);
            DebugLog::line("settings: boxart_style=%d", v);
            loadGameIcons();
        } else if (r == 6) {
            // Animazione scambio: idem, solo on/off.
            Settings::setTradeAnim(!Settings::tradeAnim());
        } else if (r == 7) {
            // Dock inferiore: mostra/nascondi (sincronizza lo stato live).
            if (!dockLoaded_) dockStateLoad();
            dockState_.visible = !dockState_.visible;
            if (!dockState_.visible) dockClearFocus();
            dockStateSave();
        } else if (r == 8) {
            // Stile box: Classico/Retro/Galleria, come Stile boxart sopra.
            int v = (Settings::boxStyle() + dir + 3) % 3;
            Settings::setBoxStyle(v);
            DebugLog::line("settings: box_style=%d", v);
        } else {
            // Reset ordine dock: torna al factory e salva.
            if (!dockLoaded_) dockStateLoad();
            dockStateResetToDefault();
            dockStateSave();
            dockFocusFirst();
            showMessageAndWait(i18n::get(StrKey::SetDockReset), "OK");
        }
    } else if (cat == 2) {
        if (row == 0) {
            setCryptoEngine(useOpenHome() ? CryptoEngine::PK : CryptoEngine::OH);
#ifndef OH_LINUX
        } else if (row == 1) {
            installLauncherForwarder();
#endif
        } else if (row == sysConfirmRow()) {
            Settings::setConfirmExit(!Settings::confirmExit());
        } // Emulatore predefinito (ghost compresa): riga info, nessuna azione
    } else if (cat == 3) {
        row = dataRowAt(row);
        if (row == 0) {
            // Stessa lista del menu + (Import): toggle/rimuovi percorsi.
            showSettings_ = false;
            importFromSettings_ = true;
            showImportSettings_ = true;
            importSettingsCursor_ = 0;
        } else if (row == 1) {
            rescanImportedGames();
            showMessageAndWait(i18n::get(StrKey::SetTitle),
                i18n::fmt(StrKey::SetScanDone, std::to_string((int)importedGames_.size())));
        } else if (row == 2) {
            static const long STEPS[] = {32, 64, 128, 256, 512, 1024};
            long cur = backupCapMb(false);
            int i = 0;
            for (; i < 6; i++)
                if (STEPS[i] >= cur) break;
            if (i > 5) i = 5;
            int ni = i + dir;
            if (ni < 0) ni = 0;
            if (ni > 5) ni = 5;
            if (writeBackupMb(basePath_, STEPS[ni]))
                DebugLog::line("settings: backup_mb=%ld", STEPS[ni]);
        } else if (row == 3) {
            if (showConfirmDialog(i18n::get(StrKey::SetTitle),
                    i18n::get(StrKey::SetCleanConfirm))) {
                uint64_t freed = prunePoolToCap(false) + prunePoolToCap(true);
                char msg[64];
                std::snprintf(msg, sizeof(msg), "%s %.1f MB",
                    i18n::get(StrKey::SetCleanDone).c_str(), freed / 1048576.0);
                showMessageAndWait(i18n::get(StrKey::SetTitle), msg);
            }
        } else if (row == 4) {
            runBoxartRename();
        } else if (row == 5) {
            runBoxartUpdate();
        } else if (row == 6) {
            clearBoxartCache();
        } else if (row == 7) {
            bool on = !Settings::showRomsWithoutSave();
            Settings::setShowRomsWithoutSave(on);
            DebugLog::line("settings: show_roms_without_save=%d", on ? 1 : 0);
            rescanImportedGames();
            loadGameIcons();
#ifdef OH_LINUX
        } else if (row == 8) {
            bool on = !Settings::searchOtherLocalBanks();
            Settings::setSearchOtherLocalBanks(on);
            DebugLog::line("settings: search_other_local_banks=%d", on ? 1 : 0);
        } else if (row == 9) {
            bool on = !Settings::extBankWrite();
            Settings::setExtBankWrite(on);
            DebugLog::line("settings: ext_banks_writable=%d", on ? 1 : 0);
#else
        } else if (row == 8) {
            bool on = !Settings::showFrlgRoms();
            Settings::setShowFrlgRoms(on);
            DebugLog::line("settings: show_frlg_roms=%d", on ? 1 : 0);
            rescanImportedGames();
            loadGameIcons();
        } else if (row == 9) {
            if (showConfirmDialog(i18n::get(StrKey::SyncFrlgTitle),
                    i18n::get(StrKey::SyncFrlgConfirm)))
                syncFrlgSaves(false);
        } else if (row == 10) {
            bool on = !Settings::frlgAutoSync();
            Settings::setFrlgAutoSync(on);
            DebugLog::line("settings: frlg_auto_sync=%d", on ? 1 : 0);
        } else if (row == 11) {
            bool on = !Settings::searchOtherLocalBanks();
            Settings::setSearchOtherLocalBanks(on);
            DebugLog::line("settings: search_other_local_banks=%d", on ? 1 : 0);
        } else if (row == 12) {
            bool on = !Settings::extBankWrite();
            Settings::setExtBankWrite(on);
            DebugLog::line("settings: ext_banks_writable=%d", on ? 1 : 0);
#endif
        }
        // Riga Spazio rimossa: il conteggio rallentava tutto (verra rifatta bene).
    } else if (cat == 4) {
        if (row == 0) {
            if (checkForUpdate(false)) running = false;
        } else if (row == 1) {
            // Toggle del check al boot. Default ON se update.cfg non ha scritto
            // un valore esplicito (vedi readUpdateAutoCfg).
            UpdateCfg cfg;
            readUpdateCfg(basePath_, cfg);
            std::string next = cfg.autoOn ? "0" : "1";
            if (writeUpdateCfgKey(basePath_, "auto", next))
                DebugLog::line("settings: auto=%s", next.c_str());
        } else if (row == 2) {
            // Switch GitHub <-> custom senza ridigitare: se non esiste alcun
            // file, apre direttamente l'edit per crearlo. NESSUN gate debug:
            // il custom serve anche all'utente normale (server locale).
            // (Il gate debug resta solo sulla riga Modifica qui sotto.)
            std::string cfg, off;
            findUpdateCfgFiles(basePath_, cfg, off);
            // Se NON esiste nessuna URL da nessuna parte (né attivo né .off),
            // il toggle rinominerebbe file vuoti senza cambiare niente
            // (valore sempre "GitHub", check sempre su GitHub): meglio aprire
            // subito l'edit (mDNS -> storico -> IP col pad su R36S).
            {
                bool hasUrl = (!cfg.empty() && fileHasKey(cfg, "url")) ||
                              (!off.empty() && fileHasKey(off, "url"));
                if (!hasUrl) {
                    DebugLog::line("settings: sorgente, nessuna url salvata -> apro edit");
                    editUpdateUrlSmart();
                    return;
                }
            }
            if (cfg.empty() && off.empty()) {
                editUpdateUrlSmart();
            } else if (!cfg.empty()) {
                // Se l'attivo non ha url ma l'off sì, cfg è un'esca di un
                // write passato: ripiega channel/backup nell'off e rimuovila
                // invece di sovrascrivere l'off perdendo l'url (bug 2026-09-12).
                if (!off.empty() && !fileHasKey(cfg, "url") && fileHasKey(off, "url")) {
                    UpdateCfg decoy;
                    readUpdateCfg(basePath_, decoy); // mergia già entrambi
                    if (!decoy.channel.empty() && !fileHasKey(off, "channel"))
                        setKeyInFile(off, "channel", decoy.channel);
                    std::remove(cfg.c_str());
                    DebugLog::line("settings: sorgente -> GitHub (esca %s ripiegata)", cfg.c_str());
                    if (setRow_ == 4) setRow_ = 3;
                } else {
                    std::string dst = cfg + ".off";
                    if (std::rename(cfg.c_str(), dst.c_str()) == 0) {
                        DebugLog::line("settings: sorgente -> GitHub (%s disattivato)", cfg.c_str());
                        // La ghost Modifica collassa sotto: il cursore non
                        // resta sulla riga che sparisce.
                        if (setRow_ == 4) setRow_ = 3;
                    } else
                        showMessageAndWait(i18n::get(StrKey::SetTitle), std::string("rename FAIL:\n") + cfg);
                }
            } else {
                std::string dst = off.substr(0, off.size() - 4);
                if (std::rename(off.c_str(), dst.c_str()) == 0)
                    DebugLog::line("settings: sorgente -> custom (%s)", dst.c_str());
                else
                    showMessageAndWait(i18n::get(StrKey::SetTitle), std::string("rename FAIL:\n") + off);
            }
        } else if (row == 3) {
            // 2026-09-19: era "row == 2", stessa condizione del blocco Sorgente
            // appena sopra -- da quando il boot-toggle (nuovo row==1) ha
            // spostato Sorgente/Canale di una posizione, questo ramo era
            // diventato IRRAGGIUNGIBILE (il primo "row == 2" vince sempre) e
            // la riga "Canale" (ora davvero row==3) cadeva nel fallback
            // sottostante, aprendo l'edit dell'URL al posto del toggle
            // stabile/beta.
            // Canale stabile/beta: solo 2 valori, qualunque dir alterna.
            UpdateCfg cfg;
            readUpdateCfg(basePath_, cfg);
            std::string next = (cfg.channel == "beta") ? "stable" : "beta";
            if (writeUpdateCfgKey(basePath_, "channel", next))
                DebugLog::line("settings: channel=%s", next.c_str());
        } else {
            if (!sendAvailable()) return; // ghost Modifica: nessuna azione
            editUpdateUrlSmart();
        }
    } else if (cat == 6) {
        // Sincronizzazione save: dispatch per tag come sopra.
        int l = syncRowAt(syncShownList(), row);
        if (l == 0) {
            Settings::setSyncAutoBoot(!Settings::syncAutoBoot());
        } else if (l == 1) {
            // Auto/Manuale: 2 valori, qualunque dir alterna (come Canale).
            Settings::setSyncConnAuto(!Settings::syncConnAuto());
            DebugLog::line("settings: sync conn -> %s",
                           Settings::syncConnAuto() ? "auto" : "manuale");
        } else if (l == 2) {
#ifdef OH_LINUX
            // R36S: niente tastiera virtuale — IP/porta col D-pad.
            {
                std::string ip;
                int port = 8321;
                if (promptIpPort(Settings::remoteSyncHost(), port, ip, port) && !ip.empty()) {
                    std::string hh = ip + ":" + std::to_string(port);
                    Settings::setRemoteSyncHost(hh);
                    DebugLog::line("settings: sync host (pad) -> %s", hh.c_str());
                }
            }
#else
            beginTextInput(TextInputPurpose::EditSyncHost);
#endif
        } else if (l == 3) {
#ifdef OH_LINUX
            { std::string t = promptTextPad(i18n::get(StrKey::SyncUserHdr), Settings::remoteSyncUser(), 63, true, false);
              if (!t.empty()) { Settings::setRemoteSyncUser(t); DebugLog::line("settings: sync user (pad) -> %s", t.c_str()); } }
#else
            beginTextInput(TextInputPurpose::EditSyncUser);
#endif
        } else if (l == 4) {
#ifdef OH_LINUX
            { std::string t = promptTextPad(i18n::get(StrKey::SyncPassHdr), "", 63, true, true);
              if (!t.empty()) { Settings::setRemoteSyncPass(t); DebugLog::line("settings: sync pass (pad) cambiata"); } }
#else
            beginTextInput(TextInputPurpose::EditSyncPass);
#endif
        } else if (l == 5) {
            // Dispositivo: un'unica riga che connette. Associato: mostra
            // l'istanza, niente azione (c'e' Dissocia sotto). Libero in
            // Manuale: login all'IP digitato; libero in Auto: discovery+pair
            // (stessa connessione, sorgente diversa -- niente piu' doppione
            // Connetti/Cerca). Fallito -> messaggio + latch warn.
            if (!Settings::syncServerInstance().empty()) return;
            if (!Settings::syncConnAuto()) {
                std::string hh = Settings::remoteSyncHost();
                if (hh.empty()) {
                    showMessageAndWait(i18n::get(StrKey::SyncDevice),
                                       i18n::get(StrKey::SyncNoHost));
                } else {
                    std::string token, err;
                    if (remoteSyncLogin(hh, Settings::syncLoginUser(),
                                        Settings::syncLoginPass(), token, err)) {
                        std::string role = remoteSyncRoleForIp(hh);
                        if (!role.empty()) remoteSyncNoteRole(hh, role);
                        remoteDeviceAvailable_ = true;
                        remoteDeviceHost_ = hh;
                        remoteDeviceToken_ = token;
                        Settings::setRemoteSyncHost(hh);
                        updateRemoteRole(hh);
                        syncProblem_ = false;
                        markDirty();
                        char body[128];
                        std::snprintf(body, sizeof(body),
                                              i18n::get(StrKey::SyncConnected).c_str(), hh.c_str());
                        showMessageAndWait(i18n::get(StrKey::SyncDevice), body);
                        DebugLog::line("remote sync: connetti manuale ok su %s", hh.c_str());
                    } else {
                        // IP manuale che non connette: non va memorizzato.
                        Settings::setRemoteSyncHost("");
                        syncProblem_ = true;
                        markDirty();
                        char body[192];
                        std::snprintf(body, sizeof(body),
                                              i18n::get(StrKey::SyncConnectFail).c_str(), err.c_str());
                        syncLastErr_ = body; // resta in pagina finche' non riconnetti
                        showMessageAndWait(i18n::get(StrKey::SyncDevice), body);
                        DebugLog::line("remote sync: connetti manuale fallito su %s: %s",
                                       hh.c_str(), err.c_str());
                    }
                }
            } else {
                remoteSyncPairRow();
            }
        } else {
            std::string inst = Settings::syncServerInstance();
            if (inst.empty()) return;
            char body[192];
            std::snprintf(body, sizeof(body), i18n::get(StrKey::SyncUnpairConfirm).c_str(),
                          inst.c_str());
            if (showConfirmDialog(i18n::get(StrKey::SyncUnpair), body)) {
                Settings::setSyncServerInstance("");
                // Dissocia = smonta tutto: niente icona finche' non ci si
                // riconnette (il watchdog da solo non basta se l'host vive).
                remoteDeviceAvailable_ = false;
                remoteDeviceHost_.clear();
                remoteDeviceToken_.clear();
                remoteIsServer_ = false;
                syncProblem_ = false;
                syncLastErr_.clear();
                markDirty();
                showMessageAndWait(i18n::get(StrKey::SyncUnpair),
                                   i18n::get(StrKey::SyncUnpaired));
            }
        }
    } else if (cat == 5) {
        // Dispatch per tag (devRowList): l'ordine delle righe vive in UN solo
        // posto. I corpi sotto sono invariati rispetto alla vecchia versione
        // a indici (solo ri-ancorati ai tag).
        DevRow tag = devRowAt(devShownList(), row);
        if (!devG_.expanding && devG_.isGhost(tag))
            return; // ghost in chiusura: nessuna azione
        if (tag == DevRow::DevSync) {
            remoteSyncTestRow();
        } else if (tag == DevRow::DevForget) {
            // Dimentica host salvato: la prossima sync fa scansione piena
            // (mDNS + sweep) invece del login diretto. Non distruttivo.
            Settings::setRemoteSyncHost("");
            showMessageAndWait(i18n::get(StrKey::DevForgetTitle),
                               i18n::get(StrKey::DevForgetDone));
        } else if (tag == DevRow::ExtractWp) {
            // Estrae gli sfondi veri dalle ROM Gen3 presenti e li installa
            // in <base>/wallpapers/ (usati come sfondi Home da li' in poi).
            int nRoms = 0;
            int nWp = extractRomWallpapers(nRoms);
            if (nWp > 0)
                showMessageAndWait(i18n::get(StrKey::ExtractWpTitle),
                    i18n::fmt(StrKey::ExtractWpDone, std::to_string(nWp), std::to_string(nRoms)));
            else
                showMessageAndWait(i18n::get(StrKey::ExtractWpTitle),
                    i18n::get(StrKey::ExtractWpNone));
        } else if (tag == DevRow::ProbeTimeout) {
            // Slider 50-800 step 50 (stesso schema dello zoom).
            int v = Settings::remoteSyncProbeMs() + dir * 50;
            if (v < 50) v = 50;
            if (v > 800) v = 800;
            Settings::setRemoteSyncProbeMs(v);
        } else if (tag == DevRow::DbgToggle) {
            bool on = !DebugLog::enabled();
            DebugLog::setEnabled(on);
            std::string flag = basePath_ + "debug.enable";
            if (on) {
                FILE* f = std::fopen(flag.c_str(), "w");
                if (f) std::fclose(f);
            } else {
                std::remove(flag.c_str());
                if (setRow_ > 1) setRow_ = 0; // le righe extra spariscono
            }
        } else if (tag == DevRow::QuickMenu) {
            // Menu debug rapido: ON = gear apre il + classico, OFF = impostazioni.
            writeQuickMenu(basePath_, !readQuickMenu(basePath_));
        } else if (tag == DevRow::ClearBp) {
            if (showConfirmDialog(i18n::get(StrKey::ClearBpHistTitle), i18n::get(StrKey::ClearBpHistBody))) {
                if (Backpack::clearJournal(basePath_))
                    showMessageAndWait(i18n::get(StrKey::ClearBpHistTitle), i18n::get(StrKey::ClearBpHistDone));
                else
                    showMessageAndWait(i18n::get(StrKey::ClearBpHistTitle), i18n::get(StrKey::ClearBpHistFailed));
            }
        } else if (tag == DevRow::Normalize) {
            // Normalize save: analizza tutti i save salvati in sdmc e
            // corregge i Delta GBA con i 16B extra.  TODO: estendere a
            // scan cartelle ROM per corruzione/normalizzazione.
            // Occorrenza per-tile (non sempre 0): con doppioni altrimenti
            // si normalizza solo il primo e gli altri mai.
            int count = 0, fixed = 0;
            for (size_t i = 0; i < availableGames_.size(); i++) {
                int occ = importedOccurrence((int)i); // -1 sulle native: saltate
                if (occ < 0) continue;
                std::string p = importedSavePath(availableGames_[i], occ);
                if (p.empty()) continue;
                std::string info;
                if (SaveFile::normalizeDeltaSave(p, info)) fixed++;
                count++;
            }
            char buf[128];
            std::snprintf(buf, sizeof(buf), "%s: %d/%d %s",
                normalizeRowLabel().c_str(), fixed, count,
                fixed > 0 ? "corretti" : "tutto OK");
            showMessageAndWait(normalizeRowLabel(), buf);
        } else if (tag == DevRow::ClearGal) {
            // Pulisci cache Galleria: svuota la mappa in RAM + il file su
            // disco (gallery_cache.dat). Non tocca i save dei giochi -- si
            // ricostruisce da sola al primo giro su ogni gioco (stesso
            // meccanismo del bump v3->v4, ma a richiesta invece che
            // automatico a ogni fix di formato).
            if (showConfirmDialog(i18n::get(StrKey::ClearGalCacheTitle), i18n::get(StrKey::ClearGalCacheBody))) {
                galPartyCache_.clear();
                std::remove((basePath_ + "gallery_cache.dat").c_str());
                showMessageAndWait(i18n::get(StrKey::ClearGalCacheTitle), i18n::get(StrKey::ClearGalCacheDone));
            }
        } else if (tag == DevRow::SendLog) {
            sendLogNow();
        } else {
            // DevRow::Crash: ultima rimasta, niente tag ambiguo possibile
            // (devRowAt mappa sempre dentro la lista).
            openCrashList();
        }
    } else {
        if (row == 1) {
            // Crediti: resta nelle impostazioni, B dall'About torna qui.
            showAbout_ = true;
        }
    }
    markDirty();
}

void UI::drawSettingsPopup() {
    dimScreen();
#ifdef OH_LINUX
    // 4:3 (640x480): popup compatto, stessa struttura (12 righe max
    // in Sviluppatore x 32px + titolo = 454 <= 460).
    constexpr int POP_W = 620;
    constexpr int POP_H = 460;
    constexpr int ROW_H = 32;
    constexpr int CAT_W = 170;
#else
    constexpr int POP_W = 1000;
    constexpr int POP_H = 560;
    constexpr int ROW_H = 44;
    constexpr int CAT_W = 280;
#endif
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
    drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
    drawTextCentered(i18n::get(StrKey::SetTitle), popX + POP_W / 2, popY + 24, T().text, font_);
    const char* cats[8] = { StrKey::SetUser, StrKey::SetAppearance, StrKey::SetEngine,
                            StrKey::SetData, StrKey::SetUpdate, StrKey::SetDebug,
                            StrKey::SetSync, StrKey::SetInfo };
    int listY = popY + 70;
    for (int c = 0; c < 8; c++) {
        int rowY = listY + c * ROW_H;
        int tabCat = settingsTabOrder(c);
        if (tabCat == setCat_ && setFocusLeft_) {
            popupRow(popX + 20, rowY, CAT_W - 20, ROW_H);
        }
        drawText(i18n::get(cats[tabCat]), popX + 26, rowY + 8, T().text, font_);
    }
    // Divisore verticale
    SDL_SetRenderDrawColor(renderer_, T().popupBorder.r, T().popupBorder.g, T().popupBorder.b, T().popupBorder.a);
    int divX = popX + CAT_W + 10;
#ifdef OH_LINUX
    SDL_RenderDrawLine(renderer_, divX, listY, divX, popY + POP_H - 20);
#else
    SDL_RenderDrawLine(renderer_, divX, listY, divX, popY + POP_H - 50);
#endif
    int rx = divX + 24;
    {
        // Tendine ghost (GhostList generica per cat 1/5/6, ad hoc solo per
        // cat 2/4 che hanno una sola riga che appare/scompare mai in lista
        // dinamica vera). Step qui (una volta per frame), non per-riga: la
        // ghost potrebbe essere fuori finestra e non verrebbe mai avanzata.
        // Aspetto (cat 1) usava un ciclo di disegno tutto suo con indici
        // propri: portato alla stessa disciplina di Sviluppatore/Sync dopo
        // un bug reale (una riga nuova aggiunta alle tre funzioni canoniche
        // ma mai a quel ciclo separato, 2026-09-30) — un solo posto da
        // tenere in sync, non piu' quattro.
        if (setCat_ == 2 && emuAnim_.step(mgbaPath_.empty() ? 1.0f : 0.0f)) markDirty();
        if (setCat_ == 4 && modUrlAnim_.step(sendAvailable() ? 0.0f : 1.0f)) markDirty();

        if (setCat_ == 1) {
            std::vector<int> cur = appearanceRowList(gameSelectorLayout_ == GameSelectorLayout::Gallery);
            if (apG_.update(cur, &setRow_)) markDirty();
        }
        if (setCat_ == 5) {
            // Tendina righe dev (GhostList generica): il toggle debug /
            // sorgente cambia la lista; le righe tolte/aggiunte sono ghost
            // che collassano/espandono, quelle sotto risalgono/scendono.
            std::vector<DevRow> cur = devRowList(DebugLog::enabled(), sendAvailable());
            if (devG_.update(cur, &setRow_)) markDirty();
        }
        if (setCat_ == 6) {
            // Stessa macchina per le credenziali sync (toggle Auto/Manuale
            // + associa/dissocia): identico budino di cat 5, zero codice ad hoc.
            std::vector<int> cur = syncRowList(!Settings::syncConnAuto(),
                                              !Settings::syncServerInstance().empty());
            if (syncG_.update(cur, &setRow_)) markDirty();
        }
        int n = settingsRowCount(setCat_);
        // Finestra scorrevole: centra la selezione, lascia spazio per footer.
        // visRows viene dallo spazio POPUP davvero disponibile (gia' meno
        // margine footer via -30/-40) -- niente cap fisso sopra: un cap
        // piu' stretto dello spazio reale (5 su Switch, 8 su R36S) era
        // rimasto da quando Sviluppatore aveva meno voci, e con lo scroll
        // ora coerente (vedi break sotto) tagliava righe che c'entravano
        // benissimo invece di scrollare solo quando serve davvero.
#ifdef OH_LINUX
        int visRows = (popY + POP_H - 30 - listY) / ROW_H;
#else
        int visRows = (popY + POP_H - 40 - listY) / ROW_H;
#endif
        if (visRows < 1) visRows = 1;
        int first = 0;
        if (n > visRows) {
            first = setRow_ - visRows / 2;
            if (first < 0) first = 0;
            if (first + visRows > n) first = n - visRows;
            if (first < 0) first = 0; // cursore oltre la coda (ghost appena chiusa)
        }
        // Frecce di scroll (come liste banche e popup): indicano le voci sopra/sotto.
        if (first > 0)
            drawTextCentered("^", rx + (POP_W - (rx - popX) - 28) / 2, listY - 14, T().arrow, font_);
        if (first + visRows < n)
            drawTextCentered("v", rx + (POP_W - (rx - popX) - 28) / 2, listY + visRows * ROW_H + 2, T().arrow, font_);
        for (int r = first; r < n; r++) {
            int vy = r - first;
            if (vy >= visRows) break; // rispetta il cap che decide anche dove va la freccia sotto
            int rowY = listY + vy * ROW_H;
            if (rowY + ROW_H > popY + POP_H) break;
            // Frame tendina UNICO (stessi helper di Aspetto): solo le ghost sfumano.
            bool ghost = (setCat_ == 2 && r == 2 && sysEmuRow() == 2 && mgbaPath_.empty()) ||
                         (setCat_ == 4 && r == 4 && !sendAvailable());
            float gcol = 0.0f;
            if (ghost) gcol = (setCat_ == 2) ? emuAnim_.v : modUrlAnim_.v;
            // Cat 5: ghost da GhostList generica.
            int ghostsAbove = 0;
            if (setCat_ == 5 && !devG_.ghosts.empty()) {
                DevRow rtag = devRowAt(devG_.drawn, r);
                if (devG_.isGhost(rtag)) {
                    ghost = true;
                    gcol = devG_.anim.v;
                }
                ghostsAbove = devG_.ghostsAbove(devG_.drawn, r);
            }
            // Cat 6: ghost da GhostList generica (come cat 5).
            if (setCat_ == 6 && !syncG_.ghosts.empty()) {
                int stag = syncRowAt(syncG_.drawn, r);
                if (syncG_.isGhost(stag)) {
                    ghost = true;
                    gcol = syncG_.anim.v;
                }
                ghostsAbove = syncG_.ghostsAbove(syncG_.drawn, r);
            }
            // Cat 1: ghost da GhostList generica (come cat 5/6) — Zoom/Menu
            // radiale spariscono in layout Galleria.
            if (setCat_ == 1 && !apG_.ghosts.empty()) {
                int atag = appearanceRowAt(apG_.drawn, r);
                if (apG_.isGhost(atag)) {
                    ghost = true;
                    gcol = apG_.anim.v;
                }
                ghostsAbove = apG_.ghostsAbove(apG_.drawn, r);
            }
            Uint8 gMul = ghost ? collapseAlphaMul(gcol) : 255;
            if (ghost && gMul == 0) continue; // completamente nascosta: niente da disegnare
            int growX = ghost ? rx + collapseXShift(gcol) : rx; // scivola a destra mentre sfuma
            // Stesso helper di Aspetto: le righe sotto le ghost risalgono
            // di una riga per ghost seguendo la molla (con overshoot).
            // Cat 2 ne ha una (Conferma sotto Emulatore), cat 5 fino a 3
            // (toggle debug); Modifica e' sempre ultima.
            float belowShift = 0.0f;
            if (setCat_ == 2 && mgbaPath_.empty() && !emuAnim_.settled(1.0f) && r > 2)
                belowShift = collapseRowShift(emuAnim_.v, 1, ROW_H);
            if (setCat_ == 5 && ghostsAbove > 0)
                belowShift = collapseRowShift(devG_.anim.v, ghostsAbove, ROW_H);
            if (setCat_ == 6 && ghostsAbove > 0)
                belowShift = collapseRowShift(syncG_.anim.v, ghostsAbove, ROW_H);
            if (setCat_ == 1 && ghostsAbove > 0)
                belowShift = collapseRowShift(apG_.anim.v, ghostsAbove, ROW_H);
            rowY -= (int)(belowShift + 0.5f);
            if (r == setRow_ && !setFocusLeft_) {
                popupRow(rx - 8, rowY, POP_W - (rx - popX) - 28, ROW_H);
            }
            drawTextFaded(settingsRowLabel(setCat_, r), growX, rowY + 8, T().text, gMul, font_);
            std::string v = settingsRowValue(setCat_, r);
            if (!v.empty()) {
                const auto& e = getTextEntry(v, font_, T().selected);
                // Tronca a larghezza utile (evita che "Aggiornamento" spinga fuori).
                std::string vt = v;
                int maxV = popX + POP_W - 36 - (rx + 8) - 12;
                while (vt.size() > 4 && e.w > maxV) {
                    vt = vt.substr(0, vt.size() - 5) + "..";
                    // ricalcola su vt, non su v
                    auto ee = getTextEntry(vt, font_, T().selected);
                    if (ee.w <= maxV) break;
                }
                const auto& ee = getTextEntry(vt, font_, T().selected);
                drawTextFaded(vt, popX + POP_W - 36 - ee.w, rowY + 8, T().selected, gMul, font_);
            }
            if (setCat_ == 1 && appearanceRowAt(apShownList(), r) == 3) {
                // Slider zoom 0..16px con pallino, accanto al valore (stessa riga).
                // Larghezza riservata fissa su "16px" così la barra non balla quando passa da 1 a 2 cifre.
                static int maxVw = -1;
                if (maxVw < 0) maxVw = getTextEntry("16px", font_, T().selected).w;
                int bw = 100, bh = 8;
                int bx = popX + POP_W - 36 - maxVw - 14 - bw;
                int by = rowY + (ROW_H - 4) / 2 - bh / 2;
                SDL_Color barCol = T().textDim; barCol.a = (Uint8)((int)barCol.a * gMul / 255);
                drawRect(bx, by, bw, bh, barCol);
                int dxp = bx + (int)(bw * zoomGrow_ / 16.0);
                if (dxp < bx) dxp = bx;
                if (dxp > bx + bw) dxp = bx + bw;
                auto dot = [&](int cx, int cy, int rr, SDL_Color c) {
                    SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, c.a);
                    for (int ddy = -rr; ddy <= rr; ddy++) {
                        int ddx = static_cast<int>(std::sqrt((double)(rr * rr - ddy * ddy)));
                        SDL_RenderDrawLine(renderer_, cx - ddx, cy + ddy, cx + ddx, cy + ddy);
                    }
                };
                SDL_Color dotCol = T().selected;
                dotCol.a = (Uint8)((int)dotCol.a * gMul / 255);
                dot(dxp, by + bh / 2, 7, dotCol);
            }
        }
    }
    // Footer contestuale: se la riga focalizzata è uno slider, mostra hint con Stick ←/→
    bool _isSlider = !setFocusLeft_ && ((setCat_ == 1 && appearanceRowAt(apShownList(), setRow_) == 3) || (setCat_ == 3 && dataRowAt(setRow_) == 2) ||
        (setCat_ == 5 && devRowAt(devShownList(), setRow_) == DevRow::ProbeTimeout));
    const char* _footKey = _isSlider ? StrKey::SetFooterSlider : StrKey::SetFooter;
    std::string _foot = i18n::get(_footKey);
    if (_isSlider && _foot == _footKey) _foot = i18n::get(StrKey::SetFooter); // fallback se traduzione manca
    // Errore sync in pagina: ultima riga disponibile (warn in barra inclusa).
    // Troncato: un errore di rete lungo usciva dal popup arrotondato.
    if (setCat_ == 6 && !syncLastErr_.empty()) {
        std::string err = syncLastErr_;
        constexpr size_t MAX_ERR = 64;
        if (err.size() > MAX_ERR) err = err.substr(0, MAX_ERR - 3) + "...";
        _foot += std::string("  ! ") + err;
    }
    drawHintLineCentered(_foot, popX + POP_W / 2, popY + POP_H - 20, T().textDim);
}

void UI::handleSettingsInput(const SDL_Event& event, bool& running) {
    auto _isSliderRow = [&](int cat, int row) -> bool {
        if ((cat == 1 && appearanceRowAt(apShownList(), row) == 3) || (cat == 3 && dataRowAt(row) == 2))
            return true;
        // Slider probe: dispatch per tag (le righe dev si spostano con le ghost).
        if (cat == 5 && devRowAt(devShownList(), row) == DevRow::ProbeTimeout) return true;
        return false;
    };
    // Stick analogico: su/giu come il D-pad (con repeat), sulla colonna attiva.
    // In impostazioni usiamo anche LEFTX per regolare gli slider (zoom / backup).
    if (event.type == SDL_CONTROLLERAXISMOTION) {
        if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX ||
            event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY ||
            event.caxis.axis == SDL_CONTROLLER_AXIS_RIGHTY) {
            int16_t lx = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTX);
            int16_t ly = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTY);
            updateStick(lx, ly);
        }
    }
    // Slider via stick orizzontale: ← diminuisce, → aumenta (solo a fuoco destro su riga slider)
    if (!setFocusLeft_ && stickDirX_ != 0 && _isSliderRow(setCat_, setRow_)) {
        uint32_t now = SDL_GetTicks();
        if (now - stickMoveTime_ >= (stickMoved_ ? STICK_REPEAT_DELAY : STICK_INITIAL_DELAY)) {
            int dir = (stickDirX_ > 0) ? 1 : -1;
            settingsRowActivate(setCat_, setRow_, dir, running);
            stickMoveTime_ = now;
            stickMoved_ = true;
            markDirty();
            return;
        }
    }
    if (stickDirY_ != 0) {
        uint32_t now = SDL_GetTicks();
        if (now - stickMoveTime_ >= (stickMoved_ ? STICK_REPEAT_DELAY : STICK_INITIAL_DELAY)) {
            int d = (stickDirY_ > 0) ? 1 : -1;
            if (setFocusLeft_) {
                setCat_ = settingsTabMove(setCat_, d);
                setRow_ = 0;
            } else {
                int n = settingsRowCount(setCat_);
                setRow_ = (setRow_ + d + n) % n;
            }
            stickMoveTime_ = now;
            stickMoved_ = true;
            markDirty();
        }
    }
    if (event.type == SDL_CONTROLLERBUTTONDOWN) {
        markDirty();
        int n = settingsRowCount(setCat_);
        switch (event.cbutton.button) {
            case SDL_CONTROLLER_BUTTON_DPAD_UP:
                if (setFocusLeft_) { setCat_ = settingsTabMove(setCat_, -1); setRow_ = 0; }
                else setRow_ = (setRow_ + n - 1) % n;
                break;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                if (setFocusLeft_) { setCat_ = settingsTabMove(setCat_, 1); setRow_ = 0; }
                else setRow_ = (setRow_ + 1) % n;
                break;
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                if (!setFocusLeft_ && _isSliderRow(setCat_, setRow_)) settingsRowActivate(setCat_, setRow_, -1, running);
                else if (!setFocusLeft_) setFocusLeft_ = true;
                break;
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                if (setFocusLeft_) { setFocusLeft_ = false; setRow_ = 0; }
                else if (_isSliderRow(setCat_, setRow_)) settingsRowActivate(setCat_, setRow_, 1, running);
                break;
            case SDL_CONTROLLER_BUTTON_B: // Switch A
                if (setFocusLeft_) { setFocusLeft_ = false; setRow_ = 0; }
                else settingsRowActivate(setCat_, setRow_, 1, running);
                break;
            case SDL_CONTROLLER_BUTTON_X: // Switch Y
                if (!setFocusLeft_) settingsRowActivate(setCat_, setRow_, -1, running);
                break;
            case SDL_CONTROLLER_BUTTON_A: // Switch B
                if (!setFocusLeft_) setFocusLeft_ = true;
                else showSettings_ = false;
                break;
            case SDL_CONTROLLER_BUTTON_BACK:
            case SDL_CONTROLLER_BUTTON_START:
                showSettings_ = false;
                break;
        }
    }
}
