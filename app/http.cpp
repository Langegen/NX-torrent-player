#include "http.hpp"

#include <curl/curl.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <strings.h>  // strncasecmp

#include <borealis.hpp>

#include "config.hpp"
#include "appdata.hpp"
#include "netutil.hpp"
#include <unistd.h>


namespace http
{

// Answers held in memory (JSON, an image) are capped: an addon or a proxy
// streaming an endless body would otherwise take the console's RAM with it.
// Returning short makes curl fail the transfer (CURLE_WRITE_ERROR).
static constexpr size_t kMaxBody = 32u * 1024 * 1024;

static size_t writeCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* s  = (std::string*)userdata;
    size_t n = size * nmemb;
    if (s->size() + n > kMaxBody) return 0;
    s->append(ptr, n);
    return n;
}

struct BufWriteCtx
{
    std::string* s = nullptr;
    size_t cap     = kMaxBody;
};

static size_t bufWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* c  = (BufWriteCtx*)userdata;
    size_t n = size * nmemb;
    if (c->s->size() + n > c->cap) return 0;
    c->s->append(ptr, n);
    return n;
}

static size_t responseHeaderCb(char* buf, size_t size, size_t nitems, void* userdata)
{
    size_t n = size * nitems;
    auto* out = (std::vector<std::pair<std::string, std::string>>*)userdata;
    if (n >= 5 && strncasecmp(buf, "HTTP/", 5) == 0)
    {
        out->clear();
        return n;
    }
    const char* colon = (const char*)std::memchr(buf, ':', n);
    if (!colon) return n;
    std::string key(buf, (size_t)(colon - buf));
    std::string val(colon + 1, n - (size_t)(colon + 1 - buf));
    auto trim = [](std::string& s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
        s = s.substr(a, b - a);
    };
    trim(key);
    trim(val);
    if (!key.empty()) out->emplace_back(std::move(key), std::move(val));
    return n;
}

// One easy handle per thread, reset and reused for get() and postJson(): curl
// keeps its open connections and TLS sessions on the handle, so the posters of
// a screen (one host) share a connection instead of paying a TLS handshake --
// and a parse of the CA bundle -- each, which on the console is the slow part.
// Every handle made is listed, for shutdown().
static std::mutex g_handlesLock;
static std::vector<CURL*> g_handles;
static thread_local CURL* t_handle = nullptr;

static CURL* threadHandle()
{
    if (t_handle)
    {
        curl_easy_reset(t_handle);  // options only: the caches stay
        return t_handle;
    }
    t_handle = curl_easy_init();
    if (t_handle)
    {
        std::lock_guard<std::mutex> g(g_handlesLock);
        g_handles.push_back(t_handle);
    }
    return t_handle;
}

void shutdown()
{
    std::lock_guard<std::mutex> g(g_handlesLock);
    for (CURL* h : g_handles) curl_easy_cleanup(h);
    g_handles.clear();
}

// Set by abortAll() as the app quits: every transfer in flight stops at its
// next progress tick (about once a second, connecting included) instead of
// running to its timeout. A network call still running when main() returns
// is a crash on the Switch (socketExit tears the sockets down under it).
static std::atomic<bool> g_stopping{ false };

void abortAll() { g_stopping.store(true, std::memory_order_release); }
bool isStopping() { return g_stopping.load(std::memory_order_acquire); }

static int stopCb(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return g_stopping ? 1 : 0;  // non-zero aborts the transfer
}

static void stoppable(CURL* curl)
{
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, stopCb);
    // Every request goes through here, so the common limits do too: curl's
    // own connect timeout is 300 s, and without NOSIGNAL a resolver timeout
    // would use signals, which the worker threads cannot take.
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
}

// Copied from config by applyProxy(): requests run on worker threads, which
// must not read a std::string the settings screen may be assigning to.
static std::mutex g_proxyLock;
static std::string g_proxy;

void applyProxy()
{
    std::string p = config::get().proxyUrl;
    if (p.find("rootu.top") != std::string::npos || p.find("themoviedb.org") != std::string::npos || p.find("workers.dev") != std::string::npos)
    {
        p.clear();
        config::get().proxyUrl.clear();
    }
    {
        std::lock_guard<std::mutex> g(g_proxyLock);
        g_proxy = p;
    }
    // https playback (engine/httpsrc.c) takes its proxy from the player, per
    // URL, through proxyFor().
    brls::Logger::info("[http] proxy {}", p.empty() ? "off" : "on");
}

std::string proxyFor(const std::string& url)
{
    if (netutil::isLocalHost(netutil::hostOf(url))) return "";
    if (url.find("rootu.top") != std::string::npos) return "";
    std::lock_guard<std::mutex> g(g_proxyLock);
    if (g_proxy.find("rootu.top") != std::string::npos || g_proxy.find("themoviedb.org") != std::string::npos || g_proxy.find("workers.dev") != std::string::npos) return "";
    return g_proxy;
}

// Turn certificate checking on, against the CA store we ship ourselves. The
// console mounts none, so the roots ride along in the nro's romfs as
// cacert.pem (Mozilla's, from curl.se/ca -- see the CMakeLists copy).
//
// It has to be a *file*: curl here is 7.69 with the mbedTLS backend, so
// CURLOPT_CAINFO_BLOB (7.77+) does not exist. romfs goes through newlib's
// devoptab, so mbedtls_x509_crt_parse_file fopen()s it like any other path.
// It is re-parsed on every handshake -- an ASN.1 walk over ~120 roots, no
// signature maths, which is small next to the handshake it precedes.
//
// The proxy (Options -> Network) is set here too, since every request passes
// through: on for the internet, off for a host on the local network.
static void verifyTls(CURL* curl, const std::string& url)
{
#ifdef __SWITCH__
    curl_easy_setopt(curl, CURLOPT_CAINFO, "romfs:/cacert.pem");
#elif defined(__ANDROID__) || defined(ANDROID)
    if (access(APPDATA_DIR "/cacert.pem", F_OK) == 0)
        curl_easy_setopt(curl, CURLOPT_CAINFO, APPDATA_DIR "/cacert.pem");
#else
    if (access(APP_RES("cacert.pem"), 0) == 0)
        curl_easy_setopt(curl, CURLOPT_CAINFO, APP_RES("cacert.pem"));
#ifdef CURLSSLOPT_NATIVE_CA
    curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
#endif
#endif
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    // "" turns off any proxy curl might take from the environment.
    curl_easy_setopt(curl, CURLOPT_PROXY, proxyFor(url).c_str());
}

// curl's own words for a rejected chain ("SSL peer certificate ... not OK") send
// people looking for a network fault. On a console the overwhelmingly likely
// cause is the clock: a certificate is only valid between two dates, and a
// Switch that lost its RTC charge boots in 2000 and fails every host at once.
static std::string tlsAwareErr(CURLcode rc, const char* errbuf)
{
    if (rc == CURLE_PEER_FAILED_VERIFICATION)
        return "could not verify the site's certificate -- check the console's "
               "date and time, a wrong clock rejects every site";
    // Not a network fault at all: the bundle is missing from the romfs, so the
    // nro was built without the CMakeLists copy of assets/cacert.pem.
    if (rc == CURLE_SSL_CACERT_BADFILE)
        return "the bundled certificate store is missing or unreadable";
    return errbuf[0] ? errbuf : curl_easy_strerror(rc);
}

// Shared POST-JSON helper. Returns the body, or sets err.
bool postJson(const char* url, const std::string& body, std::string& resp,
              std::string& err)
{
    if (isStopping())
    {
        err = "cancelled";
        return false;
    }
    CURL* curl = threadHandle();  // reused: see threadHandle
    if (!curl)
    {
        err = "cannot initialise the network";
        return false;
    }

    char errbuf[CURL_ERROR_SIZE] = { 0 };
    struct curl_slist* hdrs      = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    // GitHub answers 403 to a request with no User-Agent.
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "NX-torrent-player");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    verifyTls(curl, url);  // the Stremio password goes through here
    stoppable(curl);

    CURLcode rc = curl_easy_perform(curl);
    curl_slist_free_all(hdrs);
    // The handle stays with this thread (threadHandle): leave it nothing
    // that dies with this call (curl may report into the error buffer while
    // it closes an old connection later on).
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, nullptr);

    if (rc != CURLE_OK)
    {
        err = tlsAwareErr(rc, errbuf);
        return false;
    }
    return true;
}

// Addon resources are plain GETs off the addon's own host. `accept` is opt-in:
// image hosts content-negotiate, and with no Accept header at all they are free
// to answer with WebP -- which stb_image (nanovg's decoder) cannot read, so the
// poster silently never appeared.
bool get(const std::string& url, std::string& resp, std::string& err,
         const char* accept, long timeoutSec, long* status)
{
    if (status) *status = 0;
    if (isStopping())
    {
        err = "cancelled";
        return false;
    }
    CURL* curl = threadHandle();  // reused: see threadHandle
    if (!curl)
    {
        err = "cannot initialise the network";
        return false;
    }
    char errbuf[CURL_ERROR_SIZE] = { 0 };
    struct curl_slist* hdrs      = nullptr;
    if (accept)
    {
        hdrs = curl_slist_append(hdrs, accept);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    // GitHub answers 403 to a request with no User-Agent.
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "NX-torrent-player");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    verifyTls(curl, url);
    stoppable(curl);
    CURLcode rc = curl_easy_perform(curl);
    if (status) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status);
    if (hdrs) curl_slist_free_all(hdrs);
    // The handle stays with this thread (threadHandle): leave it nothing
    // that dies with this call (curl may report into the error buffer while
    // it closes an old connection later on).
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, nullptr);
    if (rc != CURLE_OK)
    {
        err = tlsAwareErr(rc, errbuf);
        return false;
    }
    return true;
}

// Percent-encodes an id for use in a URL path. Episode ids carry ':' separators
// ("tt123:1:3") which some addon hosts reject unencoded.
// Streams the body straight to disk: an .nro is tens of MB, and holding that in
// RAM next to a running mpv is asking for trouble.
struct DlCtx
{
    FILE* f = nullptr;
    std::function<bool(int64_t, int64_t)> progress;
    bool aborted = false;
};

static size_t fileWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* c = (DlCtx*)userdata;
    return std::fwrite(ptr, size, nmemb, c->f);
}

static int progressCb(void* userdata, curl_off_t total, curl_off_t now,
                      curl_off_t, curl_off_t)
{
    auto* c = (DlCtx*)userdata;
    if (g_stopping) return 1;
    if (!c->progress) return 0;
    if (!c->progress((int64_t)now, (int64_t)total))
    {
        c->aborted = true;
        return 1;  // non-zero aborts the transfer
    }
    return 0;
}

bool download(const std::string& url, const std::string& path, std::string& err,
              std::function<bool(int64_t, int64_t)> progress)
{
    if (isStopping())
    {
        err = "cancelled";
        return false;
    }
    DlCtx ctx;
    ctx.progress = std::move(progress);
    ctx.f        = std::fopen(path.c_str(), "wb");
    if (!ctx.f)
    {
        err = "cannot write " + path;
        return false;
    }

    CURL* curl = curl_easy_init();
    if (!curl)
    {
        std::fclose(ctx.f);
        std::remove(path.c_str());
        err = "cannot initialise the network";
        return false;
    }

    char errbuf[CURL_ERROR_SIZE] = { 0 };
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    // GitHub answers 403 to a request with no User-Agent.
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "NX-torrent-player");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fileWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    // No CURLOPT_TIMEOUT here, unlike the other calls: this transfer is tens of
    // MB over hotel wifi. LOW_SPEED_* kills it when it actually stalls instead.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);  // curl's default is 300 s
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);  // GitHub redirects to a CDN
    verifyTls(curl, url);  // this one lands an executable nro on the SD card
    stoppable(curl);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progressCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    CURLcode rc = curl_easy_perform(curl);
    long code   = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    // fclose flushes stdio's buffer: on a full SD card that is where the
    // write fails, after every fwrite has "succeeded".
    bool closed = std::fclose(ctx.f) == 0;

    if (rc != CURLE_OK)
    {
        std::remove(path.c_str());
        err = ctx.aborted ? "cancelled" : tlsAwareErr(rc, errbuf);
        return false;
    }
    if (!closed)
    {
        std::remove(path.c_str());
        err = "cannot write " + path;
        return false;
    }
    // A 404 is a perfectly successful transfer of an error page, and would land
    // on disk as a "download" -- check what we were actually served.
    if (code >= 400)
    {
        std::remove(path.c_str());
        err = "HTTP " + std::to_string(code);
        return false;
    }
    return true;
}

// Keeps the last Location: header of the transfer. It is read from the raw
// headers rather than from curl, because curl itself gives up on a redirect to
// a scheme it does not speak (magnet:) before telling us where it pointed.
static size_t locationHeaderCb(char* buf, size_t size, size_t nitems, void* userdata)
{
    size_t n = size * nitems;
    static const char kName[] = "location:";
    const size_t kLen = sizeof(kName) - 1;
    if (n > kLen && strncasecmp(buf, kName, kLen) == 0)
    {
        std::string v(buf + kLen, n - kLen);
        size_t a = v.find_first_not_of(" \t");
        size_t b = v.find_last_not_of(" \t\r\n");
        *(std::string*)userdata = (a == std::string::npos) ? "" : v.substr(a, b - a + 1);
    }
    return n;
}

bool downloadTorrent(const std::string& url, const std::string& path,
                     std::string& magnet, std::string& err)
{
    magnet.clear();
    if (isStopping())
    {
        err = "cancelled";
        return false;
    }

    // Into .part, renamed over `path` only when complete: the cached .torrent
    // a history entry or Continue points at must survive a failed refetch
    // (Jackett offline, a magnet redirect, a cut transfer).
    const std::string part = path + ".part";
    DlCtx ctx;
    ctx.f = std::fopen(part.c_str(), "wb");
    if (!ctx.f)
    {
        err = "cannot write " + path;
        return false;
    }

    CURL* curl = curl_easy_init();
    if (!curl)
    {
        std::fclose(ctx.f);
        std::remove(part.c_str());
        err = "cannot initialise the network";
        return false;
    }

    std::string location;
    char errbuf[CURL_ERROR_SIZE] = { 0 };
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "NX-torrent-player");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fileWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, locationHeaderCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &location);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, (long)(64 * 1024 * 1024));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    // Only plain web redirects are followed; a magnet: one stops the transfer
    // and is picked up from the header below.
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    verifyTls(curl, url);
    stoppable(curl);

    CURLcode rc = curl_easy_perform(curl);
    long code   = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    bool closed = std::fclose(ctx.f) == 0;

    if (location.compare(0, 7, "magnet:") == 0 && (rc != CURLE_OK || (code >= 300 && code < 400)))
    {
        std::remove(part.c_str());
        magnet = location;
        return true;
    }
    if (rc != CURLE_OK)
    {
        std::remove(part.c_str());
        err = tlsAwareErr(rc, errbuf);
        return false;
    }
    if (code >= 400)
    {
        std::remove(part.c_str());
        err = "HTTP " + std::to_string(code);
        return false;
    }
    std::remove(path.c_str());  // FAT cannot rename over a file
    if (!closed || std::rename(part.c_str(), path.c_str()) != 0)
    {
        std::remove(part.c_str());
        err = "cannot write " + path;
        return false;
    }
    return true;
}

std::string urlEncode(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s)
    {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out += (char)c;
        else
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0xF];
        }
    }
    return out;
}

bool request(const std::string& url, const RequestOptions& opt, std::string& resp,
             std::string& err, long* status)
{
    if (status) *status = 0;
    resp.clear();
    if (isStopping())
    {
        err = "cancelled";
        return false;
    }
    CURL* curl = threadHandle();
    if (!curl)
    {
        err = "cannot initialise the network";
        return false;
    }

    char errbuf[CURL_ERROR_SIZE] = { 0 };
    struct curl_slist* hdrs = nullptr;

    if (!opt.contentType.empty())
        hdrs = curl_slist_append(hdrs, ("Content-Type: " + opt.contentType).c_str());
    if (opt.method == "POST" || opt.method == "PUT" || opt.method == "PATCH")
        hdrs = curl_slist_append(hdrs, "Expect:");
    bool hasCustomUa = false;
    for (const auto& h : opt.headers)
    {
        if (h.size() >= 11 && strncasecmp(h.c_str(), "user-agent:", 11) == 0)
            hasCustomUa = true;
        hdrs = curl_slist_append(hdrs, h.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (!hasCustomUa)
    {
        const char* ua = opt.userAgent.empty() ? "NX-torrent-player" : opt.userAgent.c_str();
        curl_easy_setopt(curl, CURLOPT_USERAGENT, ua);
    }
    if (hdrs)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    if (opt.autoDecompress)
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    if (opt.method == "POST")
    {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, opt.body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)opt.body.size());
    }
    else if (opt.method == "PUT")
    {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, opt.body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)opt.body.size());
    }
    else if (opt.method == "PROPFIND" || opt.method == "MKCOL" || opt.method == "DELETE" || opt.method == "PATCH")
    {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, opt.method.c_str());
        if (!opt.body.empty())
        {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, opt.body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)opt.body.size());
        }
    }
    else
    {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    if (!opt.username.empty() || !opt.password.empty())
    {
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
        curl_easy_setopt(curl, CURLOPT_USERNAME, opt.username.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, opt.password.c_str());
    }
    else if (!opt.userPwd.empty())
    {
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
        curl_easy_setopt(curl, CURLOPT_USERPWD, opt.userPwd.c_str());
    }

    BufWriteCtx writeCtx{ &resp, opt.maxBytes > 0 ? opt.maxBytes : kMaxBody };
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, bufWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &writeCtx);
    if (opt.responseHeadersOut)
    {
        opt.responseHeadersOut->clear();
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, responseHeaderCb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, opt.responseHeadersOut);
    }
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, opt.timeoutSec);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, opt.followLocation ? 1L : 0L);
    verifyTls(curl, url);
    stoppable(curl);

    CURLcode rc = curl_easy_perform(curl);
    if (hdrs) curl_slist_free_all(hdrs);

    if (status)
    {
        long s = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &s);
        *status = s;
    }
    if (opt.effectiveUrlOut)
    {
        char* eff = nullptr;
        if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff) == CURLE_OK && eff)
            *opt.effectiveUrlOut = eff;
    }

    // Clear stack/transient pointers on the reused thread-local CURL handle.
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, nullptr);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, nullptr);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, nullptr);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, nullptr);

    if (rc != CURLE_OK)
    {
        err = tlsAwareErr(rc, errbuf);
        return false;
    }
    return true;
}

bool connectRaw(const std::string& url, long timeoutSec, void*& outCurl, std::string& err)
{
    outCurl = nullptr;
    if (isStopping())
    {
        err = "cancelled";
        return false;
    }

    std::string httpUrl = url;
    if (httpUrl.rfind("wss://", 0) == 0)
        httpUrl.replace(0, 6, "https://");
    else if (httpUrl.rfind("ws://", 0) == 0)
        httpUrl.replace(0, 5, "http://");

    CURL* curl = curl_easy_init();
    if (!curl)
    {
        err = "cannot initialise the network";
        return false;
    }

    char errbuf[CURL_ERROR_SIZE] = { 0 };
    curl_easy_setopt(curl, CURLOPT_URL, httpUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
    // Avoid HTTP/2 ALPN negotiation so HTTP/1.1 WebSocket Upgrade works reliably.
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_SSL_ENABLE_ALPN, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    verifyTls(curl, httpUrl);
    stoppable(curl);

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, nullptr);

    if (rc != CURLE_OK)
    {
        err = tlsAwareErr(rc, errbuf);
        curl_easy_cleanup(curl);
        return false;
    }

    outCurl = curl;
    return true;
}

} // namespace http
