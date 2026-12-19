#include "ui.h"
#include <cctype>
#include "path_utils.h"
#include "player_identity.h"
#include "retroarch_cfg.h"
#include "platform_env.h"
#include "ui_util.h"
#include "i18n.h"
#include "crypto_engine.h"
#include "debug_log.h"
#include "nro_version.h"
#include "app_version.h"
#include "update_net.h"
#include "remote_sync.h"
#include "sync_fingerprint.h"
#include "forwarder.h"
#include "settings_cfg.h"
#include "emulator.h"
#include "trade_evo.h"
#include "boxart.h"
#include "rominfo.h"
#include "pokedex.h"
#include "job.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <cerrno>
#include <cmath>
#include <functional>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <iterator>
#include <sys/stat.h>
#ifdef OH_USB_UPDATE
#include <usbhsfs.h>
#endif


bool UI::remoteSyncEnsureLogin(const std::string& title, std::string& host,
                                std::string& user, std::string& pass, std::string& token) {
    host = Settings::remoteSyncHost();
    user = Settings::syncLoginUser();
    pass = Settings::syncLoginPass();
    std::string err;
    bool ok = false;

    // 1) Host gia' noto (stesso device di prima): riprova diretto, e' il
    //    caso comune -- zero attesa di scansione. Se il token è ancora valido
    //    (JWT 2h) lo riusiamo senza rifare login.
    if (!host.empty()) {
      if (!runWithConnecting([&]() {
        if (remoteSyncGetCachedToken(host, token)) {
            ok = true;
            DebugLog::line("remote sync: token cached riusato per %s (no login)", host.c_str());
        } else {
            ok = remoteSyncLogin(host, user, pass, token, err);
            if (!ok) {
                DebugLog::line("remote sync: login FALLITO su host noto %s: %s", host.c_str(), err.c_str());
            }
        }
        if (ok) {
            // Login ok (o token riusato) ma potrebbe essere un altro device (router che risponde
            // 200 con token fake) -- verifico subito che la root sia listabile,
            // altrimenti invalido e passo alla scansione (gestisce IP cambiato
            // es. 192.168.4.5 → 192.168.4.28).
            std::vector<RemoteEntry> probeEntries;
            std::string probeErr;
            if (!remoteSyncListPath(host, token, "", probeEntries, probeErr)) {
                DebugLog::line("remote sync: host noto %s login ok ma root non listabile (%s) → invalido, provo scansione", host.c_str(), probeErr.c_str());
                ok = false;
            }
        }
      })) {
        // Annullato con B: non cadere nella scansione, esci subito.
        showMessageAndWait(title, i18n::get(StrKey::DevSyncCancelled));
        return false;
      }
    }

    // 2) Host sconosciuto o non risponde piu' (es. IP cambiato via DHCP):
    //    scansione automatica della LAN che prova il login vero su OGNI
    //    host che risponde sulla porta 80, non solo il primo -- su una rete
    //    con piu' web-server (router, NAS, ecc.) il primo a rispondere e'
    //    quasi sempre il router e non e' un Filebrowser: fermarsi li' era
    //    il bug segnalato (login sempre rifiutato, nessun modo di andare
    //    oltre). Si ferma solo al primo che risponde 200 al login.
    //    Annullabile con B (vedi remote_sync.cpp).
    std::string lastScanErr;
    if (!ok) {
        std::string scanErr, foundHost, foundToken;
        // Scansione su worker (job.h): il main resta libero per barra e B
        // in tempo reale (stesso pump-loop di scraper/updater). Solo la
        // scansione gira sul worker: prompt e dialoghi restano sul main.
        // Thread-safe: curl con handle freschi, nifm sotto lock condiviso,
        // DebugLog sotto mutex, Settings in sola lettura.
        bool scanCancel = false;
        bool scanOk = false;
        BackgroundJob job;
        auto scanWorker = [&](BackgroundJob& j) {
            scanOk = remoteSyncScanLan(user, pass, foundHost, foundToken, scanErr,
                                       [&](const std::string& s) { j.report(s); },
                                       &scanCancel);
        };
        if (!job.start(scanWorker)) {
            DebugLog::line("remote sync: job.start fallita, scan sincrona");
            scanOk = remoteSyncScanLan(user, pass, foundHost, foundToken, scanErr,
                                       [this](const std::string& s) { showWorking(s); });
        } else {
            pumpJobCancel(job, scanCancel,
                          i18n::get(StrKey::DevSyncTitle));
            if (scanCancel) scanErr = "annullato";
        }
        if (scanOk && !scanCancel) {
            host = foundHost;
            token = foundToken;
            ok = true;
        } else {
            DebugLog::line("remote sync: scansione LAN senza esito: %s", scanErr.c_str());
            lastScanErr = scanErr;
        }
    }

    // 3) Ancora niente: si chiede l'host a mano -- ma solo se l'utente vuole.
    //    Prima la scansione spammava subito IP/user/pass anche se l'utente
    //    aveva appena premuto B per annullare. Ora chiediamo conferma.
    if (!ok) {
        // Se la scansione è stata annullata con B, torna subito senza chiedere altro
        if (lastScanErr.find("annullato") != std::string::npos) {
            showMessageAndWait(title, i18n::get(StrKey::DevSyncCancelled));
            return false;
        }
        if (!showConfirmDialog(title, "Scansione non ha trovato dispositivi.\nVuoi inserire un IP fisso manualmente?")) {
            showMessageAndWait(title, i18n::get(StrKey::DevSyncCancelled));
            return false;
        }
        std::string typed = promptTextBlocking(i18n::get(StrKey::DevSyncHostPrompt), host, 63);
        if (typed.empty()) { showMessageAndWait(title, i18n::get(StrKey::DevSyncCancelled)); return false; }
        host = typed;
        ok = remoteSyncLogin(host, user, pass, token, err);
    }

    // 4) ...poi le credenziali, solo se anche l'host appena confermato (che
    //    sia quello scansionato o quello digitato) rifiuta user/pass default.
    if (!ok) {
        user = promptTextBlocking(i18n::get(StrKey::DevSyncUserPrompt), user, 31);
        if (user.empty()) { showMessageAndWait(title, i18n::get(StrKey::DevSyncCancelled)); return false; }
        pass = promptTextBlocking(i18n::get(StrKey::DevSyncPassPrompt), "", 31);
        ok = remoteSyncLogin(host, user, pass, token, err);
    }

    if (!ok) {
        showMessageAndWait(title, i18n::fmt(StrKey::DevSyncLoginFailed, err));
        DebugLog::line("remote sync: login FALLITO (host=%s): %s", host.c_str(), err.c_str());
        return false;
    }

    // Login riuscito: salva sempre host/credenziali che hanno funzionato --
    // che fossero gia' salvati, trovati dalla scansione o appena digitati --
    // cosi' la prossima volta si riparte dal passo 1 (istantaneo).
    Settings::setRemoteSyncHost(host);
    Settings::setRemoteSyncUser(user);
    Settings::setRemoteSyncPass(pass);
    return true;
}

namespace {
enum RowSt { RS_PENDING = 0, RS_EQUAL, RS_LOCAL_NEWER, RS_REMOTE_NEWER, RS_ONLY_LOCAL,
             RS_ONLY_REMOTE, RS_CONFLICT, RS_ERROR, RS_SKIP };
struct LocalCopy {
    GameType type;
    std::string path;
};
int rowSeverity(int st) {
    switch (st) {
        case RS_CONFLICT: return 4;
        case RS_ERROR: return 3;
        case RS_LOCAL_NEWER: case RS_REMOTE_NEWER: case RS_ONLY_LOCAL: case RS_ONLY_REMOTE: return 2;
        case RS_EQUAL: return 1;
        default: return 0;
    }
}
bool rowNeedsSync(int st) { return rowSeverity(st) == 2; }
int rowFromVerdict(FpVerdict v) {
    switch (v) {
        case FpVerdict::Equal: return RS_EQUAL;
        case FpVerdict::LocalNewer: return RS_LOCAL_NEWER;
        case FpVerdict::RemoteNewer: return RS_REMOTE_NEWER;
        default: return RS_CONFLICT;
    }
}

// ---------------------------------------------------------------------------
// Ricezione "tutti i path abilitati" (decisione utente 2026-11-08, dopo il
// bug Rosso Fuoco: il download andava in saves/ radice mentre l'emulatore
// legge saves/gba/ -> save arrivato ma "mai sincronizzato").
//
// Destinazioni in ordine:
//  1. canonica RetroArch: retroarchSaveDir() + <sys>/ sempre, se la dir e'
//     impostata nel cfg RA: e' dove l'emulatore legge/scrive con
//     sort_savefiles_by_core_name, il save deve abitarci a prescindere dal
//     toggle in Percorsi, altrimenti e' invisibile all'emulatore;
//  2. accanto alle ROM: /roms/<sys>/ solo se quell'entry e' abilitata in
//     Percorsi (import_paths.cfg; regola del mittente: "se abiliti entrambe
//     sincronizza entrambe, se solo RA solo quella");
//  3. fallback (RA assente / sys sconosciuta): la dir flat di prima
//     (romsDir(): sdmc su Switch, /roms su Linux), cosi' nessun caso perde
//     una destinazione rispetto al comportamento pre-fix.
std::vector<std::string> receiveDestDirs(GameType type,
                                         const std::vector<ImportPathEntry>& paths) {
    std::vector<std::string> out;
    std::string sys = sysFolderForUpload(type);
    auto pushDir = [&out](std::string d) {
        if (d.empty()) return;
        while (d.size() > 1 && d.back() == '/') d.pop_back();
        d += "/";
        for (const auto& e : out)
            if (e == d) return;
        out.push_back(d);
    };
#ifdef OH_LINUX
    // 1) Canonica RA + sottocartella sistema.
    std::string raDirSys = retroarchSaveDirForSys(sys);
    if (!raDirSys.empty()) pushDir(raDirSys);
#endif
    // 2) Accanto alle ROM, solo se quel path e' abilitato in Percorsi.
    // ZyperOS: i save vivono solo in Saves/; un .srm dentro Roms/<sistema>/ e'
    // rumore (ZyperOS lo tratta come file non-gioco) e duplica la voce nell'app.
    if (!sys.empty() && !PlatformEnv::isZyperOS()) {
        std::string romsSys = PlatformEnv::romDirForSys(sys);
        while (romsSys.size() > 1 && romsSys.back() == '/') romsSys.pop_back();
        for (const auto& e : paths) {
            if (!e.enabled) continue;
            std::string p = e.path;
            while (p.size() > 1 && p.back() == '/') p.pop_back();
            if (p == romsSys) { pushDir(romsSys); break; }
        }
    }
    // 3) Fallback: niente RA e /roms/<sys> spenta -> la vecchia dir flat.
    if (out.empty()) {
        pushDir(PlatformEnv::romDirForSys(sys));
    }
    return out;
}

// Scrive i byte di un file gia' ricevuto anche nelle ALTRE destinazioni
// ricevibili (copia atomica <dest>.ohx-tmp -> rename). Logga ogni copia;
// il fallimento di una copia extra non tocca la primaria. Ritorna le copie
// extra scritte.
int mirrorReceived(const std::string& receivedPath, GameType type,
                   const std::vector<ImportPathEntry>& paths) {
    // ZyperOS: un solo save per gioco, in Saves/ (nessuna copia accanto
    // alle ROM: produceva doppioni che l'app e il launcher vedevano due volte).
    if (PlatformEnv::isZyperOS()) return 0;
    std::string name = fileName(receivedPath);
    size_t dot = name.find_last_of('.');
    std::string base = dot == std::string::npos ? name : name.substr(0, dot);
    std::string ext = dot == std::string::npos ? std::string() : name.substr(dot);
    std::string srcDir = parentDir(receivedPath);
    while (!srcDir.empty() && srcDir.back() == '/') srcDir.pop_back();
    srcDir += "/";

    std::ifstream in(receivedPath, std::ios::binary);
    if (!in.is_open()) {
        DebugLog::line("remote sync: mirror, sorgente illeggibile %s", receivedPath.c_str());
        return 0;
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    if (bytes.empty()) {
        DebugLog::line("remote sync: mirror, sorgente vuota %s", receivedPath.c_str());
        return 0;
    }

    int written = 0;
    for (const std::string& d : receiveDestDirs(type, paths)) {
        if (d == srcDir) continue;
        ensureDir(d);
        std::string dst = d + base + ext;
        std::string tmp = dst + ".ohx-tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out.is_open() || !out.write(bytes.data(), (std::streamsize)bytes.size())) {
                DebugLog::line("remote sync: mirror FALLITO su %s", tmp.c_str());
                std::remove(tmp.c_str());
                continue;
            }
        }
        if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
            DebugLog::line("remote sync: mirror rename fallito %s (errno=%d)", dst.c_str(),
                           errno);
            std::remove(tmp.c_str());
            continue;
        }
        written++;
        DebugLog::line("remote sync: mirror %s -> %s", receivedPath.c_str(), dst.c_str());
    }
    return written;
}

// Copia locale atomica (scrittura su <dst>.ohx-tmp + rename). Usata per
// allineare copie locali diverse dello stesso save (es. /roms/<sys> e la
// cartella save dell'emulatore): mai lasciare il dst troncato se la
// scrittura muore a meta' (SD piena, spegnimento). Non tocca l'origine.
bool copyLocalFile(const std::string& src, const std::string& dst) {
    if (src.empty() || dst.empty()) return false;
    if (src == dst) return true;
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) {
        DebugLog::line("remote sync: copia locale, sorgente illeggibile %s", src.c_str());
        return false;
    }
    std::string tmp = dst + ".ohx-tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            DebugLog::line("remote sync: copia locale, impossibile scrivere %s", tmp.c_str());
            return false;
        }
        out << in.rdbuf();
        if (!out.good()) {
            DebugLog::line("remote sync: copia locale FALLITA %s -> %s", src.c_str(), dst.c_str());
            std::remove(tmp.c_str());
            return false;
        }
    }
    if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
        DebugLog::line("remote sync: copia locale rename fallito %s (errno=%d)", dst.c_str(), errno);
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}
} // namespace

void UI::drawSyncStroke(int x1, int y1, int x2, int y2, SDL_Color col) {
    int steps = std::max(std::abs(x2 - x1), std::abs(y2 - y1));
    if (steps < 1) steps = 1;
    for (int s = 0; s <= steps; s++)
        drawDisc(x1 + (x2 - x1) * s / steps, y1 + (y2 - y1) * s / steps, 2, col, 255);
}

void UI::drawSyncRowGlyph(int st, int gx, int gy, float spin) {
    const SDL_Color ok = {46, 160, 96, 255}, warn = {214, 128, 30, 255}, bad = {200, 60, 60, 255};
    switch (st) {
        case RS_PENDING:
            if (iconSync_) {
                SDL_SetTextureColorMod(iconSync_, T().textDim.r, T().textDim.g, T().textDim.b);
                SDL_Rect d = {gx - 11, gy - 11, 22, 22};
                SDL_RenderCopyEx(renderer_, iconSync_, nullptr, &d, spin, nullptr, SDL_FLIP_NONE);
                SDL_SetTextureColorMod(iconSync_, 255, 255, 255);
            }
            break;
        case RS_EQUAL:
            drawSyncStroke(gx - 8, gy, gx - 2, gy + 6, ok);
            drawSyncStroke(gx - 2, gy + 6, gx + 9, gy - 7, ok);
            break;
        case RS_LOCAL_NEWER: case RS_ONLY_LOCAL:
            drawSyncStroke(gx, gy + 9, gx, gy - 9, warn);
            drawSyncStroke(gx, gy - 9, gx - 7, gy - 2, warn);
            drawSyncStroke(gx, gy - 9, gx + 7, gy - 2, warn);
            break;
        case RS_REMOTE_NEWER: case RS_ONLY_REMOTE:
            drawSyncStroke(gx, gy - 9, gx, gy + 9, warn);
            drawSyncStroke(gx, gy + 9, gx - 7, gy + 2, warn);
            drawSyncStroke(gx, gy + 9, gx + 7, gy + 2, warn);
            break;
        case RS_CONFLICT: case RS_ERROR:
            if (iconSyncWarn_) {
                SDL_Color wc = (st == RS_CONFLICT) ? bad : warn;
                SDL_SetTextureColorMod(iconSyncWarn_, wc.r, wc.g, wc.b);
                SDL_Rect d = {gx - 13, gy - 13, 26, 26};
                SDL_RenderCopy(renderer_, iconSyncWarn_, nullptr, &d);
                SDL_SetTextureColorMod(iconSyncWarn_, 255, 255, 255);
            }
            break;
        case RS_SKIP:
            drawDisc(gx, gy, 3, T().textDim, 255);
            break;
        default: break;
    }
}

// Un frame dell'overlay di progresso (stesso aspetto del picker): striscia
// in alto (mode 0/1 in corso con frecce che ruotano, 2 ok, 3 problema) e
// lista righe con il loro glifo. focus = riga da tenere in vista.
void UI::drawBulkProgress(const std::string& headline, int mode,
                          const std::vector<std::string>& labels,
                          const std::vector<int>& states, int focus) {
    if (!renderer_) return;
    const SDL_Color COL_OK = {46, 160, 96, 255}, COL_WARN = {214, 128, 30, 255};
    const SDL_Color COL_WHITE = {255, 255, 255, 255};
#ifdef OH_LINUX
    const int POP_W = 560, POP_H = 340, ROW_H = 32, VIS = 6;
#else
    const int POP_W = 640, POP_H = 420, ROW_H = 44, VIS = 6;
#endif
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    float spin = -(float)((SDL_GetTicks() / 4) % 360);
    dimScreen();
    drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
    drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
    drawTextCentered(i18n::get(StrKey::DevSyncPickerTitle), popX + POP_W / 2, popY + 18, T().text, fontLarge_);
    SDL_Color bg = T().menuHighlight, fg = T().text;
    if (mode == 2) { bg = COL_OK; fg = COL_WHITE; }
    else if (mode == 3) { bg = COL_WARN; fg = COL_WHITE; }
    bg.a = 255;
    drawRoundRect(popX + 12, popY + 52, POP_W - 24, 34, 12, bg);
    drawTextCentered(headline, popX + POP_W / 2, popY + 69, fg, font_);
    if (mode < 2 && iconSync_) {
        SDL_SetTextureColorMod(iconSync_, fg.r, fg.g, fg.b);
        SDL_Rect d = {popX + 24, popY + 57, 24, 24};
        SDL_RenderCopyEx(renderer_, iconSync_, nullptr, &d, spin, nullptr, SDL_FLIP_NONE);
        SDL_SetTextureColorMod(iconSync_, 255, 255, 255);
    } else if (mode == 2) {
        drawSyncStroke(popX + 29, popY + 69, popX + 34, popY + 74, COL_WHITE);
        drawSyncStroke(popX + 34, popY + 74, popX + 44, popY + 63, COL_WHITE);
    }
    int n = (int)labels.size();
    int vis = std::min(n, VIS);
    int start = 0;
    if (n > VIS) start = std::clamp(focus - VIS / 2, 0, n - VIS);
    const int listY = popY + 94;
    for (int i = 0; i < vis; i++) {
        int idx = start + i;
        int rowY = listY + i * ROW_H;
        int st = idx < (int)states.size() ? states[(size_t)idx] : RS_SKIP;
        if (idx == focus) {
            drawRoundRect(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().menuHighlight);
            drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().cursor, 2);
        }
        drawText(labels[(size_t)idx], popX + 28, rowY + 10, st == RS_EQUAL ? T().textDim : T().text, font_);
        drawSyncRowGlyph(st, popX + POP_W - 44, rowY + (ROW_H - 6) / 2, spin);
    }
    SDL_RenderPresent(renderer_);
}

bool UI::runWithConnecting(const std::function<void()>& fn) {
    // Modale condiviso cancellabile (B): le chiamate singole (login, probe,
    // candidates) hanno timeout curl di 4-8s e prima tenevano la UI inchiodata
    // senza via d'uscita. Il cancel e' cooperativo al ritorno della chiamata
    // (curl non si interrompe a meta'): il chiamante scarta il risultato.
    BackgroundJob job;
    if (!job.start([&](BackgroundJob&) { fn(); })) {
        fn();
        return true;
    }
    bool cancel = false;
    pumpJobCancel(job, cancel, i18n::get(StrKey::SyncStateConnecting));
    if (cancel)
        DebugLog::line("remote sync: operazione rete annullata (B), risultato scartato");
    markDirty();
    return !cancel;
}

std::string UI::resolveNativeSaveTmp(GameType gtype, const std::string& dst) {
    int profileIdx = -1;
    if (selectedProfile_ >= 0 && account_.hasSaveData(selectedProfile_, gtype))
        profileIdx = selectedProfile_;
    else {
        for (int p = 0; p < account_.profileCount(); p++)
            if (account_.hasSaveData(p, gtype)) { profileIdx = p; break; }
    }
    if (profileIdx < 0) return "";
    std::string mnt = account_.mountSave(profileIdx, gtype);
    if (mnt.empty()) return "";
    bool ok = false;
    {
        std::ifstream in(mnt + saveFileNameOf(gtype), std::ios::binary);
        if (in.is_open()) {
            std::ofstream out(dst, std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                out << in.rdbuf();
                ok = out.good();
            }
        }
    }
    account_.unmountSave();
    return ok ? dst : "";
}

// Picker dei giochi sincronizzabili. UNA RIGA PER COPIA (primaria + ombre
// dello stesso gruppo, ognuna col suo stato e tag [SW]/[ROM]): la vecchia
// riga aggregata per gioco mostrava il peggiore e nascondeva quale copia
// fosse pending ("1 da sincronizzare" perenne). Un worker confronta ogni
// riga con l'hub (sha gratis, poi fingerprint dei soli save diversi).
// Ritorna l'indice in outRows, outRows.size() per "Sincronizza tutto",
// -1 se annullato.
int UI::pickRemoteSyncGame(const std::vector<SyncCandidate>& candidates,
                           const std::string& host, const std::string& token,
                           const std::vector<ImportedGame>& localGames,
                           const std::string& tmpDir,
                           std::vector<SyncPickRow>& outRows) {
    if (!renderer_ || candidates.empty()) return -1;
    markDirty();
    int sel = 0;
    const int n = (int)candidates.size();
    int rows = 1; // ricalcolato sotto: riga 0 = "Sincronizza tutto" (nascosta se e' tutto a posto)
    bool hasBulk = true;
    int result = -2;

    // Copie locali per riga (primaria + ombre dello stesso gruppo). I save
    // nativi Switch si risolvono QUI sul main (mount mai dal worker).
    // outRows porta gli ORIGINALI (i tmp nativi muoiono a fine picker):
    // il flusso singolo ri-risolve da solo.
    std::vector<std::vector<LocalCopy>> locals((size_t)n);
    std::vector<std::string> nativeTmps;
    outRows.clear();
    auto isNativePath = [](const std::string& p, const std::string& tag) {
        return p.rfind("save:/", 0) == 0 || tag == "Switch";
    };
    for (int i = 0; i < n; i++) {
        const SyncCandidate& c = candidates[(size_t)i];
        if (!c.hasLocal) {
            // Solo remoto: riga stub senza copia (download nel flusso).
            // copyIdx 0 come la primaria (il chiamante distingue da hasLocal).
            SyncPickRow r;
            r.candIdx = i;
            r.copyIdx = 0;
            r.type = c.type;
            outRows.push_back(r);
            locals[(size_t)i].push_back({c.type, ""});
            continue;
        }
        int k = 0;
        auto add = [&](GameType t, const std::string& p, const std::string& tag) {
            std::string path = p;
            if (p.rfind("save:/", 0) == 0) {
                path = resolveNativeSaveTmp(
                    t, tmpDir + "pick_" + std::to_string(i) + "_" + std::to_string(k) + ".tmp");
                if (!path.empty()) nativeTmps.push_back(path);
            }
            k++;
            locals[(size_t)i].push_back({t, path});
            if (path.empty() && (int)locals[(size_t)i].size() > 1) return; // ombra illeggibile: niente riga
            SyncPickRow r;
            r.candIdx = i;
            // copyIdx denso per candidato (0 = primaria): conta le righe gia'
            // spinte per i — stessa regola qui e in rowOf sotto.
            int copy = 0;
            for (const auto& e : outRows)
                if (e.candIdx == i) copy++;
            r.copyIdx = copy;
            r.type = t;
            r.localPath = p;
            r.isNative = isNativePath(p, tag);
            outRows.push_back(r);
        };
        add(c.type, c.localPath, c.localIsNativeSwitch ? "Switch" : "");
        for (const auto& lg : localGames) {
            if (lg.filePath.empty() || lg.filePath == c.localPath) continue;
            if (!sameSaveGroup(lg.type, c.type)) continue;
            add(lg.type, lg.filePath, lg.sourceTag);
        }
    }
    const int nRows = (int)outRows.size();

    // Riga piatta per (candidato, copia): rowOf[i][k] = indice in outRows/st,
    // -1 se la copia non ha riga (ombra illeggibile). Stessa regola di add():
    // la primaria (k=0) ha sempre riga, le ombre solo se leggibili — quindi
    // l'n-esima copia usabile ha copyIdx n.
    std::vector<std::vector<int>> rowOf((size_t)n);
    for (int i = 0; i < n; i++) {
        rowOf[(size_t)i].assign(locals[(size_t)i].size(), -1);
        int copy = 0;
        for (size_t k = 0; k < locals[(size_t)i].size(); k++) {
            if (k > 0 && locals[(size_t)i][k].path.empty()) continue;
            for (int r = 0; r < nRows; r++) {
                if (outRows[(size_t)r].candIdx == i && outRows[(size_t)r].copyIdx == copy) {
                    rowOf[(size_t)i][k] = r;
                    break;
                }
            }
            copy++;
        }
    }

    std::unique_ptr<std::atomic<int>[]> st(new std::atomic<int>[(size_t)nRows]);
    for (int i = 0; i < nRows; i++) st[(size_t)i].store(RS_PENDING);
    BackgroundJob job;
    auto work = [&](BackgroundJob& j) {
        for (int i = 0; i < n; i++) {
            if (j.cancelled()) break;
            const SyncCandidate& c = candidates[(size_t)i];
            const auto& lc = locals[(size_t)i];
            auto setRow = [&](size_t k, int v) {
                int r = (k < rowOf[(size_t)i].size()) ? rowOf[(size_t)i][k] : -1;
                if (r >= 0) st[(size_t)r].store(v, std::memory_order_release);
            };
            if (!c.hasLocal && !c.hasRemoteSave) {
                for (size_t k = 0; k < lc.size(); k++) setRow(k, RS_SKIP);
                if (lc.empty()) setRow(0, RS_SKIP);
            } else if (!c.playerIsLocal) {
                // Variante di un altro giocatore: nessun download di controllo
                // (non e' una copia con cui sincronizzarsi), riga con lucchetto.
                for (size_t k = 0; k < lc.size(); k++) setRow(k, RS_SKIP);
                if (lc.empty()) setRow(0, RS_SKIP);
            } else if (c.hasLocal && !c.hasRemoteSave) {
                // Solo locale: nessun remoto da confrontare. Tutte le copie
                // sono "da inviare"; se ce n'e' piu' di una il confronto e'
                // interno, sul CONTENUTO (playtime -> Pokedex), cosi' si vede
                // subito quale copia e' avanti e quale verra' allineata.
                SaveFingerprint baseFp;
                if (!lc.empty() && !lc[0].path.empty())
                    baseFp = syncFingerprintFile(lc[0].path, lc[0].type);
                for (size_t k = 0; k < lc.size(); k++) {
                    if (lc[k].path.empty()) { setRow(k, RS_SKIP); continue; }
                    if (k == 0) { setRow(k, RS_ONLY_LOCAL); continue; }
                    FILE* f = std::fopen(lc[k].path.c_str(), "rb");
                    if (!f) { setRow(k, RS_SKIP); continue; }
                    std::fclose(f);
                    SaveFingerprint sf = syncFingerprintFile(lc[k].path, lc[k].type);
                    FpVerdict v = syncCompareFp(sf, baseFp);
                    setRow(k, v == FpVerdict::LocalNewer ? RS_LOCAL_NEWER
                              : v == FpVerdict::RemoteNewer ? RS_REMOTE_NEWER
                                                            : RS_ONLY_LOCAL);
                }
                if (lc.empty()) setRow(0, RS_ERROR);
            } else if (!c.hasLocal && c.hasRemoteSave) {
                setRow(0, RS_ONLY_REMOTE);
            } else if (lc.empty() || lc[0].path.empty()) {
                setRow(0, RS_ERROR);
            } else {
                std::string rtmp = tmpDir + "pick_remote_" + std::to_string(i) + ".tmp";
                bool haveRemote = false;
                SaveFingerprint rf;
                for (size_t k = 0; k < lc.size(); k++) {
                    if (j.cancelled()) break;
                    if (lc[k].path.empty()) { setRow(k, RS_SKIP); continue; }
                    if (k > 0) {
                        FILE* f = std::fopen(lc[k].path.c_str(), "rb");
                        if (!f) { setRow(k, RS_SKIP); continue; }
                        std::fclose(f);
                    }
                    if (syncSameSha(lc[k].path, c.remoteSaveSha)) { setRow(k, RS_EQUAL); continue; }
                    if (!haveRemote) {
                        std::string derr;
                        if (!remoteSyncDownload(host, token, c.remoteSavePath, rtmp, derr)) {
                            for (size_t q = k; q < lc.size(); q++) setRow(q, RS_ERROR);
                            break;
                        }
                        rf = syncFingerprintFile(rtmp, c.type);
                        haveRemote = true;
                    }
                    SaveFingerprint lf = syncFingerprintFile(lc[k].path, lc[k].type);
                    setRow(k, rowFromVerdict(syncCompareFp(lf, rf)));
                }
                if (haveRemote) std::remove(rtmp.c_str());
            }
        }
    };
    if (!job.start(work)) work(job);

    const SDL_Color COL_OK = {46, 160, 96, 255};
    const SDL_Color COL_WARN = {214, 128, 30, 255};
    const SDL_Color COL_BAD = {200, 60, 60, 255};
    const SDL_Color COL_WHITE = {255, 255, 255, 255};
#ifdef OH_LINUX
    const int POP_W = 560, POP_H = 340, ROW_H = 32, VIS = 6;
#else
    const int POP_W = 640, POP_H = 420, ROW_H = 44, VIS = 6;
#endif
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    uint32_t lastStickMs = 0;
    while (result == -2) {
        int nDone = 0, nSync = 0, nConf = 0, nErr = 0;
        for (int r = 0; r < nRows; r++) {
            int s = st[(size_t)r].load(std::memory_order_acquire);
            if (s != RS_PENDING) nDone++;
            if (rowNeedsSync(s)) nSync++;
            else if (s == RS_CONFLICT) nConf++;
            else if (s == RS_ERROR) nErr++;
        }
        bool allDone = (nDone == nRows);
        if (allDone) syncDockState_ = nConf > 0 ? 3 : ((nSync + nErr) > 0 ? 2 : 1);
        {
            // Tutto a posto: la riga "Sincronizza" non serve, la striscia verde basta.
            bool wantBulk = !(allDone && nSync + nConf + nErr == 0);
            if (hasBulk && !wantBulk && sel > 0) sel--; // resta sullo stesso gioco
            hasBulk = wantBulk;
            rows = nRows + (hasBulk ? 1 : 0);
            if (sel >= rows) sel = rows - 1;
        }
        const int off = hasBulk ? 1 : 0;
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = -1;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
                    sel = (sel - 1 + rows) % rows;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                    sel = (sel + 1) % rows;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B) // Switch A = conferma
                    result = (hasBulk && sel == 0) ? nRows : sel - off;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) // Switch B = annulla
                    result = -1;
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    uint32_t now = SDL_GetTicks();
                    if (now - lastStickMs > 180) {
                        if (event.caxis.value < -12000) {
                            sel = (sel - 1 + rows) % rows;
                            lastStickMs = now;
                        } else if (event.caxis.value > 12000) {
                            sel = (sel + 1) % rows;
                            lastStickMs = now;
                        }
                    }
                }
            }
        }
        float spin = -(float)((SDL_GetTicks() / 4) % 360);

        dimScreen();
        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
        drawTextCentered(i18n::get(StrKey::DevSyncPickerTitle), popX + POP_W / 2, popY + 18, T().text, fontLarge_);

        // Striscia riassuntiva: si capisce al volo se e' tutto a posto.
        {
            char msg[160];
            SDL_Color bg = T().menuHighlight;
            SDL_Color fg = T().text;
            if (!allDone) {
                std::snprintf(msg, sizeof(msg), i18n::get(StrKey::SyncStateChecking).c_str(), nDone, nRows);
            } else if (nConf > 0) {
                std::snprintf(msg, sizeof(msg), i18n::get(StrKey::SyncStateConflict).c_str(), nConf);
                bg = COL_BAD; fg = COL_WHITE;
            } else if (nSync + nErr > 0) {
                std::snprintf(msg, sizeof(msg), i18n::get(StrKey::SyncStatePending).c_str(), nSync + nErr);
                bg = COL_WARN; fg = COL_WHITE;
            } else {
                std::snprintf(msg, sizeof(msg), "%s", i18n::get(StrKey::SyncStateOk).c_str());
                bg = COL_OK; fg = COL_WHITE;
            }
            bg.a = 255;
            drawRoundRect(popX + 12, popY + 52, POP_W - 24, 34, 12, bg);
            int cx = popX + POP_W / 2;
            drawTextCentered(msg, cx, popY + 69, fg, font_);
            if (!allDone && iconSync_) {
                SDL_SetTextureColorMod(iconSync_, fg.r, fg.g, fg.b);
                SDL_Rect d = {popX + 24, popY + 57, 24, 24};
                SDL_RenderCopyEx(renderer_, iconSync_, nullptr, &d, spin, nullptr, SDL_FLIP_NONE);
                SDL_SetTextureColorMod(iconSync_, 255, 255, 255);
            } else if (allDone && nConf == 0 && nSync + nErr == 0) {
                int gx = popX + 36, gy = popY + 69;
                drawSyncStroke(gx - 7, gy, gx - 2, gy + 5, COL_WHITE);
                drawSyncStroke(gx - 2, gy + 5, gx + 8, gy - 6, COL_WHITE);
            }
        }

        const int listY = popY + 94;
        int vis = std::min<int>(rows, VIS);
        for (int i = 0; i < vis; i++) {
            int idx = i;
            if (rows > VIS) {
                int start = std::clamp(sel - VIS / 2, 0, rows - VIS);
                idx = start + i;
                if (idx >= rows) break;
            }
            int rowY = listY + i * ROW_H;
            int rs = (hasBulk && idx == 0) ? RS_PENDING : st[(size_t)(idx - off)].load(std::memory_order_acquire);
            if (idx == sel) {
                drawRoundRect(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().menuHighlight);
                drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().cursor, 2);
            }
            if (!(hasBulk && idx == 0) && rs == RS_CONFLICT)
                drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, COL_BAD, 2);
            if (hasBulk && idx == 0) {
                char lbl[96];
                if (!allDone)
                    std::snprintf(lbl, sizeof(lbl), "%s", i18n::get(StrKey::BulkEntry).c_str());
                else
                    std::snprintf(lbl, sizeof(lbl), i18n::get(StrKey::BulkEntryN).c_str(), nSync + nConf + nErr);
                drawText(lbl, popX + 28, rowY + 10, T().text, font_);
                continue;
            }
            const SyncPickRow& pr = outRows[(size_t)(idx - off)];
            const SyncCandidate& c = candidates[(size_t)pr.candIdx];
            const GameInfo& gi = gameInfo(pr.type);
            // Riga = una copia: nome del SUO gioco (Rosso Fuoco vs Verde
            // Foglia separati) + tag lato + " (copia)" se omonima.
            std::string label = gi.displayName;
            label += pr.isNative ? " [SW]" : (pr.copyIdx >= 0 && !pr.localPath.empty() ? " [ROM]" : " [R36S]");
            if (pr.copyIdx > 0) {
                const GameInfo& prim = gameInfo(candidates[(size_t)pr.candIdx].type);
                if (gi.displayName == prim.displayName) label += " (copia)";
            }
            // Con piu' giocatori sullo stesso gioco le righe sarebbero
            // identiche: l'OT/TID sul nome e' l'unico modo per scegliere.
            if (!c.playerLabel.empty()) label += " · " + c.playerLabel;
            // Molte varianti e identita' non leggibile: la riga si distingue
            // almeno come "non e' la tua" senza aggiungere chiavi i18n.
            else if (!c.playerIsLocal) label += " · ?";
            drawText(label, popX + 28, rowY + 10, rs == RS_EQUAL ? T().textDim : T().text, font_);

            drawSyncRowGlyph(rs, popX + POP_W - 44, rowY + (ROW_H - 6) / 2, spin);
        }
        drawHintLineCentered(i18n::get(StrKey::DevSyncPickerHint), popX + POP_W / 2, popY + POP_H - 24, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    job.requestCancel();
    job.join();
    for (const auto& p : nativeTmps) std::remove(p.c_str());
    markDirty();
    return result;
}

// Chooser server mDNS (prima config / pair): come pickRemoteSyncGame ma su
// stringhe. Ritorna l'indice o -1 (annulla). Dimensioni contenute per R36S.
int UI::pickSyncHub(const std::vector<MdnsOhnxResult>& hubs) {
    if (!renderer_ || hubs.empty()) return -1;
    markDirty();
    int sel = 0;
    int result = -2;
#ifdef OH_LINUX
    const int POP_W = 560, POP_H = 340, ROW_H = 32;
#else
    const int POP_W = 640, POP_H = 420, ROW_H = 44;
#endif
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    uint32_t lastStickMs = 0;
    while (result == -2) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = -1;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
                    sel = (sel - 1 + (int)hubs.size()) % (int)hubs.size();
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                    sel = (sel + 1) % (int)hubs.size();
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B)
                    result = sel;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A)
                    result = -1;
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    uint32_t now = SDL_GetTicks();
                    if (now - lastStickMs > 180) {
                        if (event.caxis.value < -12000) {
                            sel = (sel - 1 + (int)hubs.size()) % (int)hubs.size();
                            lastStickMs = now;
                        } else if (event.caxis.value > 12000) {
                            sel = (sel + 1) % (int)hubs.size();
                            lastStickMs = now;
                        }
                    }
                }
            }
        }
        dimScreen();
        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
        drawTextCentered(i18n::get(StrKey::FirstCfgChoose), popX + POP_W / 2, popY + 18, T().text, fontLarge_);
        const int listY = popY + 60;
        int vis = std::min<int>((int)hubs.size(), 5);
        for (int i = 0; i < vis; i++) {
            int idx = i;
            if ((int)hubs.size() > 5) {
                int start = std::clamp(sel - 2, 0, (int)hubs.size() - 5);
                idx = start + i;
                if (idx >= (int)hubs.size()) break;
            }
            int rowY = listY + i * ROW_H;
            if (idx == sel) {
                drawRoundRect(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().menuHighlight);
                drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().cursor, 2);
            }
            drawText(hubs[(size_t)idx].instance, popX + 28, rowY + 10, T().text, font_);
        }
        drawHintLineCentered(i18n::get(StrKey::FirstCfgHint), popX + POP_W / 2, popY + POP_H - 24, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    markDirty();
    return result;
}

// Chooser generico su stringhe (stesso aspetto di pickSyncHub). Ritorna
// l'indice scelto o -1 (annulla).
int UI::pickFromList(const std::string& title, const std::vector<std::string>& items) {
    if (!renderer_ || items.empty()) return -1;
    markDirty();
    int sel = 0;
    int result = -2;
#ifdef OH_LINUX
    const int POP_W = 560, POP_H = 340, ROW_H = 32;
#else
    const int POP_W = 640, POP_H = 420, ROW_H = 44;
#endif
    const int n = (int)items.size();
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    uint32_t lastStickMs = 0;
    while (result == -2) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = -1;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
                    sel = (sel - 1 + n) % n;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                    sel = (sel + 1) % n;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B)
                    result = sel;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A)
                    result = -1;
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    uint32_t now = SDL_GetTicks();
                    if (now - lastStickMs > 180) {
                        if (event.caxis.value < -12000) {
                            sel = (sel - 1 + n) % n;
                            lastStickMs = now;
                        } else if (event.caxis.value > 12000) {
                            sel = (sel + 1) % n;
                            lastStickMs = now;
                        }
                    }
                }
            }
        }
        dimScreen();
        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
        drawTextCentered(title, popX + POP_W / 2, popY + 18, T().text, fontLarge_);
        const int listY = popY + 60;
        int vis = std::min<int>(n, 5);
        for (int i = 0; i < vis; i++) {
            int idx = i;
            if (n > 5) idx = std::clamp(sel - 2, 0, n - 5) + i;
            int rowY = listY + i * ROW_H;
            if (idx == sel) {
                drawRoundRect(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().menuHighlight);
                drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().cursor, 2);
            }
            drawText(items[(size_t)idx], popX + 28, rowY + 10, T().text, font_);
        }
        drawHintLineCentered(i18n::get(StrKey::FirstCfgHint), popX + POP_W / 2, popY + POP_H - 24, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    markDirty();
    return result;
}

// Tastiera a schermo per R36S/ZyperOS (nessuna swkbd). Griglia 10x4:
// A-Z, 0-9 e tre tasti (Aa, <-, OK). D-pad = muove,
// B (conferma) = digita, A = annulla, Start = OK.
std::string UI::promptTextPad(const std::string& title, const std::string& initial, int maxLen,
                              bool full, bool mask) {
    if (!renderer_) return std::string();
    markDirty();
    std::string text;
    for (unsigned char ch : initial)
        if ((full ? (ch >= 32 && ch < 127) : (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.')) && (int)text.size() < maxLen) text.push_back((char)ch);
    // QWERTY: cifre + "<-" (cancella) in alto, lettere, OK dopo la L,
    // Aa (maiuscole/minuscole) prima della Z, "-", "_" e "." dopo la M.
    // Pagina lettere (profilo: solo questa; "full" aggiunge #+ per i simboli).
    std::vector<std::vector<std::string>> rowsAlpha = {
        {"1","2","3","4","5","6","7","8","9","0","<-"},
        {"Q","W","E","R","T","Y","U","I","O","P"},
        {"A","S","D","F","G","H","J","K","L","OK"},
        {"Aa","Z","X","C","V","B","N","M","-","_","."},
    };
    if (full) rowsAlpha[3].push_back("#+");
    const std::vector<std::vector<std::string>> rowsSym = {
        {"!","@","#","$","%","^","&","*","(",")","<-"},
        {"~","`","+","=","/","\\","|","?",":",";"},
        {"'","\"","{","}","[","]","<",">",",","OK"},
        {"ABC","-","_",".","@","(",")","!","?","#+"},
    };
    bool symPage = false;
    auto cur = [&]() -> const std::vector<std::vector<std::string>>& { return symPage ? rowsSym : rowsAlpha; };
    const int ROWS = 4;
    const int COLS = 12;
    int cx = 0, cy = 0;
    bool lower = false;
    int result = -2; // 1 conferma, -1 annulla
    const int POP_W = 560, POP_H = 380;
    const int CW = 44, CH = 44;
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    uint32_t lastStickMs = 0;
    auto move = [&](int dx, int dy) {
        cy = (cy + dy + ROWS) % ROWS;
        int n = (int)cur()[(size_t)cy].size();
        if (cx >= n) cx = n - 1;
        if (dx) cx = (cx + dx + n) % n;
        markDirty();
    };
    auto press = [&]() {
        const std::string k = cur()[(size_t)cy][(size_t)cx];
        if (k == "Aa") lower = !lower;
        else if (k == "#+" || k == "ABC") { symPage = !symPage; cx = 0; cy = 3; }
        else if (k == "<-") { if (!text.empty()) text.pop_back(); }
        else if (k == "OK") { if (!text.empty()) result = 1; }
        else if ((int)text.size() < maxLen) {
            char c = k[0];
            if (std::isalpha((unsigned char)c) && lower) c = (char)std::tolower((unsigned char)c);
            text.push_back(c);
        }
        markDirty();
    };
    while (result == -2) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = -1;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                switch (event.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:    move(0, -1); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  move(0, 1); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  move(-1, 0); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: move(1, 0); break;
                    case SDL_CONTROLLER_BUTTON_B:          press(); break;      // conferma
                    case SDL_CONTROLLER_BUTTON_A:          result = -1; break;  // annulla
                    case SDL_CONTROLLER_BUTTON_START:      if (!text.empty()) result = 1; break;
                    default: break;
                }
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                uint32_t now = SDL_GetTicks();
                if (now - lastStickMs > 180) {
                    if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                        if (event.caxis.value < -12000) { move(0, -1); lastStickMs = now; }
                        else if (event.caxis.value > 12000) { move(0, 1); lastStickMs = now; }
                    } else if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) {
                        if (event.caxis.value < -12000) { move(-1, 0); lastStickMs = now; }
                        else if (event.caxis.value > 12000) { move(1, 0); lastStickMs = now; }
                    }
                }
            }
        }
        dimScreen();
        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
        drawTextCentered(title, popX + POP_W / 2, popY + 16, T().text, fontLarge_);
        // Testo digitato con cursore.
        std::string shown = (mask ? std::string(text.size(), '*') : text) + (((SDL_GetTicks() / 500) % 2) ? "_" : " ");
        drawRoundRect(popX + 30, popY + 56, POP_W - 60, 40, 8, T().menuHighlight);
        drawTextCentered(shown, popX + POP_W / 2, popY + 66, T().text, font_);
        const int gx = popX + (POP_W - COLS * CW) / 2;
        const int gy = popY + 116;
        for (int r = 0; r < ROWS; r++) {
            for (int c = 0; c < (int)cur()[(size_t)r].size(); c++) {
                std::string k = cur()[(size_t)r][(size_t)c];
                if (lower && k.size() == 1 && std::isalpha((unsigned char)k[0]))
                    k[0] = (char)std::tolower((unsigned char)k[0]);
                int x = gx + c * CW, y = gy + r * CH;
                bool sel = (r == cy && c == cx);
                drawRoundRect(x + 2, y + 2, CW - 4, CH - 4, 6, sel ? T().menuHighlight : T().panelBg);
                drawRoundRectOutline(x + 2, y + 2, CW - 4, CH - 4, 6, sel ? T().cursor : T().textDim, sel ? 2 : 1);
                drawTextCentered(k, x + CW / 2, y + 12, sel ? T().text : T().textDim, font_);
            }
        }
        drawHintLineCentered(i18n::get(StrKey::ProfilePadHint), popX + POP_W / 2, popY + POP_H - 24, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    markDirty();
    return result == 1 ? text : std::string();
}

// Profilo giocatore: un solo nome per il dispositivo, chiesto la prima volta
// che serve il sync (solo R36S/ZyperOS; su Switch si imposta dalla riga
// Profilo). Switch: tastiera di sistema. R36S: tastiera a schermo (D-pad).
bool UI::editProfile() {
    std::string cur = Settings::profileName();
    std::string name;
#ifdef OH_LINUX
    // R36S/ZyperOS: tastiera a schermo col D-pad.
    name = promptTextPad(i18n::get(StrKey::ProfileKbHeader), cur, 10);
    if (name.empty()) return false;
#else
    name = promptTextBlocking(i18n::get(StrKey::ProfileKbHeader), cur, 10);
    // Solo lettere/numeri: finisce nel nome file sull'hub.
    std::string clean;
    for (unsigned char ch : name)
        if (std::isalnum(ch) && clean.size() < 10) clean.push_back((char)ch);
    name = clean;
    if (name.empty()) return false;
#endif
    Settings::setProfileName(name);
    DebugLog::line("profilo: impostato '%s' (era '%s')", name.c_str(), cur.c_str());
    markDirty();
    return true;
}

bool UI::ensureProfile() {
    if (!Settings::profileName().empty()) return true;
#ifndef OH_LINUX
    return true; // Switch: nessuna richiesta automatica (resta OT/TID)
#else
    return editProfile();
#endif
}

// Overlay con 3 grossi bottoni arrotondati (stesso stile Trade/Bank).
// Ritorna 0=Invia, 1=Ricevi, 2=Sincronizza, -1=annulla. Blocca con loop eventi.
int UI::pickRemoteSyncAction(const SyncCandidate& c) {
    if (!renderer_) return -1;
    markDirty();
    const GameInfo& gi = gameInfo(c.type);
    int sel = 0;
    // Determina quali azioni sono sensate (per disabilitare visivamente)
    bool canSend = c.hasLocal;
    bool canReceive = c.hasRemoteSave;
    // Sincronizza ha senso solo se entrambi presenti (check identità fatto dopo)
    bool canSync = c.hasLocal && c.hasRemoteSave;
    if (!c.playerIsLocal) {
        // Variante di UN ALTRO giocatore (stesso gioco, OT/TID diverso).
        // Mai inviare/sincronizzare sopra la sua partita: resta possibile
        // solo riceverla (adozione esplicita, con conferma).
        canSend = false;
        canSync = false;
        canReceive = c.hasRemoteSave;
        if (c.playerCollidesWithLocal) {
            // Il save locale di questo gioco esiste ed e' del giocatore
            // attuale: ricevere qui significherebbe sovrascriverlo.
            canReceive = false;
        }
        DebugLog::line("remote sync: variante di '%s', invio/sync negati (ricevi=%d)",
                       c.playerLabel.c_str(), int(canReceive));
    }
    int result = -2;
    const int POP_W = 520, POP_H = 360;
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    const int BTN_W = 340, BTN_H = 56, BTN_R = 12;
    const int BTN_X = popX + (POP_W - BTN_W) / 2;
    // Label brevi (senza {0}) per i bottoni
    const char* labels[3] = { StrKey::DevSyncActionSend, StrKey::DevSyncActionReceive, StrKey::DevSyncActionSync };
    bool enabled[3] = { canSend, canReceive, canSync };
    // Parti dal primo abilitato (se "Invia" è disabilitato vai su "Ricevi")
    for (int k = 0; k < 3; k++) if (enabled[k]) { sel = k; break; }
    auto nextSel = [&](int dir) {
        for (int step = 1; step <= 3; step++) {
            int cand = (sel + dir * step + 3) % 3;
            if (enabled[cand]) { sel = cand; break; }
        }
    };
    uint32_t lastStickMs = 0;
    while (result == -2) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = -1;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
                    nextSel(-1);
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                    nextSel(1);
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B) { // Switch A
                    if (enabled[sel]) result = sel;
                } else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) // Switch B
                    result = -1;
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    uint32_t now = SDL_GetTicks();
                    if (now - lastStickMs > 180) {
                        if (event.caxis.value < -12000) { nextSel(-1); lastStickMs = now; }
                        else if (event.caxis.value > 12000) { nextSel(1); lastStickMs = now; }
                    }
                }
            }
        }
        dimScreen();
        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
        drawTextCentered(i18n::fmt(StrKey::DevSyncActionTitle,
                                   c.playerLabel.empty() ? gi.displayName
                                                         : std::string(gi.displayName) + " · " + c.playerLabel),
                         popX + POP_W / 2, popY + 18, T().text, font_);
        for (int i = 0; i < 3; i++) {
            int y = popY + 70 + i * (BTN_H + 18);
            bool focused = (i == sel);
            SDL_Color bg = focused ? T().menuHighlight : T().bg;
            SDL_Color fg = enabled[i] ? T().text : T().textDim;
            if (!enabled[i] && focused) bg = T().panelBg;
            drawRoundRect(BTN_X, y, BTN_W, BTN_H, BTN_R, bg);
            drawRoundRectOutline(BTN_X, y, BTN_W, BTN_H, BTN_R, focused ? T().cursor : T().textDim, focused ? 2 : 1);
            std::string txt = i18n::get(labels[i]);
            if (!enabled[i]) txt += " (--)";
            // Centra testo nel bottone
            auto e = getTextEntry(txt, font_, fg);
            drawText(txt, BTN_X + (BTN_W - e.w) / 2, y + (BTN_H - e.h) / 2, fg, font_);
        }
        // Variante di un altro giocatore (o nome identico al save locale):
        // spiega perche' i bottoni sono spenti, altrimenti il popup sembra
        // rotto ("A non fa niente").
        if (!c.playerIsLocal) {
            std::string msg = i18n::fmt(StrKey::DevSyncOtherPlayer,
                                        c.playerLabel.empty() ? std::string("?") : c.playerLabel);
            int y = popY + 288;
            for (auto& ln : wrapText(msg, fontSmall_, POP_W - 44)) {
                drawTextCentered(ln, popX + POP_W / 2, y, T().textDim, fontSmall_);
                y += 18;
                if (y > popY + POP_H - 46) break;
            }
        }
        drawHintLineCentered("A: scegli  B: annulla", popX + POP_W / 2, popY + POP_H - 22, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    markDirty();
    return result;
}

// ---- Bulk F3: piano automatico + conflitti bloccanti ----
// (BulkItem definito in ui.h, riusato da dichiarazione e implementazione.)

// Sondaggio B (Switch B = BUTTON_A) con drenaggio coda: per i loop rete
// modali senza popup (fingerprint debug, piano bulk). Ritorna true se
// annullare: su WiFi instabile ogni download puo' prendere 8s di timeout
// e senza via d'uscita la UI sembra piantata (visto su R36S). Gli altri
// eventi si scartano: qui conta solo B.
static bool bulkCancelPressed() {
    SDL_Event ev;
    bool cancel = false;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) cancel = true;
        if (ev.type == SDL_CONTROLLERBUTTONDOWN &&
            ev.cbutton.button == SDL_CONTROLLER_BUTTON_A) cancel = true;
    }
    return cancel;
}

// Schermata conflitti bloccanti: righe rosse finche' non decise. A sulla
// riga = scegli direzione (modale a 2 voci), B = annulla tutto. Ritorna
// true solo se OGNI conflitto ha una direzione (esecuzione sbloccata).
bool UI::runBulkConflictScreen(std::vector<BulkItem>& items) {
    if (!renderer_) return false;
    markDirty();
    auto decided = [&]() {
        for (auto& it : items) if (it.conflict && it.conflictDir == 0) return false;
        return true;
    };
    // Indici dei soli conflitti per la nav.
    std::vector<size_t> rows;
    for (size_t i = 0; i < items.size(); i++)
        if (items[i].conflict) rows.push_back(i);
    if (rows.empty()) return true;
    size_t sel = 0;
    int result = -2;
#ifdef OH_LINUX
    const int POP_W = 560, POP_H = 380, ROW_H = 32;
#else
    const int POP_W = 640, POP_H = 420, ROW_H = 44;
#endif
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    uint32_t lastStickMs = 0;
    while (result == -2) {
        if (decided()) { result = 1; break; }
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = 0;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
                    sel = (sel + rows.size() - 1) % rows.size();
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                    sel = (sel + 1) % rows.size();
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B) {
                    // Compare diretto: entrambi i save affiancati con freccia
                    // sul suggerito (fp-newer, o mtime se ignoto). A conferma
                    // il verso, X lo inverte (poi A), B torna qui indeciso.
                    BulkItem& b = items[rows[sel]];
                    const std::string& disp = gameInfo(b.c.type).displayName;
                    SyncSideInfo li, ri;
                    li.trainer = b.fpLocal.ot;
                    li.playTimeSeconds = b.fpLocal.playSeconds;
                    li.dexCaught = b.fpLocal.dexCaught;
                    li.dexTotal = b.fpLocal.dexTotal;
                    li.dexSupported = b.fpLocal.dexCaught >= 0;
                    li.modifiedUnix = b.localMtime;
                    ri.trainer = b.fpRemote.ot;
                    ri.playTimeSeconds = b.fpRemote.playSeconds;
                    ri.dexCaught = b.fpRemote.dexCaught;
                    ri.dexTotal = b.fpRemote.dexTotal;
                    ri.dexSupported = b.fpRemote.dexCaught >= 0;
                    ri.modifiedUnix = b.c.remoteSaveModifiedUnix;
                    bool suggestedNewer;
                    const char* crit;
                    if (b.verdict == FpVerdict::DifferentPlayer) {
                        suggestedNewer = false; // nessun segnale: tieni il tuo
                        crit = StrKey::SyncCriterionPlayer;
                    } else {
                        suggestedNewer = b.c.remoteSaveModifiedUnix > b.localMtime;
                        crit = StrKey::DevSyncCriterionMtime;
                    }
                    bool finalNewer = suggestedNewer;
                    if (showSyncCompareDialog(disp, li, ri, suggestedNewer, crit,
                                              false, &finalNewer))
                        b.conflictDir = finalNewer ? 2 : 1;
                } else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A)
                    result = 0; // B = annulla tutto
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    uint32_t now = SDL_GetTicks();
                    if (now - lastStickMs > 180) {
                        if (event.caxis.value < -12000) {
                            sel = (sel + rows.size() - 1) % rows.size();
                            lastStickMs = now;
                        } else if (event.caxis.value > 12000) {
                            sel = (sel + 1) % rows.size();
                            lastStickMs = now;
                        }
                    }
                }
            }
        }
        dimScreen();
        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
        drawTextCentered(i18n::get(StrKey::BulkConflictTitle), popX + POP_W / 2, popY + 18, T().text, fontLarge_);
        const int listY = popY + 60;
        int vis = std::min<int>((int)rows.size(), 5);
        for (int i = 0; i < vis; i++) {
            size_t ridx = i;
            if ((int)rows.size() > 5) {
                int start = std::clamp((int)sel - 2, 0, (int)rows.size() - 5);
                ridx = (size_t)(start + i);
                if (ridx >= rows.size()) break;
            }
            BulkItem& it = items[rows[ridx]];
            int rowY = listY + i * ROW_H;
            bool cur = (ridx == sel);
            SDL_Color hl = it.conflictDir == 0 ? T().red : T().menuHighlight;
            if (cur) {
                drawRoundRect(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, hl);
                drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().cursor, 2);
            } else if (it.conflictDir == 0) {
                drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().red, 2);
            }
            std::string label = gameInfo(it.c.type).displayName + it.origin;
            label += (it.conflictDir == 1) ? " [>>]" : (it.conflictDir == 2) ? " [<<]" : " [?]";
            drawText(label, popX + 28, rowY + 10, cur ? T().text : T().textDim, font_);
        }
        drawHintLineCentered(i18n::get(StrKey::BulkHint), popX + POP_W / 2, popY + POP_H - 24, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    markDirty();
    return result == 1;
}

// Scelta globale sui conflitti: invia tutto / ricevi tutto / uno a uno /
// annulla. Ritorna 1/2/3/0.
int UI::pickBulkGlobal(int nConf) {
    if (!renderer_) return 0;
    markDirty();
    int sel = 0;
    int result = -2;
    const char* labels[4] = {StrKey::BulkSendAll, StrKey::BulkReceiveAll,
                             StrKey::BulkOneByOne, StrKey::BulkCancelRow};
#ifdef OH_LINUX
    const int POP_W = 560, POP_H = 380, ROW_H = 32;
#else
    const int POP_W = 640, POP_H = 420, ROW_H = 44;
#endif
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    char body[160];
    std::snprintf(body, sizeof(body), i18n::get(StrKey::BulkGlobalBody).c_str(), nConf);
    std::string bodyStr = body;
    uint32_t lastStickMs = 0;
    while (result == -2) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = 0;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
                    sel = (sel + 3) % 4;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                    sel = (sel + 1) % 4;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B)
                    result = sel + 1;
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A)
                    result = 0;
            } else if (event.type == SDL_CONTROLLERAXISMOTION) {
                if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    uint32_t now = SDL_GetTicks();
                    if (now - lastStickMs > 180) {
                        if (event.caxis.value < -12000) { sel = (sel + 3) % 4; lastStickMs = now; }
                        else if (event.caxis.value > 12000) { sel = (sel + 1) % 4; lastStickMs = now; }
                    }
                }
            }
        }
        dimScreen();
        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);
        drawTextCentered(i18n::get(StrKey::BulkGlobalTitle), popX + POP_W / 2, popY + 18, T().text, fontLarge_);
        drawTextCentered(bodyStr, popX + POP_W / 2, popY + 52, T().textDim, fontSmall_);
        const int listY = popY + 90;
        for (int i = 0; i < 4; i++) {
            int rowY = listY + i * ROW_H;
            if (i == sel) {
                drawRoundRect(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().menuHighlight);
                drawRoundRectOutline(popX + 12, rowY, POP_W - 24, ROW_H - 6, 8, T().cursor, 2);
            }
            drawText(i18n::get(labels[i]), popX + 28, rowY + 10, T().text, font_);
        }
        drawHintLineCentered(i18n::get(StrKey::BulkHint), popX + POP_W / 2, popY + POP_H - 24, T().textDim);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    markDirty();
    return result;
}

// Bulk F3: piano su tutti i candidati (auto dove deciso, conflitti dove
// no), scelta globale, schermata rossa bloccante, esecuzione, riepilogo.
// Ritorna true se ha trasferito qualcosa.
bool UI::remoteSyncBulk(const std::string& host, const std::string& token,
                        const std::vector<SyncCandidate>& candidates,
                        const std::vector<ImportedGame>& localGames,
                        const std::string& tmpDir, const std::string& title) {
    auto baseOf = [](const std::string& p) -> std::string {
        size_t slash = p.find_last_of('/');
        std::string f = (slash == std::string::npos) ? p : p.substr(slash + 1);
        size_t dot = f.find_last_of('.');
        return (dot == std::string::npos) ? f : f.substr(0, dot);
    };
    auto remoteExtFor = [&](GameType t) -> std::string {
        if (remoteIsServer_) return ".sav"; // hub: tiene l'estensione locale
        if (isGen4File(t) || isGen5File(t)) return ".dsv";
        return ".srm";
    };
    // Risolve un marker save:/ in tmp reale (copia del blocco in testRow).
    // Suffix per tmp unici (primario + ombre dello stesso gioco). Delega a
    // resolveNativeSaveTmp (stessa sequenza mount->copia->unmount), qui solo
    // path bulk + log dedicato.
    auto resolveSwitch = [&](GameType gtype, const std::string& tag, const std::string& suffix) -> std::string {
        std::string dst = resolveNativeSaveTmp(gtype, tmpDir + tag + "_bulk_switch" + suffix + ".tmp");
        if (!dst.empty())
            DebugLog::line("remote sync: bulk, save Switch %s in tmp", tag.c_str());
        return dst;
    };

    // Progresso a schermo: le chiamate di rete girano su un worker mentre il
    // main ridisegna l'overlay (frecce che ruotano), cosi' si vede sempre che
    // sta lavorando. In fase piano A/B annulla; in esecuzione no (mezzo giro
    // di invii sarebbe peggio).
    std::vector<std::string> pLabels;
    std::vector<int> pStates;
    std::string pHead;
    int pMode = 0, pFocus = 0;
    auto drawProg = [&]() { drawBulkProgress(pHead, pMode, pLabels, pStates, pFocus); };
    // Esecuzione NON cancellabile a meta' per scelta (un mezzo giro di invii
    // sarebbe peggio di un giro completo): niente ascolto B qui dentro, il
    // piano sopra si interrompe col suo sondaggio dedicato.
    auto netCall = [&](const std::function<bool()>& fn) -> bool {
        bool ok = false;
        BackgroundJob nj;
        if (!nj.start([&](BackgroundJob&) { ok = fn(); })) return fn();
        while (!nj.done()) {
            drawProg();
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) SDL_PushEvent(&ev); // non mangiarla
            }
            SDL_Delay(16);
        }
        nj.join();
        return ok;
    };
    for (const auto& c : candidates) {
        std::string lbl = gameInfo(c.type).displayName;
        pLabels.push_back(lbl);
        pStates.push_back(RS_SKIP);
    }

    // Fase 1: piano (nessun trasferimento ancora). Cancellabile con B
    // a ogni candidato: i download di controllo su WiFi instabile possono
    // prendere 8s l'uno (visto su R36S, sembrava un freeze).
    //
    // CHI HA I PROGRESSI PIU' AVANTI (2026-12-12) -- ogni copia dello stesso
    // save conta: la primaria e le ombre in altre cartelle (es. /roms/<sys> e
    // la cartella save dell'emulatore). Il criterio e' SOLO il contenuto:
    // tempo di gioco e poi Pokedex (syncFingerprint). La data del file non si
    // guarda mai: un save ricopiato (USB, backup, emulatore che riscrive) ha
    // mtime nuovo e contenuto vecchio. Vince la copia piu' avanti e TUTTE le
    // altre -- remota compresa -- ricevono quel contenuto: le copie locali
    // convergono sempre e non capita piu' "niente da sincronizzare" con una
    // copia diversa rimasta in giro.
    std::vector<BulkItem> plan;
    // Ogni tmp creato qui (save nativo risolto, remoto scaricato) va tolto
    // alla fine anche se nessun item del piano lo referenzia: prima bastava
    // un'ombra "pari" o un remoto identico per lasciare file orfani in
    // remote_sync_tmp/.
    std::vector<std::string> bulkTmps;
    int skipped = 0;
    bool planAborted = false;
    int ci = -1;
    for (const auto& c : candidates) {
        ci++;
        if (ci > 0) pStates[(size_t)ci - 1] = RS_SKIP;
        pStates[(size_t)ci] = RS_PENDING;
        pFocus = ci;
        {
            char hb[96];
            std::snprintf(hb, sizeof(hb), i18n::get(StrKey::SyncStateChecking).c_str(), ci + 1, (int)candidates.size());
            pHead = hb;
        }
        drawProg();
        if (bulkCancelPressed()) {
            DebugLog::line("remote sync: bulk, piano interrotto (B)");
            planAborted = true;
            break;
        }
        const char* tag = gameInfo(c.type).gameTag;
        // Chiave unica per i tmp di QUESTO candidato: il gameTag da solo
        // collide (FR e LG sono entrambi "FRLG") e il piano viene eseguito
        // dopo averlo costruito tutto, quindi due candidati si
        // sovrascriverebbero il file temporaneo -- con il rischio di
        // copiare il contenuto di un gioco dentro il save dell'altro.
        const std::string candKey = std::to_string(ci) + "_" + tag;
        if (!c.playerIsLocal) {
            DebugLog::line("remote sync: bulk, %s di '%s' non e' di questo giocatore, salto",
                           tag, c.playerLabel.c_str());
            skipped++;
            pStates[(size_t)ci] = RS_SKIP;
            continue;
        }
        if (!c.hasLocal && !c.hasRemoteSave) { skipped++; continue; }

        BulkItem it;
        it.c = c;
        const bool primaryNative = c.hasLocal && c.localPath.rfind("save:/", 0) == 0;
        if (c.hasLocal) {
            if (primaryNative) {
                it.localResolved = resolveSwitch(c.type, candKey, "");
                if (it.localResolved.empty()) {
                    DebugLog::line("remote sync: bulk, %s locale non leggibile, salto", tag);
                    skipped++;
                    pStates[(size_t)ci] = RS_SKIP;
                    continue;
                }
                it.nativeWrite = true;
                bulkTmps.push_back(it.localResolved);
            } else {
                it.localResolved = c.localPath;
            }
        }
        const std::string primaryPath = it.localResolved;

        // Copie locali dello stesso save (ombre: stesso gruppo, altro path).
        // Raccolte una volta e usate in entrambi i casi (solo locale e
        // entrambi i lati): servono anche per allineare le cartelle tra loro.
        struct ShadowCopy {
            std::string path;
            GameType type;
            bool nativeWrite = false;
            SaveFingerprint fp;
            bool fpRead = false;
        };
        std::vector<ShadowCopy> shadows;
        {
            int shadowIdx = 0;
            for (const auto& lg : localGames) {
                if (lg.filePath == c.localPath) continue;
                if (!sameSaveGroup(lg.type, c.type)) continue;
                ShadowCopy sc;
                sc.path = lg.filePath;
                sc.type = lg.type;
                sc.nativeWrite = lg.filePath.rfind("save:/", 0) == 0 || lg.sourceTag == "Switch";
                if (sc.path.rfind("save:/", 0) == 0) {
                    sc.path = resolveSwitch(sc.type, candKey, "_s" + std::to_string(shadowIdx++));
                    if (sc.path.empty()) {
                        DebugLog::line("remote sync: bulk, %s (copia) non leggibile, salto", tag);
                        continue;
                    }
                    bulkTmps.push_back(sc.path);
                } else {
                    FILE* f = std::fopen(sc.path.c_str(), "rb");
                    if (!f) continue;
                    std::fclose(f);
                }
                shadows.push_back(sc);
            }
        }
        auto fpOf = [](ShadowCopy& sc) -> const SaveFingerprint& {
            if (!sc.fpRead) {
                sc.fp = syncFingerprintFile(sc.path, sc.type);
                sc.fpRead = true;
            }
            return sc.fp;
        };
        // Allinea una copia locale al contenuto vincente: autoDir 3 = copia
        // di file (nessuna rete); save nativo Switch = scrittura nel mount
        // (autoDir 2 + nativeWrite, mai un path "save:/..." diretto).
        auto addAlign = [&](const std::string& src, const std::string& dstPath,
                            GameType dstType, bool dstNative, bool mirror, const char* why) {
            if (src.empty()) return;
            if (!dstNative && (dstPath.empty() || dstPath == src)) return;
            BulkItem sh;
            sh.c = c;
            sh.c.type = dstType;
            sh.localResolved = dstNative ? c.localPath : dstPath;
            sh.copyFrom = src;
            sh.downDest = dstPath;
            sh.nativeWrite = dstNative;
            sh.mirror = mirror;
            sh.autoDir = dstNative ? 2 : 3;
            const bool primaryDst = dstNative ? (dstType == c.type) : (dstPath == primaryPath);
            sh.origin = primaryDst ? "" : " (copia)";
            sh.verdict = FpVerdict::RemoteNewer;
            plan.push_back(sh);
            DebugLog::line("remote sync: bulk, %s allineo %s -> %s (%s)", tag, src.c_str(),
                           dstNative ? "<save nativo>" : dstPath.c_str(), why);
        };

        if (c.hasLocal && !c.hasRemoteSave) {
            // Nessun remoto: la copia da inviare e' quella con piu'
            // progressi (contenuto, non data); le altre copie locali
            // vengono allineate a lei.
            std::string bestPath = primaryPath;
            SaveFingerprint bestFp = syncFingerprintFile(bestPath, c.type);
            bool bestValid = bestFp.valid;
            for (auto& sc : shadows) {
                const SaveFingerprint& sf = fpOf(sc);
                if (!sf.valid) {
                    DebugLog::line("remote sync: bulk, %s (copia) progressi non leggibili, non tocco", tag);
                    continue;
                }
                if (!bestValid) {
                    bestPath = sc.path;
                    bestFp = sf;
                    bestValid = true;
                    continue;
                }
                FpVerdict v = syncCompareFp(sf, bestFp);
                if (v == FpVerdict::DifferentPlayer) {
                    DebugLog::line("remote sync: bulk, %s (copia) di un altro giocatore, non tocco", tag);
                    continue;
                }
                if (v == FpVerdict::LocalNewer) {
                    bestPath = sc.path;
                    bestFp = sf;
                }
            }
            it.autoDir = 1;
            it.localResolved = bestPath;
            // Nome sull'hub: dal path VERO della copia; se la copia scelta e'
            // un save nativo Switch il path e' solo un tmp di lavoro
            // ("<n>_<tag>_bulk_switch.tmp"), quindi il nome viene dal gioco --
            // altrimenti sull'hub finiva un file chiamato col nome del tmp.
            std::string upBase = baseOf(bestPath);
            if (bestPath.rfind(tmpDir, 0) == 0 || bestPath == c.localPath) {
                upBase = c.remoteRomBaseName.empty() ? std::string(gameInfo(c.type).displayName)
                                                     : c.remoteRomBaseName;
            }
            for (char& ch : upBase)
                if (ch == '/' || ch == '\\' || ch == ':') ch = '_';
            it.upDest = c.remoteDir +
                        playerKeyedSaveName(upBase, remoteExtFor(c.type), c.playerKey);
            plan.push_back(it);
            DebugLog::line("remote sync: bulk, %s solo locale -> invio la copia piu' avanti "
                           "(PT=%ld dex=%d, %s)", tag, bestFp.playSeconds, bestFp.dexCaught,
                           bestValid ? (bestPath == primaryPath ? "primaria" : "copia")
                                     : "progressi non leggibili");
            if (bestValid) {
                if (primaryNative) {
                    if (c.localPath != bestPath)
                        addAlign(bestPath, c.localPath, c.type, true, false, "solo locale");
                } else if (primaryPath != bestPath) {
                    addAlign(bestPath, primaryPath, c.type, false, true, "solo locale");
                }
                for (auto& sc : shadows) {
                    if (sc.path == bestPath) continue;
                    if (syncCompareFp(fpOf(sc), bestFp) != FpVerdict::RemoteNewer) continue;
                    addAlign(bestPath, sc.path, sc.type, sc.nativeWrite, false, "solo locale");
                }
            }
        } else if (!c.hasLocal && c.hasRemoteSave) {
            // Solo remoto: ricevo nella prima destinazione abilitata e (nel
            // ramo dir==2) specchio nelle altre. Base del nome: dal VERO nome
            // remoto -- il gameTag collide tra FR e LG -- senza la coda
            // @OT-TID, perche' sul dispositivo il save deve avere il nome
            // della ROM (l'identita' sta nel file, non nel nome).
            bool fileBacked = isFRLG(c.type) || isImportedFile(c.type) || isGen1File(c.type) ||
                              isGen2File(c.type) || isGen4File(c.type) || isGen5File(c.type);
            std::string destDir;
            if (fileBacked) {
                std::vector<std::string> dests = receiveDestDirs(c.type, importPaths_);
                if (!dests.empty()) {
                    destDir = dests.front();
                } else {
                    destDir = importPaths_.empty() ? (basePath_ + "import/")
                                                   : importPaths_.front().path;
                }
            } else {
                destDir = importPaths_.empty() ? (basePath_ + "import/") : importPaths_.front().path;
            }
            if (!destDir.empty() && destDir.back() != '/') destDir += "/";
            std::string base = playerSaveBaseName(baseOf(c.remoteSavePath));
            if (base.empty())
                base = c.remoteRomBaseName.empty() ? std::string(gameInfo(c.type).gameTag)
                                                   : c.remoteRomBaseName;
            for (char& ch : base) if (ch == '/' || ch == '\\') ch = '_';
            it.autoDir = 2;
            it.mirror = true;
            it.downDest = destDir + base + localSaveExt(c.type);
            DebugLog::line("remote sync: bulk, %s solo remoto -> ricevo %s", tag,
                           it.downDest.c_str());
            plan.push_back(it);
        } else {
            // Entrambi i lati. Contenuto del remoto: scaricato una volta
            // sola, a meno che una copia locale abbia gia' lo stesso sha
            // (stesso contenuto, zero rete).
            SaveFingerprint curRemote;
            std::string curRemoteFile; // file locale col contenuto del remoto
            const bool primarySame = syncSameSha(it.localResolved, c.remoteSaveSha);
            if (primarySame) {
                curRemote = syncFingerprintFile(it.localResolved, c.type);
                curRemoteFile = it.localResolved;
                DebugLog::line("remote sync: bulk, %s primaria sha identico al remoto, niente download", tag);
            } else {
                it.remoteTmp = tmpDir + candKey + "_bulk_check.tmp";
                bulkTmps.push_back(it.remoteTmp);
                std::string derr;
                if (!netCall([&]() { return remoteSyncDownload(host, token, c.remoteSavePath, it.remoteTmp, derr); })) {
                    DebugLog::line("remote sync: bulk, %s download controllo fallito: %s", tag, derr.c_str());
                    skipped++;
                    continue;
                }
                curRemote = syncFingerprintFile(it.remoteTmp, c.type);
                curRemoteFile = it.remoteTmp;
            }
            it.fpRemote = curRemote;
            SaveFingerprint primaryFp =
                primarySame && curRemote.valid ? curRemote : syncFingerprintFile(it.localResolved, c.type);
            it.fpLocal = primaryFp;
            if (!primaryNative) {
                struct stat st;
                if (stat(it.localResolved.c_str(), &st) == 0)
                    it.localMtime = (long long)st.st_mtime;
            }

            // Pool: il contenuto del remoto (vincente di partenza, indice
            // -1 in "winner") + le copie locali dello stesso giocatore.
            // Progressi non leggibili o di un altro giocatore = fuori dal
            // pool, mai toccate.
            struct GroupCopy {
                std::string path;
                GameType type;
                SaveFingerprint fp;
                bool nativeWrite;
                bool isPrimary;
            };
            std::vector<GroupCopy> copies;
            copies.push_back({it.localResolved, c.type, primaryFp, it.nativeWrite, true});
            for (auto& sc : shadows) {
                if (syncSameSha(sc.path, c.remoteSaveSha)) {
                    DebugLog::line("remote sync: bulk, %s (copia) sha identico al remoto, skip", tag);
                    continue;
                }
                copies.push_back({sc.path, sc.type, fpOf(sc), sc.nativeWrite, false});
            }

            const bool orderable = curRemote.valid;
            int winner = -1;
            if (!orderable) {
                DebugLog::line("remote sync: bulk, %s progressi del remoto non leggibili: decide l'utente", tag);
            } else {
                for (size_t k = 0; k < copies.size(); k++) {
                    GroupCopy& g = copies[k];
                    if (!g.fp.valid) {
                        if (g.isPrimary)
                            DebugLog::line("remote sync: bulk, %s progressi locali non leggibili", tag);
                        continue;
                    }
                    const SaveFingerprint& ref = winner < 0 ? curRemote : copies[(size_t)winner].fp;
                    FpVerdict v = syncCompareFp(g.fp, ref);
                    if (v == FpVerdict::DifferentPlayer) {
                        DebugLog::line("remote sync: bulk, %s %s di un altro giocatore, non tocco", tag,
                                       g.isPrimary ? "primaria" : "(copia)");
                        g.fp.valid = false; // mai scrivere sopra un'altra partita
                        continue;
                    }
                    if (v == FpVerdict::LocalNewer) winner = (int)k;
                }
            }
            const bool primaryConflict =
                !orderable || !primaryFp.valid ||
                (curRemote.valid &&
                 syncCompareFp(primaryFp, curRemote) == FpVerdict::DifferentPlayer);
            if (primaryConflict) {
                // Nessun ordinamento sicuro: conflitto bloccante, decide
                // l'utente (come sempre). Le ombre non si toccano.
                it.conflict = true;
                it.verdict = (primaryFp.valid && curRemote.valid)
                                 ? syncCompareFp(primaryFp, curRemote)
                                 : FpVerdict::Unknown;
                DebugLog::line("remote sync: bulk, %s conflitto (%s)", tag,
                               syncFpVerdictName(it.verdict));
                plan.push_back(it);
                continue;
            }

            const SaveFingerprint& winFp = winner < 0 ? curRemote : copies[(size_t)winner].fp;
            const std::string winFile = winner < 0 ? curRemoteFile : copies[(size_t)winner].path;
            const char* winName = winner < 0
                                      ? "remoto"
                                      : (copies[(size_t)winner].isPrimary ? "primaria" : "copia locale");
            DebugLog::line("remote sync: bulk, %s contenuto piu' avanti: %s (PT=%ld dex=%d)",
                           tag, winName, winFp.playSeconds, winFp.dexCaught);
            // 1) Se il contenuto vincente e' locale, va inviato -- una volta
            //    sola, e solo se non e' gia' equivalente al remoto.
            if (winner >= 0 && syncCompareFp(winFp, curRemote) != FpVerdict::Equal) {
                if (copies[(size_t)winner].isPrimary) {
                    it.autoDir = 1;
                    it.upDest = c.remoteSavePath;
                    it.verdict = FpVerdict::LocalNewer;
                    plan.push_back(it);
                } else {
                    BulkItem up;
                    up.c = c;
                    up.c.type = copies[(size_t)winner].type;
                    up.localResolved = winFile;
                    up.autoDir = 1;
                    up.upDest = c.remoteSavePath;
                    up.verdict = FpVerdict::LocalNewer;
                    up.fpLocal = winFp;
                    up.fpRemote = curRemote;
                    up.origin = " (copia)";
                    plan.push_back(up);
                }
                DebugLog::line("remote sync: bulk, %s invio il contenuto piu' avanti (%s)", tag, winName);
            } else if (winner >= 0) {
                DebugLog::line("remote sync: bulk, %s contenuto uguale al remoto: niente invio", tag);
            }
            // 2) Ogni altra copia locale rimasta indietro riceve il contenuto
            //    vincente: dal remoto gia' scaricato o da una copia locale,
            //    quindi zero download in piu'.
            for (size_t k = 0; k < copies.size(); k++) {
                if ((int)k == winner) continue;
                GroupCopy& g = copies[k];
                if (!g.fp.valid) continue; // altro giocatore / illeggibile
                FpVerdict v = syncCompareFp(g.fp, winFp);
                if (v != FpVerdict::RemoteNewer) continue; // gia' allineata o non ordinabile
                if (g.nativeWrite)
                    addAlign(winFile, c.localPath, g.type, true, false, "contenuto piu' avanti");
                else
                    addAlign(winFile, g.path, g.type, false, g.isPrimary,
                             "contenuto piu' avanti");
            }
        }
    }

    // Pulizia tmp: remote condivisi + qualsiasi risolto sotto tmpDir
    // (marker primario e ombre). I file veri non stanno mai li' sotto.
    auto cleanTmps = [&]() {
        for (const auto& p : bulkTmps)
            if (!p.empty()) std::remove(p.c_str());
        for (auto& it : plan) {
            if (!it.remoteTmp.empty()) std::remove(it.remoteTmp.c_str());
            if (!it.localResolved.empty() && it.localResolved.rfind(tmpDir, 0) == 0)
                std::remove(it.localResolved.c_str());
        }
    };
    if (planAborted) {
        cleanTmps();
        DebugLog::line("remote sync: bulk annullato in fase piano");
        return false;
    }
    int nConf = 0, nAuto = 0;
    for (auto& it : plan) {
        if (it.conflict) nConf++;
        else if (it.autoDir) nAuto++;
    }
    if (nAuto == 0 && nConf == 0) {
        showMessageAndWait(title, i18n::get(StrKey::BulkNothing));
        DebugLog::line("remote sync: bulk, niente da fare");
        return false;
    }

    // Fase 2: conflitti (bloccanti: senza direzione non si esegue nulla).
    if (nConf > 0) {
        int g = pickBulkGlobal(nConf);
        if (g == 0) {
            DebugLog::line("remote sync: bulk, annullato su %d conflitti", nConf);
            cleanTmps();
            return false;
        } else if (g == 1 || g == 2) {
            for (auto& it : plan)
                if (it.conflict) it.conflictDir = g;
        } else {
            if (!runBulkConflictScreen(plan)) {
                DebugLog::line("remote sync: bulk, schermata conflitti annullata");
                cleanTmps();
                return false;
            }
        }
    }

    // Fase 3: esecuzione. Prima gli auto, poi i conflitti decisi
    // dall'utente: la scelta esplicita vince sempre (mai sovrascritta da
    // un auto di un'ombra valutata prima).
    int sent = 0, received = 0, failed = 0, aligned = 0;
    pLabels.clear();
    pStates.clear();
    for (int phase = 0; phase < 2; phase++)
        for (auto& it : plan) {
            if ((phase == 0) == it.conflict) continue;
            if ((it.conflict ? it.conflictDir : it.autoDir) == 0) continue;
            pLabels.push_back(std::string(gameInfo(it.c.type).displayName) + it.origin);
            pStates.push_back(RS_SKIP);
        }
    pMode = 1;
    size_t progIdx = 0;
    const int progTotal = (int)pLabels.size();
    for (int phase = 0; phase < 2; phase++) {
    for (auto& it : plan) {
        if ((phase == 0) == it.conflict) continue;
        const char* tag = gameInfo(it.c.type).gameTag;
        int dir = it.conflict ? it.conflictDir : it.autoDir;
        if (dir == 0) continue;
        size_t pi = progIdx++;
        pStates[pi] = RS_PENDING;
        pFocus = (int)pi;
        {
            char hb[96];
            std::snprintf(hb, sizeof(hb), i18n::get(StrKey::SyncStateRunning).c_str(), (int)pi + 1, progTotal);
            pHead = hb;
        }
        drawProg();
        const int failedBefore = failed;
        struct ProgGuard {
            std::function<void()> f;
            ~ProgGuard() { f(); }
        } progGuard{[&]() { pStates[pi] = (failed > failedBefore) ? RS_ERROR : RS_EQUAL; drawProg(); }};
        if (dir == 1) {
            std::string dest = it.conflict ? it.c.remoteSavePath : it.upDest;
            std::string opErr;
            if (netCall([&]() { return remoteSyncUpload(host, token, it.localResolved, dest, opErr); })) {
                sent++;
                DebugLog::line("remote sync: bulk, inviato %s", tag);
            } else {
                failed++;
                DebugLog::line("remote sync: bulk, invio FALLITO %s: %s", tag, opErr.c_str());
            }
        } else if (dir == 2 || dir == 3) {
            // dir 2 = ricezione (anche conflitto deciso "ricevi"), dir 3 =
            // allineamento fra copie locali (nessuna rete). Sorgente byte:
            // la copia gia' disponibile (remoto scaricato per il controllo di
            // contenuto, o la copia locale che ha i progressi piu' avanti);
            // se manca, si scarica dal server.
            std::string dest = it.conflict ? it.localResolved : it.downDest;
            std::string src = it.copyFrom.empty() ? it.remoteTmp : it.copyFrom;
            // Nativo = scrittura nel mount save:/ del gioco. Mai un path
            // "save:/..." diretto (qui non e' montato). Un'ombra che vive in
            // una cartella normale resta un file, anche se la primaria e'
            // nativa (prima veniva trattata come nativa per errore).
            const bool nativeDst =
                it.nativeWrite || (it.localResolved.rfind("save:/", 0) == 0);
            if (nativeDst) {
                if (src.empty()) {
                    failed++;
                    DebugLog::line("remote sync: bulk, %s save nativo senza sorgente, salto", tag);
                    continue;
                }
                std::string mnt;
                int profileIdx = (selectedProfile_ >= 0 && account_.hasSaveData(selectedProfile_, it.c.type))
                                     ? selectedProfile_ : -1;
                if (profileIdx < 0) {
                    for (int p = 0; p < account_.profileCount(); p++)
                        if (account_.hasSaveData(p, it.c.type)) { profileIdx = p; break; }
                }
                if (profileIdx >= 0) mnt = account_.mountSave(profileIdx, it.c.type);
                if (mnt.empty() && profileIdx >= 0) {
                    // Mount transiente occupato (un mount precedente non ancora
                    // rilasciato dal sistema): un tentativo dopo unmount
                    // esplicito, poi si dichiara fallito con motivo.
                    account_.unmountSave();
                    mnt = account_.mountSave(profileIdx, it.c.type);
                    if (!mnt.empty())
                        DebugLog::line("remote sync: bulk, mount nativo %s ok al retry", tag);
                }
                if (!mnt.empty()) {
                    std::ifstream in(src, std::ios::binary);
                    bool okCopy = false;
                    if (in.is_open()) {
                        std::ofstream out(mnt + saveFileNameOf(it.c.type),
                                          std::ios::binary | std::ios::trunc);
                        if (out.is_open()) {
                            out << in.rdbuf();
                            okCopy = out.good();
                        }
                    }
                    // Commit obbligatorio su Horizon: senza, la scrittura resta
                    // in cache e il prossimo mount rilegge i dati vecchi (era
                    // contato come ricevuto lo stesso — finto successo).
                    bool okCommit = okCopy && account_.commitSave();
                    if (okCopy && !okCommit)
                        DebugLog::line("remote sync: bulk, commitSave FALLITO %s", tag);
                    account_.unmountSave();
                    if (okCopy && okCommit) received++;
                    else failed++;
                    DebugLog::line("remote sync: bulk, ricevuto nativo %s (%s)", tag,
                                   (okCopy && okCommit) ? "OK" : "FALLITO");
                } else {
                    failed++;
                    DebugLog::line("remote sync: bulk, mount nativo fallito %s", tag);
                }
            } else if (dir == 3) {
                // Allineamento locale: scrive la copia vincente sopra quella
                // rimasta indietro (atomica). Nessuna rete, nessun rischio di
                // sovrascrivere una partita altrui: il piano ha gia' escluso
                // le copie di altri giocatori e quelle illeggibili.
                bool ok = copyLocalFile(src, dest);
                if (ok) {
                    aligned++;
                    if (it.mirror) {
                        int mirrored = mirrorReceived(dest, it.c.type, importPaths_);
                        if (mirrored > 0)
                            DebugLog::line("remote sync: bulk, %s specchiato su %d destinazione(i)",
                                           tag, mirrored);
                    }
                    DebugLog::line("remote sync: bulk, allineata %s: %s", tag, dest.c_str());
                } else {
                    failed++;
                    DebugLog::line("remote sync: bulk, allineamento FALLITO %s: %s", tag, dest.c_str());
                }
            } else {
                std::string opErr;
                bool ok = false;
                if (!src.empty()) {
                    ok = copyLocalFile(src, dest);
                    if (!ok) opErr = "copia da sorgente locale fallita";
                } else {
                    ok = netCall([&]() { return remoteSyncDownload(host, token, it.c.remoteSavePath, dest, opErr); });
                }
                if (ok) {
                    received++;
                    // "Tutti i path abilitati": il file ricevuto primario
                    // viene specchiato anche nelle altre destinazioni
                    // (retroarchSaveDir/<sys> se e' la primaria e viceversa,
                    // /roms/<sys> se abilitata), copia atomica, log per
                    // ciascuna. Fallimenti mirror non invalidano la primaria.
                    int mirrored = mirrorReceived(dest, it.c.type, importPaths_);
                    if (mirrored > 0)
                        DebugLog::line("remote sync: bulk, %s specchiato su %d destinazione(i)",
                                       tag, mirrored);
                } else {
                    failed++;
                }
                DebugLog::line("remote sync: bulk, ricezione %s: %s", tag, ok ? "OK" : opErr.c_str());
            }
        }
    }
    }
    cleanTmps();
    // Striscia finale: verde se tutto ok, arancione (mode 3) se qualcosa e'
    // fallito — prima mode 3 esisteva nel draw ma nessuno lo impostava mai.
    auto flashStrip = [&](int mode, const std::string& head) {
        pMode = mode;
        pHead = head;
        pFocus = std::max(0, progTotal - 1);
        uint32_t t0 = SDL_GetTicks();
        while (SDL_GetTicks() - t0 < 900) {
            drawProg();
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {}
            SDL_Delay(16);
        }
    };
    if (failed == 0 && (sent + received + aligned) > 0) {
        // Fine lavoro visibile: striscia verde per un attimo.
        flashStrip(2, i18n::get(StrKey::SyncStateOk));
    } else if (failed > 0) {
        flashStrip(3, i18n::get(StrKey::SyncStatePartial));
    }
    if (received + aligned > 0) { rescanImportedGames(); galInvalidateAll(); markDirty(); }
    syncProblem_ = (failed > 0); // latch icona warn (via solo su flusso pulito)
    if (failed > 0) DebugLog::line("remote sync: warn icon ON (bulk falliti=%d)", failed);
    if (failed > 0) {
        showMessageAndWait(title, i18n::fmt(StrKey::DevSyncFlowSummary, std::to_string(sent),
                                           std::to_string(received), std::to_string(skipped),
                                           std::to_string(failed)));
    }
    DebugLog::line("remote sync: bulk completato (inviati=%d ricevuti=%d allineati=%d saltati=%d falliti=%d)",
                   sent, received, aligned, skipped, failed);
    return (sent + received + aligned) > 0;
}

void UI::appendNativeSwitchSaveCandidates(std::vector<ImportedGame>& localGames) {
    // Switch saves: presentApplications() + hasSaveData() -> se il gioco
    // Switch esiste, considera che ha un save locale anche se non c'è un
    // file in sdmc:/roms/. Il path per il sync sarà gestito come file
    // temporaneo estratto dal mount save:/ (compatibile perché il formato
    // save è identico tra Switch e ROM per FRLG).
    std::set<uint64_t> present = account_.presentApplications();
    for (GameType g : {GameType::FR, GameType::LG, GameType::FR_ES, GameType::LG_ES, GameType::FR_DE, GameType::LG_DE, GameType::FR_IT, GameType::LG_IT, GameType::FR_FR, GameType::LG_FR, GameType::FR_JA, GameType::LG_JA}) {
        if (!present.count(titleIdOf(g))) continue;
        // Controlla se c'è almeno un profilo con save per questo gioco
        bool hasAny = false;
        for (int p = 0; p < account_.profileCount(); p++) {
            if (account_.hasSaveData(p, g)) { hasAny = true; break; }
        }
        if (!hasAny) continue;
        // FR/LG e' ambiguo: lo stesso GameType vale sia per il save ROM
        // (aggiunto sopra da scanImportPaths) sia per il titolo nativo
        // Switch. Un check "ig.type == g" qui trovava sempre l'entry ROM
        // gia' presente e SALTAVA quella nativa Switch per sempre — il
        // save nativo restava invisibile al sync ogni volta che esisteva
        // ANCHE un save ROM dello stesso gioco (bug reale: sync vedeva
        // solo la copia ROM, mai quella Switch, anche con entrambe
        // presenti). Ogni g in questo loop e' un GameType distinto e
        // "Switch" e' l'unico sourceTag che questo loop stesso scrive,
        // quindi non serve alcun guard: il nativo va sempre aggiunto
        // come candidato SEPARATO, mai al posto del ROM.
        ImportedGame ig;
        ig.type = g;
        ig.filePath = std::string("save:/") + saveFileNameOf(g); // marker per Switch save
        ig.sourceTag = "Switch";
        // Identita' del giocatore letta QUI, sul main thread: il worker di
        // sync non puo' fare mount save:/ (vedi NativeSyncWrite in
        // remote_sync.h). Senza chiave, due profili dello stesso gioco
        // scriverebbero lo stesso file sull'hub (bug 0.3.8).
        {
            std::string tmpDir = basePath_ + "remote_sync_tmp/";
            ensureDir(tmpDir.c_str());
            std::string tmp = tmpDir + "native_ident_" + std::to_string((int)g) + ".tmp";
            if (!resolveNativeSaveTmp(g, tmp).empty()) {
                PlayerIdentity id = playerIdentityFromSave(g, tmp);
                if (id.known) {
                    ig.playerKey = id.key;
                    ig.playerLabel = id.label;
                }
                std::remove(tmp.c_str());
            }
        }
        localGames.push_back(ig);
        DebugLog::line("remote sync: Switch save aggiunto per %s (%s) giocatore '%s'",
                       gameInfo(g).displayName, ig.filePath.c_str(), ig.playerLabel.c_str());
    }
}

// Scrive srcFile nel save Switch nativo di "gtype": mount in scrittura ->
// copia byte grezzi -> commitSave() esplicito, il cui risultato e' SEMPRE
// controllato (senza commitSave() Horizon scarta la scrittura all'unmount) ->
// unmount sempre, anche se la copia/commit e' fallita. Mai scrittura diretta
// su "save:/..." (che non e' montato quando arriviamo qui). Chiamare SOLO sul
// thread principale (mountSave/commitSave non sono sicure da un worker in
// background, vedi NativeSyncWrite in remote_sync.h) -- prima era una lambda
// locale duplicata dentro remoteSyncTestRow(), ora condivisa anche
// dall'autoboot two-way (2026-09-28).
bool UI::writeNativeSwitchSave(const std::string& srcFile, GameType gtype) {
    const char* tag = gameInfo(gtype).gameTag;
    int profileIdx = -1;
    if (selectedProfile_ >= 0 && account_.hasSaveData(selectedProfile_, gtype))
        profileIdx = selectedProfile_;
    else {
        for (int p = 0; p < account_.profileCount(); p++)
            if (account_.hasSaveData(p, gtype)) { profileIdx = p; break; }
    }
    if (profileIdx < 0) {
        DebugLog::line("remote sync: nessun profilo con save Switch per %s (scrittura)", tag);
        return false;
    }
    std::string mnt = account_.mountSave(profileIdx, gtype);
    if (mnt.empty()) {
        DebugLog::line("remote sync: mountSave (scrittura) FALLITO per %s (profilo %d)", tag, profileIdx);
        return false;
    }
    std::string dst = mnt + saveFileNameOf(gtype);
    bool okCopy = false;
    {
        std::ifstream in(srcFile, std::ios::binary);
        if (in.is_open()) {
            std::ofstream out(dst, std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                out << in.rdbuf();
                okCopy = out.good();
            }
        }
    }
    bool okCommit = okCopy && account_.commitSave();
    if (okCopy && !okCommit)
        DebugLog::line("remote sync: commitSave FALLITO dopo scrittura save nativo %s", tag);
    account_.unmountSave();
    return okCommit;
}

void UI::remoteSyncTestRow() {
    // Primo sync: chiede il profilo giocatore (annulla = niente sync).
    if (!ensureProfile()) return;
    std::string title = i18n::get(StrKey::DevSyncTitle);
    bool netReady = false;
    if (!runWithConnecting([&]() { netReady = updateNetEnsureReady(); })) return;
    if (!netReady) {
        showMessageAndWait(title, i18n::get(StrKey::SendLogNetOff));
        return;
    }

    std::string host, user, pass, token;
    if (!remoteSyncEnsureLogin(title, host, user, pass, token))
        return;

    // "Monta" il device per il resto della UI (icona barra di stato, icone
    // dock RemoteBox/DevSync via dockStateItemVisible): senza questo, la
    // scansione manuale da qui trova il device e lo usa per la sync ma lo
    // lascia "invisibile" altrove, perche' quei campi li scrive solo il
    // worker in background al boot (vedi ui.cpp). Stesso aggiornamento,
    // solo replicato qui.
    remoteDeviceAvailable_ = true;
    remoteDeviceHost_ = host;
    remoteDeviceToken_ = token;
    updateRemoteRole(host);
    markDirty();

    // Elenco locale (bank/import) da confrontare con quello remoto -- stessa
    // scansione gia' usata dal selettore giochi, nessuna logica duplicata.
    // Aggiunge anche i save Switch montati (FRLG Switch) che altrimenti
    // verrebbero visti come "solo ROM" e non offrirebbero l'invio.
    std::vector<ImportedGame> localGames = scanImportPaths(importPaths_, autoCheckUsb_);
    appendNativeSwitchSaveCandidates(localGames);

    // Cartella per i download di controllo/ricezione E per leggere una volta
    // l'identita' dei save remoti legacy (nome senza @chiave): va creata
    // PRIMA di costruire i candidati, che la usano per la risoluzione.
    std::string tmpDir = basePath_ + "remote_sync_tmp/";
    ensureDir(tmpDir.c_str());

    std::string buildErr;
    std::vector<SyncCandidate> candidates;
    if (!runWithConnecting([&]() {
            candidates = remoteSyncBuildCandidates(host, token, localGames, buildErr, tmpDir);
        }))
        return;
    if (candidates.empty()) {
        showMessageAndWait(title, i18n::get(StrKey::DevSyncNoCandidates));
        DebugLog::line("remote sync: nessun candidato su %s", host.c_str());
        return;
    }

    // F2 fingerprint (solo debug): per ogni candidato con entrambi i lati,
    // scarica il remoto in tmp e logga OT/TID/playtime/dex + verdetto. Zero
    // costo a debug spento; base di verifica del due-vie (F3).
    if (DebugLog::enabled()) {
        for (const auto& c : candidates) {
            if (bulkCancelPressed()) {
                DebugLog::line("remote sync: fingerprint interrotto (B)");
                break;
            }
            if (!c.hasLocal || !c.hasRemoteSave) continue;
            if (!c.playerIsLocal) continue; // mai confrontare/scaricare quella di un altro giocatore
            const char* tag = gameInfo(c.type).gameTag;
            if (c.localPath.rfind("save:/", 0) == 0) {
                DebugLog::line("sync fp: %s skip (save Switch, mount solo nel flusso invio)", tag);
                continue;
            }
            if (syncSameSha(c.localPath, c.remoteSaveSha)) {
                DebugLog::line("sync fp: %s sha identico, niente download", tag);
                continue;
            }
            SaveFingerprint lf = syncFingerprintFile(c.localPath, c.type);
            std::string rtmp = tmpDir + "fp_remote.tmp";
            std::string derr;
            SaveFingerprint rf;
            if (remoteSyncDownload(host, token, c.remoteSavePath, rtmp, derr))
                rf = syncFingerprintFile(rtmp, c.type);
            else
                DebugLog::line("sync fp: %s download remoto fallito: %s", tag, derr.c_str());
            FpVerdict v = syncCompareFp(lf, rf);
            DebugLog::line(
                "sync fp: %s loc[OT=%s TID=%u SID=%u PT=%lds dex=%d/%d]"
                " rem[OT=%s TID=%u SID=%u PT=%lds dex=%d/%d] => %s",
                tag, lf.ot.c_str(), lf.id32 & 0xFFFF, (lf.id32 >> 16) & 0xFFFF,
                lf.playSeconds, lf.dexCaught, lf.dexTotal,
                rf.ot.c_str(), rf.id32 & 0xFFFF, (rf.id32 >> 16) & 0xFFFF,
                rf.playSeconds, rf.dexCaught, rf.dexTotal, syncFpVerdictName(v));
            std::remove(rtmp.c_str());
        }
    }

    int sent = 0, received = 0, skipped = 0, failed = 0;

    // NOTA: se localPath e' in realta' un marker "save:/..." (save Switch
    // nativo), il percorso reale e' gia' stato risolto una sola volta,
    // subito dopo aver scelto il candidato -- vedi "switchSaveRealPath" /
    // "switchLocalPath" piu' sotto. Qui non si guarda piu' save_/dirty_:
    // vedi il commento estenso sopra remoteSyncTestRow() per i due bug che
    // questo evita (save di un altro gioco inviato per errore; dirty_
    // azzerato per un save scorrelato dalla sync).
    auto doUpload = [&](const std::string& localPath, const std::string& remotePath) -> bool {
        std::string opErr;
        bool okUp = remoteSyncUpload(host, token, localPath, remotePath, opErr);
        if (okUp) sent++; else failed++;
        DebugLog::line("remote sync: invia %s -> %s (%s)", localPath.c_str(),
                       okUp ? "OK" : "FALLITO", opErr.c_str());
        return okUp;
    };
    auto doDownload = [&](const std::string& remotePath, const std::string& localPath, GameType gtype) -> bool {
        std::string opErr;
        bool okDown;
        if (localPath.rfind("save:/", 0) == 0) {
            // Save Switch nativo: scarica in un tmp, poi scrivilo nel mount
            // nativo con writeNativeSwitchSave() -- mai in scrittura diretta sul
            // marker "save:/..." (non montato in questo momento).
            std::string tmpRecv = tmpDir + std::string(gameInfo(gtype).gameTag) + "_switch_recv.tmp";
            okDown = remoteSyncDownload(host, token, remotePath, tmpRecv, opErr);
            if (okDown && !writeNativeSwitchSave(tmpRecv, gtype)) {
                okDown = false;
                opErr = "scrittura save nativo fallita";
            }
            std::remove(tmpRecv.c_str());
        } else {
            okDown = remoteSyncDownload(host, token, remotePath, localPath, opErr);
        }
        if (okDown) received++; else failed++;
        if (okDown) galInvalidateAll(); // schede con ore/dex vecchi, vedi sopra
        DebugLog::line("remote sync: ricevi %s -> %s (%s)", remotePath.c_str(),
                       okDown ? "OK" : "FALLITO", opErr.c_str());
        return okDown;
    };
    // Copia locale pura (nessuna rete): usata quando il file remoto e' gia'
    // stato scaricato per il controllo allenatore/TID (tmpPath) e la
    // sincronizzazione lo conferma come la copia da tenere -- riscaricarlo
    // sarebbe una richiesta di rete identica e inutile.
    auto copyLocalAsReceived = [&](const std::string& srcTmp, const std::string& dstLocal) -> bool {
        std::ifstream in(srcTmp, std::ios::binary);
        bool okCopy = false;
        if (in.is_open()) {
            std::ofstream out(dstLocal, std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                out << in.rdbuf();
                okCopy = out.good();
            }
        }
        if (okCopy) received++; else failed++;
        DebugLog::line("remote sync: sincronizza (copia da verifica gia' scaricata) %s -> %s (%s)",
                       srcTmp.c_str(), dstLocal.c_str(), okCopy ? "OK" : "FALLITO");
        return okCopy;
    };

    // Nuovo flusso: picker gioco + 3 bottoni (evita spam). B nel picker torna
    // alla schermata precedente (dock), B nei 3 bottoni torna al picker (1
    // passo indietro). L'intero corpo qui sotto (fino al riepilogo/cleanup
    // in fondo alla funzione) e' avvolto in questo while(true): finita
    // un'azione (completata, annullata con B sul dialogo di conferma, o
    // fallita) si torna alla lista giochi invece di uscire dalla funzione --
    // altrimenti l'utente doveva rientrare dalla dock per ogni singola
    // sincronizzazione, anche solo per annullarne una.
    while (true) {
    SyncCandidate c;
    const GameInfo* giPtr = nullptr;
    int action = -1;
    while (true) {
        std::vector<SyncPickRow> pickRows;
        int pickedIdx = pickRemoteSyncGame(candidates, host, token, localGames, tmpDir, pickRows);
        if (pickedIdx < 0) return;
        if (pickedIdx == (int)pickRows.size()) {
            // Riga "Sincronizza tutto": bulk F3, poi torna alla lista.
            remoteSyncBulk(host, token, candidates, localGames, tmpDir, title);
            std::string refreshErr;
            std::vector<SyncCandidate> refreshed = remoteSyncBuildCandidates(host, token, localGames, refreshErr, tmpDir);
            if (!refreshed.empty()) candidates = refreshed;
            continue;
        }
        const SyncPickRow& pr = pickRows[(size_t)pickedIdx];
        c = candidates[(size_t)pr.candIdx];
        if (pr.copyIdx > 0) {
            // Riga ombra: stesso candidato ma copia locale sua (il flusso
            // singolo operava solo sulla primaria: da qui "nulla da
            // sincronizzare" con l'ombra ancora pending).
            c.localPath = pr.localPath;
            c.type = pr.type;
            c.localIsNativeSwitch = pr.isNative;
            DebugLog::line("remote sync: riga ombra %s (%s)", gameInfo(pr.type).gameTag,
                           pr.isNative ? "SW" : "ROM");
        }
        giPtr = &gameInfo(c.type);
        // Prima di chiedere COSA fare, se le due copie differiscono mostra il
        // confronto affiancato (OT, Pokedex, ore di gioco, data): senza, "invia
        // o ricevi?" e' una scelta alla cieca. Solo file leggibili (non il
        // marker del save Switch nativo) e solo il giocatore locale.
        if (c.hasLocal && c.hasRemoteSave && c.playerIsLocal &&
            c.localPath.rfind("save:/", 0) != 0 && !syncSameSha(c.localPath, c.remoteSaveSha)) {
            showWorking(i18n::get(StrKey::DevSyncChecking));
            std::string cmpTmp = tmpDir + std::string(giPtr->gameTag) + "_cmp.tmp";
            std::string cmpErr;
            if (remoteSyncDownload(host, token, c.remoteSavePath, cmpTmp, cmpErr)) {
                SaveFingerprint lf = syncFingerprintFile(c.localPath, c.type);
                SaveFingerprint rf = syncFingerprintFile(cmpTmp, c.type);
                std::remove(cmpTmp.c_str());
                FpVerdict v = syncCompareFp(lf, rf);
                if (v != FpVerdict::Equal) {
                    struct stat cst;
                    long long lm = (stat(c.localPath.c_str(), &cst) == 0) ? (long long)cst.st_mtime : 0;
                    SyncSideInfo li, ri;
                    li.trainer = lf.ot; li.playTimeSeconds = lf.playSeconds;
                    li.dexCaught = lf.dexCaught; li.dexTotal = lf.dexTotal;
                    li.dexSupported = lf.dexCaught >= 0; li.modifiedUnix = lm;
                    ri.trainer = rf.ot; ri.playTimeSeconds = rf.playSeconds;
                    ri.dexCaught = rf.dexCaught; ri.dexTotal = rf.dexTotal;
                    ri.dexSupported = rf.dexCaught >= 0; ri.modifiedUnix = c.remoteSaveModifiedUnix;
                    bool newer;
                    const char* crit;
                    if (v == FpVerdict::DifferentPlayer) {
                        newer = false; crit = StrKey::SyncCriterionPlayer;
                    } else if (lf.playSeconds >= 0 && rf.playSeconds >= 0 && lf.playSeconds != rf.playSeconds) {
                        newer = rf.playSeconds > lf.playSeconds; crit = StrKey::DevSyncCriterionPlaytime;
                    } else if (lf.dexCaught >= 0 && rf.dexCaught >= 0 && lf.dexCaught != rf.dexCaught) {
                        newer = rf.dexCaught > lf.dexCaught; crit = StrKey::DevSyncCriterionDex;
                    } else {
                        newer = c.remoteSaveModifiedUnix > lm; crit = StrKey::DevSyncCriterionMtime;
                    }
                    if (!showSyncCompareDialog(giPtr->displayName, li, ri, newer, crit))
                        continue; // annullato -> torna al picker
                }
            } else {
                DebugLog::line("remote sync: confronto pre-azione, download fallito: %s", cmpErr.c_str());
            }
        }
        action = pickRemoteSyncAction(c);
        if (action < 0) continue; // B nei bottoni -> torna al picker
        break;
    }
    const GameInfo& gi = *giPtr;
    sent = received = skipped = failed = 0;

    // Se il candidato locale e' un save Switch nativo (marker "save:/...",
    // aggiunto per FRLG quando manca un file in sdmc:/roms/), qui non c'e'
    // ancora nessun mount reale: risolvilo UNA SOLA VOLTA in un file
    // temporaneo con i byte grezzi letti dal mount nativo del gioco ESATTO
    // scelto (c.type) -- mount -> copia file-a-file -> unmount immediato,
    // mai attraverso save_/dirty_ (vedi nota su doUpload piu' sopra). Usato
    // sia per l'invio (doUpload) sia per il controllo identita' nel flusso
    // "Sincronizza" piu' sotto; il tmp viene ripulito in fondo alla funzione.
    std::string switchSaveRealPath;
    if (c.hasLocal && c.localPath.rfind("save:/", 0) == 0) {
        int profileIdx = -1;
        if (selectedProfile_ >= 0 && account_.hasSaveData(selectedProfile_, c.type))
            profileIdx = selectedProfile_;
        else {
            for (int p = 0; p < account_.profileCount(); p++)
                if (account_.hasSaveData(p, c.type)) { profileIdx = p; break; }
        }
        if (profileIdx < 0) {
            DebugLog::line("remote sync: nessun profilo con save Switch per %s", gi.gameTag);
        } else {
            std::string mnt = account_.mountSave(profileIdx, c.type);
            if (mnt.empty()) {
                DebugLog::line("remote sync: mountSave FALLITO per %s (profilo %d)", gi.gameTag, profileIdx);
            } else {
                std::string src = mnt + saveFileNameOf(c.type);
                std::string dst = tmpDir + std::string(gi.gameTag) + "_switch_native.tmp";
                // Chiudi gli stream PRIMA di unmountSave(): distruggere un
                // ifstream ancora aperto su un device smontato ("save")
                // abortisce in _close_r (Data Abort su null, visto su HW).
                {
                    std::ifstream in(src, std::ios::binary);
                    if (in.is_open()) {
                        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
                        if (out.is_open()) {
                            out << in.rdbuf();
                            if (out.good()) switchSaveRealPath = dst;
                        }
                    }
                }
                account_.unmountSave();
                DebugLog::line("remote sync: save Switch nativo %s risolto in tmp (%s): %s",
                               gi.gameTag, switchSaveRealPath.empty() ? "FALLITO" : "OK", dst.c_str());
            }
        }
    }
    std::string switchLocalPath = switchSaveRealPath.empty() ? c.localPath : switchSaveRealPath;

    // Logica centralizzata per le 3 azioni — il save deve avere esattamente lo stesso base della ROM
    auto getExtLocal = [](const std::string& p) -> std::string {
        size_t dot = p.find_last_of('.');
        return (dot == std::string::npos) ? std::string(".sav") : p.substr(dot);
    };
    auto getBaseLocal = [](const std::string& p) -> std::string {
        size_t slash = p.find_last_of('/');
        std::string f = (slash == std::string::npos) ? p : p.substr(slash + 1);
        size_t dot = f.find_last_of('.');
        return (dot == std::string::npos) ? f : f.substr(0, dot);
    };
    // Helper per trovare la ROM locale corrispondente al save (solo per file-backed gb/gbc/gba/nds + FRLG)
    // Mai stat() su marker "save:/" (save Switch non montato qui): su Horizon
    // ha causato crash. Per i marker si usa remoteRomBaseName/gameTag.
    auto findLocalRom = [&](const std::string& savePath, GameType type) -> std::string {
        if (!(isFRLG(type) || isImportedFile(type) || isGen1File(type) || isGen2File(type) || isGen4File(type) || isGen5File(type)))
            return std::string();
        if (savePath.rfind("save:/", 0) == 0) return std::string();
        size_t slash = savePath.find_last_of('/');
        std::string dir = (slash == std::string::npos) ? "" : savePath.substr(0, slash + 1);
        std::string file = (slash == std::string::npos) ? savePath : savePath.substr(slash + 1);
        size_t dot = file.find_last_of('.');
        std::string base = (dot == std::string::npos) ? file : file.substr(0, dot);
        const char* exts[] = {".gba",".gbc",".gb",".nds"};
        for (auto ext : exts) {
            std::string cand = dir + base + ext;
            struct stat st2;
            if (stat(cand.c_str(), &st2) == 0 && S_ISREG(st2.st_mode)) return cand;
        }
        // ROM non accanto al save (ZyperOS: save in Saves/, ROM in
        // Roms/<sistema>/; dArkOS con save RetroArch in saves/<sys>/): cerca
        // nella cartella ROM del sistema. Senza questo il save ricevuto veniva
        // rinominato col nome della ROM dell'hub ("Ruby.srm") e l'emulatore
        // non lo trovava piu'.
        return Emulator::findRomForSave(savePath, type);
    };
    // Costruisci il path remoto del save facendo combaciare esattamente il base con la ROM
    // Se il locale e' un marker save:/ non usare il suo base (es. "FireRed_i"):
    // usa la ROM remota o il gameTag.
    std::string wantRomBase;
    bool localIsSaveMarker = c.localPath.rfind("save:/", 0) == 0;
    if (!c.remoteRomBaseName.empty()) wantRomBase = c.remoteRomBaseName;
    else if (!localIsSaveMarker) {
        std::string lr = findLocalRom(c.localPath, c.type);
        if (!lr.empty()) wantRomBase = getBaseLocal(lr);
        else if (!c.localPath.empty()) wantRomBase = getBaseLocal(c.localPath);
        else wantRomBase = std::string(gameInfo(c.type).gameTag);
    } else {
        wantRomBase = std::string(gameInfo(c.type).gameTag);
    }
    for (char& ch : wantRomBase) if (ch == '/' || ch == '\\') ch = '_';
    // Estensione save locale per piattaforma (Switch .sav, R36S .srm/.dsv:
    // formati raw compatibili GB/GBC/GBA, .dsv solo round-trip).
    auto getLocalSaveExtFor = [&](GameType t) -> std::string {
        return localSaveExt(t);
    };
    auto getRemoteSaveExtFor = [&](GameType t) -> std::string {
        if (isGen4File(t) || isGen5File(t)) return ".dsv"; // DraStic su R36S
        if (isFRLG(t) || isImportedFile(t) || isGen1File(t) || isGen2File(t)) return ".srm";
        return ".sav";
    };
    std::string localExtWanted = getLocalSaveExtFor(c.type);
    std::string remoteExtWanted = getRemoteSaveExtFor(c.type);
    // Se il save remoto esistente ha base diversa dalla ROM, usa il base della ROM per far combaciare
    std::string remoteTargetPath;
    if (c.hasRemoteSave && !c.playerKey.empty()) {
        // Il nome sull'hub porta la chiave del giocatore: va conservato. Il
        // rename "sulla base della ROM" qui sotto stripperebbe la chiave e
        // scriverebbe sopra la variante legacy o di un altro giocatore.
        remoteTargetPath = c.remoteSavePath;
    } else if (c.hasRemoteSave) {
        std::string curSaveBase = getBaseLocal(c.remoteSavePath);
        std::string curLower = curSaveBase, wantLower = wantRomBase;
        for (char& ch : curLower) ch = (char)std::tolower((unsigned char)ch);
        for (char& ch : wantLower) ch = (char)std::tolower((unsigned char)ch);
        if (curLower != wantLower && !wantRomBase.empty()) {
            size_t slash = c.remoteSavePath.find_last_of('/');
            std::string dir = (slash == std::string::npos) ? c.remoteDir : c.remoteSavePath.substr(0, slash + 1);
            if (dir.empty()) dir = c.remoteDir;
            remoteTargetPath = dir + wantRomBase + remoteExtWanted;
        } else {
            // Mantieni il path esistente ma assicurati l'estensione sia quella corretta per il remoto (.srm/.dsv)
            std::string curExt = getExtLocal(c.remoteSavePath);
            if (curExt != remoteExtWanted) {
                size_t slash = c.remoteSavePath.find_last_of('/');
                std::string dir = (slash == std::string::npos) ? "" : c.remoteSavePath.substr(0, slash + 1);
                remoteTargetPath = dir + curSaveBase + remoteExtWanted;
            } else {
                remoteTargetPath = c.remoteSavePath;
            }
        }
    } else {
        // Primo invio di questo giocatore: il nome DEVE portare la chiave,
        // altrimenti il secondo giocatore che arriva scrive sullo stesso file
        // (bug 0.3.8: partite che si sovrascrivevano a vicenda).
        remoteTargetPath = c.remoteDir +
                           playerKeyedSaveName(wantRomBase + remoteExtWanted, "", c.playerKey);
    }
    bool didSomething = false;
    if (action == 0) { // Invia
        if (!c.hasLocal) {
            showMessageAndWait(title, i18n::get(StrKey::DevSyncSyncNoLocalOrRemote));
        } else if (showConfirmDialog(i18n::fmt(StrKey::DevSyncSendTitle, gi.displayName), i18n::get(StrKey::DevSyncSendOnlyLocalBody))) {
            DebugLog::line("remote sync: invia confermato %s -> %s", switchLocalPath.c_str(), remoteTargetPath.c_str());
            bool ok = doUpload(switchLocalPath, remoteTargetPath);
            // Se sul remoto manca la ROM e il gioco è file-backed, invia anche la ROM
            if (ok && !c.hasRemoteRom) {
                std::string localRom = findLocalRom(c.localPath, c.type);
                if (!localRom.empty()) {
                    size_t dot = localRom.find_last_of('.');
                    std::string ext = (dot == std::string::npos) ? ".gba" : localRom.substr(dot);
                    std::string romBase = c.remoteRomBaseName.empty() ? std::string(gi.gameTag) : c.remoteRomBaseName;
                    // Pulisci romBase
                    for (char& ch : romBase) if (ch == '/' || ch == '\\') ch = '_';
                    std::string remoteRomPath = c.remoteDir + romBase + ext;
                    std::string romErr;
                    if (remoteSyncUpload(host, token, localRom, remoteRomPath, romErr)) {
                        DebugLog::line("remote sync: ROM inviata %s -> %s", localRom.c_str(), remoteRomPath.c_str());
                    } else {
                        DebugLog::line("remote sync: ROM non inviata %s: %s", localRom.c_str(), romErr.c_str());
                    }
                }
            }
            didSomething = ok;
        }
    } else if (action == 1) { // Ricevi
        if (!c.hasRemoteSave) {
            showMessageAndWait(title, i18n::get(StrKey::DevSyncSyncNoLocalOrRemote));
        } else {
            std::string body = !c.playerIsLocal
                ? i18n::fmt(StrKey::DevSyncOtherPlayer, c.playerLabel)
                : (c.hasLocal ? i18n::get(StrKey::DevSyncChooseReceiveBody)
                              : i18n::get(StrKey::DevSyncReceiveOnlyRemoteBody));
            if (showConfirmDialog(i18n::fmt(StrKey::DevSyncReceiveTitle, gi.displayName), body)) {
                bool ok = false;
                // Helper per estrarre estensione da un path (include punto)
                auto getExt = [](const std::string& p) -> std::string {
                    size_t dot = p.find_last_of('.');
                    if (dot == std::string::npos) return std::string(".sav");
                    return p.substr(dot);
                };
                if (c.hasLocal) {
                    // Quando ricevi su un save esistente, assicurati che il nome del save
                    // corrisponda esattamente al nome della ROM (stessa base). Se differiscono,
                    // rinomina il save locale per far combaciare con la ROM.
                    std::string localRom = findLocalRom(c.localPath, c.type);
                    std::string wantBase;
                    if (!localRom.empty()) {
                        size_t slash = localRom.find_last_of('/');
                        std::string romFile = (slash == std::string::npos) ? localRom : localRom.substr(slash + 1);
                        size_t dot = romFile.find_last_of('.');
                        wantBase = (dot == std::string::npos) ? romFile : romFile.substr(0, dot);
                    } else if (!c.remoteRomBaseName.empty()) {
                        wantBase = c.remoteRomBaseName;
                    }
                    std::string destPath = c.localPath;
                    if (!wantBase.empty()) {
                        size_t slash = destPath.find_last_of('/');
                        std::string dir = (slash == std::string::npos) ? "" : destPath.substr(0, slash + 1);
                        std::string ext = getLocalSaveExtFor(c.type);
                        std::string curBase;
                        {
                            std::string file = (slash == std::string::npos) ? destPath : destPath.substr(slash + 1);
                            size_t dot = file.find_last_of('.');
                            curBase = (dot == std::string::npos) ? file : file.substr(0, dot);
                        }
                        if (curBase != wantBase) {
                            destPath = dir + wantBase + ext;
                            DebugLog::line("remote sync: rinomino save locale per match ROM: %s -> %s", c.localPath.c_str(), destPath.c_str());
                        } else {
                            // Usa estensione corretta per Switch (.sav) anche se remoto era .srm
                            size_t dot2 = destPath.find_last_of('.');
                            std::string curExt = (dot2 == std::string::npos) ? "" : destPath.substr(dot2);
                            if (curExt != ext) destPath = dir + wantBase + ext;
                        }
                    }
                    ok = doDownload(c.remoteSavePath, destPath, c.type);
                    // Se il destPath è diverso dal vecchio c.localPath e il download è ok, rimuovi il vecchio file orfano
                    if (ok && destPath != c.localPath) {
                        std::remove(c.localPath.c_str());
                        DebugLog::line("remote sync: vecchio save rimosso %s", c.localPath.c_str());
                    }
                    if (ok) {
                        // Tutti i path abilitati: specchia la ricezione anche
                        // nelle altre destinazioni (canonica RA se il locale
                        // vive accanto alle ROM e viceversa), atomica.
                        mirrorReceived(destPath, c.type, importPaths_);
                        rescanImportedGames();
                        markDirty();
                    }
                } else {
                    // Per file-backed (gba/gbc/gb/nds + FRLG) atterra nella
                    // destinazione primaria di receiveDestDirs() (canonica RA
                    // con sottocartella sistema, altrimenti /roms/<sys>), e
                    // DOPO la ricezione viene specchiato nelle altre
                    // destinazioni abilitate — mai piu' nella radice RA flat
                    // (bug Rosso Fuoco). Per gli altri usa il primo import path.
                    std::string localDest;
                    bool fileBacked = isFRLG(c.type) || isImportedFile(c.type) || isGen1File(c.type) || isGen2File(c.type) || isGen4File(c.type) || isGen5File(c.type);
                    if (fileBacked) {
                        std::vector<std::string> dests = receiveDestDirs(c.type, importPaths_);
                        if (!dests.empty()) {
                            localDest = dests.front();
                        } else {
                            localDest = importPaths_.empty() ? (basePath_ + "import/")
                                                             : importPaths_.front().path;
                        }
                    }
                    else localDest = importPaths_.empty() ? (basePath_ + "import/") : importPaths_.front().path;
                    if (!localDest.empty() && localDest.back() != '/') localDest += "/";
                    ensureDir(localDest.c_str());
                    // Base dal remoteSavePath vero (il gameTag collide tra FR e LG).
                    std::string baseName;
                    {
                        size_t slash = c.remoteSavePath.find_last_of('/');
                        std::string f = (slash == std::string::npos) ? c.remoteSavePath
                                                                     : c.remoteSavePath.substr(slash + 1);
                        size_t dot = f.find_last_of('.');
                        baseName = (dot == std::string::npos) ? f : f.substr(0, dot);
                    }
                    if (baseName.empty())
                        baseName = c.remoteRomBaseName.empty() ? std::string(gi.gameTag) : c.remoteRomBaseName;
                    // Pulisci baseName da caratteri non validi per filesystem locale se serve
                    std::string safeBase = baseName;
                    for (char& ch : safeBase) if (ch == '/' || ch == '\\') ch = '_';
                    std::string ext = getLocalSaveExtFor(c.type);
                    std::string saveDest = localDest + safeBase + ext;
                    ok = doDownload(c.remoteSavePath, saveDest, c.type);
                    if (ok) {
                        // Tutti i path abilitati: specchia il save nelle altre
                        // destinazioni (se la primaria e' la canonica RA,
                        // arriva pure accanto alle ROM — e viceversa), atomica.
                        mirrorReceived(saveDest, c.type, importPaths_);
                    }
                    // Se manca il gioco (hasLocal==false) e c'è una ROM remota, chiedi se scaricare anche la ROM
                    // così il save diventa subito utilizzabile. Il save deve avere esattamente lo stesso base della ROM.
                    if (ok && c.hasRemoteRom) {
                        // Controlla se la ROM locale già esiste (con lo stesso base)
                        std::string romCheckPath = localDest + safeBase + ".gba";
                        bool romExists = false;
                        {
                            // Prova le estensioni note per vedere se una ROM con quel base esiste già
                            const char* tryExts[] = {".gba",".gbc",".gb",".nds"};
                            for (auto ext : tryExts) {
                                std::string cand = localDest + safeBase + ext;
                                struct stat st2;
                                if (stat(cand.c_str(), &st2) == 0) { romExists = true; break; }
                            }
                        }
                        if (!romExists) {
                            if (showConfirmDialog(i18n::get(StrKey::DevSyncAskRomTitle), i18n::fmt(StrKey::DevSyncAskRomBody, safeBase))) {
                                std::vector<RemoteEntry> dirEntries;
                                std::string listErr;
                                if (remoteSyncListPath(host, token, c.remoteDir, dirEntries, listErr)) {
                                    std::string romFile;
                                    std::string wantBaseLower = safeBase;
                                    for (char& ch : wantBaseLower) ch = (char)std::tolower((unsigned char)ch);
                                    for (auto& e : dirEntries) {
                                        if (e.isDir) continue;
                                        if (!remoteSyncIsRomFileName(e.name)) continue;
                                        std::string baseLower = e.name;
                                        for (char& ch : baseLower) ch = (char)std::tolower((unsigned char)ch);
                                        size_t dot = baseLower.find_last_of('.');
                                        std::string baseOnly = (dot == std::string::npos) ? baseLower : baseLower.substr(0, dot);
                                        if (baseOnly == wantBaseLower) { romFile = e.name; break; }
                                    }
                                    if (!romFile.empty()) {
                                        std::string romDest = localDest + safeBase + romFile.substr(romFile.find_last_of('.'));
                                        std::string romErr;
                                        if (remoteSyncDownload(host, token, c.remoteDir + romFile, romDest, romErr)) {
                                            DebugLog::line("remote sync: ROM ricevuta %s -> %s", (c.remoteDir + romFile).c_str(), romDest.c_str());
                                        } else {
                                            DebugLog::line("remote sync: ROM non ricevuta %s: %s", romFile.c_str(), romErr.c_str());
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                didSomething = ok;
                if (ok) {
                    // Aggiorna subito la lista giochi senza dover riavviare l'app
                    rescanImportedGames();
                    markDirty();
                }
                if (!ok) failed = 1; // assicurati che il riepilogo mostri fallito
            }
        }
    } else if (action == 2) { // Sincronizza
        if (!c.hasLocal || !c.hasRemoteSave) {
            showMessageAndWait(title, i18n::get(StrKey::DevSyncSyncNoLocalOrRemote));
        } else {
            // Verifica identità allenatore prima di confrontare date (come prima)
            DebugLog::line("remote sync: sincronizza controllo identita' %s...", gi.gameTag);
            std::string tmpPath = tmpDir + gi.gameTag + "_check.tmp";
            std::string dlErr;
            bool tmpOk = remoteSyncDownload(host, token, c.remoteSavePath, tmpPath, dlErr);
            std::string localOt;
            bool sameIdentity = false;
            // localProbe/remoteProbe dichiarati qui (non dentro l'if sotto)
            // perche' servono anche piu' avanti per il confronto
            // playtime/dex -- stesso oggetto gia' caricato per il controllo
            // identita', zero costo di rete o parsing in piu'.
            SaveFile localProbe, remoteProbe;
            if (tmpOk) {
                localProbe.setGameType(c.type);
                remoteProbe.setGameType(c.type);
                if (localProbe.load(switchLocalPath) && remoteProbe.load(tmpPath)) {
                    localOt = localProbe.dsOtName();
                    sameIdentity = !localOt.empty() && localOt == remoteProbe.dsOtName() && localProbe.dsTid() == remoteProbe.dsTid();
                }
            } else {
                DebugLog::line("remote sync: download di controllo fallito per %s: %s", gi.gameTag, dlErr.c_str());
            }
            if (!sameIdentity) {
                showMessageAndWait(title, i18n::get(StrKey::DevSyncSyncNoIdentity));
                std::remove(tmpPath.c_str());
            } else {
                // 2026-09-19: la sola data di modifica del file NON dice chi ha
                // davvero piu' progressi -- una copia via USB, un semplice
                // caricamento in un emulatore, o un orologio di sistema sballato
                // bastano a confonderla, e su questi due save (stesso allenatore,
                // appena verificato sopra) la differenza reale che conta e'
                // quanto si e' giocato. localProbe/remoteProbe sono gia' caricati
                // per il controllo identita': stesso costo di rete, nessun
                // download in piu'.
                // Priorita': 1) tempo di gioco (solo GBA per ora, vedi
                // SaveFile::playTimeSeconds) 2) Pokedex catturati (copre anche
                // GB/GBC/NDS, vedi Pokedex::getDexStatus) 3) mtime del file, come
                // ultima spiaggia quando nessuno dei due segnali e' disponibile o
                // i due save risultano identici su entrambi.
                long localPt = localProbe.playTimeSeconds();
                long remotePt = remoteProbe.playTimeSeconds();
                Pokedex::DexStatus localDex = Pokedex::getDexStatus(localProbe);
                Pokedex::DexStatus remoteDex = Pokedex::getDexStatus(remoteProbe);
                struct stat st;
                long long localModified = 0;
                if (stat(switchLocalPath.c_str(), &st) == 0) localModified = (long long)st.st_mtime;
                bool remoteNewer = false;
                bool alreadySynced = false;
                std::string howDecided;
                const char* criterionKey = nullptr;
                if (localPt >= 0 && remotePt >= 0 && localPt != remotePt) {
                    remoteNewer = remotePt > localPt;
                    howDecided = "playtime";
                    criterionKey = StrKey::DevSyncCriterionPlaytime;
                } else if (localDex.supported && remoteDex.supported && localDex.caught != remoteDex.caught) {
                    remoteNewer = remoteDex.caught > localDex.caught;
                    howDecided = "dex";
                    criterionKey = StrKey::DevSyncCriterionDex;
                } else if (localPt >= 0 && remotePt >= 0 && localDex.supported && remoteDex.supported) {
                    // Stesso tempo di gioco E stessa Pokedex catturata su
                    // entrambi i lati: sono davvero identici, il mtime non
                    // serve (e sarebbe pure fuorviante -- un save appena
                    // inviato al dispositivo remoto prende la data di invio
                    // ed e' sempre "piu' recente" anche senza alcun
                    // progresso reale).
                    alreadySynced = true;
                    howDecided = "identical";
                } else {
                    remoteNewer = c.remoteSaveModifiedUnix > localModified;
                    howDecided = "mtime";
                    criterionKey = StrKey::DevSyncCriterionMtime;
                }
                DebugLog::line("remote sync: sincronizza direzione=%s per %s (local pt=%ld dex=%d, remote pt=%ld dex=%d)",
                               howDecided.c_str(), gi.gameTag, localPt, localDex.caught, remotePt, remoteDex.caught);

                SyncSideInfo localInfo, remoteInfo;
                localInfo.trainer = localOt;
                localInfo.playTimeSeconds = localPt;
                localInfo.dexCaught = localDex.caught;
                localInfo.dexTotal = localDex.total;
                localInfo.dexSupported = localDex.supported;
                localInfo.modifiedUnix = localModified;
                remoteInfo.trainer = remoteProbe.dsOtName();
                remoteInfo.playTimeSeconds = remotePt;
                remoteInfo.dexCaught = remoteDex.caught;
                remoteInfo.dexTotal = remoteDex.total;
                remoteInfo.dexSupported = remoteDex.supported;
                remoteInfo.modifiedUnix = c.remoteSaveModifiedUnix;

                if (alreadySynced) {
                    // Stessi due riquadri della conferma normale (colpo
                    // d'occhio coerente), ma solo per mostrare "=" -- A/B
                    // chiudono senza fare nulla, non c'e' nessun trasferimento.
                    showSyncCompareDialog(gi.displayName, localInfo, remoteInfo, false, nullptr, true);
                } else if (showSyncCompareDialog(gi.displayName, localInfo, remoteInfo, remoteNewer, criterionKey)) {
                    if (remoteNewer) {
                        // Usa copia già scaricata (tmpPath) — evita seconda richiesta di rete
                        // e soprattutto non confrontare più dopo: il mtime locale va sovrascritto ora.
                        // Save Switch nativo: scrivi nel mount nativo (mai su "save:/..." diretto,
                        // non montato qui), stesso helper usato da doDownload piu' sopra.
                        if (c.localPath.rfind("save:/", 0) == 0) {
                            bool okNative = writeNativeSwitchSave(tmpPath, c.type);
                            if (okNative) received++; else failed++;
                            DebugLog::line("remote sync: sincronizza (save nativo, da verifica gia' scaricata) %s (%s)",
                                           gi.gameTag, okNative ? "OK" : "FALLITO");
                        } else {
                            copyLocalAsReceived(tmpPath, c.localPath);
                        }
                    } else {
                        bool ok = doUpload(switchLocalPath, remoteTargetPath);
                        if (ok && !c.hasRemoteRom) {
                            std::string localRom = findLocalRom(c.localPath, c.type);
                            if (!localRom.empty()) {
                                size_t dot = localRom.find_last_of('.');
                                std::string ext = (dot == std::string::npos) ? ".gba" : localRom.substr(dot);
                                std::string romBase = c.remoteRomBaseName.empty() ? std::string(gi.gameTag) : c.remoteRomBaseName;
                                for (char& ch : romBase) if (ch == '/' || ch == '\\') ch = '_';
                                std::string remoteRomPath = c.remoteDir + romBase + ext;
                                std::string romErr;
                                if (remoteSyncUpload(host, token, localRom, remoteRomPath, romErr))
                                    DebugLog::line("remote sync: ROM sincronizzata %s -> %s", localRom.c_str(), remoteRomPath.c_str());
                            }
                        }
                    }
                    didSomething = true;
                }
                std::remove(tmpPath.c_str());
                // Nota: playtime/dex/mtime sopra sono tutti letti PRIMA del
                // transfer (localProbe/localModified originali) -- dopo il
                // transfer il file locale ha mtime = now, non va mai riletto
                // per decisioni nello stesso giro.
            }
        }
    }

    // Summary per singola azione: non mostrare popup "inviato/saltati" se l'utente ha
    // appena premuto B per annullare — con B deve tornare subito alla lista
    // giochi da sincronizzare (non uscire dalla dock), senza spam. Logga solo,
    // mostra solo se fallito.
    skipped = didSomething ? 0 : 1;
    syncProblem_ = (failed > 0);
    if (failed > 0) {
        showMessageAndWait(title, i18n::fmt(StrKey::DevSyncFlowSummary, std::to_string(sent), std::to_string(received), std::to_string(skipped), std::to_string(failed)));
    }
    DebugLog::line("remote sync: flusso completato su %s (inviati=%d ricevuti=%d saltati=%d falliti=%d)",
                   host.c_str(), sent, received, skipped, failed);
    // Ripulisci il tmp del save Switch nativo risolto sopra (se creato) --
    // mai lasciato sul dispositivo dopo che il flusso e' terminato, come
    // ogni altro tmp di questa funzione.
    if (!switchSaveRealPath.empty()) std::remove(switchSaveRealPath.c_str());

    // Si torna alla lista (vedi while(true) sopra): i dati del candidato appena
    // usato (hasLocal/hasRemoteSave/mtime) sono adesso vecchi se l'azione ha
    // scritto qualcosa (es. "Ricevi" crea il locale, "Sincronizza" puo'
    // aggiornare uno dei due lati) -- senza un refresh i bottoni Invia/Ricevi
    // /Sincronizza della prossima selezione userebbero stato pre-azione. Se il
    // refresh fallisce (rete a singhiozzo) tiene la lista precedente piuttosto
    // che svuotarla e forzare un'uscita non richiesta.
    if (didSomething) {
        std::string refreshErr;
        std::vector<SyncCandidate> refreshed;
        if (!runWithConnecting([&]() {
                refreshed = remoteSyncBuildCandidates(host, token, localGames, refreshErr, tmpDir);
            })) {
            DebugLog::line("remote sync: refresh candidati annullato (B), tengo la lista precedente");
        } else if (!refreshed.empty()) {
            candidates = refreshed;
        } else {
            DebugLog::line("remote sync: refresh candidati fallito dopo l'azione: %s", refreshErr.c_str());
        }
    }
    } // while(true) -- torna alla lista giochi, vedi commento sopra il picker
}

// --- Box Remoto: apre save gia' presenti sul dispositivo remoto dentro lo
// stesso selettore giochi/banca locale. Il save scelto si scarica in un
// file temporaneo che si comporta come un ImportedGame qualunque (stessa
// UI::selectGame(), stesso bank/edit di sempre); in uscita dal gioco (non
// dal box) UI::returnToGameSelector() chiede conferma e rispedisce il file
// al dispositivo remoto solo se e' stato davvero modificato.

void UI::openRemoteBox() {
    std::string title = i18n::get(StrKey::RemoteBoxTitle);
    bool netReady = false;
    if (!runWithConnecting([&]() { netReady = updateNetEnsureReady(); })) return;
    if (!netReady) {
        showMessageAndWait(title, i18n::get(StrKey::SendLogNetOff));
        return;
    }
    if (isDualBankMode()) {
        showMessageAndWait(title, i18n::get(StrKey::RemoteBoxNotInDualMode));
        return;
    }

    std::string host, user, pass, token;
    if (!remoteSyncEnsureLogin(title, host, user, pass, token))
        return;

    // Stesso motivo di remoteSyncTestRow() sopra: tiene "montato" il device
    // per icona barra di stato/dock anche qui (in pratica il Box Remoto e'
    // raggiungibile solo quando gia' visibile, ma un token rinnovato da
    // remoteSyncEnsureLogin() va comunque ripubblicato).
    remoteDeviceAvailable_ = true;
    remoteDeviceHost_ = host;
    remoteDeviceToken_ = token;
    updateRemoteRole(host);

    std::vector<ImportedGame> localGames = scanImportPaths(importPaths_, autoCheckUsb_);
    // Tmp per la lettura una-tantum dell'identita' dei save remoti legacy
    // (nome senza @chiave): il box vero usa la sua cartella, sotto.
    std::string syncTmpDir = basePath_ + "remote_sync_tmp/";
    ensureDir(syncTmpDir.c_str());
    std::string buildErr;
    std::vector<SyncCandidate> candidates;
    if (!runWithConnecting([&]() {
            candidates = remoteSyncBuildCandidates(host, token, localGames, buildErr, syncTmpDir);
        }))
        return;
    if (candidates.empty()) {
        showMessageAndWait(title, i18n::get(StrKey::DevSyncNoCandidates));
        DebugLog::line("remote sync: nessun candidato su %s", host.c_str());
        return;
    }

    // Cartella per i save remoti scaricati mentre il box e' aperto -- ripulita
    // (i singoli file) alla chiusura in closeRemoteBox().
    std::string tmpDir = basePath_ + "remote_box_tmp/";
    ensureDir(tmpDir.c_str());

    remoteBoxEntries_.clear();
    std::vector<ImportedGame> boxGames;
    for (auto& c : candidates) {
        // Solo save che esistono gia' sul dispositivo remoto: il box apre
        // partite esistenti, non ne crea di nuove da una sola ROM (per
        // quello c'e' "Invia" nel flusso Invia/Ricevi/Sincronizza).
        if (!c.hasRemoteSave) continue;
        // Una sola entry per gioco (il box identifica il save attivo per
        // tipo): le varianti di ALTRI giocatori restano fuori. Si
        // raggiungono dal flusso "Ricevi" con conferma esplicita.
        if (!c.playerIsLocal) {
            DebugLog::line("box remoto: %s di '%s' non e' di questo giocatore, salto",
                           gameInfo(c.type).gameTag, c.playerLabel.c_str());
            continue;
        }
        // B fra un download e l'altro (stesso sondaggio del piano bulk):
        // su WiFi instabile ognuno puo' prendere 8s di timeout.
        if (bulkCancelPressed()) {
            DebugLog::line("box remoto: download interrotti (B), apro con %d save", (int)boxGames.size());
            break;
        }
        const GameInfo& gi = gameInfo(c.type);
        // Un tmp per CANDIDATO, non per gioco: con piu' giocatori sullo
        // stesso gioco le righe condividono il gameTag e si
        // sovrascriverebbero il file temporaneo a vicenda.
        std::string tmpPath = tmpDir + gi.gameTag + "_" +
                              (c.playerKey.empty() ? std::string("legacy") : c.playerKey) +
                              "_box.tmp";
        std::string dlErr;
        if (!remoteSyncDownload(host, token, c.remoteSavePath, tmpPath, dlErr)) {
            DebugLog::line("box remoto: download fallito per %s: %s", gi.gameTag, dlErr.c_str());
            continue;
        }
        RemoteBoxEntry entry;
        entry.type = c.type;
        entry.tmpPath = tmpPath;
        entry.host = host;
        entry.token = token;
        entry.remoteSavePath = c.remoteSavePath;
        {
            struct stat st;
            if (stat(tmpPath.c_str(), &st) == 0) {
                entry.snapSize = (long long)st.st_size;
                entry.snapMtime = (long long)st.st_mtime;
            }
        }
        remoteBoxEntries_.push_back(entry);

        ImportedGame ig;
        ig.type = c.type;
        ig.filePath = tmpPath;
        ig.sourceTag = "R36S";
        boxGames.push_back(ig);
    }

    if (boxGames.empty()) {
        showMessageAndWait(title, i18n::get(StrKey::RemoteBoxNoSaves));
        return;
    }

    // Salva lo stato locale della griglia -- si ripristina alla chiusura del
    // box (closeRemoteBox), esattamente come si trovava prima di entrare.
    savedAvailableGames_ = availableGames_;
    savedAvailableGamesNative_ = availableGamesNative_;
    savedImportedGames_ = importedGames_;

    importedGames_ = boxGames;
    availableGames_.clear();
    availableGamesNative_.clear();
    for (auto& ig : importedGames_) {
        availableGames_.push_back(ig.type);
        availableGamesNative_.push_back(0); // box remoto: sempre import
    }
    assertGamesInSync();

    remoteBoxActive_ = true;

    gameSelCursor_ = 0;
    gameSelPage_ = 0;
    selPageShown_ = 0;
    selSlide_ = 0.0f;
    galSelShown_ = -1;
    galSlide_ = 0.0f;
    gsSetFocus(GSFocus::Grid);
    showWorking(i18n::get(StrKey::LoadingGameIcons));
    loadGameIcons();
    screen_ = AppScreen::GameSelector;

    showMessageAndWait(title, i18n::fmt(StrKey::RemoteBoxEntered, std::to_string((int)boxGames.size())));
    DebugLog::line("box remoto: aperto, %d save da %s", (int)boxGames.size(), host.c_str());
}

void UI::closeRemoteBox() {
    availableGames_ = savedAvailableGames_;
    availableGamesNative_ = savedAvailableGamesNative_;
    importedGames_ = savedImportedGames_;
    savedAvailableGames_.clear();
    savedAvailableGamesNative_.clear();
    savedImportedGames_.clear();
    assertGamesInSync();

    // Save modificati (dimensione/mtime diversi dall'istantanea presa al
    // download, vedi RemoteBoxEntry) che nessuno ha ancora rispedito al
    // device remoto -- capita normalmente uscendo dal save con B, che porta
    // alla lista banche (UI::actionCancel) e NON passa da
    // UI::returnToGameSelector() a meno di usare il menu "Cambia gioco":
    // senza questo controllo, chiudere il box li scartava in silenzio (bug
    // segnalato: il save modificato viene scritto in locale correttamente,
    // solo mai rispedito -- "i pokemon inviati non appaiono poi nel
    // dispositivo"). Stessa policy di UI::returnToGameSelector(): mai un
    // invio automatico silenzioso, sempre una conferma prima -- qui
    // aggregata in un solo popup invece di uno per save.
    std::vector<size_t> pending;
    for (size_t i = 0; i < remoteBoxEntries_.size(); i++) {
        struct stat st;
        if (stat(remoteBoxEntries_[i].tmpPath.c_str(), &st) != 0) continue;
        if ((long long)st.st_size != remoteBoxEntries_[i].snapSize ||
            (long long)st.st_mtime != remoteBoxEntries_[i].snapMtime)
            pending.push_back(i);
    }
    if (!pending.empty()) {
        std::string title = i18n::get(StrKey::RemoteBoxSendTitle);
        if (showConfirmDialog(title, i18n::fmt(StrKey::RemoteBoxCloseSendBody,
                                               std::to_string(pending.size())))) {
            int sent = 0, failed = 0;
            for (size_t idx : pending) {
                auto& e = remoteBoxEntries_[idx];
                std::string upErr;
                if (remoteSyncUpload(e.host, e.token, e.tmpPath, e.remoteSavePath, upErr)) {
                    sent++;
                    DebugLog::line("box remoto: invio OK alla chiusura (%s)", e.tmpPath.c_str());
                } else {
                    failed++;
                    DebugLog::line("box remoto: invio FALLITO alla chiusura (%s): %s",
                                   e.tmpPath.c_str(), upErr.c_str());
                }
            }
            showMessageAndWait(title, i18n::fmt(StrKey::RemoteBoxCloseSendResult,
                                                std::to_string(sent), std::to_string(failed)));
        } else {
            DebugLog::line("box remoto: invio alla chiusura rifiutato dall'utente (%d save), modifiche solo locali",
                           (int)pending.size());
        }
    }

    for (auto& e : remoteBoxEntries_)
        std::remove(e.tmpPath.c_str());
    remoteBoxEntries_.clear();
    remoteBoxActive_ = false;

    gameSelCursor_ = 0;
    gameSelPage_ = 0;
    selPageShown_ = 0;
    selSlide_ = 0.0f;
    galSelShown_ = -1;
    galSlide_ = 0.0f;
    gsSetFocus(GSFocus::Grid);
    showWorking(i18n::get(StrKey::LoadingGameIcons));
    loadGameIcons();

    DebugLog::line("box remoto: chiuso, ripristinata lista locale");
}
