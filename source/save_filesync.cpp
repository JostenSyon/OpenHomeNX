// Vedi save_filesync.h. Solo standard C++/POSIX: dirent, stat, stdio.
// Regole:
// - Coppie(dir ROM, dir RA) fisse per ora: /roms/{gba,gbc,gb} solo livello
//   superiore (subdir saltate e loggate), dest = <raDir>/<sistema>/ (layout
//   osservato su .33: saves/gba/..., sort_savefiles_by_core_name="true").
// - Estensioni .srm/.sav (case-insensitive), tutto il resto ignorato.
// - Syncdue-direzioni "stile cartelle": copia del piu' recente su quello piu'
//   vecchio, nessuna cancellazione. Contenuti identici -> no-op.
// - Copia atomica: prima dest + ".ohx-tmp" poi rename; fallita -> temp
//   rimossa, il file gia' presente resta com'era.
// - Ogni decisione passa da DebugLog::line (fase osservazione richiesta).
#include "save_filesync.h"

#ifdef OH_LINUX
#include "retroarch_cfg.h"
#include "platform_env.h"
#include "debug_log.h"
#include "md5.h"

#include <cstdio>
#include <cstring>
#include <cerrno>
#include <string>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct SaveFileRef {
    std::string dir;      // cartella ROM di partenza (con trailing '/')
    std::string name;     // nome file
    std::string full;     // path completo
    struct stat st;
};

std::string basename(std::string p) {
    while (!p.empty() && p.back() == '/') p.pop_back();
    size_t pos = p.find_last_of('/');
    return pos == std::string::npos ? p : p.substr(pos + 1);
}

std::string lowerExt(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return "";
    std::string e = name.substr(dot + 1);
    for (auto& c : e)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return e;
}

bool isSaveExt(const std::string& name) {
    std::string e = lowerExt(name);
    return e == "srm" || e == "sav";
}

bool statRegular(const std::string& path, struct stat& st) {
    if (::stat(path.c_str(), &st) != 0) return false;
    return S_ISREG(st.st_mode);
}

bool listSaves(const std::string& dir, std::vector<SaveFileRef>& out, int& skippedSubdirs) {
    DIR* d = ::opendir(dir.c_str());
    if (!d) {
        DebugLog::line("save sync: %s -> opendir fallito (errno=%d)", dir.c_str(), errno);
        return false;
    }
    struct dirent* e;
    while ((e = ::readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        std::string name = e->d_name;
        std::string full = dir + name;
        struct stat st;
        if (::stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            skippedSubdirs++;
            continue;
        }
        if (!S_ISREG(st.st_mode) || !isSaveExt(name)) continue;
        // .ohx-tmp: residui di copia fallita, non partecipano mai.
        if (name.size() > 8 && name.rfind(".ohx-tmp") == name.size() - 8) continue;
        SaveFileRef ref;
        ref.dir = dir;
        ref.name = name;
        ref.full = full;
        ref.st = st;
        out.push_back(std::move(ref));
    }
    ::closedir(d);
    return true;
}

// MDM5 streaming e' evitato: i save sono piccoli (max ~512KB), lettura intera.
bool md5File(const std::string& path, uint8_t out[16]) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    bool ok = false;
    if (n > 0) {
        std::vector<uint8_t> buf((size_t)n);
        if (std::fread(buf.data(), 1, buf.size(), f) == buf.size()) {
            MD5::hash(buf.data(), buf.size(), out);
            ok = true;
        }
    }
    std::fclose(f);
    return ok;
}

bool filesIdentical(const std::string& a, const std::string& b, const struct stat& sa,
                    const struct stat& sb) {
    if (sa.st_size != sb.st_size) return false;
    uint8_t ha[16], hb[16];
    if (!md5File(a, ha) || !md5File(b, hb)) return false;
    return std::memcmp(ha, hb, 16) == 0;
}

// Copia a + rename, con read-back: ritorna false SENZA toccare il destino
// precedente gia' presente (il temp viene rimosso).
bool copyAtomic(const std::string& src, const std::string& dst) {
    struct stat ss;
    if (!statRegular(src, ss)) return false;
    std::string tmp = dst + ".ohx-tmp";
    FILE* in = std::fopen(src.c_str(), "rb");
    if (!in) {
        DebugLog::line("save sync: copia fallita, apertura %s (errno=%d)", src.c_str(), errno);
        return false;
    }
    FILE* out = std::fopen(tmp.c_str(), "wb");
    if (!out) {
        DebugLog::line("save sync: copia fallita, creazione %s (errno=%d)", tmp.c_str(), errno);
        std::fclose(in);
        return false;
    }
    char buf[64 * 1024];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof(buf), in)) > 0)
        if (std::fwrite(buf, 1, r, out) != r) {
            DebugLog::line("save sync: scrittura fallita su %s (errno=%d)", tmp.c_str(), errno);
            std::fclose(out);
            std::fclose(in);
            ::remove(tmp.c_str());
            return false;
        }
    std::fclose(in);
    // Read-back: byte contati = byte scritti, hash uguale.
    struct stat ts;
    if (std::fflush(out) != 0 || ::stat(tmp.c_str(), &ts) != 0 ||
        (size_t)ts.st_size != (size_t)ss.st_size) {
        DebugLog::line("save sync: read-back dimensione ko su %s (%lld vs %lld)", tmp.c_str(),
                       (long long)ts.st_size, (long long)ss.st_size);
        std::fclose(out);
        ::remove(tmp.c_str());
        return false;
    }
    uint8_t hs[16], ht[16];
    std::fclose(out); // chiuso prima dell'hash: flush garantito dal close
    if (!md5File(tmp, ht) || !md5File(src, hs) || std::memcmp(hs, ht, 16) != 0) {
        DebugLog::line("save sync: read-back hash ko su %s", tmp.c_str());
        ::remove(tmp.c_str());
        return false;
    }
    if (::rename(tmp.c_str(), dst.c_str()) != 0) {
        DebugLog::line("save sync: rename fallito %s -> %s (errno=%d)", tmp.c_str(), dst.c_str(),
                       errno);
        ::remove(tmp.c_str());
        return false;
    }
    return true;
}

bool ensureDir(const std::string& path) {
    struct stat st;
    if (::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true;
    return ::mkdir(path.c_str(), 0755) == 0;
}

} // namespace

void syncRomsSavesToRetroarch() {
    // ZyperOS: i save vivono solo in Saves/ (piatta, tutti i sistemi): non c'e'
    // una seconda sede da riallineare e la direzione "solo RA" copierebbe i
    // save di ogni sistema dentro ogni cartella ROM. Niente da fare.
    if (PlatformEnv::isZyperOS()) {
        DebugLog::line("save sync: ZyperOS, save solo in Saves/: no-op");
        return;
    }
    std::string raDir = retroarchSaveDir();
    if (raDir.empty()) {
        DebugLog::line("save sync: savefile_directory non impostata, save accanto alle ROM: no-op");
        return;
    }
    static const char* kSystems[] = {"gba", "gbc", "gb"};
    for (const char* sys : kSystems) {
        std::string romDir = PlatformEnv::romDirForSys(sys);
        std::string raSub = retroarchSaveDirForSys(sys); // layout osservato: saves/gba/...
        char hosts[256];
        std::snprintf(hosts, sizeof(hosts), "save sync: sistema %s: rom=%s ra=%s", sys,
                      romDir.c_str(), raSub.c_str());
        DebugLog::line("%s", hosts);
        if (!ensureDir(raSub)) {
            DebugLog::line("save sync: mkdir %s fallita (errno=%d), salto %s", raSub.c_str(),
                           errno, sys);
            continue;
        }
        std::vector<SaveFileRef> romSaves, raSaves;
        int skipped = 0;
        if (!listSaves(romDir, romSaves, skipped)) continue;
        if (skipped > 0)
            DebugLog::line("save sync: %s -> %d subdir saltate (solo livello superiore)",
                           romDir.c_str(), skipped);
        int skippedRa = 0;
        listSaves(raSub, raSaves, skippedRa);
        for (const auto& src : romSaves) {
            std::string dst = raSub + src.name;
            struct stat dstSt;
            bool dstExists = statRegular(dst, dstSt);
            if (!dstExists) {
                bool ok = copyAtomic(src.full, dst);
                DebugLog::line("save sync: %s -> copiato in %s (%lld byte, %s)", src.name.c_str(),
                               dst.c_str(), (long long)src.st.st_size, ok ? "ok" : "FALLITO");
                continue;
            }
            if (filesIdentical(src.full, dst, src.st, dstSt)) {
                DebugLog::line("save sync: %s -> identico (skip)", src.name.c_str());
                continue;
            }
            time_t tSrc = src.st.st_mtime, tDst = dstSt.st_mtime;
            if (tSrc > tDst) {
                bool ok = copyAtomic(src.full, dst);
                DebugLog::line("save sync: %s -> rom piu' recente (%ld > %ld), copiato rom->ra %s (%s)",
                               src.name.c_str(), (long)tSrc, (long)tDst, dst.c_str(),
                               ok ? "ok" : "FALLITO");
            } else if (tDst > tSrc) {
                DebugLog::line(
                    "save sync: %s -> ra piu' recente (%ld > %ld), copio ra->rom",
                    src.name.c_str(), (long)tDst, (long)tSrc);
                bool ok = copyAtomic(dst, src.full);
                DebugLog::line("save sync: %s -> ra->rom %s (%s)", src.name.c_str(), src.full.c_str(),
                               ok ? "ok" : "FALLITO");
            } else {
                // mtime uguale, contenuto diverso: RA e' la sede canonica
                // (dove scrive l'emulatore attivo), resta quella. Da log.
                DebugLog::line("save sync: %s -> divergenza con mtime uguale, RA resta canonica",
                               src.name.c_str());
            }
        }
        // Direzione inversa pura: save presenti solo in RA (mai visti sul lato ROM).
        for (const auto& src : raSaves) {
            std::string dst = romDir + src.name;
            struct stat dstSt;
            if (!statRegular(dst, dstSt)) {
                bool ok = copyAtomic(src.full, dst);
                DebugLog::line("save sync: %s (solo RA) -> copiato in %s (%s)", src.name.c_str(),
                               dst.c_str(), ok ? "ok" : "FALLITO");
            }
        }
    }
}

#endif // OH_LINUX
