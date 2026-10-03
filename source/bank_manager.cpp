#include "bank_manager.h"
#include "path_utils.h"
#include "settings_cfg.h"
#include "debug_log.h"
#include "i18n.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unordered_map>

namespace {
// Riempie i campi di probe di una BankInfo (valid/crossGen/occupiedSlots):
// un .bin con magic giusto ma non apribile e' corrotto, non una banca vuota.
void fillBankProbe(const std::string& fullPath, BankInfo& info) {
    info.fullPath = fullPath;
    info.valid = Bank::isValidFile(fullPath);
    info.crossGen = info.valid && Bank::isCrossGenFile(fullPath);
    int occ = info.valid ? BankManager::countOccupied(fullPath) : -1;
    if (occ < 0) {
        info.valid = false;
        info.crossGen = false;
        info.occupiedSlots = 0;
    } else {
        info.occupiedSlots = occ;
    }
}
} // namespace

bool BankManager::init(const std::string& basePath, GameType game) {
    basePath_ = basePath;
    game_ = game;
    allMode_ = false;

    // Create banks/ parent directory
    std::string banksParent = basePath + "banks/";
    ensureDir(banksParent.c_str());

    // Game-specific subdirectory (paired games share a folder)
    std::string folderName = bankFolderNameOf(game);
#ifdef OH_LINUX
    for (auto& c : folderName) c = (char)tolower((unsigned char)c);
#endif
    banksDir_ = banksParent + folderName + "/";

    ensureDir(banksDir_.c_str());

    // Migrate legacy bank.bin only for ZA
    if (game == GameType::ZA)
        migrateLegacy();

    refresh();
    return true;
}

void BankManager::refreshAll() {
    bankList_.clear();
    const std::string& basePath = basePath_;

    // Prima girava su una lista fissa di 7 GameType "rappresentativi" (solo
    // le famiglie native Switch: LetsGo/SwSh/BDSP/LA/SV/ZA/FRLG) — qualsiasi
    // gioco import da file (GBA/GB/GBC/DS/3DS: Ruby/Sapphire/Emerald,
    // Red/Blue/Yellow, Gold/Silver/Crystal, Diamond/Pearl/Platinum/HGSS,
    // Black/White/B2W2, X/Y/OmegaRuby/AlphaSapphire/Sun/Moon/UltraSun/
    // UltraMoon) non era in quella lista, quindi la sua cartella banche non
    // veniva mai guardata -- appariva come "nessuna banca" anche con banche
    // gia' create su disco. Stesso bug su Switch, solo meno visibile li'
    // perche' la maggior parte usa titoli nativi; su R36S la libreria e'
    // fatta solo di giochi import, quindi sempre riproducibile. Fix: invece
    // di elencare a mano i GameType, si legge davvero cosa c'e' sotto
    // banks/ e si risolve ogni sottocartella al suo GameType tramite
    // bankFolderNameOf() (case-insensitive, copre anche il lowercasing
    // R36S) -- funziona per ogni gioco presente e futuro senza lista da
    // mantenere.
    std::unordered_map<std::string, GameType> folderToGame;
    for (int i = 0; i < GAME_TYPE_COUNT; i++) {
        GameType g = static_cast<GameType>(i);
        std::string key = bankFolderNameOf(g);
        for (auto& c : key) c = (char)tolower((unsigned char)c);
        folderToGame.emplace(key, g); // il primo GameType vince per cartelle condivise (es. FR/LG)
    }

    std::string banksParent = basePath + "banks/";
    DIR* parent = opendir(banksParent.c_str());
    if (!parent) return;

    struct dirent* pe;
    while ((pe = readdir(parent)) != nullptr) {
        std::string folderName = pe->d_name;
        if (folderName == "." || folderName == "..") continue;
        std::string dir = banksParent + folderName + "/";
        struct stat pst;
        if (stat(dir.c_str(), &pst) != 0 || !S_ISDIR(pst.st_mode)) continue;

        std::string key = folderName;
        for (auto& c : key) c = (char)tolower((unsigned char)c);
        auto it = folderToGame.find(key);
        if (it == folderToGame.end()) continue; // cartella sconosciuta (non un bankFolderName valido)
        GameType g = it->second;

        DIR* d = opendir(dir.c_str());
        if (!d) continue;

        struct dirent* entry;
        while ((entry = readdir(d)) != nullptr) {
            std::string name = entry->d_name;
            if (name.size() < 5 || name.substr(name.size() - 4) != ".bin")
                continue;

            std::string fullPath = dir + name;

            BankInfo info;
            info.name = name.substr(0, name.size() - 4);
            info.game = g;
            fillBankProbe(fullPath, info);
            bankList_.push_back(info);
        }
        closedir(d);
    }
    closedir(parent);

    if (Settings::searchOtherLocalBanks())
        scanExternalBanksInto(bankList_, nullptr);

    // Sort by game card order then alphabetically by name
    auto gameOrder = [](GameType g) -> int {
        // Paired games share the same order index
        if (isLGPE(g)) return 0;
        if (isSwSh(g)) return 1;
        if (isBDSP(g)) return 2;
        if (g == GameType::LA) return 3;
        if (isSV(g))   return 4;
        if (g == GameType::ZA) return 5;
        if (isFRLG(g) || isImportedFile(g) || isGen1File(g) || isGen2File(g)) return 6;
        return 7;
    };
    std::sort(bankList_.begin(), bankList_.end(), [&](const BankInfo& a, const BankInfo& b) {
        if (a.crossGen != b.crossGen) return a.crossGen; // Cross-gen section first
        if (!a.crossGen) {
            int oa = gameOrder(a.game), ob = gameOrder(b.game);
            if (oa != ob) return oa < ob;
        }
        std::string la = a.name, lb = b.name;
        std::transform(la.begin(), la.end(), la.begin(), ::tolower);
        std::transform(lb.begin(), lb.end(), lb.begin(), ::tolower);
        return la < lb;
    });
}

void BankManager::scanExternalBanksInto(std::vector<BankInfo>& out, const GameType* filterGame) const {
    // sdmc:/switch/OpenHomeNX/ -> sdmc:/switch/ (via basePath_, che finisce
    // sempre per '/'): stessa derivazione ovunque serva risalire alla
    // cartella genitrice degli homebrew, nessun path assoluto hardcoded.
    std::string trimmed = basePath_;
    if (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
    size_t slash1 = trimmed.find_last_of('/');
    if (slash1 == std::string::npos) return;
    std::string ownFolder = trimmed.substr(slash1 + 1);
    std::string switchDir = trimmed.substr(0, slash1 + 1);

    std::unordered_map<std::string, GameType> folderToGame;
    for (int i = 0; i < GAME_TYPE_COUNT; i++) {
        GameType g = static_cast<GameType>(i);
        if (filterGame && g != *filterGame) continue;
        std::string key = bankFolderNameOf(g);
        for (auto& c : key) c = (char)tolower((unsigned char)c);
        folderToGame.emplace(key, g);
    }
    if (folderToGame.empty()) return;

    DIR* switchRoot = opendir(switchDir.c_str());
    if (!switchRoot) return;
    struct dirent* se;
    int siblingsSeen = 0;
    while ((se = readdir(switchRoot)) != nullptr) {
        std::string sibling = se->d_name;
        if (sibling == "." || sibling == ".." || sibling == ownFolder) continue;
        std::string siblingDir = switchDir + sibling + "/";
        struct stat sst;
        // lstat, non stat: un symlink banks/X -> /altrove uscirebbe da
        // switchDir. Mai seguire link fuori dalla nostra root.
        if (lstat(siblingDir.c_str(), &sst) != 0 || !S_ISDIR(sst.st_mode)) continue;
        if (S_ISLNK(sst.st_mode)) continue;
        // Cap anti fan-out: ogni sibling costa open+full-load per .bin.
        if (++siblingsSeen > 32) {
            DebugLog::line("bank: scan external, stop a 32 sibling (cap)");
            break;
        }

        std::string banksParent = siblingDir + "banks/";
        DIR* parent = opendir(banksParent.c_str());
        if (!parent) continue;

        struct dirent* pe;
        while ((pe = readdir(parent)) != nullptr) {
            std::string folderName = pe->d_name;
            if (folderName == "." || folderName == "..") continue;
            std::string dir = banksParent + folderName + "/";
            struct stat pst;
            if (stat(dir.c_str(), &pst) != 0 || !S_ISDIR(pst.st_mode)) continue;

            std::string key = folderName;
            for (auto& c : key) c = (char)tolower((unsigned char)c);
            auto it = folderToGame.find(key);
            if (it == folderToGame.end()) continue;
            GameType g = it->second;

            DIR* d = opendir(dir.c_str());
            if (!d) continue;
            struct dirent* entry;
            while ((entry = readdir(d)) != nullptr) {
                std::string name = entry->d_name;
                if (name.size() < 5 || name.substr(name.size() - 4) != ".bin")
                    continue;
                std::string fullPath = dir + name;
                // Solo file validi: mai elencare uno "stray .bin" di
                // un'altra app come se fosse un problema nostro da segnalare.
                // lstat: niente symlink (stesso motivo dei sibling sopra).
                struct stat fst;
                if (lstat(fullPath.c_str(), &fst) != 0 || S_ISLNK(fst.st_mode)) continue;
                if (!Bank::isValidFile(fullPath)) continue;

                // Etichetta generica ("altra banca locale"), mai il nome della
                // cartella sorgente (sibling) -- ma due fonti diverse
                // possono avere entrambe un file chiamato es. "Default.bin",
                // e il resto del codice identifica le banche per nome
                // (pathFor, activeBankName_...): senza un disambiguatore la
                // seconda diventerebbe invisibile/ambigua. Un numero si
                // aggiunge SOLO se serve davvero, mai di default.
                std::string base = name.substr(0, name.size() - 4) + " (" +
                                   i18n::get(StrKey::BankSharedLabel) + ")";
                std::string finalName = base;
                int suffix = 2;
                while (std::any_of(out.begin(), out.end(),
                                    [&](const BankInfo& e) { return e.name == finalName; })) {
                    finalName = base + " " + std::to_string(suffix++);
                }

                BankInfo info;
                info.name = finalName;
                info.game = g;
                info.external = true;
                fillBankProbe(fullPath, info);
                out.push_back(info);
            }
            closedir(d);
        }
        closedir(parent);
    }
    closedir(switchRoot);
}

bool BankManager::initAll(const std::string& basePath) {
    basePath_ = basePath;
    allMode_ = true;
    refreshAll();
    return true;
}

bool BankManager::migrateLegacy() {
    std::string legacyPath = basePath_ + "bank.bin";
    std::string newPath = banksDir_ + "Default.bin";

    // Check if legacy file exists
    struct stat st;
    if (stat(legacyPath.c_str(), &st) != 0)
        return false;  // no legacy file

    // Don't overwrite if Default.bin already exists
    if (stat(newPath.c_str(), &st) == 0)
        return false;

    return std::rename(legacyPath.c_str(), newPath.c_str()) == 0;
}

void BankManager::refresh() {
    bankList_.clear();

    DIR* dir = opendir(banksDir_.c_str());
    if (!dir)
        return;

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        // Only .bin files
        if (name.size() < 5)
            continue;
        if (name.substr(name.size() - 4) != ".bin")
            continue;

        std::string stem = name.substr(0, name.size() - 4);
        std::string fullPath = banksDir_ + name;

        BankInfo info;
        info.name = stem;
        info.game = game_;
        fillBankProbe(fullPath, info);
        bankList_.push_back(info);
    }
    closedir(dir);

    if (Settings::searchOtherLocalBanks())
        scanExternalBanksInto(bankList_, &game_);

    // Sort alphabetically (case-insensitive)
    std::sort(bankList_.begin(), bankList_.end(), [](const BankInfo& a, const BankInfo& b) {
        std::string la = a.name, lb = b.name;
        std::transform(la.begin(), la.end(), la.begin(), ::tolower);
        std::transform(lb.begin(), lb.end(), lb.begin(), ::tolower);
        return la < lb;
    });
}

const std::vector<BankInfo>& BankManager::list() const {
    return bankList_;
}

int BankManager::countOccupied(const std::string& filePath) {
    Bank temp;
    if (!temp.load(filePath))
        return -1; // corrotto/troncato: il chiamante marca invalido (vedi header)

    int count = 0;
    for (int box = 0; box < temp.boxCount(); box++) {
        for (int slot = 0; slot < temp.slotsPerBox(); slot++) {
            // Cross-gen banks keep OHPKM blobs, not decrypted PK records —
            // getSlot() is always empty for them, so count the blobs instead.
            if (temp.isCrossGen()) {
                if (!temp.ohpkmAt(box, slot).empty())
                    count++;
            } else if (!temp.getSlot(box, slot).isEmpty()) {
                count++;
            }
        }
    }
    return count;
}

int BankManager::countBanks(const std::string& basePath, GameType game) {
    std::string dir = basePath + "banks/" + bankFolderNameOf(game) + "/";
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;

    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr) {
        std::string name = entry->d_name;
        if (name.size() >= 5 && name.substr(name.size() - 4) == ".bin" &&
            Bank::isValidFile(dir + name))
            count++;
    }
    closedir(d);
    return count;
}

bool BankManager::createBank(const std::string& name, bool crossGen) {
    std::string safe = sanitizeName(name);
    if (safe.empty())
        return false;

    std::string path = banksDir_ + safe + ".bin";

    // Don't overwrite existing bank
    struct stat st;
    if (stat(path.c_str(), &st) == 0)
        return false;

    // Create an empty bank file
    Bank empty;
    if (crossGen)
        empty.makeCrossGen();
    if (!empty.save(path))
        return false;

    if (allMode_) refreshAll();
    else refresh();
    return true;
}

bool BankManager::deleteBank(const std::string& name) {
    // Find the bank entry so we know both its path and which game it belongs to
    const BankInfo* info = nullptr;
    for (const auto& b : bankList_) {
        if (b.name == name) { info = &b; break; }
    }
    if (!info)
        return false;

    // Banche external = file di un'altra app: non spostarlo mai nel nostro
    // trash (sparirebbe all'altra app). Rifiuto esplicito, loggato: il
    // chiamante mostra il motivo (mai un false muto). In modalita'
    // scrivibile (spunta Dati) l'utente lo fa apposta: si procede (il file
    // finisce nel nostro trash, recuperabile).
    if (info->external && !Settings::extBankWrite()) {
        DebugLog::line("bank: delete rifiutato, '%s' e' external sola-lettura", name.c_str());
        return false;
    }

    // Soft delete: move the file into a trash area instead of removing it,
    // preserving the per-game folder layout so it stays recoverable:
    //   banks/<game>/Name.bin  ->  banks/trash/<game>/Name.bin
    std::string trashParent = basePath_ + "banks/" + TRASH_DIR + "/";
    ensureDir(trashParent.c_str());
    std::string trashDir = trashParent + bankFolderNameOf(info->game) + "/";
    ensureDir(trashDir.c_str());

    // Avoid clobbering a previously deleted bank of the same name
    std::string destPath = trashDir + name + ".bin";
    struct stat st;
    for (int i = 2; stat(destPath.c_str(), &st) == 0; i++)
        destPath = trashDir + name + " (" + std::to_string(i) + ").bin";

    if (std::rename(info->fullPath.c_str(), destPath.c_str()) != 0)
        return false;

    if (allMode_) refreshAll();
    else refresh();
    return true;
}

bool BankManager::bankExists(const std::string& name) const {
    std::string safe = sanitizeName(name);
    if (safe.empty())
        return false;

    std::string path = banksDir_ + safe + ".bin";
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

bool BankManager::renameBank(const std::string& oldName, const std::string& newName) {
    std::string safe = sanitizeName(newName);
    if (safe.empty())
        return false;

    std::string oldPath = pathFor(oldName);
    if (oldPath.empty())
        return false;

    // Come deleteBank: un rename sposterebbe fisicamente il file dell'altra
    // app dentro la nostra banks/ (furto). Rifiuto esplicito + messaggio,
    // TRANNE in modalita' scrivibile (spunta Dati): li' si rinomina SUL
    // POSTO, nella sua cartella (stesso file, nuovo nome — RUBA davvero).
    bool isExt = false;
    for (const auto& b : bankList_) {
        if (b.name == oldName && b.external) { isExt = true; break; }
    }
    if (isExt && !Settings::extBankWrite()) {
        DebugLog::line("bank: rename rifiutato, '%s' e' external sola-lettura", oldName.c_str());
        return false;
    }

    std::string newPath;
    if (isExt) {
        // Modalita' scrivibile: stesso file, nuovo nome, SUA cartella.
        auto slash = oldPath.find_last_of("/\\");
        std::string dir = (slash == std::string::npos) ? "" : oldPath.substr(0, slash + 1);
        newPath = dir + safe + ".bin";
    } else {
        newPath = banksDir_ + safe + ".bin";
    }

    // Don't overwrite existing bank
    struct stat st;
    if (stat(newPath.c_str(), &st) == 0)
        return false;

    if (std::rename(oldPath.c_str(), newPath.c_str()) != 0)
        return false;

    if (allMode_) refreshAll();
    else refresh();
    return true;
}

std::string BankManager::loadBank(const std::string& name, Bank& bank) {
    std::string path = pathFor(name);
    if (path.empty())
        return "";

    // Load che fallisce (file corrotto dopo la scansione): mai aprire come
    // banca vuota, il save successivo lo sovrascriverebbe.
    if (!bank.load(path)) {
        DebugLog::line("bank: load FALLITO per '%s' (%s), non apro", name.c_str(), path.c_str());
        return "";
    }
    return path;
}

bool BankManager::isExternalPath(const std::string& path) const {
    for (const auto& b : bankList_) {
        if (b.external && b.fullPath == path)
            return true;
    }
    return false;
}

std::string BankManager::adoptExternalPath(const std::string& path, const std::string& renameTo) {
    const BankInfo* info = nullptr;
    for (const auto& b : bankList_) {
        if (b.external && b.fullPath == path) { info = &b; break; }
    }
    if (!info) return "";
    // Nome file d'origine (senza suffissi nostri): "Default.bin" resta
    // "Default", non "Default (banca condivisa)".
    std::string stem = info->fullPath;
    auto slash = stem.find_last_of("/\\");
    if (slash != std::string::npos) stem = stem.substr(slash + 1);
    if (stem.size() > 4 && stem.substr(stem.size() - 4) == ".bin")
        stem = stem.substr(0, stem.size() - 4);
    std::string safe = sanitizeName(renameTo.empty() ? stem : renameTo);
    if (safe.empty()) return "";
    std::string folder = bankFolderNameOf(info->game);
#ifdef OH_LINUX
    for (auto& c : folder) c = (char)tolower((unsigned char)c);
#endif
    std::string destDir = basePath_ + "banks/" + folder + "/";
    ensureDir(destDir.c_str());
    std::string dest = destDir + safe + ".bin";
    struct stat st;
    for (int i = 2; stat(dest.c_str(), &st) == 0; i++)
        dest = destDir + safe + " (" + std::to_string(i) + ").bin";
    if (!copyFile(info->fullPath, dest)) {
        DebugLog::line("bank: adopt FALLITO (copia %s -> %s)", info->fullPath.c_str(), dest.c_str());
        return "";
    }
    DebugLog::line("bank: adottata external '%s' -> %s (originale intatto)",
                   info->fullPath.c_str(), dest.c_str());
    if (allMode_) refreshAll();
    else refresh();
    return dest;
}

std::string BankManager::pathFor(const std::string& name) const {
    for (const auto& info : bankList_) {
        if (info.name == name)
            return info.fullPath;
    }
    return "";
}

int BankManager::totalVisualRows() const {
    if (!allMode_ || bankList_.empty()) return (int)bankList_.size();
    int headers = 0;
    for (int i = 0; i < (int)bankList_.size(); i++) {
        if (i == 0 || !bankSameSection(bankList_[i], bankList_[i - 1]))
            headers++;
    }
    return (int)bankList_.size() + headers;
}

std::string BankManager::sanitizeName(const std::string& raw) {
    std::string result;
    result.reserve(raw.size());

    for (char c : raw) {
        // Strip invalid filesystem characters
        if (c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            continue;
        result += c;
    }

    // Trim leading/trailing whitespace
    size_t start = result.find_first_not_of(' ');
    if (start == std::string::npos)
        return "";
    size_t end = result.find_last_not_of(' ');
    result = result.substr(start, end - start + 1);

    // Limit to 32 characters
    if (result.size() > 32)
        result = result.substr(0, 32);

    return result;
}
