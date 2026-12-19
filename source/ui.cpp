#include "ui.h"
#include "ui_util.h"
#include "crypto_engine.h"
#include "path_utils.h"
#include "pokemon_ffi.h"
#include "led.h"
#include "i18n.h"
#include "debug_log.h"
#include "autoupdate.h"
#include "remote_sync.h"
#include "save_filesync.h"
#include "settings_cfg.h"
#include "update_net.h"
#include "rominfo.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <switch.h>
#ifdef OH_USB_UPDATE
#include <usbhsfs.h>
#endif

#ifdef __APPLE__
// Build Mac di test: nessun controller garantito -> la tastiera genera
// eventi pad sintetici (un solo punto, tutti i loop vedono solo pad).
// Return = Switch A (conferma), Esc = Switch B (indietro), Space = Switch X.
static int keyToPadFilter(void*, SDL_Event* ev) {
    if (ev->type != SDL_KEYDOWN) return 1;
    int btn = -1;
    switch (ev->key.keysym.sym) {
        case SDLK_UP: btn = SDL_CONTROLLER_BUTTON_DPAD_UP; break;
        case SDLK_DOWN: btn = SDL_CONTROLLER_BUTTON_DPAD_DOWN; break;
        case SDLK_LEFT: btn = SDL_CONTROLLER_BUTTON_DPAD_LEFT; break;
        case SDLK_RIGHT: btn = SDL_CONTROLLER_BUTTON_DPAD_RIGHT; break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER: btn = SDL_CONTROLLER_BUTTON_B; break;
        case SDLK_ESCAPE:
        case SDLK_BACKSPACE: btn = SDL_CONTROLLER_BUTTON_A; break;
        case SDLK_SPACE: btn = SDL_CONTROLLER_BUTTON_Y; break;
        default: return 1;
    }
    SDL_Event out;
    SDL_memset(&out, 0, sizeof(out));
    out.type = SDL_CONTROLLERBUTTONDOWN;
    out.cbutton.button = (Uint8)btn;
    out.cbutton.state = SDL_PRESSED;
    SDL_PushEvent(&out);
    return 0;
}
#endif

bool UI::init() {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) < 0) {
        DebugLog::line("ui: SDL_Init FALLITO (%s)", SDL_GetError());
        return false;
    }
#ifdef __APPLE__
    SDL_SetEventFilter(keyToPadFilter, nullptr);
#endif

    if (TTF_Init() < 0) {
        DebugLog::line("ui: TTF_Init FALLITO (%s)", SDL_GetError());
        SDL_Quit();
        return false;
    }

    if ((IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG) & IMG_INIT_PNG) == 0) {
        DebugLog::line("ui: IMG_Init FALLITO (%s)", SDL_GetError());
        TTF_Quit();
        SDL_Quit();
        return false;
    }

    // macOS (build di test): always-on-top cosi' la finestra resta
    // visibile sopra il resto durante i test (mai distribuita).
    Uint32 winFlags = SDL_WINDOW_SHOWN;
#ifdef __APPLE__
    winFlags |= SDL_WINDOW_ALWAYS_ON_TOP;
#endif
    window_ = SDL_CreateWindow("OpenHomeNX",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        SCREEN_W, SCREEN_H, winFlags);
    if (!window_) {
        DebugLog::line("ui: CreateWindow FALLITO (%s)", SDL_GetError());
        IMG_Quit();
        TTF_Quit();
        SDL_Quit();
        return false;
    }

#ifdef OH_LINUX
    // Build Linux (R36S): il display nativo è più piccolo di SCREEN_W/H.
    // Apriamo la finestra a risoluzione nativa e lasciamo che SDL scali
    // tutto il rendering (disegnato a SCREEN_W/SCREEN_H) al display.
    // macOS (build di test): finestra 1280x720, niente fullscreen (su
    // Retina il FULLSCREEN_DESKTOP + vsync laggava). R36S invariato.
#if defined(__APPLE__)
    SDL_SetWindowSize(window_, 1280, 720);
#else
    {
        SDL_DisplayMode dm;
        if (SDL_GetCurrentDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
            SDL_SetWindowSize(window_, dm.w, dm.h);
            SDL_SetWindowFullscreen(window_, SDL_WINDOW_FULLSCREEN_DESKTOP);
        }
    }
#endif
#endif

    renderer_ = SDL_CreateRenderer(window_, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer_) {
        // Fallback software: ambienti senza GLES (test headless con driver
        // dummy, GPU non pronta). Mai fallimento silenzioso: loggato.
        DebugLog::line("ui: renderer accelerated FALLITO (%s), provo software",
                       SDL_GetError());
        renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!renderer_) {
        SDL_DestroyWindow(window_);
        IMG_Quit();
        TTF_Quit();
        SDL_Quit();
        return false;
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);

#ifdef OH_LINUX
    // Nativo 4:3 (640x480): logical 1:1, niente letterbox. Il layout
    // usa SCREEN_W/H ovunque, quindi centrature e barre seguono da sole.
    SDL_RenderSetLogicalSize(renderer_, SCREEN_W, SCREEN_H);
    SDL_RenderSetIntegerScale(renderer_, SDL_FALSE);
#endif

    // Load font
    // NOTE: PlSharedFontType_Standard covers Latin, Cyrillic, and Japanese glyphs.
    // Korean (PlSharedFontType_KO) and Chinese (PlSharedFontType_ChineseSimplified /
    // PlSharedFontType_ChineseTraditional) require loading separate system fonts.
    // SDL_ttf does not support font fallback chains, so supporting these languages
    // would require switching the primary font based on the active language.
    PlFontData fontData;
    plInitialize(PlServiceType_System);
    plGetSharedFontByType(&fontData, PlSharedFontType_Standard);
    SDL_RWops* rw = SDL_RWFromMem(fontData.address, fontData.size);
#ifdef OH_LINUX
    // Nativo 4:3: nessuna downscale, dimensioni originali (le celle del
    // layout sono disegnate per queste misure).
    font_ = TTF_OpenFontRW(rw, 0, 18);
    fontSmall_ = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, fontData.size), 0, 14);
    fontLarge_ = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, fontData.size), 0, 28);
    fontAbout_ = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, fontData.size), 0, 20);
#else
    font_ = TTF_OpenFontRW(rw, 0, 18);
    fontSmall_ = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, fontData.size), 0, 14);
    fontLarge_ = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, fontData.size), 0, 28);
    fontAbout_ = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, fontData.size), 0, 20);
#endif

    if (!font_ || !fontSmall_) {
#ifdef OH_LINUX
        if (!font_)
            font_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 18);
        if (!fontSmall_)
            fontSmall_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 14);
#else
        if (!font_)
            font_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 18);
        if (!fontSmall_)
            fontSmall_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 14);
#endif
    }
#ifdef OH_LINUX
    if (!fontLarge_)
        fontLarge_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 28);
    if (!fontAbout_)
        fontAbout_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 20);
#else
    if (!fontLarge_)
        fontLarge_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 28);
    if (!fontAbout_)
        fontAbout_ = TTF_OpenFont(romfsPath("fonts/default.ttf").c_str(), 20);
#endif
    if (!fontAbout_) fontAbout_ = font_; // mai nullo al draw

    // Load status icons
    {
        const std::string iconDir = romfsPath("icons/");
        auto loadIcon = [&](const char* name) -> SDL_Texture* {
            std::string path = std::string(iconDir) + name;
            SDL_Surface* s = IMG_Load(path.c_str());
            if (!s) return nullptr;
            SDL_Texture* t = SDL_CreateTextureFromSurface(renderer_, s);
            SDL_FreeSurface(s);
            return t;
        };
        iconShiny_      = loadIcon("shiny.png");
        iconAlpha_      = loadIcon("alpha.png");
        iconShinyAlpha_ = loadIcon("shiny_alpha.png");
        iconBoxFull_     = loadIcon("box_full.png");
        iconBoxEmpty_    = loadIcon("box_empty.png");
        iconBoxNonEmpty_ = loadIcon("box_nonempty.png");
        iconVault_       = loadIcon("safe.png");
        iconEject_       = loadIcon("eject.png");
        iconSettings_    = loadIcon("settings.png");
        iconWifi_        = loadIcon("wifi.png");
        iconLan_         = loadIcon("lan.png");
        iconDebug_       = loadIcon("debug.png");
        iconArrow_       = loadIcon("arrow.png");
        iconPack_        = loadIcon("backpack.png");
        iconRocket_      = loadIcon("rocket.png");
        iconFloppy_      = loadIcon("floppy.png");
        iconTrade_       = loadIcon("trade.png");
        iconDevBox_      = loadIcon("devbox.png");
        iconDevSync_     = loadIcon("devsync.png");
        iconDevLink_     = loadIcon("devlink.png");
        iconServer_      = loadIcon("server.png");
        iconSync_        = loadIcon("sync.png");
        iconSyncWarn_    = loadIcon("sync_warn.png");
    }

    // Game-selector logos for imported (titleId-less) games: no NS control
    // data to fetch an icon from, so these come from romfs instead — the same
    // PNGs OpenHome upstream ships at public/logos/<Name>.png, downscaled to
    // a sane icon size (source was up to 1200x675, most of it never visible
    // at tile scale).
    {
        auto loadLogo = [&](const char* name) -> SDL_Texture* {
            std::string path = std::string(romfsPath("logos/")) + name + ".png";
            SDL_Surface* s = IMG_Load(path.c_str());
            if (!s) return nullptr;
            if (SDL_Surface* rr = roundCornersSurface(s, std::min(s->w, s->h) / 12)) {
                SDL_FreeSurface(s);
                s = rr;
            }
            SDL_Texture* t = SDL_CreateTextureFromSurface(renderer_, s);
            SDL_FreeSurface(s);
            if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            return t;
        };
        gameLogoCache_[GameType::RUBY]     = loadLogo("Ruby");
        gameLogoCache_[GameType::SAPPHIRE] = loadLogo("Sapphire");
        gameLogoCache_[GameType::EMERALD]  = loadLogo("Emerald");
    }

    // HD box art for the tiles (user-provided PNGs, aspect-preserved).
    // Tries .png first, then .jpg (RBY art ships as optimized jpg).
    {
        auto loadArt = [&](GameType g, const char* name) -> SDL_Texture* {
            for (const char* ext : {".png", ".jpg"}) {
                std::string path = std::string(romfsPath("boxart/")) + name + ext;
                SDL_Surface* raw = IMG_Load(path.c_str());
                if (!raw) continue;
                // Solo RBY (full-bleed): pre-crop quadrato + maschera, il draw
                // ricampiona lo stesso quadrato. RSE (overlay SPR): texture
                // intera + maschera, la scala e tunata sulle dims originali.
                SDL_Surface* s = raw;
                bool fullBleed = (g == GameType::RED || g == GameType::BLUE || g == GameType::YELLOW);
                if (fullBleed) {
                    int side = std::min(raw->w, raw->h);
                    SDL_Surface* sq = SDL_CreateRGBSurfaceWithFormat(0, side, side, 32, SDL_PIXELFORMAT_RGBA32);
                    if (sq) {
                        SDL_Rect src = {(raw->w - side) / 2, (raw->h - side) / 2, side, side};
                        if (SDL_BlitSurface(raw, &src, sq, nullptr) != 0) {
                            SDL_FreeSurface(sq);
                            sq = nullptr;
                        }
                    }
                    SDL_FreeSurface(raw);
                    s = sq;
                }
                if (!s) continue;
                if (SDL_Surface* rr = roundCornersSurface(s, std::min(s->w, s->h) / 12)) {
                    SDL_FreeSurface(s);
                    s = rr;
                }
                SDL_Texture* t = SDL_CreateTextureFromSurface(renderer_, s);
                SDL_FreeSurface(s);
                if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
                if (t) return t;
            }
            return nullptr;
        };
        boxArtCache_[GameType::RUBY]     = loadArt(GameType::RUBY, "ruby");
        boxArtCache_[GameType::SAPPHIRE] = loadArt(GameType::SAPPHIRE, "sapphire");
        boxArtCache_[GameType::EMERALD]  = loadArt(GameType::EMERALD, "emerald");
        boxArtCache_[GameType::RED]      = loadArt(GameType::RED, "red");
        boxArtCache_[GameType::BLUE]     = loadArt(GameType::BLUE, "blue");
        boxArtCache_[GameType::YELLOW]   = loadArt(GameType::YELLOW, "yellow");
    }

    // Tile backgrounds (user-provided). Missing file = flat color stays.
    // Stesso pre-crop quadrato delle boxart (il draw ricampiona al centro).
    {
        auto loadBg = [&](const char* name) -> SDL_Texture* {
            std::string path = std::string(romfsPath("backgrounds/")) + name + ".png";
            SDL_Surface* s = IMG_Load(path.c_str());
            if (!s) return nullptr;
            int side = std::min(s->w, s->h);
            SDL_Surface* sq = SDL_CreateRGBSurfaceWithFormat(0, side, side, 32, SDL_PIXELFORMAT_RGBA32);
            if (sq) {
                SDL_Rect src = {(s->w - side) / 2, (s->h - side) / 2, side, side};
                if (SDL_BlitSurface(s, &src, sq, nullptr) != 0) {
                    SDL_FreeSurface(sq);
                    sq = nullptr;
                }
            }
            SDL_FreeSurface(s);
            if (!sq) return nullptr;
            if (SDL_Surface* rr = roundCornersSurface(sq, side / 12)) {
                SDL_FreeSurface(sq);
                sq = rr;
            }
            SDL_Texture* t = SDL_CreateTextureFromSurface(renderer_, sq);
            SDL_FreeSurface(sq);
            if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            return t;
        };
        tileBgCache_[GameType::EMERALD]  = loadBg("emerald");
        tileBgCache_[GameType::RUBY]     = loadBg("ruby");
        tileBgCache_[GameType::SAPPHIRE] = loadBg("sapphire");
    }

#ifdef OH_LINUX
    // ArkOS spedisce una mappatura SDL_GameController extra per pad senza
    // entry nel DB comunitario di SDL (es. "GO-Super Gamepad": back/start
    // sono bottoni "TRIGGER_HAPPY" fuori standard, mai esposti come
    // CONTROLLERBUTTONDOWN senza questa mappatura -- verificato su hardware:
    // ne' il joybutton grezzo ne' un fallback tastiera arrivavano affatto).
    // I tool di sistema (es. "Advanced > Controller Tester") la caricano
    // via SDL_GAMECONTROLLERCONFIG_FILE prima di aprire il pad; facciamo lo
    // stesso qui. File assente/non ArkOS -> ritorna -1, nessun problema,
    // resta solo il fallback raw-joybutton gia' in ui_input.cpp.
    // ZyperOS: la mappatura arriva dallo script di avvio via
    // SDL_GAMECONTROLLERCONFIG_FILE (PM_SDL_LINE), SDL la carica da solo.
    if (!PlatformEnv::isZyperOS()) {
        int nMap = SDL_GameControllerAddMappingsFromFile("/opt/inttools/gamecontrollerdb.txt");
        DebugLog::line("pad: SDL_GameControllerAddMappingsFromFile -> %d", nMap);
    } else {
        const char* f = std::getenv("SDL_GAMECONTROLLERCONFIG_FILE");
        DebugLog::line("pad: ZyperOS, mappatura da %s", f && f[0] ? f : "(default SDL)");
    }
#endif

    // Open game controller
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i)) {
            pad_ = SDL_GameControllerOpen(i);
            DebugLog::line("pad: aperto joystick %d ('%s') come GameController (pad_=%p)", i,
                           SDL_JoystickNameForIndex(i) ? SDL_JoystickNameForIndex(i) : "?", (void*)pad_);
            break;
        }
    }
    if (pad_) {
        padNativeBack_  = SDL_GameControllerGetBindForButton(pad_, SDL_CONTROLLER_BUTTON_BACK).bindType != SDL_CONTROLLER_BINDTYPE_NONE;
        padNativeStart_ = SDL_GameControllerGetBindForButton(pad_, SDL_CONTROLLER_BUTTON_START).bindType != SDL_CONTROLLER_BINDTYPE_NONE;
        DebugLog::line("pad: bind nativo back=%d start=%d", (int)padNativeBack_, (int)padNativeStart_);
    } else {
        DebugLog::line("pad: nessun GameController aperto");
    }

    // Set default theme (persisted selection loaded in run())
    theme_ = &getTheme(0);

    return true;
}

void UI::shutdown() {
    clearTextCache();
    freeGameIcons();
    account_.freeTextures();
    freeSprites();
    if (fontLarge_) TTF_CloseFont(fontLarge_);
    if (fontAbout_) TTF_CloseFont(fontAbout_);
    if (fontSmall_) TTF_CloseFont(fontSmall_);
    if (font_) TTF_CloseFont(font_);
    if (pad_) SDL_GameControllerClose(pad_);
    if (renderer_) SDL_DestroyRenderer(renderer_);
    if (window_) SDL_DestroyWindow(window_);
    IMG_Quit();
    TTF_Quit();
    SDL_Quit();
    plExit();
}

void UI::showSplash(int holdMs, bool fadeOut) {
    if (!renderer_) return;

    const std::string splashPath = romfsPath("splash.png");

    SDL_Surface* surf = IMG_Load(splashPath.c_str());
    if (!surf) return;

    SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer_, surf);
    SDL_FreeSurface(surf);
    if (!tex) return;

    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);

    int texW, texH;
    SDL_QueryTexture(tex, nullptr, nullptr, &texW, &texH);

#ifdef OH_LINUX
    // 4:3 fullscreen: riempi lo schermo mantenendo il rapporto,
    // tagliando i laterali (l'immagine e' centrata).
    float scale = std::max(static_cast<float>(SCREEN_W) / texW,
                           static_cast<float>(SCREEN_H) / texH);
#else
    // Scale to fit screen while preserving aspect ratio
    float scale = std::min(static_cast<float>(SCREEN_W) / texW,
                           static_cast<float>(SCREEN_H) / texH);
#endif
    int dstW = static_cast<int>(texW * scale);
    int dstH = static_cast<int>(texH * scale);
    SDL_Rect dst = {(SCREEN_W - dstW) / 2, (SCREEN_H - dstH) / 2, dstW, dstH};

    // Hold splash (logo stays on screen; with fadeOut=false the last frame
    // persists while the caller keeps initializing — no black gap).
    Uint32 start = SDL_GetTicks();
    while ((int)(SDL_GetTicks() - start) < holdMs) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) {
                SDL_DestroyTexture(tex);
                return;
            }
        }
        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);
        SDL_RenderCopy(renderer_, tex, nullptr, &dst);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }

    if (!fadeOut) {
        return; // texture cached, last logo frame stays up
    }

    // Fade out over ~0.5 seconds
    Uint32 fadeMs = 500;
    start = SDL_GetTicks();
    while (true) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) {
                SDL_DestroyTexture(tex);
                return;
            }
        }
        Uint32 elapsed = SDL_GetTicks() - start;
        if (elapsed >= fadeMs)
            break;
        int alpha = 255 - static_cast<int>(255 * elapsed / fadeMs);
        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);
        SDL_SetTextureAlphaMod(tex, static_cast<Uint8>(alpha));
        SDL_RenderCopy(renderer_, tex, nullptr, &dst);
        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }

    SDL_DestroyTexture(tex);
}

int UI::drawBodyText(const std::string& body, int startY, const std::string& footer) {
    int lineY = startY;
    const int maxW = SCREEN_W - 80;
    std::string remaining = body;
    while (!remaining.empty()) {
        size_t nl = remaining.find('\n');
        std::string line = (nl != std::string::npos) ? remaining.substr(0, nl) : remaining;
        // Word-wrap: righe troppo lunghe (URL update, ...) mai fuori schermo.
        for (auto& wl : wrapText(line, font_, maxW)) {
            drawTextCentered(wl, SCREEN_W / 2, lineY, T().textDim, font_);
            lineY += 24;
        }
        if (nl == std::string::npos) break;
        remaining = remaining.substr(nl + 1);
    }
    drawTextCentered(footer, SCREEN_W / 2, lineY + 20, T().textDim, fontSmall_);
    return lineY;
}

// Spezza una riga in piu righe entro maxW: prima per parole, poi per
// caratteri UTF-8 per le parole singole oltre il limite (URL lunghi).
std::vector<std::string> UI::wrapText(const std::string& line, TTF_Font* f, int maxW) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream iss(line);
    std::string w;
    auto width = [&](const std::string& t) { return getTextEntry(t, f, T().textDim).w; };
    auto flush = [&]() {
        if (!cur.empty()) { out.push_back(cur); cur.clear(); }
    };
    while (iss >> w) {
        std::string cand = cur.empty() ? w : cur + " " + w;
        if (width(cand) <= maxW) {
            cur = cand;
        } else {
            flush();
            if (width(w) <= maxW) {
                cur = w;
            } else {
                // Parola oltre maxW: spezza a caratteri (UTF-8 safe).
                std::string part;
                for (size_t i = 0; i < w.size();) {
                    size_t len = 1;
                    unsigned char c = static_cast<unsigned char>(w[i]);
                    if ((c & 0x80) == 0) len = 1;
                    else if ((c & 0xE0) == 0xC0) len = 2;
                    else if ((c & 0xF0) == 0xE0) len = 3;
                    else if ((c & 0xF8) == 0xF0) len = 4;
                    std::string cand2 = part + w.substr(i, len);
                    if (!part.empty() && width(cand2) > maxW) {
                        out.push_back(part);
                        part = w.substr(i, len);
                    } else {
                        part = cand2;
                    }
                    i += len;
                }
                cur = part;
            }
        }
    }
    flush();
    if (out.empty()) out.push_back("");
    return out;
}

std::vector<std::string> UI::wrapBodyLines(const std::string& body) {
    std::vector<std::string> out;
    const int maxW = SCREEN_W - 80;
    std::string remaining = body;
    while (!remaining.empty()) {
        size_t nl = remaining.find('\n');
        std::string line = (nl != std::string::npos) ? remaining.substr(0, nl) : remaining;
        for (auto& wl : wrapText(line, font_, maxW))
            out.push_back(wl);
        if (nl == std::string::npos) break;
        remaining = remaining.substr(nl + 1);
    }
    if (out.empty()) out.push_back("");
    return out;
}

int UI::dialogScrollDir(uint32_t now, uint32_t& lastTick, int& lastDir) {
    int dir = 0;
    if (pad_) {
        if (SDL_GameControllerGetButton(pad_, SDL_CONTROLLER_BUTTON_DPAD_UP))
            dir = -1;
        else if (SDL_GameControllerGetButton(pad_, SDL_CONTROLLER_BUTTON_DPAD_DOWN))
            dir = 1;
        else {
            int16_t ly = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTY);
            if (ly > 8000) dir = 1;
            else if (ly < -8000) dir = -1;
        }
    }
    if (dir == 0) { lastDir = 0; return 0; }
    if (dir != lastDir) { lastDir = dir; lastTick = now; return dir; } // scatto immediato
    if (now - lastTick >= 200) { lastTick = now; return dir; } // repeat
    return 0;
}

// Disegna la finestra scrollabile di righe [first, ...] fra topY e bottomY.
// Ritorna la y del footer (dinamica se tutto entra, fissa in basso se scroll).
int UI::drawBodyWindow(const std::vector<std::string>& lines, int first,
                       int topY, int bottomY, int lineH,
                       SDL_Color col, SDL_Color footCol) {
    int visible = (bottomY - topY) / lineH;
    if (visible < 1) visible = 1;
    int maxFirst = (int)lines.size() - visible;
    if (maxFirst < 0) maxFirst = 0;
    if (first < 0) first = 0;
    if (first > maxFirst) first = maxFirst;
    for (int i = 0; i < visible && (size_t)(first + i) < lines.size(); i++)
        drawTextCentered(lines[(size_t)(first + i)], SCREEN_W / 2,
                         topY + i * lineH, col, font_);
    if (maxFirst > 0) {
        if (first > 0)
            drawTextCentered("^", SCREEN_W / 2, topY - 20, footCol, font_);
        if (first < maxFirst)
            drawTextCentered("v", SCREEN_W / 2, bottomY + 4, footCol, font_);
        return SCREEN_H - 40; // footer fisso in basso durante lo scroll
    }
    return topY + (int)lines.size() * lineH + 20; // tutto entra: come prima
}

void UI::showMessageAndWait(const std::string& title, const std::string& body) {
    if (!renderer_) return;
    markDirty(); // Force redraw after modal returns

    const int lineH = 24;
    const int topY = SCREEN_H / 2 + 5;
    const int bottomY = SCREEN_H - 56;
    std::vector<std::string> lines = wrapBodyLines(body);
    int first = 0;
    uint32_t lastTick = 0;
    int lastDir = 0;
    bool waiting = true;
    while (waiting) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) {
                waiting = false;
            }
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) // Switch B
                    waiting = false;
            }
        }

        int maxFirst = (int)lines.size() - (bottomY - topY) / lineH;
        if (maxFirst < 0) maxFirst = 0;
        first += dialogScrollDir(SDL_GetTicks(), lastTick, lastDir);
        if (first < 0) first = 0;
        if (first > maxFirst) first = maxFirst;

        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);

        drawTextCentered(title, SCREEN_W / 2, SCREEN_H / 2 - 40, T().red, fontLarge_);
        int footY = drawBodyWindow(lines, first, topY, bottomY, lineH,
                                   T().textDim, T().textDim);
        drawTextCentered(i18n::get(StrKey::PressBToDismiss),
                         SCREEN_W / 2, maxFirst > 0 ? SCREEN_H - 40 : footY,
                         T().textDim, fontSmall_);

        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
}

void UI::showTradeResultDialog(const std::string& title, const std::string& body,
                               uint16_t species1, uint16_t species2) {
    if (!renderer_) return;
    markDirty();

    // Stessa dimensione sprite dell'animazione di scambio (playTradeEvolveAnim,
    // ui_input.cpp): e' il "vibe" scambio voluto, resta 176 su entrambe le
    // piattaforme -- solo il layout attorno si adatta all'altezza schermo.
    constexpr int SPR = 176;
#ifdef OH_LINUX
    constexpr int SPR_GAP = 16;
    constexpr int TITLE_H = 30, GAP1 = 14, GAP2 = 16, GAP3 = 14, FOOTER_H = 18;
#else
    constexpr int SPR_GAP = 24;
    constexpr int TITLE_H = 40, GAP1 = 20, GAP2 = 24, GAP3 = 20, FOOTER_H = 22;
#endif
    SDL_Texture* tex1 = getSprite(species1, 0);
    SDL_Texture* tex2 = species2 != 0 ? getSprite(species2, 0) : nullptr;

    const int lineH = 24;
    const int margin = 20; // margine minimo sopra se il blocco non ci sta centrato
    std::vector<std::string> lines = wrapBodyLines(body);

    // Blocco intero (titolo + sprite + testo + footer) centrato verticalmente
    // nello schermo, non ancorato in alto -- se il testo fosse troppo lungo
    // per starci (raro per una conferma scambio), si ancora al margine e il
    // testo scrolla come gli altri dialog (drawBodyWindow gestisce gia' il caso).
    int bodyH = (int)lines.size() * lineH;
    int totalH = TITLE_H + GAP1 + SPR + GAP2 + bodyH + GAP3 + FOOTER_H;
    int blockTop = (SCREEN_H - totalH) / 2;
    if (blockTop < margin) blockTop = margin;

    const int TITLE_Y = blockTop + TITLE_H / 2;
    const int SPR_Y = blockTop + TITLE_H + GAP1;
    const int topY = SPR_Y + SPR + GAP2;
    const int bottomY = SCREEN_H - 56;
    int first = 0;
    uint32_t lastTick = 0;
    int lastDir = 0;
    bool waiting = true;
    while (waiting) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) {
                waiting = false;
            }
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) // Switch B
                    waiting = false;
            }
        }

        int maxFirst = (int)lines.size() - (bottomY - topY) / lineH;
        if (maxFirst < 0) maxFirst = 0;
        first += dialogScrollDir(SDL_GetTicks(), lastTick, lastDir);
        if (first < 0) first = 0;
        if (first > maxFirst) first = maxFirst;

        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);

        drawTextCentered(title, SCREEN_W / 2, TITLE_Y, T().red, fontLarge_);

        if (tex2) {
            // Scambio doppio: entrambi gli sprite affiancati, centrati come coppia.
            int pairW = SPR * 2 + SPR_GAP;
            int x1 = SCREEN_W / 2 - pairW / 2;
            int x2 = x1 + SPR + SPR_GAP;
            if (tex1) drawSpriteFit(x1, SPR_Y, SPR, SPR, tex1);
            drawSpriteFit(x2, SPR_Y, SPR, SPR, tex2);
        } else if (tex1) {
            drawSpriteFit(SCREEN_W / 2 - SPR / 2, SPR_Y, SPR, SPR, tex1);
        }

        int footY = drawBodyWindow(lines, first, topY, bottomY, lineH,
                                   T().textDim, T().textDim);
        drawTextCentered(i18n::get(StrKey::PressBToDismiss),
                         SCREEN_W / 2, maxFirst > 0 ? SCREEN_H - 40 : footY,
                         T().textDim, fontSmall_);

        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
}

bool UI::showConfirmDialog(const std::string& title, const std::string& body) {
    if (!renderer_) return false;
    markDirty(); // Force redraw after modal returns

    const int lineH = 24;
    const int topY = SCREEN_H / 2 + 5;
    const int bottomY = SCREEN_H - 56;
    std::vector<std::string> lines = wrapBodyLines(body);
    int first = 0;
    uint32_t lastTick = 0;
    int lastDir = 0;
    int result = -1; // -1 = undecided
    while (result < 0) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) {
                result = 0;
            }
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B) // Switch A = confirm
                    result = 1;
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) // Switch B = cancel
                    result = 0;
            }
        }

        int maxFirst = (int)lines.size() - (bottomY - topY) / lineH;
        if (maxFirst < 0) maxFirst = 0;
        first += dialogScrollDir(SDL_GetTicks(), lastTick, lastDir);
        if (first < 0) first = 0;
        if (first > maxFirst) first = maxFirst;

        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);

        drawTextCentered(title, SCREEN_W / 2, SCREEN_H / 2 - 40, T().red, fontLarge_);
        int footY = drawBodyWindow(lines, first, topY, bottomY, lineH,
                                   T().textDim, T().textDim);
        drawTextCentered(i18n::get(StrKey::AContinueBCancel),
                         SCREEN_W / 2, maxFirst > 0 ? SCREEN_H - 40 : footY,
                         T().textDim, fontSmall_);

        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    return result == 1;
}

// Scelta tipo banca alla creazione: A = cross-gen, Y = specifica per questo
// gioco, B = annulla (davvero annulla, non crea nulla -- prima B era
// "riutilizzato" per scegliere "banca specifica" invece di uscire senza
// fare nulla, confuso perche' B ovunque nel resto dell'app significa
// "annulla/torna indietro" senza effetti collaterali).
// Ritorna: 0 = cross-gen, 1 = specifica per il gioco, -1 = annullato.
int UI::pickNewBankKind(const std::string& title, const std::string& body) {
    if (!renderer_) return -1;
    markDirty();

    int result = -2; // -2 = in attesa
    while (result == -2) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = -1;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B) result = 0;       // Switch A = cross-gen
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_X) result = 1;  // Switch Y = specifica
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) result = -1; // Switch B = annulla
            }
        }

        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);

        drawTextCentered(title, SCREEN_W / 2, SCREEN_H / 2 - 40, T().red, fontLarge_);
        drawBodyText(body, SCREEN_H / 2 + 5, i18n::get(StrKey::NewBankKindFooter));

        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    return result;
}

bool UI::showSyncCompareDialog(const std::string& gameName, const SyncSideInfo& local,
                                const SyncSideInfo& remote, bool remoteNewerIn,
                                const char* criterionKey, bool alreadySynced,
                                bool* outRemoteNewer) {
    bool remoteNewer = remoteNewerIn;
    if (!renderer_) return false;
    markDirty(); // Force redraw after modal returns

    // R36S 640x480: il layout Switch (980px) uscirebbe dallo schermo --
    // versione compatta con gli stessi contenuti (schede save una di fianco
    // all'altra ma piu' strette, font piccoli).
#ifdef OH_LINUX
    constexpr int POP_W = 620;
    constexpr int POP_H = 420;
    constexpr int BOX_GAP = 20;
    constexpr int BOX_W = (POP_W - BOX_GAP) / 2;
    constexpr int BOX_H = 250;
    constexpr int BOX_R = 8;
    constexpr int ROW_STEP = 24;
    constexpr int HEAD_Y = 70;
    constexpr int ROW_Y0 = 78;
#else
    constexpr int POP_W = 980;
    constexpr int POP_H = 424;
    constexpr int BOX_GAP = 56; // spazio attorno alla freccia ">" tra i riquadri, prima era quasi attaccata
    constexpr int BOX_W = (POP_W - BOX_GAP) / 2;
    constexpr int BOX_H = 300;
    constexpr int BOX_R = 12; // stesso raggio delle card/popup nel resto dell'app (vedi drawRoundRect altrove)
    constexpr int ROW_STEP = 32;
    constexpr int HEAD_Y = 84;
    constexpr int ROW_Y0 = 96;
#endif
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    int leftX  = popX;
    int rightX = popX + BOX_W + BOX_GAP;
    int boxY = popY + HEAD_Y;

    auto fmtRow = [&](int boxX, int rowY, const std::string& label, const std::string& value) {
        drawText(label, boxX + 20, rowY, T().textDim, fontSmall_);
        const auto& ve = getTextEntry(value, fontSmall_, T().text);
        drawText(value, boxX + BOX_W - 20 - (int)ve.w, rowY, T().text, fontSmall_);
    };
    auto fmtDate = [](long long unixTime) -> std::string {
        if (unixTime <= 0) return "--";
        time_t t = (time_t)unixTime;
        struct tm tmv;
        localtime_r(&t, &tmv);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
        return buf;
    };
    auto fmtPlaytime = [](long secs) -> std::string {
        if (secs < 0) return "--";
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%ldh %02ldm", secs / 3600, (secs % 3600) / 60);
        return buf;
    };
    auto fmtDex = [](const SyncSideInfo& s) -> std::string {
        if (!s.dexSupported) return "--";
        return std::to_string(s.dexCaught) + "/" + std::to_string(s.dexTotal);
    };

    int result = -1; // -1 = undecided
    while (result < 0) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = 0;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B) result = 1; // Switch A = conferma
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_X ||
                         event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT ||
                         event.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) {
                    // Switch Y / frecce = inverti il verso suggerito (poi A conferma).
                    if (!alreadySynced) {
                        remoteNewer = !remoteNewer;
                        markDirty();
                    }
                }
                else if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) result = 0; // Switch B = annulla
            }
        }

        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);

        drawTextCentered(i18n::fmt(StrKey::DevSyncSyncTitle, gameName), SCREEN_W / 2, popY + 18, T().red,
#ifdef OH_LINUX
                           font_);
#else
                           fontLarge_);
#endif
        if (alreadySynced) {
            drawTextCentered(i18n::get(StrKey::DevSyncCompareAlreadySynced),
                              SCREEN_W / 2, popY + 54, T().textDim, fontSmall_);
        } else {
            drawTextCentered(i18n::fmt(StrKey::DevSyncCompareCriterion, i18n::get(criterionKey)),
                              SCREEN_W / 2, popY + 54, T().textDim, fontSmall_);
        }

        // Freccia tra i due riquadri, unico indicatore del verso (niente piu'
        // "LOCALE > REMOTO" a parole sotto il titolo: col criterio mtime il
        // verso suggerito puo' essere fuorviante -- un file appena inviato al
        // remoto prende la data di invio ed e' sempre "piu' recente" anche
        // senza alcun progresso reale, quindi meglio non dichiararlo a parole
        // in grande, il bordo evidenziato sul riquadro sorgente basta). Se
        // alreadySynced non c'e' nessun verso: "=" al posto di "<"/">".
        drawTextCentered(alreadySynced ? "=" : (remoteNewer ? "<" : ">"),
                          leftX + BOX_W + BOX_GAP / 2, boxY + BOX_H / 2, T().arrow, fontLarge_);

        for (int side = 0; side < 2; side++) {
            bool isLocal = side == 0;
            const SyncSideInfo& s = isLocal ? local : remote;
            int bx = isLocal ? leftX : rightX;
            bool isSource = !alreadySynced && (isLocal ? !remoteNewer : remoteNewer);
            SDL_Color border = isSource ? T().cursor : T().textDim;

            drawRoundRect(bx, boxY, BOX_W, BOX_H, BOX_R, T().panelBg);
            drawRoundRectOutline(bx, boxY, BOX_W, BOX_H, BOX_R, border, isSource ? 3 : 1);

            drawTextCentered(i18n::get(isLocal ? StrKey::DevSyncCompareLocal : StrKey::DevSyncCompareRemote),
#ifdef OH_LINUX
                              bx + BOX_W / 2, boxY + 18, isSource ? T().cursor : T().text, fontSmall_);
            if (isSource)
                drawTextCentered(i18n::get(StrKey::DevSyncCompareSource), bx + BOX_W / 2, boxY + 40, T().cursor, fontSmall_);
#else
                              bx + BOX_W / 2, boxY + 24, isSource ? T().cursor : T().text, font_);
            if (isSource)
                drawTextCentered(i18n::get(StrKey::DevSyncCompareSource), bx + BOX_W / 2, boxY + 50, T().cursor, fontSmall_);
#endif

            int rowY = boxY + ROW_Y0;
            fmtRow(bx, rowY, i18n::get(StrKey::FilterOT), s.trainer.empty() ? "--" : s.trainer);
            rowY += ROW_STEP;
            fmtRow(bx, rowY, "Pokédex", fmtDex(s));
            rowY += ROW_STEP;
            fmtRow(bx, rowY, i18n::get(StrKey::GalPlayTime), fmtPlaytime(s.playTimeSeconds));
            rowY += ROW_STEP;
            fmtRow(bx, rowY, i18n::get(StrKey::DevSyncCompareSaveDate), fmtDate(s.modifiedUnix));
        }

        drawTextCentered(i18n::get(StrKey::BulkCompareHint), SCREEN_W / 2, popY + POP_H - 16, T().textDim, fontSmall_);

        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    if (outRemoteNewer) *outRemoteNewer = remoteNewer;
    return result == 1;
}

void UI::showLauncherPromptPopup() {
    if (!renderer_) return;
    markDirty();

    // Icona: romfs:/splash.png e' l'intero schermo di boot (1280x720,
    // logo + titolo + sottotitolo) -- schiacciarlo per intero in un'icona
    // lo rende illeggibile/deformato. Ritagliamo invece solo il marchio
    // "H" quadrato al centro (crop fisso, l'immagine di boot non cambia).
    SDL_Surface* surf = IMG_Load(romfsPath("splash.png").c_str());
    SDL_Texture* icon = surf ? SDL_CreateTextureFromSurface(renderer_, surf) : nullptr;
    if (surf) SDL_FreeSurface(surf);
    SDL_Rect iconSrc = {520, 180, 240, 240};

    // Popup vero e proprio (riquadro centrato, come quello Impostazioni),
    // non piu' testo a piena pagina: tiene icona/titolo/corpo raccolti e
    // forza il wrap del testo alla larghezza del riquadro invece che
    // all'intero schermo.
    constexpr int POP_W = 680;
    constexpr int POP_H = 380;
    constexpr int ICON_SZ = 72;
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    int maxTextW = POP_W - 80;

    int result = -1; // -1 = in attesa, 1 = installa (A), 0 = chiudi (B)
    while (result < 0) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) result = 0;
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_B) // Switch A = installa
                    result = 1;
                if (event.cbutton.button == SDL_CONTROLLER_BUTTON_A) // Switch B = chiudi
                    result = 0;
            }
        }

        SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
        SDL_RenderClear(renderer_);

        drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
        drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().cursor, 2);

        // Piu' respiro attorno al logo (era troppo a ridosso del bordo
        // superiore) e piu' distacco prima di titolo/corpo.
        int y = popY + 42;
        if (icon) {
            SDL_Rect dst = {popX + POP_W / 2 - ICON_SZ / 2, y, ICON_SZ, ICON_SZ};
            SDL_RenderCopy(renderer_, icon, &iconSrc, &dst);
            y += ICON_SZ + 30;
        }

        drawTextCentered(i18n::get(StrKey::LauncherPromptTitle), popX + POP_W / 2, y, T().text, fontLarge_);
        y += 44;

        for (auto& wl : wrapText(i18n::get(StrKey::LauncherPromptBody), font_, maxTextW)) {
            drawTextCentered(wl, popX + POP_W / 2, y, T().textDim, font_);
            y += 24;
        }

        drawHintLineCentered(i18n::get(StrKey::LauncherPromptFooter), popX + POP_W / 2, popY + POP_H - 26, T().textDim);

        SDL_RenderPresent(renderer_);
        SDL_Delay(16);
    }
    if (icon) SDL_DestroyTexture(icon);
    if (result == 1) attemptLauncherForwarderInstall();
}

void UI::showWorking(const std::string& msg) {
    if (!renderer_) return;
    markDirty(); // Force redraw after modal returns

    SDL_SetRenderDrawColor(renderer_, T().bg.r, T().bg.g, T().bg.b, 255);
    SDL_RenderClear(renderer_);

    // Progress mode if msg contains "%": layout ordinato titolo / barra / stats,
    // ognuno nel suo slot senza sovrapposizioni (niente gear in questo modo).
    int pct = -1;
    {
        size_t p = msg.find('%');
        if (p != std::string::npos && p > 0) {
            // Cerca l'inizio del numero prima di '%', tollera '(' e spazi
            // (es. " (10%) 1/10" o " 10% (1/10)") cosi' la prima riga
            // stabile non deve per forza essere " 10%".
            size_t s = p;
            while (s > 0 && std::isdigit((unsigned char)msg[s - 1])) s--;
            if (s < p) {
                pct = std::atoi(msg.substr(s, p - s).c_str());
                if (pct < 0) pct = -1;
                if (pct > 100) pct = 100;
            }
        }
    }

    // Dark card behind gear + message — same box for every showWorking() state
    // (plain message, gear, and download progress) so the update flow doesn't
    // resize the popup between steps.
    constexpr int POP_W = 400;
    constexpr int POP_H = 160;
    int popX = (SCREEN_W - POP_W) / 2;
    int popY = (SCREEN_H - POP_H) / 2;
    drawRoundRect(popX, popY, POP_W, POP_H, 16, T().panelBg);
    drawRoundRectOutline(popX, popY, POP_W, POP_H, 16, T().textDim, 2);

    if (pct >= 0) {
        // "Downloading\n  45% ..." -> title / bar / stats, laid out to fit the
        // same 160px card as the plain popup.
        std::string title = msg, stats;
        size_t nl = msg.find('\n');
        if (nl != std::string::npos) {
            title = msg.substr(0, nl);
            stats = msg.substr(nl + 1);
            size_t f = stats.find_first_not_of(" \t");
            if (f != std::string::npos) stats = stats.substr(f);
        }
        drawTextCentered(title, SCREEN_W / 2, popY + 44, T().text, font_);
        constexpr int BAR_W = 300, BAR_H = 16;
        int barX = (SCREEN_W - BAR_W) / 2;
        int barY = popY + 78;
        drawRect(barX, barY, BAR_W, BAR_H, T().textDim);
        if (pct > 0)
            drawRect(barX + 2, barY + 2, (BAR_W - 4) * pct / 100, BAR_H - 4, T().arrow);
        if (!stats.empty())
            drawTextCentered(stats, SCREEN_W / 2, popY + 124, T().textDim, fontSmall_);
        SDL_RenderPresent(renderer_);
        return;
    }

    // Draw gear icon
    int gearCX = SCREEN_W / 2;
    int gearCY = popY + 58;
    constexpr int OUTER_R = 28;
    constexpr int INNER_R = 18;
    constexpr int HOLE_R  = 9;
    constexpr int TEETH    = 8;
    constexpr int TOOTH_W  = 12;
    constexpr int TOOTH_H  = 14;

    // Filled circle helper (scanline)
    auto fillCircle = [&](int cx, int cy, int r, SDL_Color c) {
        SDL_SetRenderDrawColor(renderer_, c.r, c.g, c.b, c.a);
        for (int dy = -r; dy <= r; dy++) {
            int dx = static_cast<int>(std::sqrt(r * r - dy * dy));
            SDL_RenderDrawLine(renderer_, cx - dx, cy + dy, cx + dx, cy + dy);
        }
    };

    // Tooth rectangles around the gear (8 teeth at 45-degree intervals)
    SDL_Color gearColor = T().arrow;
    SDL_SetRenderDrawColor(renderer_, gearColor.r, gearColor.g, gearColor.b, gearColor.a);
    for (int i = 0; i < TEETH; i++) {
        double angle = i * (3.14159265 * 2.0 / TEETH);
        int tx = gearCX + static_cast<int>((INNER_R + TOOTH_H / 2) * std::cos(angle));
        int ty = gearCY + static_cast<int>((INNER_R + TOOTH_H / 2) * std::sin(angle));
        SDL_Rect tooth = {tx - TOOTH_W / 2, ty - TOOTH_W / 2, TOOTH_W, TOOTH_W};
        SDL_RenderFillRect(renderer_, &tooth);
    }

    // Gear body circle
    fillCircle(gearCX, gearCY, OUTER_R, gearColor);

    // Center hole
    fillCircle(gearCX, gearCY, HOLE_R, T().panelBg);

    // Message text below gear: wrap entro la card (max 2 righe), mai fuori.
    auto lines = wrapText(msg, font_, POP_W - 40);
    int ty = popY + POP_H - 32 - (int)(lines.size() > 1 ? (lines.size() - 1) * 22 : 0);
    for (size_t i = 0; i < lines.size() && i < 2; i++)
        drawTextCentered(lines[i], SCREEN_W / 2, ty + (int)i * 22, T().text, font_);

    SDL_RenderPresent(renderer_);
}

void UI::updateRemoteRole(const std::string& host) {
    std::string role = remoteSyncRole(host);
    remoteIsServer_ = (role.find("hub") != std::string::npos) ||
        (role.empty() && !Settings::syncServerInstance().empty());
    syncLastErr_.clear(); // connesso: l'errore vecchio non vale piu'
    DebugLog::line("remote sync: ruolo %s -> %s", host.c_str(),
                   remoteIsServer_ ? "server" : "device");
}

void UI::run(const std::string& basePath, const std::string& savePath) {
    basePath_ = basePath;
    savePath_ = savePath;
    Settings::init(basePath_); // settings.cfg (+ migrate legacy una tantum)
    uint32_t runT0 = SDL_GetTicks();
    auto runMark = [&](const char* what) {
        DebugLog::line("boot: +%ums %s", SDL_GetTicks() - runT0, what);
    };

    // Consolidate a pending self-update before anything else, so a launch from
    // hbmenu/forwarder always ends up on the freshly installed .nro. When it
    // returns true we are running from the throw-away .nro.new and the real
    // .nro has just been written: bounce straight into it (one quick
    // "Updating…" frame) instead of letting the user touch the .new instance.
    // Safety net: main() normally does this via tryUpdateBounce() before we get
    // here, so on a normal boot finalizePendingUpdate() returns false and this
    // is skipped. Kept in case the pending .new appears after main()'s check.
    // Qui siamo sempre nel boot canonico (il boot .new lo gestisce main()),
    // quindi runningIsNew=false: mai copiare, solo re-arm.
    if (finalizePendingUpdate(false)) {
        showWorking(i18n::get(StrKey::UpdateUpdating));
        SDL_Delay(150);
        return;  // main() cleans up -> libnx exit chainloads nextLoad (the real .nro)
    }

    // Load persisted theme
    themeIndex_ = loadThemeIndex(basePath_);
    zoomGrow_ = loadZoomGrow(basePath_);
    gameSelectorLayout_ = (GameSelectorLayout)loadGameSelectorLayout(basePath_);
    theme_ = &getTheme(themeIndex_);
    loadFavorites();
    galPreloadCacheFromDisk(); // party/OT/dex subito al primo draw, niente "..."

    // Load persisted crypto engine (PK/OH)
    int cryptoVal = loadCryptoEngine(basePath_);
    g_cryptoEngine = (cryptoVal == 1) ? CryptoEngine::OH : CryptoEngine::PK;

    // Load import-path settings (which folders to scan for emulator saves —
    // always seeds basePath_+"import/" if the config is missing/empty).
    importPaths_ = loadImportPaths(basePath_);
    autoCheckUsb_ = loadAutoCheckUsb(basePath_);
    for (auto& e : importPaths_)
        DebugLog::line("boot: import path [%s] %s", e.enabled ? "on" : "off", e.path.c_str());

    // All games in menu order
    constexpr GameType allGames[] = {
        GameType::GP, GameType::GE, GameType::Sw, GameType::Sh,
        GameType::BD, GameType::SP, GameType::LA, GameType::S,
        GameType::V, GameType::ZA, GameType::FR, GameType::LG,
        GameType::FR_ES, GameType::LG_ES, GameType::FR_DE, GameType::LG_DE,
        GameType::FR_IT, GameType::LG_IT, GameType::FR_FR, GameType::LG_FR,
        GameType::FR_JA, GameType::LG_JA
    };

    // Fill availableGames_ with only the games actually present on the console
    // (installed, or with account savedata). Applet mode / the no-profile
    // fallback used to list all 22 GameType entries, so uninstalled titles
    // (all 12 FireRed/LeafGreen locales, Legends Z-A) showed up as icon-less
    // phantom rows. If enumeration returns nothing, fall back to listing all.
    auto fillPresentGames = [&]() {
        std::set<uint64_t> present = account_.presentApplications();
        availableGames_.clear();
        availableGamesNative_.clear();
        if (!present.empty()) {
            for (GameType g : allGames)
                if (present.count(titleIdOf(g))) {
                    availableGames_.push_back(g);
                    availableGamesNative_.push_back(1);
                }
        }
#ifndef OH_LINUX
        if (present.empty() || availableGames_.empty()) {
            availableGames_.assign(std::begin(allGames), std::end(allGames));
            // Fallback senza profilo: phantom titleId, mai import.
            availableGamesNative_.assign(availableGames_.size(), 1);
        }
#else
        DebugLog::line("r36s: fillPresentGames present=%zu avail(before import)=%zu", present.size(), availableGames_.size());
#endif
        appendImportedGames();
        // Le ROM senza save (Settings::showRomsWithoutSave()) sono gia'
        // incluse qui sopra: scanImportPaths() le produce come ImportedGame
        // hasSave=false, e appendImportedGames() le aggiunge ad
        // availableGames_ come ogni altro import.
        applyFavoritesOrder();
#ifdef OH_LINUX
        // Save accanto alle ROM <-> dir RetroArch (solo copia, vedi
        // save_filesync.h): prima dell'import, cosi' scan e telefono vedono
        // lo stato specchiato, non quello pre-copia.
        syncRomsSavesToRetroarch();
        DebugLog::line("r36s: fillPresentGames dopo import=%zu", availableGames_.size());
#endif
    };

    if (appletMode_) {
        // Applet mode: skip profile, bank-only access
        screen_ = AppScreen::GameSelector;
        fillPresentGames();
        refreshBankCounts();
        showWorking(i18n::get(StrKey::LoadingGameIcons));
        runMark("prima icone");
        loadGameIcons();
        runMark("icone pronte");
        showMessageAndWait(i18n::get(StrKey::AppletTitle),
            i18n::get(StrKey::AppletBody));
    } else {
        showWorking(i18n::get(StrKey::LoadingProfiles));
        runMark("prima profili");
        if (account_.init() && account_.loadProfiles(renderer_)) {
            runMark("profili pronti");
            // Utente predefinito: salta il selettore profili (torna a chiedere
            // se il profilo non esiste piu o non ha save).
            int autoIdx = defaultUserIndex();
            if (autoIdx >= 0) {
                selectProfile(autoIdx);
                DebugLog::line("boot: utente predefinito #%d", autoIdx);
            }
            if (autoIdx < 0 || availableGames_.empty())
                screen_ = AppScreen::ProfileSelector;
        } else {
            runMark("no profili");
            screen_ = AppScreen::GameSelector;
            fillPresentGames();
            refreshBankCounts();
            showWorking(i18n::get(StrKey::LoadingGameIcons));
            runMark("prima icone");
            loadGameIcons();
            runMark("icone pronte");
        }
    }

    // Rilevamento mGBA una tantum (v1): fatto qui cosi' e' gia' pronto per
    // il tasto rapido in Galleria, non solo quando si apre Impostazioni.
    ensureMgbaChecked();

    bool running = true;

    while (running) {
        // Diagnosi worker auto-update su qualsiasi screen (una riga per boot).
        autoUpdateLogOnceDone();
        // Auto-update al boot: se il thread in parallelo ha trovato una build
        // più recente, lancia il flusso update normale una sola volta quando
        // siamo nella home giochi o utenti (mai durante il boot, mai due volte).
        // Popup di scoperta "Installa launcher": valutato PRIMA del blocco
        // autoupdate qui sotto apposta, perche' autoUpdateTakeResult() (nel
        // blocco successivo) consuma subito lo stato non appena lo vede a
        // "done" -- se controllassimo autoUpdateFinishedWithoutUpdate() dopo,
        // lo troveremmo gia' azzerato nello stesso frame. One-shot per boot
        // (launcherPromptChecked_, solo RAM); se questo boot trova un
        // update invece, salta il turno e si ririprova al prossimo boot
        // pulito -- il "visto per sempre" vero resta su file.
        if (!launcherPromptChecked_ && (screen_ == AppScreen::GameSelector ||
                                        screen_ == AppScreen::ProfileSelector) &&
            autoUpdateFinishedWithoutUpdate()) {
            launcherPromptChecked_ = true;
            // Niente controllo su appletMode_: Sphaira crea il forwarder
            // anche avviato da Album (R su un gioco), quindi non e' un
            // prerequisito reale -- coerente con la voce Impostazioni,
            // che infatti non lo controlla piu' nemmeno lei.
            // Su Linux (R36S) niente popup: il launcher e' lo .sh nei ports,
            // il forwarder Switch non esiste qui (era solo confusione).
#ifndef OH_LINUX
            if (!hasSeenLauncherPrompt()) {
                showLauncherPromptPopup();
                markLauncherPromptSeen();
            }
#endif
        }
        if (!autoPrompted_ && (screen_ == AppScreen::GameSelector ||
                               screen_ == AppScreen::ProfileSelector)) {
            std::string newVer;
            if (autoUpdateTakeResult(newVer)) {
                autoPrompted_ = true;
                DebugLog::line("autoupdate: trovata v%s, apro check", newVer.c_str());
                markDirty();
                if (checkForUpdate(false)) {
                    running = false;
                    break;
                }
            }
        }
        // Scoperta automatica del device remoto (worker in background --
        // vedi il commento sopra la sua implementazione in remote_sync.cpp).
        // Parte SOLO dopo che l'autoupdate si e' sistemato (autoUpdateSettled:
        // mai partito, o finito comunque vada) -- l'aggiornamento viene
        // sempre prima e non deve mai competere per la rete con questo
        // worker (bug reale, gia' visto: vedi il commento sul fallback
        // rimosso in remoteSyncWorkerMain). remoteSyncWorkerStart() e' lei
        // stessa no-op dalla seconda chiamata in poi, quindi richiamarla ogni
        // frame una volta sistemato l'autoupdate costa solo una letture
        // atomica in piu'. Poll non bloccante, una volta per frame, su
        // qualsiasi schermata: costa solo una letture atomica nel caso
        // comune (Pending). Su Found si ricorda l'host (stesso posto in cui
        // lo salva il flusso manuale a fine login) cosi' la prossima
        // apertura di RemoteBox/DevSync lo trova gia' pronto.
        if (autoUpdateSettled()) {
            remoteSyncWorkerStart();
            std::string foundHost, foundToken;
            RemoteSyncWorkerResult wr = remoteSyncWorkerPoll(foundHost, foundToken);
            if (wr == RemoteSyncWorkerResult::Found) {
                remoteDeviceAvailable_ = true;
                remoteDeviceHost_ = foundHost;
                remoteDeviceToken_ = foundToken;
                Settings::setRemoteSyncHost(foundHost);
                updateRemoteRole(foundHost);
                markDirty();
                DebugLog::line("remote sync: device trovato in background su %s", foundHost.c_str());
            } else if (wr == RemoteSyncWorkerResult::NotFound) {
                DebugLog::line("remote sync: ricerca automatica in background senza esito");
            }
            // Prima config server (un solo popup per installazione, UN SOLO
            // tentativo per boot): se mai chiesto e niente associato, cerca
            // un hub in silenzio. Senza il flag once-per-boot girava OGNI
            // frame (bug reale: modale spinner permanente, sembrava un hang).
            // Senza hub asked resta 0 e riprova al prossimo boot.
            if (!firstConfigDone_ && !Settings::syncFirstAsked() &&
                Settings::syncServerInstance().empty() &&
                screen_ == AppScreen::GameSelector && !anyPopupOpen()) {
                firstConfigDone_ = true;
                remoteSyncFirstConfig();
            }
            // Preload galleria: una tantum a boot sistemato + poll per il
            // refresh a fine giro (niente sali-scendi per caricare tutto).
            if (!galPreStarted_) galPreloadStart();
            if (galPreloadPoll()) markDirty();
            // Spinner sync: mentre l'autoboot lavora, avanza l'angolo e
            // ridisegna ogni frame (stesso schema delle altre animazioni).
            if (remoteSyncAutoBootBusy()) {
                syncAnim_ -= 8.0f;
                if (syncAnim_ <= -360.0f) syncAnim_ += 360.0f;
                markDirty();
            }
            // Auto-sync boot verso il server (un solo tentativo, thread
            // dedicato): parte dallo stesso gate, consuma il poll una volta.
            // I marker save:/ si risolvono QUI sul main (mount rapidi mai sul
            // worker): lo snapshot passato al worker ha solo path reali.
            // Senza profilo giocatore l'autoboot non parte (lo chiede il
            // primo sync manuale o la riga Profilo in Impostazioni).
#ifdef OH_LINUX
            // R36S/ZyperOS: sync attivo (hub associato o autoboot) ma nessun
            // profilo -> lo chiede subito, una volta per avvio (tastiera a
            // schermo). Annullando l'autoboot resta fermo.
            if (!profilePromptDone_ && Settings::profileName().empty() &&
                (!Settings::syncServerInstance().empty() || Settings::syncAutoBoot()) &&
                screen_ == AppScreen::GameSelector && !anyPopupOpen()) {
                profilePromptDone_ = true;
                editProfile();
            }
            const bool profileOk = !Settings::profileName().empty();
#else
            const bool profileOk = true; // Switch: identita' OT/TID come prima
#endif
            if (!autoBootLaunched_ && profileOk) {
                autoBootLaunched_ = true;
                std::vector<ImportedGame> snap = importedGames_;
                // importedGames_ = scanImportPaths(), solo ROM in sdmc:/roms/:
                // senza questo i nativi FR/LG Switch non esistono per l'autoboot
                // e il two-way confronta sempre e solo la copia ROM, anche se
                // e' ferma da giorni (bug reale, 2026-09-28: "sha identico" contro
                // un .sav mai piu' toccato mentre il nativo Switch era diverso).
                appendNativeSwitchSaveCandidates(snap);
                ensureDir((basePath_ + "remote_sync_tmp/").c_str());
                for (auto& ig : snap) {
                    if (ig.filePath.rfind("save:/", 0) != 0) continue;
                    int profileIdx = (selectedProfile_ >= 0 &&
                                      account_.hasSaveData(selectedProfile_, ig.type))
                                         ? selectedProfile_
                                         : -1;
                    if (profileIdx < 0) {
                        for (int p = 0; p < account_.profileCount(); p++)
                            if (account_.hasSaveData(p, ig.type)) { profileIdx = p; break; }
                    }
                    if (profileIdx < 0) { ig.filePath.clear(); continue; }
                    std::string mnt = account_.mountSave(profileIdx, ig.type);
                    if (mnt.empty()) { ig.filePath.clear(); continue; }
                    // Nome unico per tipo: FR e LG condividono gameTag
                    // ("FRLG") e si sovrascriverebbero a vicenda.
                    std::string dst = basePath_ + "remote_sync_tmp/auto_" +
                                      std::to_string((int)ig.type) + ".tmp";
                    // Diagnostica nativi: profilo, size e sha del mount.
                    {
                        struct stat dstSt;
                        if (stat(dst.c_str(), &dstSt) == 0) {
                            DebugLog::line(
                                "remote sync: pre-resolve %s profilo=%d size=%lld sha=%s",
                                gameInfo(ig.type).gameTag, profileIdx,
                                (long long)dstSt.st_size,
                                sha256HexFile(dst).substr(0, 12).c_str());
                        }
                    }
                    {
                        std::ifstream in(mnt + saveFileNameOf(ig.type), std::ios::binary);
                        if (in.is_open()) {
                            std::ofstream out(dst, std::ios::binary | std::ios::trunc);
                            if (out.is_open()) {
                                out << in.rdbuf();
                                if (out.good()) ig.filePath = dst;
                                else ig.filePath.clear();
                            } else ig.filePath.clear();
                        } else ig.filePath.clear();
                    }
                    account_.unmountSave();
                }
                std::string fileDir = romsDir();
                std::string importDir = importPaths_.empty() ? (basePath_ + "import/")
                                                             : importPaths_.front().path;
                remoteSyncAutoBootStart(snap, fileDir, importDir, basePath_ + "remote_sync_tmp/");
            }
            {
                std::string ah, at;
                int aup = 0, adown = 0;
                bool aproblem = false;
                std::string aproblemMsg;
                if (remoteSyncAutoBootPoll(ah, at, aup, adown, aproblem, aproblemMsg)) {
                    remoteDeviceAvailable_ = true;
                    remoteDeviceHost_ = ah;
                    remoteDeviceToken_ = at;
                    updateRemoteRole(ah);
                    if (adown > 0) { rescanImportedGames(); galInvalidateAll(); }
                    // Save nativi scaricati dal worker in un tmp (mai scritti
                    // direttamente li': mountSave/commitSave vogliono il main,
                    // vedi remote_sync.h) -- si applicano ora, qui.
                    std::vector<NativeSyncWrite> pendingNative;
                    if (remoteSyncAutoBootTakePendingNative(pendingNative)) {
                        for (const auto& pw : pendingNative) {
                            bool ok = writeNativeSwitchSave(pw.tmpFile, pw.type);
                            DebugLog::line("remote sync: autoboot, scrittura nativa %s %s",
                                           gameInfo(pw.type).gameTag, ok ? "OK" : "FALLITA");
                            if (!ok) {
                                aproblem = true;
                                aproblemMsg = std::string(gameInfo(pw.type).gameTag) + ": scrittura nativa fallita";
                            }
                            std::remove(pw.tmpFile.c_str());
                        }
                        rescanImportedGames();
                        galInvalidateAll();
                    }
                    syncDockState_ = aproblem ? 0 : 1;
                    if (aproblem) {
                        syncProblem_ = true;
                        syncLastErr_ = aproblemMsg;
                        DebugLog::line("remote sync: warn icon ON (%s)", aproblemMsg.c_str());
                    } else if (syncProblem_) {
                        syncProblem_ = false; // giro pulito (es. retry dopo kind=1): via il warn
                        syncLastErr_.clear();
                        DebugLog::line("remote sync: warn icon OFF (autoboot pulito)");
                    }
                    markDirty();
                    DebugLog::line("remote sync: server visto in background su %s (up=%d down=%d)",
                                   ah.c_str(), aup, adown);
                }
                // Fallimento autoboot: warn in barra + errore in pagina sync.
                int akind = 0;
                std::string adetail;
                if (remoteSyncAutoBootFailPoll(akind, adetail)) {
                    syncProblem_ = true;
                    if (akind == 1) syncLastErr_ = i18n::get(StrKey::SyncErrNoServer);
                    else if (akind == 3) syncLastErr_ = i18n::get(StrKey::SyncErrCreds);
                    else syncLastErr_ = i18n::get(StrKey::SyncErrUnreach);
                    markDirty();
                    DebugLog::line("remote sync: autoboot fallito kind=%d (%s)",
                                   akind, adetail.c_str());
                    if (akind == 1) autoBootNoServerPending_ = true;
                }
                // Hub non visto da mDNS al boot ma il device risulta vivo (worker
                // di presenza): il multicast era solo in ritardo, ritenta una volta.
                // Solo server (role=hub): su un peer role=device il retry
                // richiederebbe l'hub e fallirebbe daccapo.
                if (autoBootNoServerPending_ && remoteDeviceAvailable_ &&
                    remoteIsServer_ && !remoteDeviceHost_.empty()) {
                    autoBootNoServerPending_ = false;
                    bool started = remoteSyncAutoBootRetryNoServer();
                    DebugLog::line("remote sync: autoboot, retry dopo kind=1 %s",
                                   started ? "avviato" : "non avviato");
                    if (started) markDirty();
                }
            }
            // Il device trovato potrebbe essere sparito nel frattempo
            // (Switch/box remoto riacceso, cambio rete, ecc.):
            // remoteSyncWorkerStart() tenta la scoperta una sola volta per
            // boot (vedi il commento sopra), quindi senza questo controllo
            // l'app lo considererebbe "trovato" per sempre. Ping leggero
            // gestito internamente da remoteSyncWatchdogCheck(): al massimo
            // una volta ogni un paio di minuti e MAI durante un uso attivo.
            if (remoteDeviceAvailable_ && !remoteDeviceHost_.empty()) {
                if (!remoteSyncWatchdogCheck(remoteDeviceHost_)) {
                    remoteDeviceAvailable_ = false;
                    remoteIsServer_ = false;
                    syncProblem_ = false; // disconnesso: nessuna icona
                    syncDockState_ = 0;
                    markDirty();
                }
            }
        }
        // About popup intercepts input from any screen
        if (showAbout_) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT) { running = false; break; }
                if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                    if (event.cbutton.button == SDL_CONTROLLER_BUTTON_BACK ||
                        event.cbutton.button == SDL_CONTROLLER_BUTTON_A)
                        { showAbout_ = false; markDirty(); }
                }
            }
            if (!showAbout_) continue; // dismissed — let main draw section handle it
            if (dirty_) {
                dirty_ = false; // prima del draw: i markDirty durante il draw restano
                if (theme_ != lastTheme_) { clearTextCache(); lastTheme_ = theme_; }
                // Draw the underlying screen, then about popup on top
                if (screen_ == AppScreen::ProfileSelector) drawProfileSelectorFrame();
                else if (screen_ == AppScreen::GameSelector) {
                    drawGameSelectorFrame();
                    if (showGameSelMenu_) drawGameSelMenuPopup();
                    if (showGamePick_) drawGamePickPopup();
                    if (showSettings_) drawSettingsPopup();
                if (showSaveMenu_) drawSaveMenuPopup();
                if (showBackpack_) drawBackpackPopup();
                if (showBackupList_) drawBackupListPopup();
                if (showCrashList_) drawCrashListPopup();
                }
                else if (screen_ == AppScreen::BankSelector) drawBankSelectorFrame();
                else drawFrame();
                drawAboutPopup();
                SDL_RenderPresent(renderer_);
            }
            SDL_Delay(16);
            continue;
        }

        // Theme selector intercepts input from any screen
        if (showThemeSelector_) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT) { running = false; break; }
                if (event.type == SDL_CONTROLLERAXISMOTION) {
                    if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX ||
                        event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                        int16_t lx = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTX);
                        int16_t ly = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTY);
                        updateStick(lx, ly);
                    }
                }
                if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                    markDirty();
                    switch (event.cbutton.button) {
                        case SDL_CONTROLLER_BUTTON_DPAD_UP:
                            themeSelCursor_ = (themeSelCursor_ + THEME_COUNT - 1) % THEME_COUNT;
                            theme_ = &getTheme(themeSelCursor_);
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                            themeSelCursor_ = (themeSelCursor_ + 1) % THEME_COUNT;
                            theme_ = &getTheme(themeSelCursor_);
                            break;
                        case SDL_CONTROLLER_BUTTON_B: // Switch A = confirm
                            themeIndex_ = themeSelCursor_;
                            theme_ = &getTheme(themeIndex_);
                            saveThemeIndex(basePath_, themeIndex_);
                            showThemeSelector_ = false;
                            showMenu_ = false;
                            break;
                        case SDL_CONTROLLER_BUTTON_A: // Switch B = cancel
                        case SDL_CONTROLLER_BUTTON_X: // Switch Y = cancel
                            themeIndex_ = themeSelOriginal_;
                            theme_ = &getTheme(themeIndex_);
                            showThemeSelector_ = false;
                            break;
                    }
                }
            }
            // Joystick repeat
            if (stickDirY_ != 0) {
                uint32_t now = SDL_GetTicks();
                uint32_t delay = stickMoved_ ? STICK_REPEAT_DELAY : STICK_INITIAL_DELAY;
                if (now - stickMoveTime_ >= delay) {
                    themeSelCursor_ = (themeSelCursor_ + (stickDirY_ > 0 ? 1 : THEME_COUNT - 1)) % THEME_COUNT;
                    theme_ = &getTheme(themeSelCursor_);
                    stickMoveTime_ = now;
                    stickMoved_ = true;
                    markDirty();
                }
            }
            if (!showThemeSelector_) continue; // dismissed — let main draw section handle it
            if (dirty_) {
                dirty_ = false; // prima del draw: i markDirty durante il draw restano
                if (theme_ != lastTheme_) { clearTextCache(); lastTheme_ = theme_; }
                // Draw the underlying screen, then theme popup on top
                if (screen_ == AppScreen::ProfileSelector) drawProfileSelectorFrame();
                else if (screen_ == AppScreen::GameSelector) {
                    drawGameSelectorFrame();
                    if (showGameSelMenu_) drawGameSelMenuPopup();
                    if (showGamePick_) drawGamePickPopup();
                    if (showSettings_) drawSettingsPopup();
                if (showSaveMenu_) drawSaveMenuPopup();
                if (showBackpack_) drawBackpackPopup();
                if (showBackupList_) drawBackupListPopup();
                if (showCrashList_) drawCrashListPopup();
                }
                else if (screen_ == AppScreen::BankSelector) drawBankSelectorFrame();
                else drawFrame();
                drawThemeSelectorPopup();
                SDL_RenderPresent(renderer_);
            }
            SDL_Delay(16);
            continue;
        }

        // Folder browser (opened from "+ Add path...") sits on top of the
        // import settings popup. Always redraws while open: the import block
        // below clears dirty_ in the same frame the browser opens, so a
        // dirty_-gated draw here would never fire (black popup bug).
        if (showFolderBrowser_) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT) { running = false; break; }
                handleFolderBrowserInput(event);
            }
            if (!showFolderBrowser_) continue; // dismissed — let main draw section handle it
            // Hold-repeat for DPad (physical state) and left stick: initial
            // 400ms, then 70ms steps, so long lists scroll fast.
            {
                uint32_t now = SDL_GetTicks();
                int holdDir = 0;
                if (SDL_GameControllerGetButton(pad_, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) holdDir = 1;
                else if (SDL_GameControllerGetButton(pad_, SDL_CONTROLLER_BUTTON_DPAD_UP)) holdDir = -1;
                int stickDir = 0;
                if (holdDir == 0 && pad_) {
                    int16_t ly = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTY);
                    if (ly > 12000) stickDir = 1;
                    else if (ly < -12000) stickDir = -1;
                }
                int dir = (holdDir != 0) ? holdDir : stickDir;
                if (dir == 0) {
                    folderRepeatDir_ = 0;
                    folderRepeatFast_ = false;
                } else {
                    if (folderRepeatDir_ == 0) {
                        // First step immediately (like BUTTONDOWN), then repeat.
                        folderMoveCursor(dir);
                        folderRepeatDir_ = dir;
                        folderRepeatTime_ = now;
                        folderRepeatFast_ = false;
                    } else if (dir == folderRepeatDir_) {
                        uint32_t delay = folderRepeatFast_ ? 70 : 400;
                        if (now - folderRepeatTime_ >= delay) {
                            folderMoveCursor(dir);
                            folderRepeatTime_ = now;
                            folderRepeatFast_ = true;
                        }
                    }
                }
            }
            if (theme_ != lastTheme_) { clearTextCache(); lastTheme_ = theme_; }
            if (screen_ == AppScreen::ProfileSelector) drawProfileSelectorFrame();
            else if (screen_ == AppScreen::GameSelector) {
                drawGameSelectorFrame();
                if (showRadialMenu_) drawRadialMenu();
                if (showGameSelMenu_) drawGameSelMenuPopup();
                if (showGamePick_) drawGamePickPopup();
                    if (showSettings_) drawSettingsPopup();
                if (showSaveMenu_) drawSaveMenuPopup();
                if (showBackpack_) drawBackpackPopup();
                if (showBackupList_) drawBackupListPopup();
                if (showCrashList_) drawCrashListPopup();
                if (showTradeList_) drawTradeListPopup();
            }
            else if (screen_ == AppScreen::BankSelector) drawBankSelectorFrame();
            else drawFrame();
            drawImportSettingsPopup();
            drawFolderBrowserPopup();
            SDL_RenderPresent(renderer_);
            SDL_Delay(16);
            continue;
        }

        // Import-path settings intercepts input from any screen
        if (showImportSettings_) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT) { running = false; break; }
                if (event.type == SDL_CONTROLLERAXISMOTION) {
                    if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX ||
                        event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                        int16_t lx = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTX);
                        int16_t ly = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTY);
                        updateStick(lx, ly);
                    }
                }
                if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                    markDirty();
                    // Row 0 = autoCheckUsb_ toggle, rows 1..N = importPaths_
                    // (path index = cursor-1), row N+1 = "Add path...".
                    int rows = (int)importPaths_.size() + 2;
                    switch (event.cbutton.button) {
                        case SDL_CONTROLLER_BUTTON_DPAD_UP:
                            importSettingsCursor_ = (importSettingsCursor_ + rows - 1) % rows;
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                            importSettingsCursor_ = (importSettingsCursor_ + 1) % rows;
                            break;
                        case SDL_CONTROLLER_BUTTON_B: // Switch A = toggle / add
                            if (importSettingsCursor_ == 0) {
                                autoCheckUsb_ = !autoCheckUsb_;
                                saveAutoCheckUsb(basePath_, autoCheckUsb_);
                            } else if (importSettingsCursor_ == (int)importPaths_.size() + 1) {
                                // "+ Add path..." — folder browser instead of
                                // swkbd (typing paths with a pad is painful).
                                openFolderBrowser();
                            } else {
                                int pi = importSettingsCursor_ - 1;
                                importPaths_[pi].enabled = !importPaths_[pi].enabled;
                                saveImportPaths(basePath_, importPaths_);
                            }
                            break;
                        case SDL_CONTROLLER_BUTTON_Y: // Switch X = remove (the default import/ folder can't be removed)
                            if (importSettingsCursor_ >= 1 && importSettingsCursor_ <= (int)importPaths_.size()) {
                                int pi = importSettingsCursor_ - 1;
                                const std::string defaultPath = basePath_ + "import/";
                                if (importPaths_[pi].path != defaultPath) {
                                    importPaths_.erase(importPaths_.begin() + pi);
                                    saveImportPaths(basePath_, importPaths_);
                                    if (importSettingsCursor_ > 1) importSettingsCursor_--;
                                }
                            }
                            break;
                        case SDL_CONTROLLER_BUTTON_A: // Switch B = close
                        case SDL_CONTROLLER_BUTTON_X:
                        case SDL_CONTROLLER_BUTTON_BACK:
                            showImportSettings_ = false;
                            // Rescan right away — otherwise a path/toggle just
                            // changed here wouldn't show up until the next
                            // profile reselect or USB hotplug, which isn't
                            // discoverable from this screen.
                            rescanImportedGames();
                            if (importFromSettings_) {
                                importFromSettings_ = false;
                                showSettings_ = true; // torna dov'eri (cat/row intatti)
                                markDirty();
                            }
                            break;
                    }
                }
            }
            if (stickDirY_ != 0) {
                uint32_t now = SDL_GetTicks();
                uint32_t delay = stickMoved_ ? STICK_REPEAT_DELAY : STICK_INITIAL_DELAY;
                if (now - stickMoveTime_ >= delay) {
                    int rows = (int)importPaths_.size() + 2;
                    importSettingsCursor_ = (importSettingsCursor_ + (stickDirY_ > 0 ? 1 : rows - 1)) % rows;
                    stickMoveTime_ = now;
                    stickMoved_ = true;
                    markDirty();
                }
            }
            if (!showImportSettings_) continue; // dismissed — let main draw section handle it
            if (dirty_) {
                dirty_ = false; // prima del draw: i markDirty durante il draw restano
                if (theme_ != lastTheme_) { clearTextCache(); lastTheme_ = theme_; }
                if (screen_ == AppScreen::ProfileSelector) drawProfileSelectorFrame();
                else if (screen_ == AppScreen::GameSelector) {
                    drawGameSelectorFrame();
                    if (showGameSelMenu_) drawGameSelMenuPopup();
                    if (showGamePick_) drawGamePickPopup();
                    if (showSettings_) drawSettingsPopup();
                if (showSaveMenu_) drawSaveMenuPopup();
                if (showBackpack_) drawBackpackPopup();
                if (showBackupList_) drawBackupListPopup();
                if (showCrashList_) drawCrashListPopup();
                }
                else if (screen_ == AppScreen::BankSelector) drawBankSelectorFrame();
                else drawFrame();
                drawImportSettingsPopup();
                SDL_RenderPresent(renderer_);
            }
            SDL_Delay(16);
            continue;
        }

        // Language selector intercepts input from any screen
        if (showLanguageSelector_) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_QUIT) { running = false; break; }
                if (event.type == SDL_CONTROLLERAXISMOTION) {
                    if (event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX ||
                        event.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                        int16_t lx = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTX);
                        int16_t ly = SDL_GameControllerGetAxis(pad_, SDL_CONTROLLER_AXIS_LEFTY);
                        updateStick(lx, ly);
                    }
                }
                if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                    markDirty();
                    int langCount = (int)langList_.size();
                    switch (event.cbutton.button) {
                        case SDL_CONTROLLER_BUTTON_DPAD_UP:
                            langSelCursor_ = (langSelCursor_ + langCount - 1) % langCount;
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                            langSelCursor_ = (langSelCursor_ + 1) % langCount;
                            break;
                        case SDL_CONTROLLER_BUTTON_B: { // Switch A = confirm
                            std::string newLang = langList_[langSelCursor_];
                            i18n::init(newLang);
                            clearTextCache();
                            // Persist choice
                            Settings::setLanguage(newLang);
                            showLanguageSelector_ = false;
                            showMenu_ = false;
                            break;
                        }
                        case SDL_CONTROLLER_BUTTON_A: // Switch B = cancel
                        case SDL_CONTROLLER_BUTTON_X: // Switch Y = cancel
                            showLanguageSelector_ = false;
                            break;
                    }
                }
            }
            // Joystick repeat
            if (stickDirY_ != 0 && !langList_.empty()) {
                uint32_t now = SDL_GetTicks();
                uint32_t delay = stickMoved_ ? STICK_REPEAT_DELAY : STICK_INITIAL_DELAY;
                if (now - stickMoveTime_ >= delay) {
                    int langCount = (int)langList_.size();
                    langSelCursor_ = (langSelCursor_ + (stickDirY_ > 0 ? 1 : langCount - 1)) % langCount;
                    stickMoveTime_ = now;
                    stickMoved_ = true;
                    markDirty();
                }
            }
            if (!showLanguageSelector_) continue;
            if (dirty_) {
                dirty_ = false; // prima del draw: i markDirty durante il draw restano
                if (theme_ != lastTheme_) { clearTextCache(); lastTheme_ = theme_; }
                if (screen_ == AppScreen::ProfileSelector) drawProfileSelectorFrame();
                else if (screen_ == AppScreen::GameSelector) {
                    drawGameSelectorFrame();
                    if (showGameSelMenu_) drawGameSelMenuPopup();
                    if (showGamePick_) drawGamePickPopup();
                    if (showSettings_) drawSettingsPopup();
                if (showSaveMenu_) drawSaveMenuPopup();
                if (showBackpack_) drawBackpackPopup();
                if (showBackupList_) drawBackupListPopup();
                if (showCrashList_) drawCrashListPopup();
                }
                else if (screen_ == AppScreen::BankSelector) drawBankSelectorFrame();
                else drawFrame();
                drawLanguageSelectorPopup();
                SDL_RenderPresent(renderer_);
            }
            SDL_Delay(16);
            continue;
        }

#ifdef OH_USB_UPDATE
        // Hotplug: a USB drive inserted while on the game selector auto-runs the
        // update check. Cheap count poll, rising edge only.
        if (screen_ == AppScreen::GameSelector && !showGameSelMenu_) {
            static u32 s_lastUsbCount = 0;
            static u32 s_lastUsbPhys  = 0;
            u32 usbCount = usbHsFsGetMountedDeviceCount();
            u32 usbPhys  = usbHsFsGetPhysicalDeviceCount();
            if (usbCount != s_lastUsbCount || usbPhys != s_lastUsbPhys) {
                DebugLog::line("usb hotplug: physical %u->%u mounted %u->%u",
                               s_lastUsbPhys, usbPhys, s_lastUsbCount, usbCount);
                if (DebugLog::enabled() && usbPhys > 0 && usbCount == 0)
                    DebugLog::line("usb hotplug: drive present but no FAT volume mounted (blank MBR? reformat MBR+FAT32)");
            }
            bool rising = (usbCount > s_lastUsbCount);
            bool falling = (usbCount < s_lastUsbCount);
            s_lastUsbCount = usbCount;
            s_lastUsbPhys  = usbPhys;
            // Only once per session: a drive being re-seated shouldn't keep
            // re-entering the full update flow (dialogs + possible restart).
            static bool s_didHotplugCheck = false;
            if (rising && !s_didHotplugCheck) {
                s_didHotplugCheck = true;
                DebugLog::line("usb hotplug: running update check (USB-only)");
                if (checkForUpdate(true)) { running = false; break; }
                markDirty();
            }
            // Import scan re-runs on every insertion (not once-per-session
            // like the update check above): the user may swap in a different
            // drive with different emulator saves later in the same session.
            // SD-configured import paths appear passively next time the game
            // list is (re)built; a "usb:" path only ever resolves once a
            // drive is actually mounted, so this is the one that needs an
            // explicit rescan + popup on hotplug.
            if (rising)
                rescanImportedGames();
            // Falling edge (drive pulled or lost): USB games must leave the
            // list or A-press would open stale entries. Silent by design —
            // rescanImportedGames() popups only on newly found games.
            if (falling) {
                DebugLog::line("usb hotplug: drive removed, rescanning imports");
                rescanImportedGames();
                markDirty();
            }
        }
#endif

        AppScreen screenBefore = screen_;
        if (screen_ == AppScreen::ProfileSelector) {
            handleProfileSelectorInput(running);
        } else if (screen_ == AppScreen::GameSelector) {
            handleGameSelectorInput(running);
            // Ticker animazione pulsanti bassi: va avanti anche senza input
            // (es. chiavetta inserita a schermo fermo), 60fps dal loop.
            if (bottomButtonsAnim()) markDirty();
        } else if (screen_ == AppScreen::BankSelector) {
            handleBankSelectorInput(running);
        } else {
            handleInput(running);
            if (saveNow_) {
                if (!confirmQuitWithHold()) {
                    // Quit con mano occupata + B: resta, niente save.
                    saveNow_ = false;
                    running = true;
                } else if (!saveBankFiles()) {
                    saveNow_ = false;
                    running = true;
                } else if (!persistGameSaveIfDirty()) {
                    // Save & Quit abortito (party vuota + B al dialogo):
                    // resta nel gioco, niente save, memoria intatta.
                    saveNow_ = false;
                    running = true;
                } else {
                    saveNow_ = false;
                }
            }
        }
        // running just went false (quit, or checkForUpdate() is about to
        // restart us): skip the redraw below entirely. Otherwise this same
        // iteration still falls through to it before the while() condition is
        // re-checked, drawing one more frame of the screen underneath — which
        // for an update meant a flash of the game selector overwriting the
        // "Updating…" card checkForUpdate() had just presented, right before
        // the process exits. Whatever was last presented (or nothing) stays.
        if (!running) break;

        // Screen transition always triggers redraw
        if (screen_ != screenBefore)
            markDirty();
        // If a popup just activated, skip drawing here — the popup branch
        // will handle it next iteration with dirty_ still set.
        if (dirty_ && !showAbout_ && !showThemeSelector_ && !showLanguageSelector_ && !showImportSettings_) {
            dirty_ = false; // prima del draw: i markDirty durante il draw restano
            if (theme_ != lastTheme_) {
                clearTextCache();
                lastTheme_ = theme_;
            }
            if (screen_ == AppScreen::ProfileSelector) drawProfileSelectorFrame();
            else if (screen_ == AppScreen::GameSelector) {
                drawGameSelectorFrame();
                if (showRadialMenu_) drawRadialMenu();
                if (showGameSelMenu_) drawGameSelMenuPopup();
                if (showGamePick_) drawGamePickPopup();
                    if (showSettings_) drawSettingsPopup();
                if (showSaveMenu_) drawSaveMenuPopup();
                if (showBackpack_) drawBackpackPopup();
                if (showBackupList_) drawBackupListPopup();
                if (showCrashList_) drawCrashListPopup();
                if (showTradeList_) drawTradeListPopup();
            }
            else if (screen_ == AppScreen::BankSelector) drawBankSelectorFrame();
            else drawFrame();
            SDL_RenderPresent(renderer_);
        }
        SDL_Delay(16);
    }
    DebugLog::line("run loop exit (clean)");

    account_.unmountSave();
    account_.shutdown();
}

// Wrapper per i punti di "conferma" sul selettore giochi (tap/A sulla card
// quando il menu radiale e' disattivo): una ROM senza save (Settings::
// showRomsWithoutSave()) non ha alcun box da aprire, quindi selectGame()
// fallirebbe con un Mount Error -- qui si comporta invece come il pulsante
// "Avvia" del launcher. Il chiamante deve aver gia' impostato gameSelCursor_
// sull'indice giusto (requestLaunchGame() legge da li'), come fanno gia'
// tutti i call-site esistenti prima di selezionare/lanciare.
void UI::selectOrLaunchGame(GameType game, int occurrence, bool& running) {
    if (importedIsRomOnly(game, occurrence)) {
        requestLaunchGame(running);
        return;
    }
    selectGame(game, occurrence);
}

void UI::selectGame(GameType game, int occurrence) {
    // Backup del gioco precedente se modificato (prima di cambiare).
    backupOnExitIfNeeded();
    exitBackedUp_ = false;
    uint32_t openT0 = SDL_GetTicks();
    selectedGame_ = game;
    selectedOccurrence_ = occurrence;
    partyCursor_ = -1; // save changes: drop any OT-strip focus
    detailParty_ = -1;
    invalidateAllSlotDisplays();
    availableSpecies_.clear(); // rebuild on next species picker open
    save_.setGameType(game);
    bankLeft_.setGameType(game);

    if (isDualBankMode()) {
        // Switching game in dual/applet browsing: no bank is open for the new
        // game. Clearing both sides is what stops a stale activeBankName_ from
        // a previous game from tripping the "already open" check (and from
        // making B in the bank list jump to the main view).
        leftBankName_.clear();
        leftBankPath_.clear();
        activeBankName_.clear();
        activeBankPath_.clear();
        bankSelTarget_ = Panel::Bank;
    }

    if (!isDualBankMode()) {
        showWorking(i18n::get(StrKey::LoadingSaveData));
        activeSaveIsRemote_ = false;

        // FR/LG sono l'unica famiglia che puo' essere SIA nativa (titleId
        // reale, AccountManager -- chi possiede il titolo Switch/NSO GBA)
        // SIA import da file (ROM GBA scansionata -- l'unico modo di
        // averli su R36S/ArkOS, dove non esiste alcun titolo "installato").
        // Le altre famiglie qui sotto sono sempre e solo import, quindi
        // basta il GameType a deciderlo; per FR/LG serve invece controllare
        // se QUESTA occorrenza specifica ha davvero un path di import --
        // importedSavePath() ritorna "" quando non lo trova, il che
        // coincide comodamente con "non e' un import, prova il mount
        // nativo" (branch sotto). Prima mancava del tutto: un FireRed/
        // LeafGreen import restava senza nessuna delle due strade valide
        // e cadeva nel ramo finale "else" (path fittizio "basePath_+main",
        // mai esistito), fallendo il load in silenzio.
        // occurrence < 0 = tile nativa (vedi importedOccurrence): mai
        // lookup fra gli import, dritto al mount. Prima la nativa
        // risolveva occ 0 = primo import, aprendo il save della ROM.
        std::string frlgImportPath =
            (isFRLG(game) && occurrence >= 0) ? importedSavePath(game, occurrence) : std::string();

        if (isImportedFile(game) || isGen1File(game) || isGen2File(game) ||
            isGen45File(game) || isGen6XY(game) || isGen6ORAS(game) || isGen7SM(game) || isGen7USUM(game) ||
            !frlgImportPath.empty()) {
            // File-backed game (scanned emulator save) — no titleId, no
            // AccountManager mount/backup: load straight from the resolved
            // path found by appendImportedGames(). Read/write both go
            // through this same file (SaveFile::load()/save() already route
            // GBA through loadGBA()/saveGBA(), GB through loadGB()/saveGB()
            // and GBC through loadGBC()/saveGBC), so GBA writes
            // land directly on the user's own emulator save. Tutte le famiglie
            // file-backed sono scrivibili (GB/GBC/GBA/DS/3DS con write-back +
            // CRC ricalcolati dove servono).
            savePath_ = isFRLG(game) ? frlgImportPath : importedSavePath(game, occurrence);
            if (savePath_.empty()) {
                showMessageAndWait(i18n::get(StrKey::MountError), i18n::get(StrKey::FailedMountSave));
                return;
            }
            // Box Remoto: questo file temporaneo arriva da un save remoto
            // (vedi UI::openRemoteBox) -- segna la provenienza cosi'
            // UI::returnToGameSelector() sappia rispedirlo al device in
            // uscita, con conferma, invece di considerarlo un file locale
            // qualunque.
            if (remoteBoxActive_) {
                for (auto& e : remoteBoxEntries_) {
                    if (e.type == game && e.tmpPath == savePath_) {
                        activeSaveIsRemote_ = true;
                        activeRemoteHost_ = e.host;
                        activeRemoteToken_ = e.token;
                        activeRemoteSavePath_ = e.remoteSavePath;
                        break;
                    }
                }
            }
            // Come i titoli installati (backupSaveDir sopra), anche i save
            // file-backed meritano un auto-backup all'apertura: finora non ne
            // esisteva nessuno (da qui "non trova save"). Best-effort, mai
            // dialoghi: cap 10, solo log.
            if (autoBackupEntries(game).empty())
                autoBackupFileSave(game, savePath_);
            else
                DebugLog::line("save: open senza backup (non first-ever)");
        } else if (selectedProfile_ >= 0) {
            std::string mountPath = account_.mountSave(selectedProfile_, game);
            if (mountPath.empty()) {
                showMessageAndWait(i18n::get(StrKey::MountError), i18n::get(StrKey::FailedMountSave));
                return;
            }
            savePath_ = mountPath + saveFileNameOf(game);

            // Spazio: stat del singolo file (mai walk della dir).
            struct stat saveSt;
            size_t saveSize = 0;
            if (stat(savePath_.c_str(), &saveSt) == 0)
                saveSize = (size_t)saveSt.st_size;
            bool doBackup = true;

            struct statvfs vfs;
            if (saveSize > 0 && statvfs("sdmc:/", &vfs) == 0) {
                size_t freeSpace = (size_t)vfs.f_bavail * vfs.f_bsize;
                if (freeSpace < saveSize * 2) {
                    std::string msg = i18n::fmt(StrKey::LowStorageBody, formatSize(freeSpace), formatSize(saveSize));
                    if (!showConfirmDialog(i18n::get(StrKey::LowStorage), msg)) {
                        account_.unmountSave();
                        return;
                    }
                    doBackup = false;
                }
            }

            if (doBackup) {
                // All'apertura SOLO first-ever (niente backup a ogni open:
                // da ora li fa l'uscita se modificato). Check = readdir.
                if (autoBackupEntries(game).empty()) {
                    std::string backupDir = buildBackupDir(game);
                    ledBlink();
                    bool ok = AccountManager::backupSaveDir(mountPath, backupDir);
                    ledOff();
                    if (!ok) {
                        if (!showConfirmDialog(i18n::get(StrKey::BackupFailed),
                                i18n::get(StrKey::BackupFailedBody))) {
                            account_.unmountSave();
                            return;
                        }
                    } else {
                        writeAutoInfo(backupDir, saveSize,
                            saveSize > 0 ? (long)saveSt.st_mtime : 0);
                        prunePoolToCap(false);
                    }
                } else {
                    DebugLog::line("save: open senza backup (non first-ever)");
                }
            }
        } else {
            savePath_ = basePath_ + "main";
        }

        save_.load(savePath_);

        if (!save_.isLoaded()) {
            // Dettaglio tecnico solo nel debug.log, mai a schermo (nemmeno con debug off)
            DebugLog::line("save: load fallito path=%s box=%d slots=%d raw=%zu",
                savePath_.c_str(), save_.boxCount(), save_.slotsPerBox(), save_.rawDataSize());
            // Save illeggibile o senza box sbloccati (inizio gioco): schermata
            // amichevole, poi torna al selettore giochi invece di proseguire in
            // un flusso banche senza senso (save non caricato -> lista vuota).
            showMessageAndWait(i18n::get(StrKey::NoBoxesTitle),
                               i18n::get(StrKey::NoBoxesBody));
            if (DebugLog::enabled()) {
                char dbg[512];
                std::snprintf(dbg, sizeof(dbg), "Path: %s\nLoaded: %d\nBox:%d Slots:%d\nRaw:%zu",
                    savePath_.c_str(), (int)save_.isLoaded(), save_.boxCount(), save_.slotsPerBox(), save_.rawDataSize());
                showMessageAndWait("Save Load (debug)", dbg);
            }
            account_.unmountSave();
            return;
        }

        // Debug: verify encryption round-trip (encrypt(decrypt(file)) == file).
        // Only for SCBlock saves: file-backed GB/GBA/DS/3DS loaders don't
        // fill blocks_/originalFileData_ (they validate per-slot instead).
        if (!isBDSP(game) && !isLGPE(game) && !isFRLG(game) && !isImportedFile(game) && !isGen1File(game) && !isGen2File(game) &&
            !isGen45File(game) && !isGen6XY(game) && !isGen6ORAS(game) && !isGen7SM(game) && !isGen7USUM(game)) {
            std::string rtResult = save_.verifyRoundTrip();
            if (rtResult != "OK")
                showMessageAndWait(i18n::get(StrKey::RoundTripCheck), rtResult);
        }

        // Debug: PK vs OH per-slot box-bytes parity (SwSh + OH handle only).
        // Silenzioso se identico (stringa vuota), dialog solo su divergenze.
        {
            std::string parity = save_.debugCompareEnginesParity();
            if (!parity.empty())
                showMessageAndWait("PK vs OH Parity", parity);
        }
    }

    // Right-panel bank selector shows ALL banks of every game, sectioned by
    // game (cross-gen). Dual/applet mode keeps its own "All Banks" flow.
    if (!isDualBankMode()) {
        bankManager_.initAll(basePath_);
        bankRightCrossGen_ = true;
    } else {
        bankManager_.init(basePath_, game);
    }

    // Reset bank selector state
    bankSelCursor_ = 0;
    bankSelScroll_ = 0;

    screen_ = AppScreen::BankSelector;
    DebugLog::line("open %s: %ums", gameInfo(game).gameTag, SDL_GetTicks() - openT0);
}

std::string UI::buildBackupDir(GameType game) const {
    std::string profileName = "Unknown";
    if (selectedProfile_ >= 0 && selectedProfile_ < account_.profileCount())
        profileName = account_.profiles()[selectedProfile_].pathSafeName;

    std::string dir = basePath_;
    dir += "backups/";
    dir += profileName;
    dir += "/";
    dir += gamePathNameOf(game);
    dir += "/";

    time_t now = time(nullptr);
    struct tm* t = localtime(&now);
    char timestamp[64];
    std::snprintf(timestamp, sizeof(timestamp), "%s_%04d-%02d-%02d_%02d-%02d-%02d",
                  profileName.c_str(),
                  t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                  t->tm_hour, t->tm_min, t->tm_sec);
    dir += timestamp;
    dir += "/";
    return dir;
}

bool UI::saveBankFiles() {
    // Write only banks that are (a) open and (b) actually modified since load.
    // An untouched open bank is not rewritten — no popup, no LED, no file churn.
    bool writeLeft  = isDualBankMode() && !leftBankPath_.empty() && bankLeft_.isDirty();
    bool writeRight = !activeBankPath_.empty() && bank_.isDirty();
    if (!writeLeft && !writeRight)
        return true;
    // Banche external (file di un'altra app): mai scriverci sopra, ma i
    // Pokemon presi da li' devono arrivare nelle nostre (il motivo per cui
    // si aprono). A = adotta una copia nella nostra banks/ e salva li';
    // B = salta le external (ricordato per la sessione) e salva solo le
    // nostre — mai trappola, mai spam a ogni save.
    auto extDirty = [&](const std::string& path) {
        // Solo in sola lettura (default): in modalita' scrivibile i depositi
        // vanno sul file altrui come su una nativa (spunta Dati).
        return !Settings::extBankWrite() && bankManager_.isExternalPath(path) &&
               extSkipSet_.find(path) == extSkipSet_.end();
    };
    bool extLeft = writeLeft && extDirty(leftBankPath_);
    bool extRight = writeRight && extDirty(activeBankPath_);
    if (extLeft || extRight) {
        if (!showConfirmDialog(i18n::get(StrKey::BankExternalTitle),
                               i18n::get(StrKey::BankAdoptBody))) {
            if (extLeft) extSkipSet_.insert(leftBankPath_);
            if (extRight) extSkipSet_.insert(activeBankPath_);
            DebugLog::line("bank: external saltate (scelta sessione), salvo solo le nostre");
        } else {
            auto adoptOne = [&](std::string& path, std::string& name) -> bool {
                std::string np = bankManager_.adoptExternalPath(path);
                if (np.empty()) {
                    DebugLog::line("bank: adopt fallita per %s", path.c_str());
                    showMessageAndWait(i18n::get(StrKey::BankExternalTitle),
                                       i18n::get(StrKey::BankExternalBody));
                    return false;
                }
                path = np;
                auto slash = np.find_last_of("/\\");
                std::string stem = (slash == std::string::npos) ? np : np.substr(slash + 1);
                if (stem.size() > 4 && stem.substr(stem.size() - 4) == ".bin")
                    stem = stem.substr(0, stem.size() - 4);
                name = stem;
                markDirty();
                return true;
            };
            if (extLeft && !adoptOne(leftBankPath_, leftBankName_)) return false;
            if (extRight && !adoptOne(activeBankPath_, activeBankName_)) return false;
        }
    }
    // Riscrive i flag dopo adopt/skip: le adottate non sono piu' external,
    // le skippate non si salvano (il loro file non si tocca mai).
    // In modalita' scrivibile i path external si salvano diretti (deposito
    // come su nativa): nessun filtro.
    if (!Settings::extBankWrite()) {
        writeLeft = writeLeft && !bankManager_.isExternalPath(leftBankPath_);
        writeRight = writeRight && !bankManager_.isExternalPath(activeBankPath_);
    }
    if (!writeLeft && !writeRight)
        return true;
    showWorking(i18n::get(StrKey::Saving));
    ledBlink();
    if (writeLeft)  bankLeft_.save(leftBankPath_);
    if (writeRight) bank_.save(activeBankPath_);
    ledOff();
    return true;
}

bool UI::persistGameSaveIfDirty() {
    if (isDualBankMode() || !save_.isLoaded() || !save_.isDirty())
        return true;
    // Choke point unico: MAI persistere con strip vuota. Il guard write-layer
    // tiene il disco valido ma dissocia memoria/disco (box salvati, party
    // vecchio) -> al reload la squadra "resuscita" e si duplica all'infinito
    // (Smeraldo 2026-09-09: pick Treecko, box, reload, Treecko di nuovo).
    // A = Caterpie (GBA) e si salva tutto; B = false, NIENTE save, resto a
    // mano in memoria intatta (niente disco invalido, niente duplicati).
    if (!ensurePartyOnExit()) {
        DebugLog::line("persist: party vuota, save annullato (B), memoria intatta");
        return false;
    }
    showWorking(i18n::get(StrKey::Saving));
    ledBlink();
    bool ok = save_.save(savePath_);
    if (!ok)
        DebugLog::line("persist: save(%s) FALLITO", savePath_.c_str());
    if (ok && savePath_.rfind("save:/", 0) == 0 && !account_.commitSave()) {
        DebugLog::line("persist: commitSave FALLITO dopo save ok (%s)", savePath_.c_str());
        ok = false;
    }
    if (ok) galInvalidateParty(selectedGame_, selectedOccurrence_); // preview galleria da ricaricare
    ledOff();
    // Mai fallimento silenzioso: gli errori IO tornano false — l'utente deve
    // saperlo, i dati in memoria restano intatti.
    // (Il fallimento IO non annulla il flusso chiamante: come prima.)
    if (!ok)
        showMessageAndWait(i18n::get(StrKey::SaveFailedTitle),
                           i18n::get(StrKey::SaveFailedBody));
    return true;
}
