// Vedi gba_wallpaper.h. Formato LZ77 GBA tipo 0x10 (BIOS SWI 0x11):
// header u32 LE (byte0 = 0x10, byte1-3 = dimensione decompressa), poi
// flag-byte MSB-first (0 = literale, 1 = backref 2 byte: len=(hi>>4)+3,
// disp=((hi&0xF)<<8|lo)+1, copia byte-serial con overlap).
#include "gba_wallpaper.h"

#include <cstdio>


bool readFileBytes(const std::string& path, std::vector<uint8_t>& out, size_t cap) {
    if (path.empty()) return false;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    if (n <= 0 || (size_t)n > cap) {
        std::fclose(f);
        return false;
    }
    out.resize((size_t)n);
    size_t got = fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    if (got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

bool gbaLz77(const uint8_t* src, size_t cap, std::vector<uint8_t>& out, size_t* used) {
    out.clear();
    if (used) *used = 0;
    if (!src || cap < 4 || src[0] != 0x10) return false;
    size_t n = (size_t)src[1] | ((size_t)src[2] << 8) | ((size_t)src[3] << 16);
    // Sanity: tiles <= 8KB multipli di 32, tilemap 720 o 2048. Niente altro
    // ci interessa qui (filtro stretto = pochi falsi positivi dallo scan).
    bool tilesOk = n >= 32 && n <= 8192 && (n % 32) == 0;
    bool mapOk = (n == 720 || n == 2048);
    if (!tilesOk && !mapOk) return false;
    out.reserve(n);
    size_t sp = 4, dp = 0;
    // Copia byte-serial in out (con overlap per i backref): push_back e'
    // piu' lento di un buffer ma al max 8KB, trascurabile.
    while (dp < n) {
        if (sp >= cap) return false;
        uint8_t fl = src[sp++];
        for (int b = 7; b >= 0 && dp < n; b--) {
            if (fl & (1u << (unsigned)b)) {
                if (sp + 1 >= cap) return false;
                uint8_t hi = src[sp], lo = src[sp + 1];
                sp += 2;
                size_t len = (hi >> 4) + 3;
                size_t disp = (((hi & 0xF) << 8) | lo) + 1;
                if (disp == 0 || disp > dp || dp + len > n) return false;
                for (size_t i = 0; i < len; i++) {
                    out.push_back(out[dp - disp]);
                    dp++;
                }
            } else {
                if (sp >= cap || dp >= n) return false;
                out.push_back(src[sp++]);
                dp++;
            }
        }
    }
    if (dp != n) return false;
    if (used) *used = sp;
    return true;
}

namespace {

// BGR555 LE -> RGBA byte order (usare SDL_PIXELFORMAT_RGBA32, MAI RGBA8888).
inline void bgr555ToRgba(uint16_t v, uint8_t* px) {
    unsigned r = v & 0x1F, g = (v >> 5) & 0x1F, b = (v >> 10) & 0x1F;
    px[0] = (uint8_t)((r << 3) | (r >> 2));
    px[1] = (uint8_t)((g << 3) | (g >> 2));
    px[2] = (uint8_t)((b << 3) | (b >> 2));
    px[3] = 255;
}

bool palWindowOk(const uint8_t* p) {
    // 32 colori BGR555: il bit15 e' ignorato dall'hardware, quindi i dati
    // veri possono averlo sporco qua e la' (verificato su ROM: 3/32 nella
    // palette Forest). Soglia lasca ma ancora selettiva (rumore: ~16/32).
    int high = 0;
    for (int i = 0; i < 32; i++) {
        uint16_t v = (uint16_t)p[2 * i] | ((uint16_t)p[2 * i + 1] << 8);
        if (v & 0x8000 && ++high > 6) return false;
    }
    return true;
}

// Puntatore ROM (0x08......) -> offset file. -1 se fuori ROM.
long romPtrOff(const uint8_t* rom, size_t size, uint32_t ptr) {
    if (ptr < 0x08000000) return -1;
    size_t off = (size_t)(ptr - 0x08000000);
    if (off + 4 > size) return -1;
    return (long)off;
}

// Prova a leggere un wallpaper dai 3 puntatori (tiles, mappa, palette).
// false se un LZ non decodifica o le dimensioni non tornano.
bool readWallpaperAt(const uint8_t* rom, size_t size, uint32_t pTiles, uint32_t pMap,
                     uint32_t pPal, GbaWallpaper& out) {
    long tOff = romPtrOff(rom, size, pTiles);
    long mOff = romPtrOff(rom, size, pMap);
    long pOff = romPtrOff(rom, size, pPal);
    if (tOff < 0 || mOff < 0 || pOff < 0) return false;
    if (!gbaLz77(rom + tOff, size - (size_t)tOff, out.tiles)) return false;
    if (out.tiles.empty() || out.tiles.size() % 32 != 0 || out.tiles.size() > 8192) return false;
    if (!gbaLz77(rom + mOff, size - (size_t)mOff, out.tilemap)) return false;
    if (out.tilemap.size() != 720 && out.tilemap.size() != 2048) return false;
    unsigned mx = 0;
    size_t entries = out.tilemap.size() / 2;
    size_t check = entries < 360 ? entries : 360;
    for (size_t i = 0; i < check; i++) {
        unsigned e = (unsigned)out.tilemap[2 * i] | ((unsigned)out.tilemap[2 * i + 1] << 8);
        if ((e & 0x3FF) > mx) mx = e & 0x3FF;
    }
    if (mx >= out.tiles.size() / 32) return false;
    if ((size_t)pOff + 64 > size) return false;
    for (int i = 0; i < 32; i++)
        out.pal[i] = (uint16_t)rom[pOff + 2 * i] | ((uint16_t)rom[pOff + 2 * i + 1] << 8);
    out.palRows = 2;
    out.palMode = 0;
    out.hasPal = true;
    return true;
}

// Variante RS (Rubino/Zaffiro): struct WallpaperTable da pokeruby, 16B
// {tiles:u32, size:u32, tileMap:u32, palettes:u32}, palette 3x16
// (box_bg+frame+bg, 96B), mapping diretto P->riga. size e' il footprint
// ROM (non la dim. decompressa): validazione = LZ + copertura tile.
bool readWallpaperAtRS(const uint8_t* rom, size_t size, uint32_t pTiles, uint32_t tileSize,
                       uint32_t pMap, uint32_t pPal, GbaWallpaper& out) {
    long tOff = romPtrOff(rom, size, pTiles);
    long mOff = romPtrOff(rom, size, pMap);
    long pOff = romPtrOff(rom, size, pPal);
    if (tOff < 0 || mOff < 0 || pOff < 0) return false;
    // size e' il footprint ROM tiles->mappa (es. Forest 0x3d0=976: stream
    // da 973B + padding), NON la dimensione decompressa (1696B): solo
    // sanity range, la validazione vera e' LZ+copertura qui sotto.
    if (tileSize == 0 || tileSize > 65536) return false;
    if (!gbaLz77(rom + tOff, size - (size_t)tOff, out.tiles)) return false;
    if (out.tiles.empty() || out.tiles.size() % 32 != 0 || out.tiles.size() > 8192) return false;
    if (!gbaLz77(rom + mOff, size - (size_t)mOff, out.tilemap)) return false;
    if (out.tilemap.size() != 720 && out.tilemap.size() != 2048) return false;
    unsigned mx = 0;
    size_t entries = out.tilemap.size() / 2;
    size_t check = entries < 360 ? entries : 360;
    for (size_t i = 0; i < check; i++) {
        unsigned e = (unsigned)out.tilemap[2 * i] | ((unsigned)out.tilemap[2 * i + 1] << 8);
        if ((e & 0x3FF) > mx) mx = e & 0x3FF;
    }
    if (mx >= out.tiles.size() / 32) return false;
    if ((size_t)pOff + 96 > size) return false;
    for (int i = 0; i < 48; i++)
        out.pal[i] = (uint16_t)rom[pOff + 2 * i] | ((uint16_t)rom[pOff + 2 * i + 1] << 8);
    out.palRows = 3;
    out.palMode = 1;
    out.hasPal = true;
    return true;
}

} // namespace

// Render di verifica: scarta solo rumore evidente, NON arte dettagliata.
// Lezione imparata: wallpaper veri (Volcano: 16 colori top 29%) hanno
// dominanza bassa; il garbage da accoppiate spurie (24 colori top 31%)
// si distingue per numero di colori, non per dominanza. Soglie calibrate:
// buoni osservati 9-16 colori, garbage 24+.
static bool wallpaperLooksSane(const GbaWallpaper& w) {
    std::vector<uint8_t> rgba;
    if (!gbaRenderWallpaper(w, rgba) || rgba.empty()) return false;
    // Istogramma a 12 bit (non splittare per rumore di conversione).
    int hist[4096] = {};
    size_t px = rgba.size() / 4;
    for (size_t i = 0; i < px; i++) {
        unsigned key = ((rgba[4 * i] >> 4) << 8) | ((rgba[4 * i + 1] >> 4) << 4) |
                       (rgba[4 * i + 2] >> 4);
        hist[key]++;
    }
    int distinct = 0, top = 0;
    for (int i = 0; i < 4096; i++) {
        if (hist[i] > 0) distinct++;
        if (hist[i] > top) top = hist[i];
    }
    if (distinct < 2) return false;
    double topShare = 100.0 * top / (double)px;
    return topShare >= 10.0 && distinct <= 20;
}

std::vector<GbaWallpaper> gbaScanWallpapers(const uint8_t* rom, size_t size, int maxWant,
                                            std::string* diag) {
    std::vector<GbaWallpaper> out;
    auto note = [&](const std::string& s) {
        if (diag) {
            if (!diag->empty()) *diag += " ";
            *diag += s;
        }
    };
    if (!rom || size < 256 || maxWant <= 0) return out;
    // Metodo 0 (esatto RS): struct WallpaperTable da pokeruby, 16B
    // {tiles, size, tileMap, palettes}. Corsa piu' lunga di entry
    // consecutive valide: 16 di fila = tabella (Zaffiro IT @3bb9e0).
    {
        struct Quad {
            size_t off;
            uint32_t p1, sz, p2, p3;
        };
        std::vector<Quad> valid;
        for (size_t off = 0; off + 16 <= size; off += 4) {
            uint32_t p1 = (uint32_t)rom[off] | ((uint32_t)rom[off + 1] << 8) |
                          ((uint32_t)rom[off + 2] << 16) | ((uint32_t)rom[off + 3] << 24);
            uint32_t sz = (uint32_t)rom[off + 4] | ((uint32_t)rom[off + 5] << 8) |
                          ((uint32_t)rom[off + 6] << 16) | ((uint32_t)rom[off + 7] << 24);
            uint32_t p2 = (uint32_t)rom[off + 8] | ((uint32_t)rom[off + 9] << 8) |
                          ((uint32_t)rom[off + 10] << 16) | ((uint32_t)rom[off + 11] << 24);
            uint32_t p3 = (uint32_t)rom[off + 12] | ((uint32_t)rom[off + 13] << 8) |
                          ((uint32_t)rom[off + 14] << 16) | ((uint32_t)rom[off + 15] << 24);
            GbaWallpaper probe;
            if (!readWallpaperAtRS(rom, size, p1, sz, p2, p3, probe)) continue;
            valid.push_back({off, p1, sz, p2, p3});
        }
        size_t bestStart = 0, bestLen = 0, curStart = 0, curLen = 0;
        for (size_t i = 0; i < valid.size(); i++) {
            if (i == 0 || valid[i].off != valid[i - 1].off + 16) {
                if (curLen > bestLen) {
                    bestLen = curLen;
                    bestStart = curStart;
                }
                curStart = i;
                curLen = 1;
            } else {
                curLen++;
            }
        }
        if (curLen > bestLen) {
            bestLen = curLen;
            bestStart = curStart;
        }
        if (bestLen >= 8) {
            char b[64];
            std::snprintf(b, sizeof(b), "tabellaRS@%zx n=%zu", valid[bestStart].off, bestLen);
            note(b);
            for (size_t i = bestStart; i < bestStart + bestLen && (int)out.size() < maxWant; i++) {
                GbaWallpaper w;
                if (!readWallpaperAtRS(rom, size, valid[i].p1, valid[i].sz, valid[i].p2,
                                       valid[i].p3, w))
                    continue;
                out.push_back(std::move(w));
            }
            if ((int)out.size() >= 6) {
                note("metodo=tabelleRS");
                return out;
            }
            if (!out.empty()) note("tabelleRS-insufficienti");
        } else {
            char b[64];
            std::snprintf(b, sizeof(b), "no-corse-RS best=%zu", bestLen);
            note(b);
        }
    }
    // Metodo 1 (esatto): tabelle di struct {tiles, mappa, palette} come
    // sWallpapers[] nel gioco (12B cad., puntatori 0x08......). Si cerca la
    // corsa piu' lunga di triple consecutive valide: 16 di fila = tabella.
    {
        struct Triple {
            size_t off;
            uint32_t p1, p2, p3;
        };
        std::vector<Triple> valid;
        for (size_t off = 0; off + 12 <= size; off += 4) {
            uint32_t p1 = (uint32_t)rom[off] | ((uint32_t)rom[off + 1] << 8) |
                          ((uint32_t)rom[off + 2] << 16) | ((uint32_t)rom[off + 3] << 24);
            uint32_t p2 = (uint32_t)rom[off + 4] | ((uint32_t)rom[off + 5] << 8) |
                          ((uint32_t)rom[off + 6] << 16) | ((uint32_t)rom[off + 7] << 24);
            uint32_t p3 = (uint32_t)rom[off + 8] | ((uint32_t)rom[off + 9] << 8) |
                          ((uint32_t)rom[off + 10] << 16) | ((uint32_t)rom[off + 11] << 24);
            GbaWallpaper probe;
            if (!readWallpaperAt(rom, size, p1, p2, p3, probe)) continue;
            valid.push_back({off, p1, p2, p3});
        }
        size_t bestStart = 0, bestLen = 0, curStart = 0, curLen = 0;
        for (size_t i = 0; i < valid.size(); i++) {
            if (i == 0 || valid[i].off != valid[i - 1].off + 12) {
                if (curLen > bestLen) {
                    bestLen = curLen;
                    bestStart = curStart;
                }
                curStart = i;
                curLen = 1;
            } else {
                curLen++;
            }
        }
        if (curLen > bestLen) {
            bestLen = curLen;
            bestStart = curStart;
        }
        // Prima corsa valida e lunga = tabella standard (Walda dopo, a parte).
        // Puntatori esatti del gioco (come il disassembly): NESSUN filtro
        // render qui — la validazione LZ+d Copertura tile basta, e la
        // numerazione per-box (save byte = indice tabella) richiede tutti
        // e 16 al loro posto. Il gate sanity resta solo per l'euristica.
        if (bestLen >= 8) {
            char b[64];
            std::snprintf(b, sizeof(b), "tabella@%zx n=%zu", valid[bestStart].off, bestLen);
            note(b);
            for (size_t i = bestStart; i < bestStart + bestLen && (int)out.size() < maxWant; i++) {
                GbaWallpaper w;
                if (!readWallpaperAt(rom, size, valid[i].p1, valid[i].p2, valid[i].p3, w))
                    continue;
                out.push_back(std::move(w));
            }
            // Poche valide (tabelle stale su dump patchati): non bastano,
            // si prova l'euristica sotto che cerca i dati veri. Se anche
            // quella fallisce, restano queste.
            if ((int)out.size() >= 6) {
                note("metodo=tabelle");
                return out;
            }
            if (!out.empty()) note("tabelle-insufficienti");
        } else {
            char b[64];
            std::snprintf(b, sizeof(b), "no-corse-lunghe best=%zu", bestLen);
            note(b);
        }
    }
    // Metodo 2 (euristico): ancora sulle tilemap 720B, tiles all'indietro,
    // palette vicino. Per versioni con struct diverse.
    struct MapHit {
        size_t off;
        std::vector<uint8_t> map;
        unsigned maxTile;
    };
    std::vector<MapHit> maps;
    // 1) Ancora sulle tilemap 720B: segnale raro (dozzine per ROM) e forte.
    for (size_t t = 0; t + 4 <= size; t += 4) {
        if (rom[t] != 0x10) continue;
        size_t n = (size_t)rom[t + 1] | ((size_t)rom[t + 2] << 8) | ((size_t)rom[t + 3] << 16);
        if (n != 720) continue;
        std::vector<uint8_t> map;
        if (!gbaLz77(rom + t, size - t, map)) continue;
        unsigned mx = 0;
        for (int i = 0; i < 360; i++) {
            unsigned e = (unsigned)map[2 * i] | ((unsigned)map[2 * i + 1] << 8);
            if ((e & 0x3FF) > mx) mx = e & 0x3FF;
        }
        if (mx >= 256) continue;
        maps.push_back({t, std::move(map), mx});
    }
    // 2) Per mappa: tiles cercando all'indietro (fino a 64KB), palette 64B
    // vicino alle tiles. Prima che valida le entry vince.
    struct Found {
        size_t mapOff;
        std::vector<uint8_t> tiles, map;
        uint16_t pal[32];
    };
    std::vector<Found> found;
    for (const auto& m : maps) {
        bool chained = false;
        // Tiles cercando all'indietro dalla mappa (fino a 64KB, step 4).
        for (size_t d = 4; d <= 65536 && d <= m.off && !chained; d += 4) {
            size_t t = m.off - d;
            if (t + 4 > size || rom[t] != 0x10) continue;
            std::vector<uint8_t> tiles;
            if (!gbaLz77(rom + t, size - t, tiles)) continue;
            if (tiles.empty() || tiles.size() % 32 != 0 || tiles.size() > 8192) continue;
            if (tiles.size() / 32 <= m.maxTile) continue;
            // Palette: layout standard Gen3 = 64B subito prima delle tiles
            // (verificato: Forest Smeraldo pal=t-64). Prima t-64 esatto, poi
            // vicino: il primo-ok-vince sul vicinato prende spesso palette
            // altrui (visto su Zaffiro: tinte rosse/ciano su tiles giusti).
            for (size_t dd = 64; dd <= 8192 && !chained; dd += 4) {
                // prima t-64 esatto (layout standard), poi il resto: finestra
                // che finisce a t-dd. dd NON parte da 0: a t c'e' l'header LZ
                // delle tiles, che a volte passa palWindowOk per caso.
                if (dd <= t) {
                    size_t p = t - dd;
                    if (p + 64 <= size && palWindowOk(rom + p)) {
                        Found f;
                        f.mapOff = m.off;
                        f.tiles = tiles;
                        f.map = m.map;
                        for (int i = 0; i < 32; i++)
                            f.pal[i] = (uint16_t)rom[p + 2 * i] | ((uint16_t)rom[p + 2 * i + 1] << 8);
                        found.push_back(std::move(f));
                        chained = true;
                        break;
                    }
                }
                // dopo: finestra che inizia a t+dd (cap 64B oltre tiles? no:
                // le palette stanno prima, ma si prova comunque entro 8KB)
                size_t p2 = t + dd;
                if (p2 + 64 <= size && palWindowOk(rom + p2)) {
                    Found f;
                    f.mapOff = m.off;
                    f.tiles = tiles;
                    f.map = m.map;
                    for (int i = 0; i < 32; i++)
                        f.pal[i] = (uint16_t)rom[p2 + 2 * i] | ((uint16_t)rom[p2 + 2 * i + 1] << 8);
                    found.push_back(std::move(f));
                    chained = true;
                    break;
                }
            }
        }
    }
    // 3) Corsa piu' lunga di mappe adiacenti (tabella enum = 16 di fila).
    size_t bestStart = 0, bestLen = 0, curStart = 0, curLen = 0;
    for (size_t i = 0; i < found.size(); i++) {
        if (i == 0 || found[i].mapOff - found[i - 1].mapOff > 65536) {
            if (curLen > bestLen) {
                bestLen = curLen;
                bestStart = curStart;
            }
            curStart = i;
            curLen = 1;
        } else {
            curLen++;
        }
    }
    if (curLen > bestLen) {
        bestLen = curLen;
        bestStart = curStart;
    }
    if (bestLen < 6) {
        note("euristica-corta");
        return out; // troppo poche per fidarsi: fallback PNG
    }
    {
        int sane = 0, tried = 0;
        for (size_t i = bestStart; i < bestStart + bestLen && (int)out.size() < maxWant; i++) {
            GbaWallpaper w;
            w.tiles = std::move(found[i].tiles);
            w.tilemap = std::move(found[i].map);
            for (int k = 0; k < 32; k++) w.pal[k] = found[i].pal[k];
            w.hasPal = true;
            tried++;
            if (!wallpaperLooksSane(w)) continue;
            sane++;
            out.push_back(std::move(w));
        }
        char b[64];
        std::snprintf(b, sizeof(b), "euristica-sane=%d/%d", sane, tried);
        note(b);
    }
    return out;
}

bool gbaRenderWallpaper(const GbaWallpaper& wp, std::vector<uint8_t>& rgba) {
    if (!wp.hasPal || wp.tiles.empty() || wp.tilemap.size() < 720) return false;
    const size_t tileCount = wp.tiles.size() / 32;
    const size_t mapW = (wp.tilemap.size() >= 2048) ? 32 : 20;
    constexpr int W = 20, H = 18;
    rgba.assign(W * 8 * H * 8 * 4, 0);
    for (int ty = 0; ty < H; ty++) {
        for (int tx = 0; tx < W; tx++) {
            size_t mi = ((size_t)ty * mapW + tx) * 2;
            if (mi + 1 >= wp.tilemap.size()) return false;
            unsigned e = (unsigned)wp.tilemap[mi] | ((unsigned)wp.tilemap[mi + 1] << 8);
            unsigned ti = e & 0x3FF;
            bool hflip = e & 0x400, vflip = e & 0x800;
            // Riga palette per modalita':
            // - Emerald/FR/LG (palMode 0): il gioco fa entry + (palette2<<12)
            //   con palette2=(offset*2)+3 e righe caricate negli slot 4,5 =>
            //   palnum mappa P => riga ROM P-1 (P=1 frame, P=2 sfondo).
            // - RS (palMode 1): paletteOffset=(offset*3+4)<<12 con righe
            //   caricate (in word) negli slot 4,5,6 => P => riga P diretta
            //   (0=box_bg, 1=frame, 2=bg). Verificato su pokeruby + dump IT.
            unsigned pn = (e >> 12) & 0xF;
            unsigned pal;
            if (wp.palMode == 1)
                pal = (pn >= wp.palRows) ? 0 : pn;
            else
                pal = (pn == 0) ? 0 : ((pn - 1) & 1);
            if (ti >= tileCount) return false;
            const uint8_t* tile = wp.tiles.data() + ti * 32;
            for (int py = 0; py < 8; py++) {
                for (int px = 0; px < 8; px++) {
                    int sx = hflip ? 7 - px : px;
                    int sy = vflip ? 7 - py : py;
                    uint8_t b = tile[sy * 4 + sx / 2];
                    unsigned ci = (sx & 1) ? (b >> 4) : (b & 0xF);
                    uint8_t* dst = rgba.data() + (((ty * 8 + py) * W * 8) + (tx * 8 + px)) * 4;
                    bgr555ToRgba(wp.pal[pal * 16 + ci], dst);
                }
            }
        }
    }
    return true;
}
