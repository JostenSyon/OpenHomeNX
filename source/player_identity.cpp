#include "player_identity.h"

#include <cctype>
#include <cstdio>

#include "save_file.h"
#include "settings_cfg.h"

namespace {

bool isSaveExt(const std::string& ext) {
    std::string e;
    for (char c : ext) e.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return e == ".sav" || e == ".srm" || e == ".dsv";
}

// Toglie l'estensione di save nota (case-insensitive); invariato se non c'e'.
std::string stripSaveExt(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return name;
    if (!isSaveExt(name.substr(dot))) return name;
    return name.substr(0, dot);
}

// Nome file sicuro su FAT/exFAT e nei path dell'hub: solo A-Z0-9, max 10
// caratteri. Gli OT giapponesi/cirillici diventano "P" (la chiave resta
// valida grazie al TID; il nome completo vive nel save, non serve qui).
std::string sanitizeOt(const std::string& ot) {
    std::string out;
    for (unsigned char ch : ot) {
        if (std::isalnum(ch)) {
            char up = static_cast<char>(std::toupper(ch));
            if (out.size() < 10) out.push_back(up);
        }
    }
    return out.empty() ? std::string("P") : out;
}

} // namespace

PlayerIdentity playerIdentityFromProfile() {
    PlayerIdentity id;
    std::string name = Settings::profileName();
    if (name.empty()) return id;
    id.known = true;
    id.ot = name;
    id.tid = 0;
    id.key = sanitizeOt(name) + "-0000";
    id.label = name;
    return id;
}

PlayerIdentity playerIdentityFromTrainer(const std::string& ot, uint16_t tid) {
    PlayerIdentity id;
    // Con un profilo scelto l'identita' e' quella, non l'OT del save.
    if (!ot.empty() && !Settings::profileName().empty()) return playerIdentityFromProfile();
    if (ot.empty() || tid == 0) return id;  // TID 0 = header non popolato
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%04X", tid);
    id.known = true;
    id.ot = ot;
    id.tid = tid;
    id.key = sanitizeOt(ot) + "-" + hex;
    id.label = ot + " (ID " + std::to_string(tid) + ")";
    return id;
}

PlayerIdentity playerIdentityFromSave(GameType type, const std::string& path) {
    SaveFile save;
    save.setGameType(type);
    if (!save.load(path)) return PlayerIdentity{};
    // Profilo scelto: vale per ogni save leggibile, anche con TID 0.
    if (!Settings::profileName().empty()) return playerIdentityFromProfile();
    std::string ot = save.dsOtName();
    uint16_t tid = save.dsTid();
    // Gen6/7: i loader riempiono solo l'OT dal primo mon della squadra, non
    // il TID. Lo prendiamo dallo stesso mon (stessa identita' del save).
    if (tid == 0) {
        for (const auto& p : save.dsParty()) {
            if (p.isEmpty() || p.species() == 0 || p.tid() == 0) continue;
            tid = p.tid();
            if (ot.empty()) ot = p.otName();
            break;
        }
    }
    return playerIdentityFromTrainer(ot, tid);
}

std::string playerKeyFromName(const std::string& fileName) {
    std::string base = stripSaveExt(fileName);
    size_t at = base.find_last_of('@');
    if (at == std::string::npos) return std::string();  // legacy
    std::string key = base.substr(at + 1);
    return playerKeyIsValid(key) ? key : std::string();
}

std::string playerSaveBaseName(const std::string& fileName) {
    std::string base = stripSaveExt(fileName);
    size_t at = base.find_last_of('@');
    // Solo la coda che e' DAVVERO una chiave va tolta: un ROM con '@' nel
    // nome ("Pokemon @ Ruby.sav") resterebbe troncato a "Pokemon " e il
    // download finirebbe su un file sbagliato.
    if (at == std::string::npos || !playerKeyIsValid(base.substr(at + 1))) return base;
    return base.substr(0, at);
}

std::string playerKeyedFileName(const std::string& stem, const std::string& ext,
                                const std::string& key) {
    if (key.empty() || !playerKeyIsValid(key)) return stem + ext;
    return stem + "@" + key + ext;
}

std::string playerKeyedSaveName(const std::string& fileName, const std::string& forcedExt,
                                const std::string& key) {
    std::string base = fileName;
    std::string ext;
    size_t dot = fileName.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        base = fileName.substr(0, dot);
        ext = fileName.substr(dot);
    }
    if (!forcedExt.empty()) ext = forcedExt;
    return playerKeyedFileName(base, ext, key);
}

std::string playerLabelFromKey(const std::string& key) {
    if (!playerKeyIsValid(key)) return std::string();
    size_t dash = key.find_last_of('-');
    std::string ot = key.substr(0, dash);
    unsigned tid = 0;
    std::sscanf(key.c_str() + dash + 1, "%x", &tid);
    if (tid == 0) return ot; // chiave di profilo ("NOME-0000"): niente "ID 0"
    return ot + " (ID " + std::to_string(tid) + ")";
}

bool playerKeyIsValid(const std::string& key) {
    // <OT 1..10 A-Z0-9>-<4 hex>, es. "MARIO-1A2B"
    size_t dash = key.find_last_of('-');
    if (dash == std::string::npos) return false;
    std::string ot = key.substr(0, dash);
    std::string tid = key.substr(dash + 1);
    if (ot.empty() || ot.size() > 10) return false;
    for (char c : ot)
        if (!std::isalnum(static_cast<unsigned char>(c)) ||
            c != std::toupper(static_cast<unsigned char>(c)))
            return false;
    if (tid.size() != 4) return false;
    for (char c : tid)
        if (!std::isxdigit(static_cast<unsigned char>(c)) ||
            c != std::toupper(static_cast<unsigned char>(c)))
            return false;
    return true;
}
