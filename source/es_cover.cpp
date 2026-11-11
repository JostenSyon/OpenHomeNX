// Vedi es_cover.h. Merge chirurgico di gamelist.xml (condiviso con le altre
// port: MAI riscritture totali, mai cancellazioni, backup pre-overwrite).
// Include: cstdio, cstring, string, sys/stat.h, unistd.h (rename/unlink).
#include "es_cover.h"

#ifdef OH_LINUX
#include "debug_log.h"
#include "path_utils.h" // romfsPath(): mai letterali "romfs:/" sparsi

#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// basePath arriva da argv[0] e il launcher lancia con "./OpenHomeNX" dopo
// cd: e' RELATIVO (tutta l'app su R36S gira CWD-relative, va bene cosi').
// Qui serve un path assoluto per risalire a /roms/ports/, quindi lo
// risolviamo localmente con getcwd: niente cambi di semantica globale.
std::string absBasePath(const std::string& basePath) {
    if (!basePath.empty() && basePath[0] == '/') return basePath;
    char cwd[4096];
    if (::getcwd(cwd, sizeof(cwd)) == nullptr) return basePath;
    std::string rel = basePath;
    while (rel.size() >= 2 && rel.compare(0, 2, "./") == 0) rel.erase(0, 2);
    if (rel == "." || rel.empty()) return std::string(cwd) + "/";
    return std::string(cwd) + "/" + rel;
}

// /roms/ports/ a partire da basePath (es. /roms/ports/openhomenx/):
// parent + "/" di una dir con trailing slash.
std::string portsRootFromBase(const std::string& basePath) {
    std::string b = basePath;
    while (b.size() > 1 && b.back() == '/') b.pop_back();
    return parentDir(b) + "/";
}

const char kImageRel[] = "images/OpenHomeNX-image.png";
const char kImageTag[] = "<image>./images/OpenHomeNX-image.png</image>";
const char kGenreTag[] = "<genre>Homebrew</genre>";
const char kRatingTag[] = "<rating>1.0</rating>"; // ES: scala 0-1, 1.0 = 5 stelle
const char kLauncher[] = "./OpenHomeNX.sh";

// Blocco <game> completo per installazioni fresche (gamelist assente o
// voce mancante): path, nome, copertina, genere, rating.
std::string ourGameBlock(const std::string& indent) {
    return indent + "<game>\n" + indent + "\t<path>" + kLauncher + "</path>\n" +
           indent + "\t<name>OpenHomeNX</name>\n" + indent + "\t" + kImageTag +
           "\n" + indent + "\t" + kGenreTag + "\n" + indent + "\t" +
           kRatingTag + "\n" + indent + "</game>\n";
}

bool readFileStr(const std::string& p, std::string& out) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    return true;
}

bool writeFileAtomic(const std::string& dst, const std::string& data) {
    // Backup per COPIA (mai rename via dell'originale): se qualunque passo
    // sotto fallisce o l'app muore nel mezzo, gamelist.xml resta al suo
    // posto. Il vecchio schema (rename a .bak PRIMA della scrittura) aveva
    // una finestra in cui il file "spariva" — visto dal vivo (bug copertine
    // ES 2026-11-11: ES mostrava tutti i port senza metadata).
    struct stat st;
    if (stat(dst.c_str(), &st) == 0) {
        std::string bak = dst + ".ohx-bak";
        if (!copyFile(dst, bak))
            return false; // senza backup non tocchiamo l'originale
    }
    std::string tmp = dst + ".ohx-tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    size_t w = std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    if (w != data.size()) {
        std::remove(tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

// Indice del blocco <game> che contiene "needle" (-1 se assente).
// Cerca <game> PRIMA del needle e </game> DOPO: ambiguita' impossibili
// perche' i blocchi non annidano.
bool locateGameBlock(const std::string& xml, size_t needle,
                     size_t& blockStart, size_t& blockEnd) {
    size_t gs = xml.rfind("<game>", needle);
    if (gs == std::string::npos) return false;
    size_t ge = xml.find("</game>", needle);
    if (ge == std::string::npos) return false;
    blockStart = gs;
    blockEnd = ge + 7; // lunghezza "</game>"
    return true;
}

} // namespace

void esCoverEnsure(const std::string& basePath) {
    // 1) Layout port: il launcher deve stare nella dir parent di basePath.
    std::string portsRoot = portsRootFromBase(absBasePath(basePath));
    if (!fileExists(portsRoot + "OpenHomeNX.sh")) {
        DebugLog::line("es cover: layout port assente (%s), skip",
                       (portsRoot + "OpenHomeNX.sh").c_str());
        return;
    }

    // 2) Immagine: copia dal romfs SOLO se manca (custom utente vince).
    std::string imgDst = portsRoot + kImageRel;
    struct stat st;
    if (stat(imgDst.c_str(), &st) != 0) {
        ensureDir(parentDir(imgDst) + "/");
        if (!copyFile(romfsPath("splash.png"), imgDst)) {
            // Non fatale: la gamelist puo' comunque andare a posto al
            // prossimo avvio; mai fallimento silenzioso -> log.
            DebugLog::line("es cover: copia splash -> %s FALLITA", imgDst.c_str());
        } else {
            DebugLog::line("es cover: splash -> %s", imgDst.c_str());
        }
    }

    // 3) Merge gamelist.xml (solo <image> mancante nella NOSTRA voce).
    std::string gl = portsRoot + "gamelist.xml";
    std::string xml;
    bool hadFile = readFileStr(gl, xml);
    if (!hadFile) {
        // Auto-recupero: se un run precedente (con il vecchio schema
        // rename-to-bak) ha lasciato gamelist.xml assente ma il backup c'e',
        // il merge parte DAL BACKUP — ricreare da zero cancellerebbe le
        // voci delle altre port.
        std::string bak = gl + ".ohx-bak";
        if (readFileStr(bak, xml)) {
            hadFile = true;
            DebugLog::line("es cover: gamelist assente, merge dal backup");
        }
    }
    if (hadFile && !xml.empty()) {
        size_t needle = xml.find(kLauncher);
        if (needle == std::string::npos) {
            // Voce nostra assente (prima installazione): append minimale
            // prima di </gameList>; tutto il resto invariato.
            size_t close = xml.find("</gameList>");
            if (close == std::string::npos) {
                DebugLog::line("es cover: gamelist senza </gameList>, skip");
                return;
            }
            xml.insert(close, ourGameBlock("\t"));
            DebugLog::line("es cover: voce aggiunta a gamelist.xml");
        } else {
            size_t bs, be;
            if (!locateGameBlock(xml, needle, bs, be)) {
                DebugLog::line("es cover: blocco <game> non trovato, skip");
                return;
            }
            std::string block = xml.substr(bs, be - bs);
            // Campi che l'app gestisce: solo se MANCANO. Un valore gia'
            // presente (scraper ES, scelta utente) vince sempre.
            size_t pathTag = block.find("<path>");
            if (pathTag == std::string::npos) {
                DebugLog::line("es cover: <path> non nel blocco, skip");
                return;
            }
            size_t pathLineEnd = block.find('\n', pathTag);
            if (pathLineEnd == std::string::npos) pathLineEnd = block.size();
            // Indentazione della riga <path>, presa dal blocco reale.
            size_t lineStart = block.rfind('\n', pathTag);
            std::string indent =
                (lineStart == std::string::npos) ? std::string("\t\t")
                                                 : block.substr(lineStart + 1, pathTag - lineStart - 1);
            std::string toInsert;
            if (block.find("<image") == std::string::npos)
                toInsert += indent + kImageTag + "\n";
            if (block.find("<genre") == std::string::npos)
                toInsert += indent + kGenreTag + "\n";
            if (block.find("<rating") == std::string::npos)
                toInsert += indent + kRatingTag + "\n";
            if (toInsert.empty()) {
                return; // no-op totale: niente riscrittura, zero rischi
            }
            block.insert(pathLineEnd, "\n" + toInsert);
            if (block[block.size() - 1] == '\n') block.pop_back();
            xml.replace(bs, be - bs, block);
            DebugLog::line("es cover: campi inseriti nella voce esistente");
        }
        if (!writeFileAtomic(gl, xml)) {
            DebugLog::line("es cover: scrittura gamelist FALLITA (%s)", gl.c_str());
            return;
        }
        DebugLog::line("es cover: gamelist.xml aggiornata (backup .ohx-bak)");
    } else if (!hadFile) {
        // Prima installazione senza gamelist.xml: creiamola minimale
        // (equivalente di quello che fa PortMaster installando).
        std::string fresh = "<?xml version=\"1.0\"?>\n<gameList>\n" +
                            ourGameBlock("\t") + "</gameList>\n";
        if (!writeFileAtomic(gl, fresh)) {
            DebugLog::line("es cover: creazione gamelist FALLITA (%s)", gl.c_str());
            return;
        }
        DebugLog::line("es cover: gamelist.xml creata con la nostra voce");
    }
    // hadFile && xml.empty(): file vuoto anomalo — skip, non ripariamo
    // un file che non sappiamo chi ha scritto.
}

#endif // OH_LINUX
