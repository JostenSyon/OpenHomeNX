#pragma once
// Wallpaper Gen3 (R/S/E/FR/LG) estratti dalla ROM a runtime.
//
// Ogni wallpaper nel gioco = 3 blob: tiles 4bpp (LZ77), tilemap (LZ77),
// 2 palette da 16 colori BGR555 raw. Nessun offset fisso pubblicato (cambia
// per gioco/revisione/lingua): li troviamo con scan a catena — palette raw
// (bit15 sempre 0, filtro forte) -> tiles.lz adiacente -> tilemap.lz 720B
// (20x18) con entry validate. Solo dipendenze standard, niente SDL: il
// render produce RGBA8888 e la texture la crea il chiamante.
#include <cstdint>
#include <string>
#include <vector>

struct GbaWallpaper {
    std::vector<uint8_t> tiles;   // decompressi, multipli di 32 (32B = 1 tile 4bpp)
    std::vector<uint8_t> tilemap; // decompressi, 720 (20x18) o 2048 (32x32)
    uint16_t pal[48];             // raw LE dal ROM (2x16 BGR555 Emerald, 3x16 RS)
    uint8_t palRows = 2;          // 2 (Emerald/FR/LG) o 3 (RS: box_bg+frame+bg)
    uint8_t palMode = 0;          // 0 = Emerald (P-1), 1 = RS diretto (P)
    bool hasPal = false;
};

// LZ77 GBA tipo 0x10. used = byte input consumati (per trovare lo stream
// successivo). false = header invalido / overrun / dimensioni assurde.
bool gbaLz77(const uint8_t* src, size_t cap, std::vector<uint8_t>& out, size_t* used = nullptr);

// Scansiona la ROM per set di wallpaper in ordine enum. Fino a maxWant set
// (tipicamente 16), vettore vuoto se niente di coerente. diag (opzionale)
// riceve "maps=X runs=Y metodo=..." per capire i miss senza debugger.
std::vector<GbaWallpaper> gbaScanWallpapers(const uint8_t* rom, size_t size, int maxWant = 16,
                                            std::string* diag = nullptr);

// Render 20x18 tile (160x144 px) in RGBA8888. false se dati insufficienti.
bool gbaRenderWallpaper(const GbaWallpaper& wp, std::vector<uint8_t>& rgba);

// Legge un file intero in memoria (cap default 32MB). false se illeggibile.
bool readFileBytes(const std::string& path, std::vector<uint8_t>& out, size_t cap = 32u << 20);
