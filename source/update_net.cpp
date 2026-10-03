#include "update_net.h"
#include "debug_log.h"
#include "string_utils.h"
#include "path_utils.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <ctime>
#include <vector>
#include <atomic>
#include <memory>
#include <mutex>

#include <switch.h>
#include <curl/curl.h>
// md.h generico invece di sha256.h diretto: mbedtls 4.x (Homebrew, build
// Mac di test) ha rimosso gli header hash legacy, l'API md_* c'e' dalla
// 2.x in poi (devkitPro incluso) -- stesso codice ovunque.
#include <mbedtls/md.h>
#include <SDL2/SDL.h>

namespace {

// Scritto dal worker (runWithConnecting) e letto dal main: atomico, mai
// bool liscio (data race reale: updateNetEnsureReady sul worker,
// updateNetAvailable/download sul main).
std::atomic<bool> g_netReady{false};
bool g_nifmReady = false; // vedi updateNetEnsureNifm()
std::mutex g_nifmMutex; // vedi updateNetNifmMutex() in update_net.h

// Assume il lock g_nifmMutex GIA' preso dal chiamante (updateNetEnsureNifm()
// o updateNetLinkStr(), che lo tengono per tutta la funzione) -- mai da
// chiamare direttamente altrove: stesso bug/stessa soluzione di
// logPathUnlocked() in debug_log.cpp (mutex non ricorsivo -- richiamarla da
// dentro una funzione che ha gia' il lock preso sarebbe un doppio lock sullo
// stesso thread, hang garantito).
bool ensureNifmLocked() {
    if (g_nifmReady) return true;
    if (R_FAILED(nifmInitialize(NifmServiceType_User))) return false;
    g_nifmReady = true;
    return true;
}

// romfsPath("cacert.pem") e' opzionale. Se manca (target e' un webserver HTTP
// locale, oppure non lo abbiamo ancora impacchettato) si disattiva la verifica
// del certificato: accettabile per uso personale, l'utente sceglie la sorgente.
// Funzione (non globale): il prefisso romfs dipende da g_romfsFlat, deciso in
// main() DOPO l'init dei globali — un const globale congelerebbe "romfs:/".
inline std::string caBundlePath() { return romfsPath("cacert.pem"); }

bool caBundlePresent() {
    FILE* f = std::fopen(caBundlePath().c_str(), "rb");
    if (f) { std::fclose(f); return true; }
    return false;
}

size_t writeToString(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* s = static_cast<std::string*>(userdata);
    s->append(ptr, size * nmemb);
    return size * nmemb;
}

// Download in RAM: la rete non aspetta mai la SD. Tetto 256MB (un NRO
// è ~18MB): oltre si abortisce esplicito, mai OOM silenzioso.
constexpr size_t kRamCap = 256u * 1024u * 1024u;
struct MemSink {
    std::vector<uint8_t> data;
    size_t contentLen = 0;  // da Content-Length, 0 se chunked/sconosciuto
    bool overCap = false;
};
size_t writeToMemory(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* m = static_cast<MemSink*>(userdata);
    size_t n = size * nmemb;
    if (m->overCap || m->contentLen > kRamCap || m->data.size() + n > kRamCap) {
        m->overCap = true;
        return 0;  // -> CURLE_WRITE_ERROR, mappato in errore leggibile
    }
    m->data.insert(m->data.end(), ptr, ptr + n);
    return n;
}
size_t headerToMem(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* m = static_cast<MemSink*>(userdata);
    size_t n = size * nmemb;
    // "Content-Length: 12345" case-insensitive
    const char* kKey = "content-length:";
    if (n > strlen(kKey)) {
        bool match = true;
        for (size_t i = 0; i < strlen(kKey); i++)
            if (std::tolower((unsigned char)ptr[i]) != kKey[i]) { match = false; break; }
        if (match) {
            unsigned long v = strtoul(ptr + strlen(kKey), nullptr, 10);
            m->contentLen = (size_t)v;
            if (m->contentLen > kRamCap) m->overCap = true;
            else if (m->contentLen > 0) m->data.reserve(m->contentLen);
        }
    }
    return n;
}

void applyCommonOpts(CURL* c, const std::string& token, struct curl_slist** hdrs) {
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);   // GitHub 302 -> objects.githubusercontent.com
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);  // < 1 KB/s per 30s -> abort
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "OpenHomeNX-updater/1");
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    // Buffer più grandi per throughput (default 16KB)
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 256 * 1024L);
    // HTTP/2 su GitHub (richiede libcurl compilato con nghttp2)
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
    // TCP keepalive per connessioni lunghe
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPIDLE, 30L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPINTVL, 10L);
    if (caBundlePresent()) {
        curl_easy_setopt(c, CURLOPT_CAINFO, caBundlePath().c_str());
    } else {
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    *hdrs = curl_slist_append(*hdrs, "Accept: application/octet-stream");
    // GitHub: preferisce compression per JSON, ma NRO è già compresso
    if (!token.empty()) {
        std::string h = "Authorization: Bearer " + token;
        *hdrs = curl_slist_append(*hdrs, h.c_str());
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, *hdrs);
}

// Estrae il valore stringa di "key" da un JSON piatto (il latest.json lo
// generiamo noi, niente annidamento). "" se assente.
std::string jsonStr(const std::string& body, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t k = body.find(needle);
    if (k == std::string::npos) return "";
    size_t colon = body.find(':', k + needle.size());
    if (colon == std::string::npos) return "";
    size_t q1 = body.find('"', colon + 1);
    if (q1 == std::string::npos) return "";
    size_t q2 = body.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return body.substr(q1 + 1, q2 - q1 - 1);
}

std::string joinUrl(const std::string& base, const std::string& rel) {
    if (rel.rfind("http://", 0) == 0 || rel.rfind("https://", 0) == 0) return rel;
    if (!base.empty() && base.back() == '/') return base + rel;
    return base + "/" + rel;
}

static bool mdSha256(const uint8_t* data, size_t len, mbedtls_md_context_t* ctx) {
    const mbedtls_md_info_t* mi = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!mi) return false;
    mbedtls_md_init(ctx);
    if (mbedtls_md_setup(ctx, mi, 0) != 0) { mbedtls_md_free(ctx); return false; }
    if (mbedtls_md_starts(ctx) != 0) { mbedtls_md_free(ctx); return false; }
    if (len > 0 && mbedtls_md_update(ctx, data, len) != 0) { mbedtls_md_free(ctx); return false; }
    return true;
}

std::string sha256HexBuf(const uint8_t* data, size_t len) {
    mbedtls_md_context_t ctx;
    if (!mdSha256(data, len, &ctx)) return "";
    unsigned char out[32];
    if (mbedtls_md_finish(&ctx, out) != 0) { mbedtls_md_free(&ctx); return ""; }
    mbedtls_md_free(&ctx);
    static const char* hex = "0123456789abcdef";
    std::string s;
    s.reserve(64);
    for (unsigned char b : out) { s += hex[b >> 4]; s += hex[b & 0xF]; }
    return s;
}


} // namespace

std::string sha256HexFile(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return "";
    mbedtls_md_context_t ctx;
    // Buffer su heap (non stack): chiamato anche da thread con stack limitato
    std::vector<unsigned char> buf(65536);
    const mbedtls_md_info_t* mi = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    bool ok = (mi != nullptr);
    if (ok) {
        mbedtls_md_init(&ctx);
        ok = mbedtls_md_setup(&ctx, mi, 0) == 0 && mbedtls_md_starts(&ctx) == 0;
    }
    size_t n = 0;
    while (ok && (n = std::fread(buf.data(), 1, buf.size(), f)) > 0) {
        if (mbedtls_md_update(&ctx, buf.data(), n) != 0) { ok = false; break; }
    }
    if (std::ferror(f)) ok = false;
    std::fclose(f);
    if (!ok) { mbedtls_md_free(&ctx); return ""; }
    unsigned char out[32];
    if (mbedtls_md_finish(&ctx, out) != 0) { mbedtls_md_free(&ctx); return ""; }
    mbedtls_md_free(&ctx);
    static const char* hex = "0123456789abcdef";
    std::string s;
    s.reserve(64);
    for (unsigned char b : out) { s += hex[b >> 4]; s += hex[b & 0xF]; }
    return s;
}

bool updateNetAvailable() { return g_netReady; }
void updateNetSetReady(bool ready) { g_netReady = ready; }

void updateNetInitCurl() {
    // Chiamata una sola volta dal boot (main thread): niente guard, niente
    // mutex — il chiamante garantisce il contesto single-threaded.
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        DebugLog::line("update-net: curl_global_init FALLITA");
}

bool updateNetEnsureReady() {
    if (!g_netReady) {
        Result rc = socketInitializeDefault();
        g_netReady = R_SUCCEEDED(rc);
        DebugLog::line("update-net: retry socket -> 0x%08X (%s)", (unsigned)rc,
                       g_netReady ? "on" : "off");
    }
    return g_netReady;
}

namespace {
// Tempo di parete in secondi. `clock()` su newlib/Switch è tempo CPU: durante un
// download il processo è bloccato su I/O e `clock()` non avanza → il throttle
// non scadeva mai e il callback non emetteva. Uso il tick di sistema di libnx.
double wallSeconds() {
    return (double)armTicksToNs(armGetSystemTick()) / 1.0e9;
}

// Throttle UI a 0.1s (era 0.25s): barra piu fluida senza affamare il socket.
struct DlProgress {
    UpdateProgressFn cb;
    const bool* cancel = nullptr; // se alzato, curl abortisce al prossimo tick
    std::string label = "Downloading";
    double lastEmit = 0.0;
    double startTime = 0.0;
};

int dlXferInfoUI(void* p, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* dp = static_cast<DlProgress*>(p);
    if (dp->cancel && *dp->cancel) return 1; // CURLE_ABORTED_BY_CALLBACK
    if (!dp->cb) return 0; // solo cancel, niente UI
    double now = wallSeconds();
    if (dp->lastEmit != 0.0 && now - dp->lastEmit < 0.1) return 0;
    dp->lastEmit = now;
    double elapsed = now - dp->startTime;
    double mbps = (elapsed > 0.05) ? ((double)dlnow / elapsed / (1024.0 * 1024.0)) : 0.0;
    char line[160];
    if (dltotal > 0) {
        int pct = (int)((dlnow * 100) / dltotal);
        std::snprintf(line, sizeof(line), "Downloading\n  %d%%  (%.1f / %.1f MB)  -  %.1f MB/s",
                      pct, dlnow / (1024.0 * 1024.0), dltotal / (1024.0 * 1024.0), mbps);
    } else {
        std::snprintf(line, sizeof(line), "Downloading\n  %.1f MB  -  %.1f MB/s",
                      dlnow / (1024.0 * 1024.0), mbps);
    }
    dp->cb(line);
    return 0;
}
} // namespace

// Init nifm:u condivisa (idempotente): usata sia da updateNetLinkStr() qui
// sotto sia da remoteSyncScanLan() (remote_sync.cpp) per l'IP locale. Presa
// del lock qui -- vedi ensureNifmLocked() sopra per il perche' non e' lei
// stessa a chiamarsi da dentro updateNetLinkStr() (che il lock lo tiene
// gia').
bool updateNetEnsureNifm() {
    std::lock_guard<std::mutex> lock(g_nifmMutex);
    return ensureNifmLocked();
}

std::mutex& updateNetNifmMutex() { return g_nifmMutex; }

// Poll throttled dello stato link via nifm (nifm:u). Lazy-init: se nifm non si
// apre, resta OFF e riprova al poll successivo. Mai fatale, mai bloccante.
const char* updateNetLinkStr() {
    std::lock_guard<std::mutex> lock(g_nifmMutex);
    static double lastPoll = -1e9;
    static char cached[8] = "OFF";
    double now = (double)armTicksToNs(armGetSystemTick()) / 1.0e9;
    if (now - lastPoll < 2.0)
        return cached;
    lastPoll = now;
    if (!ensureNifmLocked())
        return cached; // resta OFF, riprova tra 2s
    NifmInternetConnectionType type = (NifmInternetConnectionType)0;
    u32 strength = 0;
    NifmInternetConnectionStatus st = (NifmInternetConnectionStatus)0;
    const char* s = "OFF";
    if (R_SUCCEEDED(nifmGetInternetConnectionStatus(&type, &strength, &st)) &&
        st == NifmInternetConnectionStatus_Connected) {
        s = (type == NifmInternetConnectionType_Ethernet) ? "LAN" : "WiFi";
    }
    std::snprintf(cached, sizeof(cached), "%s", s);
    return cached;
}

bool updateNetFetchInfo(const std::string& baseUrl, const std::string& token,
                        RemoteUpdateInfo& out, std::string& err,
                        const bool* cancel, const char* infoFile) {
    if (!g_netReady) { err = "rete non inizializzata"; return false; }
    const std::string url = joinUrl(baseUrl, infoFile ? infoFile : "latest.json");

    CURL* c = curl_easy_init();
    if (!c) { err = "curl_easy_init fallito"; return false; }
    std::string body;
    struct curl_slist* hdrs = nullptr;
    applyCommonOpts(c, token, &hdrs);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeToString);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    DlProgress dp;
    if (cancel) {
        dp.cancel = cancel;
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dlXferInfoUI);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &dp);
    }

    CURLcode rc = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);

    if (rc != CURLE_OK) { err = std::string("GET latest.json: ") + curl_easy_strerror(rc); return false; }
    if (http != 200)    { err = "latest.json HTTP " + std::to_string(http); return false; }

    out.version = jsonStr(body, "version");
    out.nroUrl  = jsonStr(body, "nro");
    out.sha256  = toLower(jsonStr(body, "sha256"));
    if (out.version.empty() || out.nroUrl.empty()) {
        err = "latest.json senza 'version'/'nro'";
        return false;
    }
    out.nroUrl = joinUrl(baseUrl, out.nroUrl);
    DebugLog::line("update-net: latest v%s nro=%s", out.version.c_str(), out.nroUrl.c_str());
    return true;
}

namespace {
// Scrive con tetto (la lista releases API può crescere): oltre si abortisce.
constexpr size_t kApiCap = 512u * 1024u;
struct CappedSink {
    std::string s;
    bool over = false;
};
size_t writeCapped(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* m = static_cast<CappedSink*>(userdata);
    size_t n = size * nmemb;
    if (m->over || m->s.size() + n > kApiCap) { m->over = true; return 0; }
    m->s.append(ptr, n);
    return n;
}

// Valore stringa di "key" da pos (whitespace tollerato). "" se assente.
std::string jsonStrAt(const std::string& body, size_t pos, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t k = body.find(needle, pos);
    if (k == std::string::npos) return "";
    size_t colon = body.find(':', k + needle.size());
    if (colon == std::string::npos) return "";
    size_t q1 = body.find('"', colon + 1);
    if (q1 == std::string::npos) return "";
    size_t q2 = body.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return body.substr(q1 + 1, q2 - q1 - 1);
}

// Bool di "key" da pos (whitespace tollerato). false se assente/malformato.
bool jsonBoolAt(const std::string& body, size_t pos, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t k = body.find(needle, pos);
    if (k == std::string::npos) return false;
    size_t colon = body.find(':', k + needle.size());
    if (colon == std::string::npos) return false;
    size_t v = colon + 1;
    while (v < body.size() && (body[v] == ' ' || body[v] == '\t' ||
                               body[v] == '\n' || body[v] == '\r')) v++;
    return body.compare(v, 4, "true") == 0;
}
} // namespace

bool updateNetFetchBetaBase(const std::string& owner, const std::string& repo,
                            const std::string& token, std::string& outBase,
                            std::string& outTag, std::string& err,
                            const bool* cancel) {
    if (!g_netReady) { err = "rete non inizializzata"; return false; }
    const std::string url = "https://api.github.com/repos/" + owner + "/" + repo + "/releases";
    CURL* c = curl_easy_init();
    if (!c) { err = "curl_easy_init fallito"; return false; }
    CappedSink sink;
    struct curl_slist* hdrs = nullptr;
    // Niente applyCommonOpts: l'API vuole Accept JSON (octet-stream dà 406),
    // ma serve comunque User-Agent (senza dà 403).
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "OpenHomeNX-updater/1");
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    if (caBundlePresent()) {
        curl_easy_setopt(c, CURLOPT_CAINFO, caBundlePath().c_str());
    } else {
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    hdrs = curl_slist_append(hdrs, "Accept: application/vnd.github+json");
    if (!token.empty()) {
        std::string h = "Authorization: Bearer " + token;
        hdrs = curl_slist_append(hdrs, h.c_str());
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeCapped);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    DlProgress dp;
    if (cancel) {
        dp.cancel = cancel;
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dlXferInfoUI);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &dp);
    }
    CURLcode rc = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) { err = std::string("GET releases: ") + curl_easy_strerror(rc); return false; }
    if (http != 200)    { err = "releases HTTP " + std::to_string(http); return false; }
    if (sink.over)      { err = "releases oltre il tetto 512KB"; return false; }
    // La lista è newest-first: la prima con prerelease=true è la beta corrente.
    size_t pos = 0;
    for (int guard = 0; guard < 60; guard++) {
        size_t tagPos = sink.s.find("\"tag_name\"", pos);
        if (tagPos == std::string::npos) break;
        size_t nextTag = sink.s.find("\"tag_name\"", tagPos + 10);
        size_t spanEnd = (nextTag == std::string::npos) ? sink.s.size() : nextTag;
        std::string tag = jsonStrAt(sink.s, tagPos, "tag_name");
        // prerelease deve stare nello span di QUESTA release (non della next).
        size_t prePos = sink.s.find("\"prerelease\"", tagPos);
        bool isPre = (prePos != std::string::npos && prePos < spanEnd) &&
                     jsonBoolAt(sink.s, tagPos, "prerelease");
        if (isPre && !tag.empty()) {
            outTag = tag;
            outBase = "https://github.com/" + owner + "/" + repo + "/releases/download/" + tag;
            DebugLog::line("update-net: beta %s -> %s", tag.c_str(), outBase.c_str());
            return true;
        }
        pos = spanEnd;
        if (nextTag == std::string::npos) break;
    }
    err = "none";
    return false;
}


bool updateNetDownload(const std::string& url, const std::string& token,
                       const std::string& destPath, const std::string& expectSha256,
                       std::string& err, UpdateProgressFn progress,
                       const bool* cancel) {
    if (!g_netReady) { err = "rete non inizializzata"; return false; }

    // Tutto in RAM (veloce: niente SD nel percorso caldo), poi una sola
    // scrittura sequenziale + rename. Throttle UI 0.1s.
    MemSink mem;
    CURL* c = curl_easy_init();
    if (!c) { err = "curl_easy_init fallito"; return false; }
    struct curl_slist* hdrs = nullptr;
    applyCommonOpts(c, token, &hdrs);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeToMemory);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &mem);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, headerToMem);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &mem);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);

    DlProgress dp;
    if (progress || cancel) {
        dp.cb = progress;
        dp.cancel = cancel;
        dp.startTime = wallSeconds();
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dlXferInfoUI);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &dp);
    }

    // Niente eccezioni nel build Switch (-fno-exceptions): la protezione
    // OOM e il tetto kRamCap controllato in writeToMemory/headerToMem.
    CURLcode rc = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_off_t dlBytes = 0, dlNanos = 0;
    double dlAvg = 0.0;
    curl_easy_getinfo(c, CURLINFO_SIZE_DOWNLOAD_T, &dlBytes);
    curl_easy_getinfo(c, CURLINFO_TOTAL_TIME_T, &dlNanos);
    curl_easy_getinfo(c, CURLINFO_SPEED_DOWNLOAD, &dlAvg);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);

    if (rc == CURLE_WRITE_ERROR && mem.overCap) {
        err = "file oltre il tetto RAM 256MB, download abortito";
        return false;
    }
    if (rc == CURLE_ABORTED_BY_CALLBACK) { err = "annullato"; return false; }
    if (rc != CURLE_OK) {
        err = std::string("download: ") + curl_easy_strerror(rc);
        return false;
    }
    if (http != 200) {
        err = "download HTTP " + std::to_string(http);
        return false;
    }
    if (mem.data.empty()) { err = "download vuoto"; return false; }
    if (dlNanos > 0)
        DebugLog::line("update-net: %.1f MB in RAM in %.1fs (rete %.1f MB/s)",
                       mem.data.size() / (1024.0 * 1024.0),
                       dlNanos / 1.0e6, dlAvg / (1024.0 * 1024.0));

    // L'ultima chiamata di curl con dlnow==dltotal (il vero 100%) quasi
    // sempre cade dentro la finestra di throttle di dlXferInfoUI (0.1s) e
    // viene scartata: curl_easy_perform torna subito dopo senza un'altra
    // occasione di emetterla, quindi la barra restava ferma all'ultimo
    // valore visto (98-99%) mentre sotto il download era gia' completo.
    // Emissione esplicita del 100%, fuori dal throttle, prima di passare
    // a verifica/scrittura.
    if (progress) {
        double mb = mem.data.size() / (1024.0 * 1024.0);
        char line[160];
        std::snprintf(line, sizeof(line), "Downloading\n  100%%  (%.1f / %.1f MB)  -  %.1f MB/s",
                      mb, mb, dlAvg / (1024.0 * 1024.0));
        progress(line);
    }

    if (!expectSha256.empty()) {
        std::string got = sha256HexBuf(mem.data.data(), mem.data.size());
        if (got != toLower(expectSha256)) {
            err = "sha256 non combacia (atteso " + expectSha256.substr(0, 12) +
                  "…, ottenuto " + got.substr(0, 12) + "…)";
            return false;
        }
        DebugLog::line("update-net: sha256 ok");
    }

    // La cartella di destinazione puo' non esistere (visto su R36S con
    // update/ mai creata): senza non si scrive nulla e sembra rete rotta.
    if (!ensureDir(parentDir(destPath))) { err = "impossibile creare cartella per " + destPath; return false; }
    const std::string tmp = destPath + ".part";
    std::remove(tmp.c_str());
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) { err = "impossibile scrivere " + tmp; return false; }
    size_t w = std::fwrite(mem.data.data(), 1, mem.data.size(), f);
    bool wok = (w == mem.data.size()) && (std::fflush(f) == 0);
    std::fclose(f);
    if (!wok) {
        std::remove(tmp.c_str());
        err = "scrittura SD incompleta (" + std::to_string(w) + "/" +
              std::to_string(mem.data.size()) + " byte)";
        return false;
    }
    std::remove(destPath.c_str());
    if (std::rename(tmp.c_str(), destPath.c_str()) != 0) {
        std::remove(tmp.c_str());
        err = "rename " + tmp + " -> " + destPath + " fallito";
        return false;
    }
    DebugLog::line("update-net: scaricato -> %s", destPath.c_str());
    return true;
}

static bool uploadOneFile(const std::string& baseUrl, const std::string& token,
                          const std::string& path, const std::string& remoteName,
                          std::string& err, const std::string& endpoint = "/upload",
                          long maxBytes = 4 * 1024 * 1024) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { err = path + " non trovato (errno " + std::strerror(errno) + ")"; return false; }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); err = path + " vuoto"; return false; }
    if (sz > maxBytes) { std::fclose(f); err = path + " troppo grande (>" + std::to_string(maxBytes / (1024 * 1024)) + "MB)"; return false; }

    std::string url = baseUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += endpoint;
    if (!remoteName.empty()) url += "?f=" + remoteName;

    CURL* c = curl_easy_init();
    if (!c) { std::fclose(f); err = "curl_easy_init fallito"; return false; }
    struct curl_slist* hdrs = nullptr;
    applyCommonOpts(c, token, &hdrs);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_READDATA, f);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)sz);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    // invia come binary
    hdrs = curl_slist_append(hdrs, "Content-Type: application/octet-stream");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);

    CURLcode rc = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    std::fclose(f);
    if (rc != CURLE_OK) { err = std::string("upload: ") + curl_easy_strerror(rc); return false; }
    if (http < 200 || http >= 300) { err = "upload HTTP " + std::to_string(http); return false; }
    DebugLog::line("update-net: %s inviato -> %s (%ld byte)", path.c_str(), url.c_str(), sz);
    return true;
}

bool updateNetUploadLog(const std::string& baseUrl, const std::string& token,
                        const std::string& basePath, std::string& err,
                        bool* outSentLibLog) {
    if (outSentLibLog) *outSentLibLog = false;
    if (!g_netReady) { err = "rete non inizializzata"; return false; }
    std::string logPath;
    if (!DebugLog::flushAndReopenForUpload(logPath)) {
        // fallback: prova basePath diretto se flush fallisce (debug appena attivato senza file)
        logPath = basePath + "debug.log";
        DebugLog::line("upload: flush fallito, provo %s", logPath.c_str());
        FILE* tf = std::fopen(logPath.c_str(), "rb");
        if (!tf) {
            std::string alt = "sdmc:/switch/OpenHomeNX/debug.log";
            tf = std::fopen(alt.c_str(), "rb");
            if (tf) { std::fclose(tf); logPath = alt; }
            else { err = "debug.log non trovato in " + logPath + " (attiva Debug log dal menu +)"; return false; }
        } else std::fclose(tf);
        // riapri comunque il log per continuare
        std::string dummy;
        DebugLog::flushAndReopenForUpload(dummy);
    }
    if (!uploadOneFile(baseUrl, token, logPath, "", err)) {
        DebugLog::reopenAfterUpload();
        return false;
    }
    DebugLog::reopenAfterUpload();
    // Best-effort: se esiste anche il log della libreria USB, invialo. Un suo
    // fallimento non invalida l'upload principale (già riuscito).
    {
        const char* libLog = "sdmc:/libusbhsfs.log";
        FILE* probe = std::fopen(libLog, "rb");
        if (probe) {
            std::fclose(probe);
            std::string libErr;
            if (uploadOneFile(baseUrl, token, libLog, "libusbhsfs", libErr)) {
                if (outSentLibLog) *outSentLibLog = true;
            } else {
                DebugLog::line("upload: libusbhsfs.log saltato: %s", libErr.c_str());
            }
        } else {
            DebugLog::line("upload: sdmc:/libusbhsfs.log assente, invio solo debug.log");
        }
    }
    return true;
}

bool updateNetUploadSave(const std::string& baseUrl, const std::string& token,
                         const std::string& filePath, const std::string& gameTag,
                         std::string& err) {
    if (!g_netReady) { err = "rete non inizializzata"; return false; }
    // 128MB: i save Switch superano di molto il tetto 4MB dei log.
    if (!uploadOneFile(baseUrl, token, filePath, gameTag, err, "/upload-save",
                       128L * 1024 * 1024))
        return false;
    return true;
}
