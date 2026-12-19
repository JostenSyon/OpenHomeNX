#include "ui.h"
#include <cstdlib>
#include "ui_util.h"
#include "i18n.h"
#include "platform_env.h"
#include "crypto_engine.h"
#include "debug_log.h"
#include "nro_version.h"
#include "app_version.h"
#include "update_net.h"
#include "remote_sync.h"
#include "forwarder.h"
#include "settings_cfg.h"
#include "emulator.h"
#include "trade_evo.h"
#include "boxart.h"
#include "job.h"
#include "rominfo.h"
#include "pokedex.h"
#include "string_utils.h"
#include "mdns.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#ifdef OH_LINUX
#include <unistd.h>
#include <sys/wait.h>
#endif
#ifdef OH_USB_UPDATE
#include <usbhsfs.h>
#endif


// URL update via mDNS (role=="update", pubblicato da tools/serve_upload.py /
// release.sh serve o dall'hub con --dist): retry quando l'URL custom salvata
// fallisce (IP DHCP cambiato). Query con doppio giro condiviso su worker +
// modale cancellabile (prima: singola query bloccante ~2s senza B).
std::string UI::firstUpdateServerUrlCancel(bool& cancelled) {
    cancelled = false;
    MdnsOhnxResult found[MDNS_MAX_RESULTS];
    int n = -1;
    BackgroundJob job;
    auto worker = [&](BackgroundJob&) {
        n = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2000, nullptr);
    };
    if (!job.start(worker)) {
        DebugLog::line("update: mdns worker non partito, query sincrona");
        n = mdnsQueryOhnxRetry(found, MDNS_MAX_RESULTS, 2000, nullptr);
    } else {
        bool cancel = false;
        pumpJobCancel(job, cancel, i18n::fmt(StrKey::UpdateContacting, "mDNS"));
        if (cancel) {
            DebugLog::line("update: ricerca server mDNS annullata (B)");
            cancelled = true;
            return "";
        }
    }
    for (int i = 0; i < n; i++)
        if (std::string(found[i].role).find("update") != std::string::npos)
            return "http://" + std::string(found[i].ip) + ":" + std::to_string(found[i].port);
    return "";
}

// update.cfg accanto all'NRO (o in sdmc:/switch/OpenHomeNX/). Righe key=value:
//   url=http://192.168.1.50:8000            (radice con latest.json + il .nro)
//   token=<PAT>                             (solo repo privati, header Bearer)
//   auto=1                                  (check update in parallelo al boot)
//   channel=stable|beta                     (canale update, default stable)
// Senza `url=` il check update usa le GitHub releases pubbliche
// (githubReleasesUrl sotto); Send log/save richiedono comunque `url=`
// (GitHub non riceve upload).
// REGOLA HOME (bug 2026-09-12): url+channel+backup vivono in UN solo file,
// quello con url= (attivo o .off che sia). Scrivere altrove crea un'esca
// che lo switch GitHub/Custom sovrascrive perdendo l'url per sempre.
// Etichetta corta per la sorgente update nei popup: l'URL intero sborda
// dalle card (github.../download = 60+ caratteri). Il fetch usa sempre
// l'URL completo, qui solo display.
static std::string updateSourceLabel(const std::string& url) {    auto gh = url.find("github.com/");
    if (gh != std::string::npos) {
        std::string rest = url.substr(gh + 11);
        auto slash = rest.find('/');
        if (slash != std::string::npos) {
            std::string repo = rest.substr(slash + 1);
            auto end = repo.find('/');
            if (end != std::string::npos) repo = repo.substr(0, end);
            return "GitHub (" + rest.substr(0, slash) + "/" + repo + ")";
        }
        return "GitHub";
    }
    std::string h = url;
    auto proto = h.find("://");
    if (proto != std::string::npos) h = h.substr(proto + 3);
    auto slash = h.find('/');
    if (slash != std::string::npos) h = h.substr(0, slash);
    if (!h.empty() && h.size() <= 48) return "Rete locale (" + h + ")";
    const std::string& t = h.empty() ? url : h;
    return t.size() <= 48 ? t : "..." + t.substr(t.size() - 45);
}
// Spazio per update Switch: download (19MB) + staging .new (19MB) vivono
// insieme per un attimo — sotto soglia il download e' tempo buttato (e la
// copia fallisce dopo). Mostra il motivo, mai un no-op muto.
bool UI::checkUpdateSpace() {
#ifdef OH_LINUX
    return true;
#else
    constexpr long long NEED = 40LL * 1024 * 1024;
    struct statvfs vfs;
    long long freeBytes = -1;
    if (statvfs("sdmc:/", &vfs) == 0)
        freeBytes = (long long)vfs.f_bavail * vfs.f_bsize;
    if (freeBytes >= 0 && freeBytes < NEED) {
        DebugLog::line("update: spazio insufficiente (%lld MB < 40), non scarico", freeBytes / (1024 * 1024));
        showMessageAndWait(i18n::get(StrKey::UpdateTitle),
            i18n::fmt(StrKey::UpdateNoSpace, formatSize((size_t)freeBytes), formatSize((size_t)NEED)));
        return false;
    }
    return true;
#endif
}

#ifndef OH_LINUX
// Sostituzione in-place del .nro IN USO. Tecnica da pkHouse
// (source/update.cpp, funzione overwriteFile): fopen("wb") sul file in uso
// fallisce a meta' (truncate = EIO) lasciando l'eseguibile corrotto —
// crash visto dal vivo. Invece:
//  1. backup del corrente (lettura sicura, mai scrittura sul file in uso);
//  2. romfsExit: la RomFS e' montata dal nostro stesso file e blocca la
//     scrittura (0xE02); romfsInit subito dopo, in ogni caso;
//  3. scrittura via API FS native: create (ok se esiste) + open-write +
//     setSize (copre anche build piu' piccole, niente coda) + commit;
//  4. rilettura versione dal file: se non verifica, rollback dal backup.
// Mai calling draw/asset nuovi fra romfsExit e romfsInit (solo showWorking
// con texture gia' in RAM, come fa il chiamante).
static bool overwriteRunningNro(const std::string& src, const std::string& dst,
                                const std::string& wantedVer, std::string& err) {
    std::string backup = dst + ".backup";
    std::remove(backup.c_str());
    if (!copyFileTo(dst, backup)) {
        err = "backup del corrente fallito";
        return false;
    }
    auto rollback = [&]() {
        // Ripristino best-effort con la stessa via nativa; il backup resta
        // se fallisce pure questo (meglio un file in piu' che uno in meno).
        FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
        if (!sd) return;
        std::string bp = backup, dp = dst;
        auto strip = [](std::string& p) {
            size_t c = p.find(':');
            if (c != std::string::npos) p.erase(0, c + 1);
        };
        strip(bp);
        strip(dp);
        FILE* in = std::fopen(backup.c_str(), "rb");
        if (!in) return;
        fseek(in, 0, SEEK_END);
        long total = ftell(in);
        rewind(in);
        bool ok = total > 0;
        FsFile file{};
        if (ok && R_FAILED(fsFsOpenFile(sd, dp.c_str(), FsOpenMode_Write, &file))) ok = false;
        if (ok && R_FAILED(fsFileSetSize(&file, total))) ok = false;
        std::vector<char> buf(65536);
        s64 off = 0;
        while (ok && off < total) {
            size_t got = fread(buf.data(), 1, buf.size(), in);
            if (got == 0) { ok = false; break; }
            if (R_FAILED(fsFileWrite(&file, off, buf.data(), got, FsWriteOption_None))) { ok = false; break; }
            off += (s64)got;
        }
        fsFileClose(&file);
        std::fclose(in);
        if (ok) fsFsCommit(sd);
    };

    // Scrittura nativa del nuovo build sopra il corrente.
    bool written = false;
    std::string why;
    romfsExit();
    {
        FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
        FILE* in = sd ? std::fopen(src.c_str(), "rb") : nullptr;
        long total = 0;
        if (in) {
            fseek(in, 0, SEEK_END);
            total = ftell(in);
            rewind(in);
        }
        std::string dp = dst;
        size_t c = dp.find(':');
        if (c != std::string::npos) dp.erase(0, c + 1);
        FsFile file{};
        bool ok = sd && in && total > 0;
        if (ok && R_FAILED(fsFsCreateFile(sd, dp.c_str(), (s64)total, 0))) {
            // Esiste gia': normale, si prosegue (create fallisce, non e' errore).
        }
        if (ok && R_FAILED(fsFsOpenFile(sd, dp.c_str(), FsOpenMode_Write, &file))) {
            ok = false;
            why = "apertura in scrittura fallita";
        }
        if (ok && R_FAILED(fsFileSetSize(&file, (s64)total))) {
            ok = false;
            why = "set size fallito";
        }
        std::vector<char> buf(65536);
        s64 off = 0;
        while (ok && off < total) {
            size_t got = fread(buf.data(), 1, buf.size(), in);
            if (got == 0) { ok = false; why = "lettura sorgente fallita"; break; }
            Result wrc = fsFileWrite(&file, off, buf.data(), got, FsWriteOption_None);
            if (R_FAILED(wrc)) { ok = false; why = "scrittura fallita"; break; }
            off += (s64)got;
        }
        fsFileClose(&file);
        if (in) std::fclose(in);
        if (ok && R_FAILED(fsFsCommit(sd))) {
            ok = false;
            why = "commit SD fallito";
        }
        written = ok;
        if (!ok && why.empty()) why = "sconosciuto";
    }
    romfsInit();
    if (!written) {
        DebugLog::line("update: in-place nativo FALLITO (%s), rollback", why.c_str());
        rollback();
        err = why;
        return false;
    }
    // Read-back: la versione su disco deve essere quella voluta, altrimenti
    // rollback (stessa garanzia di pkHouse).
    std::string gotVer;
    if (!readNroDisplayVersion(dst, gotVer) || compareVersionStrings(gotVer, wantedVer) != 0) {
        DebugLog::line("update: in-place verifica FALLITA (letto '%s', voluto '%s'), rollback",
                       gotVer.c_str(), wantedVer.c_str());
        rollback();
        err = "verifica post-scrittura fallita";
        return false;
    }
    std::remove(backup.c_str());
    return true;
}
#else // OH_LINUX: percorso Switch morto qui (R36S usa zip+exit42): mai in-place.
static bool overwriteRunningNro(const std::string&, const std::string&,
                                const std::string&, std::string& err) {
    err = "non supportato su Linux";
    return false;
}
#endif // !OH_LINUX

// Da qui in poi metodi UI:: (fuori da qualunque namespace).
// updateCfgPaths/fileHasKey/updateCfgHome/parseUpdateCfgFile/readUpdateCfg
// servono anche a ui_selectors.cpp/ui_backups.cpp/ui_settings.cpp dopo lo
// split, e l'anonymous namespace da solo le avrebbe rese comunque
// interne a questo file (il linkage non dipende solo da `static`).

// Cerca update.cfg/.off nelle due dir note (duplica findUpdateCfgFiles,
// che è membro UI definito più sotto e qui non visibile come free).
void updateCfgPaths(const std::string& basePath, std::string& cfg, std::string& off) {
    cfg.clear();
    off.clear();
    const std::string dirs[] = { basePath, "sdmc:/switch/OpenHomeNX/" };
    for (const auto& d : dirs) {
        struct stat st;
        if (cfg.empty() && stat((d + "update.cfg").c_str(), &st) == 0) cfg = d + "update.cfg";
        if (off.empty() && stat((d + "update.cfg.off").c_str(), &st) == 0) off = d + "update.cfg.off";
    }
}

// true se il file contiene una riga url= (anche vuota? no: chiave presente).
bool fileHasKey(const std::string& path, const std::string& want) {
    std::ifstream f(path);
    if (!f.good()) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto eq = line.find('=');
        std::string k = (eq == std::string::npos) ? line : line.substr(0, eq);
        while (!k.empty() && (k.front() == ' ' || k.front() == '\t')) k.erase(k.begin());
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        if (k == want) return true;
    }
    return false;
}

// Il file home della config (vedi REGOLA HOME sopra): quello con url=,
// attivo o spento che sia; altrimenti l'attivo; altrimenti path da creare.
std::string updateCfgHome(const std::string& basePath) {
    std::string cfg, off;
    updateCfgPaths(basePath, cfg, off);
    if (!off.empty() && fileHasKey(off, "url") && (cfg.empty() || !fileHasKey(cfg, "url")))
        return off;
    if (!cfg.empty())
        return cfg;
    if (!off.empty())
        return off;
    return basePath + "update.cfg";
}

// Parsa un file cfg in out; se keysOnlyChannel, prende solo channel
// (per l'altro file: non deve mai sovrascrivere la home).
void parseUpdateCfgFile(const std::string& path, UpdateCfg& out, bool channelOnly) {
    std::ifstream f(path);
    if (!f.good()) return;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        trim(k); trim(v);
        if (channelOnly) {
            if (k == "channel" && out.channel.empty()) out.channel = v;
            continue;
        }
        if (k == "url") out.url = v;
        else if (k == "token") out.token = v;
        else if (k == "channel") out.channel = v;
        else if (k == "backup_mb") out.backupMb = std::atol(v.c_str());
        else if (k == "backup_mb_sd") out.backupMbSd = std::atol(v.c_str());
        else if (k == "auto") out.autoOn = (v == "1" || v == "on" || v == "yes" || v == "true");
    }
}

bool readUpdateCfg(const std::string& basePath, UpdateCfg& out) {
    // Precedenza: prima il file ATTIVO per intero (solo lui decide url e
    // modalità GitHub/custom: l'url di un .off non deve mai riattivarsi da
    // solo), poi l'altro file SOLO per il channel mancante. Un'esca senza
    // url non sovrascrive mai nulla (bug 2026-09-12).
    std::string cfg, off;
    updateCfgPaths(basePath, cfg, off);
    if (!cfg.empty()) parseUpdateCfgFile(cfg, out, false);
    if (!off.empty()) {
        parseUpdateCfgFile(off, out, true); // channel: fallback se l'attivo non lo ha
        // 2026-09-19: "auto" (check aggiornamenti al boot) è una preferenza
        // dell'utente indipendente dalla sorgente (url/GitHub vs custom) --
        // ma updateCfgHome() sceglie come "home" il file con l'url quando
        // esiste (per non riattivare mai un url da un .off), quindi
        // writeUpdateCfgKey("auto", ...) in modalità GitHub finiva scritto
        // nel .off (l'unico file con url in quel momento). channelOnly sopra
        // legge SOLO channel da quel file, ignorando "auto": il toggle
        // risultava sempre bloccato su ON, mai spegnibile con sorgente
        // GitHub, perché la scrittura c'era ma la lettura non la vedeva mai.
        // Fix: se l'attivo non specifica "auto" esplicitamente, recuperalo
        // dal .off con un parse isolato (mai in "out" direttamente, per non
        // fargli sovrascrivere url/channel/token già decisi sopra).
        if (cfg.empty() || !fileHasKey(cfg, "auto")) {
            UpdateCfg offAuto;
            parseUpdateCfgFile(off, offAuto, false);
            out.autoOn = offAuto.autoOn;
        }
    }
    return !out.url.empty();
}

// Consolidate an update left as OpenHomeNX.nro.new by the previous run.
// After envSetNextLoad(.new) + restart we are executing from .new, so the
// canonical .nro is not in use and can be overwritten with a plain copy
// (a rename of the in-use file is what failed before). MUST run at every
// boot, not only when the user opens "Check for update" — otherwise .nro
// stays stale (hbmenu keeps launching the old build) and the residual
// nextLoad keeps relaunching .new, which looks like a double restart.
bool UI::finalizePendingUpdate(bool runningIsNew) {
    const std::string runningNro = basePath_ + "OpenHomeNX.nro";
    const std::string pending = runningNro + ".new";
    struct stat st;
    if (stat(pending.c_str(), &st) != 0)
        return false;                   // nothing pending

    // Giriamo dal canonico (chainload nel .new ignorato dal loader, o
    // rilancio da hbmenu): il .nro in uso NON si tocca. Su SD (FAT) la
    // sovrascrittura di un file aperto non fallisce — corrompe l'immagine
    // in esecuzione e crasha appena esegue codice paginato (visto dal vivo
    // in update). Mai copiare qui: prima pulisci un eventuale resto gia'
    // applicato (marcatore .applied: rimozione sicura sempre), poi ri-armo
    // il nextLoad e basta — il finalize vero avverra' dal boot .new.
    if (!runningIsNew) {
        const std::string appliedMarker = pending + ".applied";
        struct stat mst;
        if (stat(appliedMarker.c_str(), &mst) == 0) {
            std::remove(pending.c_str());
            std::remove(appliedMarker.c_str());
            DebugLog::line("update: resto gia' applicato (marcatore), .new rimosso dal canonico");
            return false;
        }
        DebugLog::line("update: pending presente ma giro dal canonico, niente copia (sovrascrivere l'eseguibile = crash) — re-arm nextLoad");
        if (envHasNextLoad()) envSetNextLoad(pending.c_str(), pending.c_str());
        return false;
    }

    // NOTE: never call envSetNextLoad("", "") to "clear" a pending nextLoad.
    // Setting it to an empty path makes hbloader try to chainload "" on the
    // next exit, which is the fatal-error ("ugly crash") screen the user saw.
    // And a pending nextLoad->.new is NOT consumed by chainloading (verified
    // 2026-09-08: without the bounce every exit relaunched .new) — it must be
    // overwritten with the canonical .nro, which is exactly what the bounce does.

    std::string pendVer;
    if (!readNroDisplayVersion(pending, pendVer)) {
        // NACP non leggibile: NON cancellare (era la causa di "aggiorna, riavvia,
        // ma sono ancora alla vecchia versione" — un read transitorio buttava via
        // l'update). Se il file ha una dimensione plausibile lo finalizziamo lo
        // stesso; lo scartiamo solo se è vuoto/minuscolo o se la copia fallisce.
        if (st.st_size < 1024 * 1024) {
            DebugLog::line("update: pending %s illeggibile e troppo piccolo (%lld B) -> rimuovo",
                           pending.c_str(), (long long)st.st_size);
            std::remove(pending.c_str());
            return false;
        }
        DebugLog::line("update: pending %s NACP illeggibile (%lld B) -> finalizzo comunque",
                       pending.c_str(), (long long)st.st_size);
        pendVer = "?";
        if (copyFileTo(pending, runningNro)) {
            DebugLog::line("update: finalized (blind) %s -> %s", pending.c_str(), runningNro.c_str());
            if (std::remove(pending.c_str()) != 0)
                DebugLog::line("update: .new is the running image, cleaned next boot");
            if (envHasNextLoad()) { envSetNextLoad(runningNro.c_str(), runningNro.c_str()); return true; }
            return false;
        }
        if (envHasNextLoad()) envSetNextLoad(pending.c_str(), pending.c_str());
        return false;
    }

    // Same version in canonical and pending: either a stale leftover (a previous
    // finalize succeeded but .new couldn't be deleted) or a genuine same-version
    // reinstall. Used to tell them apart via remove()-success (stale = unlink
    // works, genuine = we ARE the running .new so unlink fails) -- but that
    // depends entirely on hbloader having actually chainloaded into .new, which
    // on this forwarder is NOT reliable: verified 2026-09-28 that the exact same
    // update, retried back to back with nothing else changed, silently dropped
    // the pending build twice (remove() succeeded even though .new was never
    // applied) before finally landing on the third try.
    // sha256 alone doesn't fix it either: a deliberate reinstall of BYTE-
    // IDENTICAL content (the debug same-version-reinstall test, see sameBits
    // below) makes canonical and pending compare equal even on a fresh,
    // never-applied .new -- content can't tell "already done" from "not yet,
    // but happens to match" apart when they're defined to be the same bytes.
    // The only thing that actually distinguishes them is whether THIS
    // SPECIFIC pending file was already applied: a sentinel next to it
    // (pending + ".applied"), written right after a successful copy below and
    // always cleared before a fresh download starts (see checkForUpdate()).
    // No sentinel = never applied yet, whatever the bytes say -> must apply.
    const std::string appliedMarker = pending + ".applied";
    std::string nroVer;
    bool nroReadable = readNroDisplayVersion(runningNro, nroVer);
    if (nroReadable && nroVer == pendVer) {
        struct stat mst;
        if (stat(appliedMarker.c_str(), &mst) == 0) {
            std::remove(pending.c_str());
            std::remove(appliedMarker.c_str());
            DebugLog::line("update: canonical already v%s (marcatore presente), stale .new removed",
                           nroVer.c_str());
            return false;
        }
        DebugLog::line("update: same-version reinstall v%s, nessun marcatore -> finalizzo per davvero",
                       nroVer.c_str());
        // fall through to copyFileTo below: canonical isn't in use from here,
        // so the copy lands; the bounce + next-boot cleanup handle the rest.
    }

    if (copyFileTo(pending, runningNro)) {
        DebugLog::line("update: finalized pending %s -> %s v%s (copy)",
                       pending.c_str(), runningNro.c_str(), pendVer.c_str());
        // Try to drop the sidecar. If we ARE .new (Horizon refuses to unlink
        // the running image) it stays and the next canonical boot removes it
        // via the same-version branch above -- but only because we leave the
        // ".applied" marker here first: without it that boot has no way to
        // tell this exact leftover apart from a fresh, never-applied .new
        // that merely happens to match the canonical version string.
        if (std::remove(pending.c_str()) != 0) {
            FILE* mf = std::fopen(appliedMarker.c_str(), "wb");
            if (mf) std::fclose(mf);
            DebugLog::line("update: .new is the running image, cleaned next boot");
        } else {
            std::remove(appliedMarker.c_str()); // niente da lasciare indietro
        }
        // Bounce into the canonical .nro (now the new build) behind the
        // "Updating…" mask. This *is* a second restart, but the throw-away
        // .new boot that runs it is stripped to the bone (see main.cpp:
        // no net/USB/text-data/splash), so it's a quick flash, not a full
        // second app launch. The bounce also overwrites the stale
        // nextLoad->.new: without it every exit chainloads .new again
        // (verified 2026-09-08: exit rebooted instead of quitting).
        if (envHasNextLoad()) {
            envSetNextLoad(runningNro.c_str(), runningNro.c_str());
            return true;
        }
        return false;
    }

    // Copia fallita partendo dal boot .new (es. SD rimossa a meta'): il
    // canonico e' comunque intatto. Re-arm del nextLoad per riprovare al
    // prossimo riavvio. Keep .new.
    DebugLog::line("update: canonical %s in use, re-arming nextLoad -> %s",
                   runningNro.c_str(), pending.c_str());
    if (envHasNextLoad()) envSetNextLoad(pending.c_str(), pending.c_str());
    return false;
}

// Called from main() BEFORE net/USB/text-data/splash when OpenHomeNX.nro.new is
// present. Consolidates the update into OpenHomeNX.nro; if a bounce into the
// fresh .nro is armed, flashes the "Updating…" card and returns true so main()
// exits straight away (libnx then chainloads the nextLoad). Returns false when
// there is nothing to bounce (a stale .new was just cleared) — main() then
// continues a normal boot. Needs init() (renderer) already done.
bool UI::tryUpdateBounce(const std::string& basePath, bool runningIsNew) {
    basePath_ = basePath;
    // Card PRIMA della copia finalize (18MB a schermo nero sembravano un hang).
    showWorking(i18n::get(StrKey::UpdateUpdating));
    if (!finalizePendingUpdate(runningIsNew))
        return false;
    // finalizePendingUpdate() armed envSetNextLoad(the real .nro). Draw one
    // frame of the card so the chainload isn't a black gap, then let main exit.
    showWorking(i18n::get(StrKey::UpdateUpdating));
    SDL_Delay(150);
    return true;
}

// Prima di scaricare dalla rete, rimuove eventuali .nro stantii lasciati da
// update precedenti — SOLO file che si chiamano esattamente "OpenHomeNX.nro"
// (mai update.nro, mai l'nro in uso). Evita che un vecchio file in update/ o
// in root venga consumato/installato al posto del download fresco.
static void removeStaleLocalUpdates(const std::string& basePath, const std::string& runningNro) {
    std::vector<std::string> paths = {
        basePath + "update/OpenHomeNX.nro",
        "sdmc:/switch/OpenHomeNX/update/OpenHomeNX.nro",
        "sdmc:/OpenHomeNX.nro",
    };
    for (auto& p : paths) {
        if (p == runningNro) continue;
        auto slash = p.rfind('/');
        std::string base = (slash == std::string::npos) ? p : p.substr(slash + 1);
        if (base != "OpenHomeNX.nro") continue; // safety: solo quel basename
        if (std::remove(p.c_str()) == 0)
            DebugLog::line("update: rimosso stale %s", p.c_str());
    }
}

void UI::pumpJobCancel(BackgroundJob& job, bool& cancel, const std::string& idle) {
    std::string hint = i18n::get(StrKey::JobCancelHint);
    std::string cancelling = i18n::get(StrKey::JobCancelling);
    std::string line;
    while (!job.done()) {
        job.poll(line);
        if (!cancel) {
            std::string msg = line.empty() ? idle : line;
            size_t nl = msg.find('\n');
            if (nl != std::string::npos) msg.insert(nl, "  " + hint);
            else msg += "  " + hint;
            showWorking(msg);
        } else {
            showWorking(cancelling);
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                cancel = true;
                SDL_PushEvent(&e); // non mangiarla: la vede il loop esterno
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN &&
                       e.cbutton.button == SDL_CONTROLLER_BUTTON_A) {
                cancel = true;
            }
        }
        SDL_Delay(16);
    }
    job.join();
}

UI::NetCancelResult UI::fetchInfoCancel(const std::string& url, const std::string& token,
                                       RemoteUpdateInfo& info, std::string& err,
                                       const char* infoFile) {
    bool cancel = false;
    bool ok = false;
    BackgroundJob job;
    if (!job.start([&](BackgroundJob&) {
            ok = updateNetFetchInfo(url, token, info, err, &cancel, infoFile);
        })) {
        DebugLog::line("update: job.start fallita, fetch sincrona");
        return updateNetFetchInfo(url, token, info, err, nullptr, infoFile) ? NetCancelResult::Ok
                                                                            : NetCancelResult::Failed;
    }
    pumpJobCancel(job, cancel, i18n::fmt(StrKey::UpdateContacting, updateSourceLabel(url)));
    if (cancel) { DebugLog::line("update: fetch info annullata"); return NetCancelResult::Cancelled; }
    return ok ? NetCancelResult::Ok : NetCancelResult::Failed;
}

UI::NetCancelResult UI::fetchBetaCancel(const std::string& token,
                                       std::string& outBase, std::string& outTag, std::string& err) {
    bool cancel = false;
    bool ok = false;
    BackgroundJob job;
    if (!job.start([&](BackgroundJob&) {
            ok = updateNetFetchBetaBase("JostenSyon", "OpenHomeNX", token, outBase, outTag, err, &cancel);
        })) {
        DebugLog::line("update: job.start fallita, fetch beta sincrona");
        return updateNetFetchBetaBase("JostenSyon", "OpenHomeNX", token, outBase, outTag, err)
                   ? NetCancelResult::Ok
                   : NetCancelResult::Failed;
    }
    pumpJobCancel(job, cancel, i18n::fmt(StrKey::UpdateContacting, "GitHub beta"));
    if (cancel) { DebugLog::line("update: fetch beta annullata"); return NetCancelResult::Cancelled; }
    return ok ? NetCancelResult::Ok : NetCancelResult::Failed;
}

UI::NetCancelResult UI::downloadFileCancel(const std::string& url, const std::string& token,
                                         const std::string& dst, const std::string& sha,
                                         const std::string& ver, std::string& err) {
    // Download sempre sincrono, niente BackgroundJob per l'update Switch: il
    // thread separato introdotto il 23 settembre (job.h/BackgroundJob) rendeva
    // poco affidabile envSetNextLoad+exit sul forwarder dedicato -- prima del
    // thread il doppio riavvio funzionava sempre, dopo si bloccava a meta'
    // (nextLoad non consumato, canonico ricaricato invece di .new). Niente
    // barra di progresso annullabile qui: e' il prezzo per un update che si
    // completa sempre.
    DebugLog::line("update: download sincrono, ver=%s", ver.c_str());
    if (!updateNetDownload(url, token, dst, sha, err,
                           [this](const std::string& s){ showWorking(s); }))
        return NetCancelResult::Failed;
    return NetCancelResult::Ok;
}

#ifdef OH_LINUX
// Scompatta uno zip sopra la root (percorsi home/... o roms/... dentro
// l'archivio, secondo il formato del pacchetto). fork+exec di /usr/bin/unzip
// (presente su ArkOS/dArkOSen), niente shell.
// ZyperOS: stesso metodo di R36S Store. Si estrae in una cartella di appoggio
// sulla stessa SD e poi ogni file va al suo posto con un rename: un file NUOVO
// sostituisce quello vecchio, che resta aperto a chi lo sta usando (il binario
// in esecuzione, il launcher .sh). Mai riscrittura sul posto (ETXTBSY).
static bool moveTreeInto(const std::string& srcDir, const std::string& dstDir, std::string& err) {
    DIR* d = opendir(srcDir.c_str());
    if (!d) { err = "opendir " + srcDir; return false; }
    bool ok = true;
    while (struct dirent* e = readdir(d)) {
        std::string nm = e->d_name;
        if (nm == "." || nm == "..") continue;
        std::string src = srcDir + "/" + nm, dst = dstDir + "/" + nm;
        struct stat st;
        if (stat(src.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            mkdir(dst.c_str(), 0755); // esiste gia': va bene (exFAT ignora maiuscole)
            if (!moveTreeInto(src, dst, err)) { ok = false; break; }
        } else if (std::rename(src.c_str(), dst.c_str()) != 0) {
            err = "rename " + nm;
            ok = false;
            break;
        }
    }
    closedir(d);
    return ok;
}

static bool unzipToRoot(const std::string& zipPath, std::string& err) {
    const bool zy = PlatformEnv::isZyperOS();
    const std::string stage = "/mnt/SDCARD/.ohnx-stage";
    pid_t pid = fork();
    if (pid < 0) { err = "fork fallita"; return false; }
    if (pid == 0) {
        if (zy) {
            // pulizia di un residuo e cartella di appoggio
            std::string rmcmd = "rm -rf '" + stage + "' && mkdir -p '" + stage + "'";
            if (std::system(rmcmd.c_str()) != 0) _exit(126);
        }
        execl("/usr/bin/unzip", "unzip", "-o", "-q", zipPath.c_str(), "-d",
              zy ? stage.c_str() : "/", (char*)nullptr);
        _exit(127); // execl fallita
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        err = "unzip rc=" + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        if (zy) std::system(("rm -rf '" + stage + "'").c_str());
        return false;
    }
    if (zy) {
        bool ok = moveTreeInto(stage, "/mnt/SDCARD", err);
        std::system(("rm -rf '" + stage + "'").c_str());
        return ok;
    }
    return true;
}

// Updater R36S: manifest latest-r36s.json (stessa release GitHub, asset
// dedicato), zip scaricato con B-annulla, sha verificata dal download,
// unzip in place (binario + romfs + script, niente staleness), exit 42 per
// il rilancio dal launcher. Il binario in esecuzione non viene toccato
// finche' unzip non lo sovrascrive a freddo (inode nuovo, processo al sicuro).
bool UI::checkForUpdateR36S(const std::string& curVer) {
    UpdateCfg cfg;
    readUpdateCfg(basePath_, cfg);
    std::string netUrl;
    if (!cfg.url.empty()) {
        netUrl = cfg.url;
    } else if (cfg.channel == "beta") {
        std::string betaBase, betaTag, betaErr;
        if (!updateNetEnsureReady()) {
            showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                i18n::fmt(StrKey::UpdateNetOff, "GitHub beta"));
            return false;
        }
        NetCancelResult bfr = fetchBetaCancel(cfg.token, betaBase, betaTag, betaErr);
        if (bfr == NetCancelResult::Cancelled) return false;
        if (bfr == NetCancelResult::Failed) {
            if (betaErr == "none") {
                showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                    i18n::fmt(StrKey::UpdateBetaNone, curVer));
            } else {
                DebugLog::line("update: beta resolve fallito: %s", betaErr.c_str());
                showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                    i18n::fmt(StrKey::UpdateUnreachable, betaErr, "GitHub beta"));
            }
            return false;
        }
        netUrl = betaBase;
    } else {
        netUrl = githubReleasesUrl("JostenSyon", "OpenHomeNX");
    }
    DebugLog::line("update: r36s url=%s token=%s", netUrl.c_str(), cfg.token.empty() ? "no" : "yes");
    if (!updateNetEnsureReady()) {
        showMessageAndWait(i18n::get(StrKey::UpdateTitle),
            i18n::fmt(StrKey::UpdateNetOff, updateSourceLabel(netUrl)));
        return false;
    }
    RemoteUpdateInfo info;
    std::string err;
    NetCancelResult ifr = fetchInfoCancel(netUrl, cfg.token, info, err, "latest-r36s.json");
    DebugLog::line("update: r36s fetch primo tentativo -> %s (err=%s)",
                   ifr == NetCancelResult::Ok ? "ok" : (ifr == NetCancelResult::Cancelled ? "annullato" : "fallito"),
                   err.c_str());
    if (ifr == NetCancelResult::Cancelled) return false;
    if (ifr == NetCancelResult::Failed && !cfg.url.empty()) {
        // URL custom irraggiungibile: il caso comune e' un IP DHCP cambiato
        // da quando fu salvata (R36S non ha tastiera per corregerla a mano)
        // — riprova UNA volta via mDNS prima di arrenderti (modale
        // cancellabile, come gli altri flussi rete).
        bool mdnsCancelled = false;
        std::string mdnsUrl = firstUpdateServerUrlCancel(mdnsCancelled);
        if (mdnsCancelled) return false;
        DebugLog::line("update: r36s retry mDNS -> %s",
                       mdnsUrl.empty() ? "nessun server trovato" : mdnsUrl.c_str());
        if (!mdnsUrl.empty() && mdnsUrl != netUrl) {
            NetCancelResult ifr2 = fetchInfoCancel(mdnsUrl, cfg.token, info, err, "latest-r36s.json");
            DebugLog::line("update: r36s fetch via mDNS -> %s (err=%s)",
                           ifr2 == NetCancelResult::Ok ? "ok" : (ifr2 == NetCancelResult::Cancelled ? "annullato" : "fallito"),
                           err.c_str());
            if (ifr2 == NetCancelResult::Cancelled) return false;
            if (ifr2 != NetCancelResult::Failed) {
                netUrl = mdnsUrl;
                writeUpdateCfgUrl(basePath_, mdnsUrl); // corretta una volta, resta buona
                Settings::noteUpdateUrlOk(mdnsUrl); // storico per i miss mDNS futuri
                ifr = ifr2;
            }
        }
    }
    if (ifr == NetCancelResult::Failed) {
        DebugLog::line("update: r36s entrambi i tentativi falliti, apro editUpdateUrlSmart");
        showMessageAndWait(i18n::get(StrKey::UpdateTitle),
            i18n::fmt(StrKey::UpdateUnreachable, err, updateSourceLabel(netUrl)));
        // Ne' url salvata ne' mDNS hanno funzionato: solo ora chiedi (come
        // richiesto — mDNS prima, l'inserimento manuale come ultima spiaggia).
        editUpdateUrlSmart();
        return false;
    }
    int cmp = compareVersionStrings(info.version, curVer);
    DebugLog::line("update: r36s remoto v%s cmp=%d", info.version.c_str(), cmp);
    if (cmp > 0) {
        if (!showConfirmDialog(i18n::get(StrKey::UpdateAvailNetTitle),
                i18n::fmt(StrKey::UpdateAvailNetBody, info.version, curVer, updateSourceLabel(netUrl))))
            return false;
    } else if (cmp < 0 && DebugLog::enabled()) {
        // Downgrade esplicito (debug): come Switch, mai silenzioso.
        DebugLog::line("update: r36s downgrade remoto v%s < v%s",
            info.version.c_str(), curVer.c_str());
        if (!showConfirmDialog(i18n::get(StrKey::UpdateDowngradeTitle),
                i18n::fmt(StrKey::UpdateDowngradeBody, info.version, curVer,
                          updateSourceLabel(netUrl))))
            return false;
    } else if (cmp == 0 && DebugLog::enabled()) {
        // Reinstall stessa versione (debug): come Switch — confronta gli
        // sha live solo per dirtelo, ma chiede sempre se reinstallare.
        // (Niente regola sha qui: il manifest ha lo sha dello ZIP, il locale
        // e' il binario scompattato — mai uguali per costruzione.)
        std::string localShort = "?", remoteShort = "?";
        if (!info.sha256.empty()) {
            showWorking(i18n::fmt(StrKey::UpdateContacting, "sha…"));
            std::string local = sha256HexFile(basePath_ + "OpenHomeNX");
            localShort = local.empty() ? "?" : local.substr(0, 8);
            remoteShort = info.sha256.substr(0, 8);
            DebugLog::line("update: r36s sha local=%s remote=%.16s same=%d",
                local.empty() ? "(unreadable)" : local.c_str(),
                info.sha256.c_str(), local == info.sha256 ? 1 : 0);
        }
        if (!showConfirmDialog(i18n::get(StrKey::UpdateSameDbgTitle),
                i18n::fmt(StrKey::UpdateSameDbgBody, curVer, localShort,
                          info.version, remoteShort)))
            return false;
    } else {
        showMessageAndWait(i18n::get(StrKey::UpdateTitle),
            i18n::fmt(StrKey::UpdateLatestBody, curVer, info.version));
        return false;
    }
    const std::string dst = basePath_ + "update/OpenHomeNX-r36s.zip";
    NetCancelResult dlr = downloadFileCancel(info.nroUrl, cfg.token, dst, info.sha256, info.version, err);
    if (dlr == NetCancelResult::Cancelled) return false;
    if (dlr == NetCancelResult::Failed) {
        showMessageAndWait(i18n::get(StrKey::UpdateTitle),
            i18n::fmt(StrKey::UpdateDlFailed, err));
        return false;
    }
    showWorking(i18n::get(StrKey::UpdateUpdating));
    if (!unzipToRoot(dst, err)) {
        DebugLog::line("update: r36s unzip fallito: %s", err.c_str());
        showMessageAndWait(i18n::get(StrKey::UpdateTitle),
            i18n::fmt(StrKey::UpdateDlFailed, err));
        return false;
    }
    std::remove(dst.c_str());
    DebugLog::line("update: r36s zip v%s installato, exit 42", info.version.c_str());
    showWorking(i18n::fmt(StrKey::UpdateUpdatingTo, info.version));
    SDL_Delay(700);
    setExitCode(42);
    return true; // caller stops the loop -> main() returns 42 -> launcher rilancia
}
#endif

bool UI::checkForUpdate(bool usbOnly) {
    const std::string runningNro = basePath_ + "OpenHomeNX.nro";
    finalizePendingUpdate();
    const std::string curVer =
#ifdef APP_VERSION
        APP_VERSION;
#else
        "0.0.0";
#endif
    DebugLog::line("update: check start, running v%s, base=%s, applet=%d",
                   curVer.c_str(), basePath_.c_str(), (int)appletMode_);
#ifdef OH_LINUX
    // R36S: niente NRO locali ne' chainloader — manifest zip + unzip + exit 42.
    return checkForUpdateR36S(curVer);
#endif

    // Candidate NRO locations, checked in order. USB drives (FAT/exFAT) come
    // first when built with OH_USB_UPDATE; the SD "update/" folder always works.
    std::vector<std::string> candidates;
#ifdef OH_USB_UPDATE
    {
        // Instant check only — never wait/retry here. USB drives are handled
        // by the hotplug poll in run() (which re-scans import paths and, once
        // per session, calls this same function right after a rising edge —
        // by then the drive is already mounted, so n reflects it immediately).
        // Waiting here too used to make the manual "Check for Update" menu
        // entry slow for no reason: this menu isn't when a drive gets
        // detected, only when the user asks "is there an update", and that
        // question should answer from SD/network without a multi-second USB
        // stall (explicit user request 2026-09-05).
        u32 phys = usbHsFsGetPhysicalDeviceCount();
        u32 n = usbHsFsGetMountedDeviceCount();
        DebugLog::line("update: USB physical=%u mounted=%u", phys, n);
        if (DebugLog::enabled() && phys > 0 && n == 0)
            DebugLog::line("update: USB drive seen but no FAT volume mounted (blank MBR? reformat MBR+FAT32)");
        if (n > 0) {
            if (n > 8) n = 8;
            std::vector<UsbHsFsDevice> devs(n);
            u32 got = usbHsFsListMountedDevices(devs.data(), n);
            for (u32 i = 0; i < got; i++) {
                DebugLog::line("update: UMS[%u] name='%s' fs=%u cap=%llu",
                               i, devs[i].name, (unsigned)devs[i].fs_type,
                               (unsigned long long)devs[i].capacity);
                std::string mnt = devs[i].name; // e.g. "ums0:"
                candidates.push_back(mnt + "/OpenHomeNX.nro");
                candidates.push_back(mnt + "/switch/OpenHomeNX/OpenHomeNX.nro");
            }
        }
    }
#endif
    // Auto-check USB: solo candidati USB, niente SD e niente rete dopo.
    if (!usbOnly) {
        candidates.push_back(basePath_ + "update/OpenHomeNX.nro");
        candidates.push_back("sdmc:/switch/OpenHomeNX/update/OpenHomeNX.nro");
        // SD root (richiesta utente: butta direttamente in sdmc:/)
        candidates.push_back("sdmc:/OpenHomeNX.nro");
        candidates.push_back("sdmc:/OpenHomeNX/update.nro");
    }
    // Dedup (basePath_ è spesso già sdmc:/switch/OpenHomeNX/) e mai il file in uso.
    {
        std::vector<std::string> uniq;
        for (auto& c : candidates)
            if (c != runningNro && std::find(uniq.begin(), uniq.end(), c) == uniq.end())
                uniq.push_back(c);
        candidates.swap(uniq);
    }

    std::string foundPath, foundVer;
    int foundCmp = 0;
    for (const auto& c : candidates) {
        std::string v;
        bool ok = readNroDisplayVersion(c, v);
        int cmp = ok ? compareVersionStrings(v, curVer) : 0;
        DebugLog::line("update: try '%s' -> read=%d ver='%s' cmp=%d",
                       c.c_str(), (int)ok, ok ? v.c_str() : "", cmp);
        if (ok) {
            foundPath = c;
            foundVer = v;
            foundCmp = cmp;
            if (cmp > 0) break; // prefer newer, ma tieni anche older per prompt
        }
    }
    DebugLog::line("update: result found='%s' v%s cmp=%d",
                   foundPath.empty() ? "(none)" : foundPath.c_str(),
                   foundVer.c_str(), foundCmp);

    if (usbOnly && foundCmp <= 0) {
        // Auto-trigger su inserimento: parla solo se l'USB ha davvero un
        // update (newer). Vuoto/older/same = silenzio totale, niente rete,
        // niente dialoghi informativi.
        DebugLog::line("update: USB auto-check, nothing newer -> silent");
        return false;
    }

    // Layer 1 — sorgente di rete. Solo se nessuna build LOCALE più recente è
    // già stata trovata (una .nro locale più nuova vince senza toccare la rete).
    // URL: update.cfg `url=` se presente, altrimenti le release GitHub
    // pubbliche. Mai in modo usbOnly.
    bool fromNet = false;
    if (!usbOnly && foundCmp <= 0) {
        UpdateCfg cfg;
        readUpdateCfg(basePath_, cfg);
        std::string netUrl;
        if (!cfg.url.empty()) {
            netUrl = cfg.url; // custom vince sempre (anche in beta)
        } else if (cfg.channel == "beta") {
            // Canale beta: prima risolvi la pre-release corrente via API.
            // Mai fallback silenzioso sullo stabile: se fallisce lo dici.
            std::string betaBase, betaTag, betaErr;
            if (!updateNetEnsureReady()) {
                showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                    i18n::fmt(StrKey::UpdateNetOff, "GitHub beta"));
                return false;
            }
            NetCancelResult bfr = fetchBetaCancel(cfg.token, betaBase, betaTag, betaErr);
            if (bfr == NetCancelResult::Cancelled) return false;
            if (bfr == NetCancelResult::Failed) {
                if (betaErr == "none") {
                    showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                        i18n::fmt(StrKey::UpdateBetaNone, curVer));
                } else {
                    DebugLog::line("update: beta resolve fallito: %s", betaErr.c_str());
                    showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                        i18n::fmt(StrKey::UpdateUnreachable, betaErr, "GitHub beta"));
                }
                return false;
            }
            netUrl = betaBase;
        } else {
            netUrl = githubReleasesUrl("JostenSyon", "OpenHomeNX");
        }
        {
            DebugLog::line("update: net url=%s token=%s", netUrl.c_str(),
                           cfg.token.empty() ? "no" : "yes");
            if (!updateNetEnsureReady()) {
                DebugLog::line("update: rete non disponibile, salto Layer 1");
                showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                    i18n::fmt(StrKey::UpdateNetOff, updateSourceLabel(netUrl)));
            } else {
                RemoteUpdateInfo info;
                std::string err;
                NetCancelResult ifr = fetchInfoCancel(netUrl, cfg.token, info, err);
                if (ifr == NetCancelResult::Cancelled) return false;
                if (ifr == NetCancelResult::Failed && !cfg.url.empty()) {
                    // Stesso retry di checkForUpdateR36S: URL custom
                    // irraggiungibile, il caso comune e' un IP DHCP cambiato.
                    bool mdnsCancelled = false;
                    std::string mdnsUrl = firstUpdateServerUrlCancel(mdnsCancelled);
                    if (mdnsCancelled) return false;
                    if (!mdnsUrl.empty() && mdnsUrl != netUrl) {
                        DebugLog::line("update: url custom fallita (%s), riprovo via mDNS -> %s",
                                       err.c_str(), mdnsUrl.c_str());
                        NetCancelResult ifr2 = fetchInfoCancel(mdnsUrl, cfg.token, info, err);
                        if (ifr2 == NetCancelResult::Cancelled) return false;
                        if (ifr2 != NetCancelResult::Failed) {
                            netUrl = mdnsUrl;
                            writeUpdateCfgUrl(basePath_, mdnsUrl);
                            Settings::noteUpdateUrlOk(mdnsUrl);
                            ifr = ifr2;
                        }
                    }
                }
                if (ifr == NetCancelResult::Failed) {
                    DebugLog::line("update: fetch info fallito: %s", err.c_str());
                    showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                        i18n::fmt(StrKey::UpdateUnreachable, err, updateSourceLabel(netUrl)));
                    // Ne' url salvata ne' mDNS hanno funzionato: solo ora
                    // chiedi (swkbd, sempre disponibile su Switch).
                    editUpdateUrlSmart();
                } else {
                    int cmp = compareVersionStrings(info.version, curVer);
                    DebugLog::line("update: remoto v%s cmp=%d", info.version.c_str(), cmp);
                    if (cmp > 0) {
                        if (!showConfirmDialog(i18n::get(StrKey::UpdateAvailNetTitle),
                                i18n::fmt(StrKey::UpdateAvailNetBody, info.version, curVer, updateSourceLabel(netUrl))))
                            return false;
                        removeStaleLocalUpdates(basePath_, runningNro);
                        if (!checkUpdateSpace()) return false;
                        const std::string dst = basePath_ + "update/OpenHomeNX.nro";
                        NetCancelResult dlr = downloadFileCancel(info.nroUrl, cfg.token, dst,
                                                                info.sha256, info.version, err);
                        if (dlr == NetCancelResult::Cancelled) return false;
                        if (dlr == NetCancelResult::Failed) {
                            showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                                i18n::fmt(StrKey::UpdateDlFailed, err));
                            return false;
                        }
                        foundPath = dst;
                        foundVer = info.version;
                        foundCmp = 1;
                        fromNet = true;
                    } else if (cmp < 0) {
                        // Downgrade: la rete e piu vecchia. Mai silenzioso:
                        // solo debug offre installazione esplicita.
                        DebugLog::line("update: downgrade remoto v%s < v%s",
                            info.version.c_str(), curVer.c_str());
                        if (DebugLog::enabled()) {
                            if (!showConfirmDialog(i18n::get(StrKey::UpdateDowngradeTitle),
                                    i18n::fmt(StrKey::UpdateDowngradeBody, info.version, curVer,
                                              updateSourceLabel(netUrl))))
                                return false;
                            removeStaleLocalUpdates(basePath_, runningNro);
                            if (!checkUpdateSpace()) return false;
                            const std::string dst = basePath_ + "update/OpenHomeNX.nro";
                            NetCancelResult dlr = downloadFileCancel(info.nroUrl, cfg.token, dst,
                                                                    info.sha256, info.version, err);
                            if (dlr == NetCancelResult::Cancelled) return false;
                            if (dlr == NetCancelResult::Failed) {
                                showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                                    i18n::fmt(StrKey::UpdateDlFailed, err));
                                return false;
                            }
                            foundPath = dst;
                            foundVer = info.version;
                            foundCmp = -1;
                            fromNet = true;
                        } else {
                            showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                                i18n::fmt(StrKey::UpdateLatestBody, curVer, info.version));
                            return false;
                        }
                    } else {
                        // Stessa versione: decide lo SHA (regola debug e non).
                        // Build diverse -> reinstalla (e' il flusso dev: stessa
                        // versione, bit diversi). Stessi bit -> "gia'
                        // aggiornato" SOLO senza debug: mai download inutili
                        // per l'utente normale, ma con debug attivo la
                        // dialog di reinstall resta sempre disponibile anche
                        // a bit identici -- e' l'unico modo per forzare un
                        // redownload di test, e il fix del loop non deve
                        // togliere quella capacita' a chi sta sviluppando.
                        std::string localShort = "?", remoteShort = "?";
                        bool sameBits = true;
                        if (!info.sha256.empty()) {
                            showWorking(i18n::fmt(StrKey::UpdateContacting, "sha…"));
                            std::string local = sha256HexFile(runningNro);
                            localShort = local.empty() ? "?" : local.substr(0, 8);
                            remoteShort = info.sha256.substr(0, 8);
                            sameBits = !local.empty() && (local == info.sha256);
                            DebugLog::line("update: sha local=%s remote=%.16s same=%d",
                                local.empty() ? "(unreadable)" : local.c_str(),
                                info.sha256.c_str(), sameBits ? 1 : 0);
                        }
                        if (sameBits && !DebugLog::enabled()) {
                            showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                                i18n::fmt(StrKey::UpdateLatestBody, curVer, info.version));
                            return false;
                        } else {
                            if (showConfirmDialog(i18n::get(StrKey::UpdateSameDbgTitle),
                                    i18n::fmt(StrKey::UpdateSameDbgBody, curVer, localShort,
                                              info.version, remoteShort))) {
                                removeStaleLocalUpdates(basePath_, runningNro);
                                if (!checkUpdateSpace()) return false;
                                const std::string dst = basePath_ + "update/OpenHomeNX.nro";
                                NetCancelResult dlr = downloadFileCancel(info.nroUrl, cfg.token, dst,
                                                                        info.sha256, info.version, err);
                                if (dlr == NetCancelResult::Cancelled) return false;
                                if (dlr == NetCancelResult::Failed) {
                                    showMessageAndWait(i18n::get(StrKey::UpdateTitle),
                                        i18n::fmt(StrKey::UpdateDlFailed, err));
                                    return false;
                                }
                                foundPath = dst; foundVer = info.version; foundCmp = 0; fromNet = true;
                            } else {
                                return false;
                            }
                        }
                    }
                }
            }
        }
    }

    if (foundPath.empty()) {
        showMessageAndWait(i18n::get(StrKey::UpdateTitle),
            i18n::fmt(StrKey::UpdateNoBuildBody, curVer));
        return false;
    }

    if (fromNet) {
        // già confermato prima del download — niente doppio prompt
    } else if (foundCmp > 0) {
        if (!showConfirmDialog(i18n::get(StrKey::UpdateAvailTitle),
                i18n::fmt(StrKey::UpdateAvailBody, foundVer, curVer, foundPath)))
            return false;
    } else if (foundCmp == 0) {
        if (!showConfirmDialog(i18n::get(StrKey::UpdateSameTitle),
                i18n::fmt(StrKey::UpdateSameBody, foundVer, curVer, foundPath)))
            return false;
    } else {
        if (!showConfirmDialog(i18n::get(StrKey::UpdateDowngradeTitle),
                i18n::fmt(StrKey::UpdateDowngradeBody, foundVer, curVer, foundPath)))
            return false;
    }

    showWorking(i18n::get(StrKey::UpdateUpdating));
    const std::string tmp = runningNro + ".new";
    std::remove(tmp.c_str());
    // Marcatore "gia' applicato" di un .new precedente (vedi finalizePendingUpdate):
    // questo e' un download NUOVO, anche se i byte finiranno identici a un
    // update gia' fatto in passato (reinstall stessa versione, stesso sha) —
    // deve poter riapplicarsi, non essere scartato come "gia' visto".
    std::remove((tmp + ".applied").c_str());
    if (!copyFileTo(foundPath, tmp)) {
        // Mai muto: errno + spazio libero dicono se e' SD piena (il caso
        // comune: servono ~38MB transienti fra sorgente e .new).
        int ec = errno;
        long long freeMB = -1;
        struct statvfs vfs;
        if (statvfs("sdmc:/", &vfs) == 0)
            freeMB = (long long)vfs.f_bavail * vfs.f_bsize / (1024 * 1024);
        struct stat sst;
        long long srcBytes = (stat(foundPath.c_str(), &sst) == 0) ? (long long)sst.st_size : -1;
        DebugLog::line("update: copia %s -> %s FALLITA (errno=%d, sorgente=%lld B, liberi=%lld MB)",
                       foundPath.c_str(), tmp.c_str(), ec, srcBytes, freeMB);
        std::remove(tmp.c_str());
        showMessageAndWait(i18n::get(StrKey::UpdateTitle), i18n::get(StrKey::UpdateCopyFailed));
        return false;
    }

    // Consume-once: an update dropped somewhere on the SD (root or an update/
    // folder) is removed now that its bytes are safe in the pending .new file,
    // so it doesn't re-trigger the prompt on every boot. Never touch the
    // running NRO itself, nor files on a USB drive (external master copy).
    if (foundPath != runningNro && foundPath.rfind("sdmc:/", 0) == 0) {
        if (std::remove(foundPath.c_str()) == 0)
            DebugLog::line("update: consumed source %s (removed)", foundPath.c_str());
        else
            DebugLog::line("update: could not remove source %s", foundPath.c_str());
    }
    // NON ELIMINARE questo tentativo in-place, anche se sul forwarder fallisce
    // sempre e cade nel fallback sotto (bisect 2026-09-28, vedi e179965).
    // Via nativa pkHouse-style (backup + romfsExit + commit + verifica +
    // rollback): MAI fopen("wb") sul file in uso (truncate = EIO a meta' e
    // crash, visto dal vivo 2026-10-02).
    std::string owErr;
    if (overwriteRunningNro(tmp, runningNro, foundVer, owErr)) {
        DebugLog::line("update: overwrote %s in place -> v%s", runningNro.c_str(), foundVer.c_str());
        std::remove(tmp.c_str());
        if (envHasNextLoad()) envSetNextLoad(runningNro.c_str(), runningNro.c_str());
        // Auto-bounce, no button press: mirrors the boot-time finalize screen so
        // the whole update is a couple of "Updating…" frames, not taps.
        showWorking(i18n::fmt(StrKey::UpdateUpdatingTo, foundVer));
        SDL_Delay(700);
        return true;
    }

    // Fallback: in-place overwrite refused. Chainload the .new sidecar and let
    // the boot-time finalizePendingUpdate() consolidate .nro on the next run.
    // On a forwarder this may cost a second restart, but the update still lands.
    DebugLog::line("update: in-place overwrite of %s failed, using .new sidecar", runningNro.c_str());
    if (envHasNextLoad()) {
        envSetNextLoad(tmp.c_str(), tmp.c_str());
        DebugLog::line("update: nextLoad -> %s", tmp.c_str());
        showWorking(i18n::fmt(StrKey::UpdateUpdatingTo, foundVer));
        SDL_Delay(700);
        return true;
    }
    std::remove(runningNro.c_str());
    if (std::rename(tmp.c_str(), runningNro.c_str()) != 0) {
        showMessageAndWait(i18n::get(StrKey::UpdateTitle), i18n::get(StrKey::UpdateReplaceFailed));
        return false;
    }
    showMessageAndWait(i18n::get(StrKey::UpdateTitle), i18n::fmt(StrKey::UpdateInstalled, foundVer));
    return false;
}
