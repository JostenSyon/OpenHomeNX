#pragma once
#include <cstdint>
#include <string>

#include "game_type.h"

// Identita' del giocatore letta DAL SAVE (OT + TID), non dal device.
//
// Perche' esiste: il sync hub indicizzava i save per gioco, quindi due
// profili Switch (o due R36S in casa) sullo stesso gioco scrivevano lo
// stesso percorso e si sovrascrivevano a vicenda, senza conflitto e senza
// backup. La chiave giusta e' il giocatore: sta gia' dentro il save
// (OT + TID, presente in tutte le famiglie supportate), quindi non serve
// collegare gli account della console ne' un DB sull'hub.
//
// La chiave finisce nel NOME del file sull'hub:
//   <stem>.sav                 -> legacy, identita' sconosciuta (pre-0.3.9)
//   <stem>@<OT>-<TID>.sav      -> identita' nota, es. "Pokemon - Rosso@MARIO-1A2B.sav"
// L'hub resta un file store stupido: a distinguere i giocatori sono i nomi,
// non una sua logica.
struct PlayerIdentity {
    bool known = false;  // true solo se il save e' leggibile e OT/TID trovati
    std::string ot;      // OT come nel save (UTF-8)
    uint16_t tid = 0;    // TID 16 bit (SID non e' uniforme tra le famiglie)
    std::string key;     // filesystem-safe, es. "MARIO-1A2B"; "" se !known
    std::string label;   // per la UI, es. "MARIO (ID 4660)"; "" se !known
};

// Profilo giocatore scelto dall'utente (Settings::profileName). Se impostato
// e' l'identita' di TUTTI i save di questo dispositivo, qualunque sia l'OT nel
// save: chiave "<NOME>-0000" (stessa forma delle chiavi OT-TID, quindi i nomi
// file sull'hub e i controlli esistenti restano validi). known=false se il
// profilo non e' impostato.
PlayerIdentity playerIdentityFromProfile();

// Legge OT/TID dal save su disco. Riusa SaveFile (setGameType + load) e i
// campi dsOtName_/dsTid_ gia' popolati da ogni loader: nessun parser nuovo,
// nessuna crittografia duplicata. Costo: un load completo del save, quindi
// va chiamata una volta per file (i chiamanti cachano il risultato).
PlayerIdentity playerIdentityFromSave(GameType type, const std::string& path);

// Stessa cosa partendo da OT/TID gia' in memoria (es. save nativo Switch
// gia' letto, o trainer info di un pkm).
PlayerIdentity playerIdentityFromTrainer(const std::string& ot, uint16_t tid);

// Chiave codificata nel nome file: "" se il nome e' legacy (nessun '@') o
// la chiave non e' valida. Riconosce ".sav", ".srm", ".dsv" in coda.
std::string playerKeyFromName(const std::string& fileName);

// Nome del file senza estensione e senza "@<chiave>": la base condivisa da
// tutte le varianti giocatore dello stesso gioco ("Pokemon - Rosso@X.sav"
// -> "Pokemon - Rosso"). Serve per riconoscere le varianti tra loro.
std::string playerSaveBaseName(const std::string& fileName);

// Compone "<stem>@<key><ext>"; se key e' vuota torna "<stem><ext>" (legacy).
std::string playerKeyedFileName(const std::string& stem, const std::string& ext,
                                const std::string& key);

// Come sopra ma partendo dal nome file completo (con la sua estensione):
// "Pokemon - Rosso.sav" + key + ext forzata "" -> "Pokemon - Rosso@K.sav".
// Un'estensione forzata non vuota sostituisce quella originale (il caller
// decide il formato dell'emulatore di destinazione).
std::string playerKeyedSaveName(const std::string& fileName, const std::string& forcedExt,
                                const std::string& key);

// Etichetta UI ricostruita dalla sola chiave ("MARIO-1A2B" -> "MARIO (ID
// 6699)"), per le varianti remote di cui non si e' scaricato il save.
// "" se la chiave non e' valida.
std::string playerLabelFromKey(const std::string& key);

// true se "key" ha la forma prodotta da playerIdentityFromTrainer (usato per
// scartare nomi malevoli/corrotti che finirebbero in un path remoto).
bool playerKeyIsValid(const std::string& key);
