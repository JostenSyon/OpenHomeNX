#pragma once
#include "bank.h"
#include "save_file.h"  // for GameType
#include <string>
#include <vector>

struct BankInfo {
    std::string name;       // filename without .bin (gia' con " — <cartella>"
                             // in coda se external: vedi scanExternalBanksInto)
    std::string fullPath;
    int occupiedSlots;      // 0..960
    GameType game = GameType::ZA;  // which game this bank belongs to
    bool valid = true;      // false = stray .bin that isn't a real bank file
    bool crossGen = false;  // OHPKM universal-storage bank (VERSION_CROSSGEN)
    bool external = false;  // trovata fuori dalla nostra banks/ (altra app
                             // homebrew con lo stesso formato file, mai
                             // nominata: solo "quello che troviamo", vedi
                             // scanExternalBanksInto)
};

// Grouping key for the sectioned bank selector: all cross-gen banks form one
// "Cross-gen" section, the rest group by game.
inline bool bankSameSection(const BankInfo& a, const BankInfo& b) {
    if (a.crossGen != b.crossGen) return false;
    if (a.crossGen) return true;
    return a.game == b.game;
}

class BankManager {
public:
    bool init(const std::string& basePath, GameType game);
    void refresh();
    const std::vector<BankInfo>& list() const;

    bool createBank(const std::string& name, bool crossGen = false);
    // True if a bank file with this (sanitized) name already exists in the
    // current game folder. Used to give feedback when a create is rejected.
    bool bankExists(const std::string& name) const;
    bool deleteBank(const std::string& name);
    bool renameBank(const std::string& oldName, const std::string& newName);
    // true se path appartiene a una banca external (file di un'altra app):
    // sola lettura qui, mai scriverci/spostarlo/cancellarlo.
    bool isExternalPath(const std::string& path) const;
    // Adotta una banca external: la copia nella NOSTRA banks/<gioco>/ (nome
    // unico, mai overwrite) e ricarica la lista. Il file originale non viene
    // mai toccato/cancellato. Ritorna il nuovo path, "" se fallisce.
    // renameTo vuoto = stesso nome file d'origine.
    std::string adoptExternalPath(const std::string& path, const std::string& renameTo = "");
    std::string loadBank(const std::string& name, Bank& bank);
    std::string pathFor(const std::string& name) const;
    // -1 se il file non si apre/parse (corrotto/troncato): il chiamante deve
    // marcarlo invalido, mai elencarlo come banca sana a 0 slot (aprirla la
    // mostrerebbe vuota e il primo save la sovrascriverebbe).
    static int countOccupied(const std::string& filePath);
    static int countBanks(const std::string& basePath, GameType game);

    // Scan all game folders and build a combined bank list
    bool initAll(const std::string& basePath);
    bool isAllMode() const { return allMode_; }

    // Returns total visual rows (banks + group headers)
    int totalVisualRows() const;

private:
    // Subfolder under banks/ that deleted banks are moved into (soft delete).
    // The per-game folder structure is mirrored inside it, e.g.
    // banks/trash/za/Name.bin. No leading dot: some Switch file managers hide
    // dot-folders, which would make trashed banks unrecoverable for users.
    static constexpr const char* TRASH_DIR = "trash";

    bool allMode_ = false;
    std::string banksDir_;   // basePath + "banks/sv/" or "banks/za/"
    std::string basePath_;
    GameType game_ = GameType::ZA;
    std::vector<BankInfo> bankList_;
    static std::string sanitizeName(const std::string& raw);
    bool migrateLegacy();    // move basePath/bank.bin -> banks/za/Default.bin (ZA only)
    void refreshAll();       // re-scan di tutte le cartelle (modo all-banks)
    // Cerca file banca (stesso formato, verificato via Bank::isValidFile():
    // mai un nome di app hardcoded, solo "cosa risponde al nostro magic")
    // nelle cartelle sorelle sotto sdmc:/switch/ (o basePath equivalente),
    // saltando la nostra. filterGame != nullptr = solo quella cartella gioco
    // (refresh() singolo); nullptr = tutte (refreshAll()). Ogni trovata
    // aggiunge " — <cartella sorella>" al nome per distinguerla senza un
    // campo/etichetta in piu' da mostrare in UI. Solo file validi: niente
    // "stray .bin" di app altrui, non e' roba nostra da segnalare come rotta.
    void scanExternalBanksInto(std::vector<BankInfo>& out, const GameType* filterGame) const;
};
