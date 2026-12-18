#include "lampac_rch.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#include "json.hpp"
#include "lampac_provider.hpp"

#ifndef ONLINE_NO_UI
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <poll.h>
#endif

#include <curl/curl.h>
#include <borealis.hpp>

#include "http.hpp"
#ifdef __SWITCH__
extern "C" {
#include "thread_cfg.h"
}
#endif
#endif // !ONLINE_NO_UI

namespace online
{
namespace
{

constexpr size_t kMaxWsFrameBytes   = 4u * 1024u * 1024u;
constexpr size_t kMaxRchFetchBytes  = 8u * 1024u * 1024u;
constexpr int kRchFetchThreads      = 4;
constexpr int kRchFetchTimeoutSec   = 8;
constexpr int kRchPostTimeoutSec    = 8;
constexpr int kRchConnectTimeoutSec = 10;
constexpr int kRchPingIntervalSec   = 45;
constexpr int kRchIdleTimeoutSec    = 300;

std::string trimRch(const std::string& s)
{
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) a++;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

std::string toLowerRch(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) out += (char)std::tolower((unsigned char)c);
    return out;
}

bool decodeJsonStringToken(const std::string& tok, std::string& out)
{
    std::string t = trimRch(tok);
    if (t.size() < 2 || t.front() != '"' || t.back() != '"') return false;
    out = json::str("{\"v\":" + t + "}", "v");
    return true;
}

std::string extractAuthority(const std::string& url)
{
    size_t sc = url.find("://");
    size_t b  = (sc == std::string::npos) ? 0 : sc + 3;
    size_t e  = url.find_first_of("/?#", b);
    std::string auth = url.substr(b, e == std::string::npos ? std::string::npos : e - b);
    size_t at        = auth.rfind('@');
    if (at != std::string::npos) auth = auth.substr(at + 1);
    return auth;
}

std::string extractHostOnly(const std::string& url)
{
    std::string auth = extractAuthority(url);
    if (auth.empty()) return "";
    if (auth.front() == '[')
    {
        size_t close = auth.find(']');
        if (close == std::string::npos) return "";
        return toLowerRch(auth.substr(1, close - 1));
    }
    size_t colon = auth.find(':');
    if (colon != std::string::npos) auth = auth.substr(0, colon);
    return toLowerRch(auth);
}

bool parseIpv4(const std::string& host, unsigned int octets[4])
{
    if (host.empty()) return false;
    int part     = 0;
    size_t start = 0;
    while (start <= host.size())
    {
        if (part >= 4) return false;
        size_t dot = host.find('.', start);
        std::string seg = (dot == std::string::npos) ? host.substr(start) : host.substr(start, dot - start);
        if (seg.empty() || seg.size() > 3) return false;
        for (char c : seg)
        {
            if (c < '0' || c > '9') return false;
        }
        unsigned long val = std::strtoul(seg.c_str(), nullptr, 10);
        if (val > 255) return false;
        octets[part++] = (unsigned int)val;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return part == 4;
}

bool isLocalOrPrivateHost(const std::string& hostLower)
{
    if (hostLower.empty()) return true;
    if (hostLower == "localhost" || hostLower == "ip6-localhost" || hostLower == "local") return true;
    if (hostLower.size() > 10 && hostLower.compare(hostLower.size() - 10, 10, ".localhost") == 0)
        return true;
    if (hostLower.size() > 6 && hostLower.compare(hostLower.size() - 6, 6, ".local") == 0)
        return true;

    // IPv6 literals (hostLower has brackets stripped)
    if (hostLower.find(':') != std::string::npos)
    {
        if (hostLower == "::1" || hostLower == "::" || hostLower == "0:0:0:0:0:0:0:1" ||
            hostLower == "0:0:0:0:0:0:0:0")
            return true;
        if (hostLower.rfind("fe80:", 0) == 0 || hostLower.rfind("fc", 0) == 0 ||
            hostLower.rfind("fd", 0) == 0 || hostLower.rfind("::ffff:", 0) == 0)
            return true;
        return false;
    }

    unsigned int ip[4] = { 0, 0, 0, 0 };
    if (parseIpv4(hostLower, ip))
    {
        if (ip[0] == 127 || ip[0] == 10 || ip[0] == 0) return true;
        if (ip[0] == 192 && ip[1] == 168) return true;
        if (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) return true;
        if (ip[0] == 169 && ip[1] == 254) return true;
        return false;
    }

    if (hostLower.find('.') == std::string::npos) return true;
    return false;
}

#ifndef ONLINE_NO_UI

std::string normalizeBaseKey(const std::string& rawBase)
{
    std::string b = trimRch(rawBase);
    while (!b.empty() && b.back() == '/') b.pop_back();
    return b;
}

std::string base64Encode(const uint8_t* data, size_t len)
{
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3)
    {
        uint32_t v = ((uint32_t)data[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)data[i + 1]) << 8;
        if (i + 2 < len) v |= ((uint32_t)data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

void randomBytes(uint8_t* out, size_t n)
{
    static std::mutex rngMu;
    static std::mt19937_64 rng([]() {
        std::random_device rd;
        uint64_t seed = ((uint64_t)rd() << 32) ^ (uint64_t)rd() ^
                        (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
        return std::mt19937_64(seed);
    }());
    std::lock_guard<std::mutex> g(rngMu);
    for (size_t i = 0; i < n;)
    {
        uint64_t r = rng();
        for (int b = 0; b < 8 && i < n; b++, i++)
            out[i] = (uint8_t)((r >> (b * 8)) & 0xFF);
    }
}

std::string randomHex32()
{
    uint8_t buf[16];
    randomBytes(buf, sizeof(buf));
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (uint8_t b : buf)
    {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

std::string makeEncodedWsTextFrame(const std::string& text)
{
    uint8_t mask[4];
    randomBytes(mask, sizeof(mask));
    return wsEncodeFrame(0x01, text, mask);
}

std::string makeEncodedWsControlFrame(uint8_t opcode, const std::string& payload)
{
    uint8_t mask[4];
    randomBytes(mask, sizeof(mask));
    return wsEncodeFrame(opcode, payload, mask);
}

std::string buildWsConnectUrl(const std::string& baseUrl, const std::string& nwsUrl, const std::string& nwsId)
{
    std::string u = trimRch(nwsUrl);
    if (u.empty())
        u = resolveRelativeUrl(baseUrl, "/nws");
    else if (u.rfind("ws://", 0) != 0 && u.rfind("wss://", 0) != 0)
        u = resolveRelativeUrl(baseUrl, u);

    if (u.rfind("https://", 0) == 0) u.replace(0, 8, "wss://");
    else if (u.rfind("http://", 0) == 0) u.replace(0, 7, "ws://");

    if (u.find("id=") == std::string::npos)
        u += std::string(u.find('?') == std::string::npos ? "?" : "&") + "id=" + encodePct(nwsId);
    if (u.find("ver=") == std::string::npos)
        u += std::string(u.find('?') == std::string::npos ? "?" : "&") + "ver=1";
    return u;
}

std::string extractPathAndQuery(const std::string& url)
{
    size_t sc = url.find("://");
    size_t b  = (sc == std::string::npos) ? 0 : sc + 3;
    size_t p  = url.find('/', b);
    if (p == std::string::npos) return "/";
    return url.substr(p);
}

bool waitSocket(curl_socket_t sock, bool forWrite, int timeoutMs)
{
#ifdef _WIN32
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET((SOCKET)sock, &fds);
    timeval tv{};
    tv.tv_sec  = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    int r = select(0, forWrite ? nullptr : &fds, forWrite ? &fds : nullptr, nullptr, &tv);
    return r > 0;
#else
    struct pollfd pfd{};
    pfd.fd     = (int)sock;
    pfd.events = forWrite ? POLLOUT : POLLIN;
    int r      = poll(&pfd, 1, timeoutMs);
    return r > 0;
#endif
}

struct RchSession
{
    std::string baseUrl;
    std::string wsUrl;
    std::string hostHeader;
    std::string nwsId;

    std::mutex mu;
    bool registered      = false;
    bool dead            = false;
    std::atomic<bool> stopRequested{ false };
    std::string connectionId;
    std::string lastError;
    std::chrono::steady_clock::time_point lastActivity = std::chrono::steady_clock::now();
    std::deque<std::string> txQueue;
    std::thread wsThread;
};

struct FetchJob
{
    std::string baseUrl;
    std::weak_ptr<RchSession> session;
    RchClientCommand cmd;
};

struct RchManager
{
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<bool> aborting{ false };
    std::map<std::string, std::shared_ptr<RchSession>> sessions;
    std::vector<std::shared_ptr<RchSession>> retired;

    std::mutex fetchMu;
    std::condition_variable fetchCv;
    std::deque<FetchJob> fetchQueue;
    std::vector<std::thread> fetchWorkers;
    bool fetchStarted  = false;
    std::atomic<bool> fetchStopping{ false };
};

RchManager& mgr()
{
    static RchManager instance;
    return instance;
}

void enqueueSessionFrame(const std::shared_ptr<RchSession>& sess, std::string encodedFrame)
{
    if (!sess) return;
    std::lock_guard<std::mutex> g(sess->mu);
    if (!sess->dead && !sess->stopRequested)
        sess->txQueue.push_back(std::move(encodedFrame));
}

void postRchResult(const std::string& baseUrl,
                   const std::weak_ptr<RchSession>& weakSess,
                   const std::string& rchId,
                   const std::string& payload)
{
    if (rchId.empty() || http::isStopping() || mgr().aborting) return;

    std::string postUrl = resolveRelativeUrl(baseUrl, "/rch/result") + "?id=" + encodePct(rchId);
    http::RequestOptions opt;
    opt.method         = "POST";
    opt.body           = payload;
    opt.contentType    = "application/octet-stream";
    opt.timeoutSec     = kRchPostTimeoutSec;
    opt.followLocation = true;

    std::string resp, err;
    long status = 0;
    bool ok     = http::request(postUrl, opt, resp, err, &status);
    if (!ok || status < 200 || status >= 300)
    {
        brls::Logger::warning("[rch] POST {} failed: status={} err={}", postUrl, status, err);
        if (auto sess = weakSess.lock())
        {
            std::string fallback = "{\"method\":\"RchResult\",\"args\":[\"" +
                                   json::escape(rchId) + "\",\"\"]}";
            enqueueSessionFrame(sess, makeEncodedWsTextFrame(fallback));
        }
    }
}

void executeRchFetchJob(const FetchJob& job)
{
    if (http::isStopping() || mgr().aborting) return;
    const RchClientCommand& cmd = job.cmd;

    if (cmd.url == "ping")
    {
        postRchResult(job.baseUrl, job.session, cmd.rchId, "pong");
        return;
    }
    if (cmd.url == "eval" || cmd.url == "evalrun")
    {
        brls::Logger::warning("[rch] Ignoring unsafe RchClient command '{}'", cmd.url);
        postRchResult(job.baseUrl, job.session, cmd.rchId, "");
        return;
    }
    if (!isSafeRchFetchUrl(cmd.url, job.baseUrl))
    {
        brls::Logger::warning("[rch] Blocked unsafe RchClient target URL: {}", cmd.url);
        postRchResult(job.baseUrl, job.session, cmd.rchId, "");
        return;
    }

    http::RequestOptions opt;
    opt.method         = cmd.hasData ? "POST" : "GET";
    opt.body           = cmd.data;
    opt.timeoutSec     = kRchFetchTimeoutSec;
    opt.followLocation = true;
    opt.autoDecompress = true;
    opt.maxBytes       = kMaxRchFetchBytes;
    opt.userAgent =
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

    bool hasContentType = false;
    for (const auto& kv : cmd.headers)
    {
        std::string lk = toLowerRch(kv.first);
        if (lk == "host" || lk == "content-length" || lk == "accept-encoding" || lk == "connection")
            continue;
        if (lk == "content-type") hasContentType = true;
        opt.headers.push_back(kv.first + ": " + kv.second);
    }
    if (cmd.hasData && !hasContentType)
        opt.contentType = "application/x-www-form-urlencoded";

    std::string effectiveUrl;
    std::vector<std::pair<std::string, std::string>> respHeaders;
    if (cmd.returnHeaders)
    {
        opt.effectiveUrlOut    = &effectiveUrl;
        opt.responseHeadersOut = &respHeaders;
    }

    std::string resp, err;
    long status = 0;
    if (!http::request(cmd.url, opt, resp, err, &status))
    {
        brls::Logger::debug("[rch] fetch failed for {}: {}", cmd.url, err);
        postRchResult(job.baseUrl, job.session, cmd.rchId, "");
        return;
    }

    if (cmd.returnHeaders)
    {
        if (effectiveUrl.empty()) effectiveUrl = cmd.url;
        std::string env = buildRchHeadersEnvelope(resp, respHeaders, effectiveUrl);
        postRchResult(job.baseUrl, job.session, cmd.rchId, env);
    }
    else
    {
        postRchResult(job.baseUrl, job.session, cmd.rchId, resp);
    }
}

void fetchWorkerLoop()
{
#ifdef __SWITCH__
    tsnx_thread_pin_self(TSNX_CORE_WORK, TSNX_PRIO_IMAGE);
#endif
    auto& m = mgr();
    for (;;)
    {
        FetchJob job;
        {
            std::unique_lock<std::mutex> g(m.fetchMu);
            m.fetchCv.wait(g, [&]() { return m.fetchStopping || !m.fetchQueue.empty(); });
            if (m.fetchStopping) return;
            job = std::move(m.fetchQueue.front());
            m.fetchQueue.pop_front();
        }
        executeRchFetchJob(job);
    }
}

void ensureFetchPoolStarted()
{
    auto& m = mgr();
    std::lock_guard<std::mutex> g(m.fetchMu);
    if (m.fetchStarted || m.fetchStopping) return;
    m.fetchStarted = true;
    for (int i = 0; i < kRchFetchThreads; i++)
    {
        m.fetchWorkers.emplace_back(fetchWorkerLoop);
    }
}

void enqueueFetchJob(FetchJob job)
{
    ensureFetchPoolStarted();
    auto& m = mgr();
    {
        std::lock_guard<std::mutex> g(m.fetchMu);
        if (m.fetchStopping) return;
        m.fetchQueue.push_back(std::move(job));
    }
    m.fetchCv.notify_one();
}

bool sendAllRaw(CURL* curl, curl_socket_t sock, const std::string& bytes,
                const std::shared_ptr<RchSession>& sess, std::string& errOut)
{
    size_t sentTotal = 0;
    auto deadline    = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (sentTotal < bytes.size())
    {
        if (http::isStopping() || mgr().aborting || sess->stopRequested)
        {
            errOut = "cancelled";
            return false;
        }
        size_t n = 0;
        CURLcode rc = curl_easy_send(curl, bytes.data() + sentTotal, bytes.size() - sentTotal, &n);
        if (rc == CURLE_OK)
        {
            sentTotal += n;
            continue;
        }
        if (rc == CURLE_AGAIN)
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                errOut = "WebSocket send timeout";
                return false;
            }
            waitSocket(sock, true, 50);
            continue;
        }
        errOut = curl_easy_strerror(rc);
        return false;
    }
    return true;
}

void handleNwsTextMessage(const std::shared_ptr<RchSession>& sess, const std::string& msg)
{
    if (msg == "pong") return;

    std::string method;
    std::vector<std::string> rawArgs;
    if (!parseNwsMessage(msg, method, rawArgs)) return;

    if (method == "Connected")
    {
        std::string cid;
        if (!rawArgs.empty()) decodeJsonStringToken(rawArgs[0], cid);
        if (cid.empty()) cid = sess->nwsId;
        {
            std::lock_guard<std::mutex> g(sess->mu);
            sess->connectionId = cid;
            sess->lastActivity = std::chrono::steady_clock::now();
        }
        enqueueSessionFrame(sess, makeEncodedWsTextFrame(buildRchRegistryMessage(sess->hostHeader)));
    }
    else if (method == "RchRegistry")
    {
        {
            std::lock_guard<std::mutex> g(sess->mu);
            sess->registered   = true;
            sess->lastActivity = std::chrono::steady_clock::now();
        }
        mgr().cv.notify_all();
    }
    else if (method == "RchClient")
    {
        {
            std::lock_guard<std::mutex> g(sess->mu);
            sess->lastActivity = std::chrono::steady_clock::now();
        }
        RchClientCommand cmd;
        if (parseRchClientCommand(rawArgs, cmd))
        {
            enqueueFetchJob({ sess->baseUrl, sess, std::move(cmd) });
        }
    }
}

void runSessionThread(std::shared_ptr<RchSession> sess)
{
#ifdef __SWITCH__
    tsnx_thread_pin_self(TSNX_CORE_WORK, TSNX_PRIO_IMAGE);
#endif
    void* rawCurl = nullptr;
    std::string err;
    if (!http::connectRaw(sess->wsUrl, kRchConnectTimeoutSec, rawCurl, err))
    {
        {
            std::lock_guard<std::mutex> g(sess->mu);
            sess->lastError = err;
            sess->dead      = true;
        }
        mgr().cv.notify_all();
        return;
    }

    CURL* curl         = (CURL*)rawCurl;
    curl_socket_t sock = CURL_SOCKET_BAD;
    if (curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sock) != CURLE_OK || sock == CURL_SOCKET_BAD)
    {
        curl_easy_cleanup(curl);
        {
            std::lock_guard<std::mutex> g(sess->mu);
            sess->lastError = "No active WebSocket socket";
            sess->dead      = true;
        }
        mgr().cv.notify_all();
        return;
    }

    uint8_t keyBytes[16];
    randomBytes(keyBytes, sizeof(keyBytes));
    std::string secKey = base64Encode(keyBytes, sizeof(keyBytes));
    std::string req    = wsBuildUpgradeRequest(sess->hostHeader, extractPathAndQuery(sess->wsUrl), secKey);

    if (!sendAllRaw(curl, sock, req, sess, err))
    {
        curl_easy_cleanup(curl);
        {
            std::lock_guard<std::mutex> g(sess->mu);
            sess->lastError = err;
            sess->dead      = true;
        }
        mgr().cv.notify_all();
        return;
    }

    std::string rxBuf;
    bool upgradeDone = false;
    bool upgradeOk   = false;
    auto hsDeadline  = std::chrono::steady_clock::now() + std::chrono::seconds(kRchConnectTimeoutSec);

    while (!upgradeDone)
    {
        if (http::isStopping() || mgr().aborting || sess->stopRequested)
        {
            err = "cancelled";
            break;
        }
        char buf[4096];
        size_t n    = 0;
        CURLcode rc = curl_easy_recv(curl, buf, sizeof(buf), &n);
        if (rc == CURLE_OK)
        {
            if (n == 0)
            {
                err = "WebSocket closed during handshake";
                break;
            }
            rxBuf.append(buf, n);
            if (rxBuf.size() > 64 * 1024)
            {
                err = "WebSocket handshake header too large";
                break;
            }
            std::string preview = rxBuf;
            upgradeDone = wsParseUpgradeResponse(rxBuf, upgradeOk);
            if (upgradeDone && !upgradeOk)
            {
                size_t eol = preview.find("\r\n");
                if (eol != std::string::npos) preview.resize(eol);
                err = "WebSocket upgrade rejected (" + preview + ")";
            }
        }
        else if (rc == CURLE_AGAIN)
        {
            if (std::chrono::steady_clock::now() >= hsDeadline)
            {
                err = "WebSocket handshake timeout";
                break;
            }
            waitSocket(sock, false, 50);
        }
        else
        {
            err = curl_easy_strerror(rc);
            break;
        }
    }

    if (!upgradeDone || !upgradeOk)
    {
        curl_easy_cleanup(curl);
        {
            std::lock_guard<std::mutex> g(sess->mu);
            sess->lastError = err.empty() ? "WebSocket upgrade rejected" : err;
            sess->dead      = true;
        }
        mgr().cv.notify_all();
        return;
    }

    brls::Logger::info("[rch] WebSocket connected to {} (id={})", sess->baseUrl, sess->nwsId);

    std::string fragBuf;
    bool inFrag        = false;
    uint8_t fragOpcode = 0;
    auto lastPing      = std::chrono::steady_clock::now();

    while (!http::isStopping() && !mgr().aborting)
    {
        bool shouldStop = false;
        bool idleOut    = false;
        std::deque<std::string> pendingTx;
        auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> g(sess->mu);
            shouldStop = sess->stopRequested;
            if (now - sess->lastActivity > std::chrono::seconds(kRchIdleTimeoutSec))
                idleOut = true;
            if (now - lastPing >= std::chrono::seconds(kRchPingIntervalSec))
            {
                lastPing = now;
                sess->txQueue.push_back(makeEncodedWsTextFrame("ping"));
            }
            pendingTx.swap(sess->txQueue);
        }

        if (shouldStop || idleOut)
        {
            std::string closeErr;
            sendAllRaw(curl, sock, makeEncodedWsControlFrame(0x08, ""), sess, closeErr);
            break;
        }

        bool txFailed = false;
        while (!pendingTx.empty())
        {
            std::string frame = std::move(pendingTx.front());
            pendingTx.pop_front();
            if (!sendAllRaw(curl, sock, frame, sess, err))
            {
                txFailed = true;
                break;
            }
        }
        if (txFailed) break;

        // Always try curl_easy_recv before polling the socket so buffered TLS
        // bytes are drained immediately.
        bool peerClosed = false;
        bool rxFailed   = false;
        bool gotAgain   = false;
        for (int iter = 0; iter < 16; iter++)
        {
            char buf[8192];
            size_t n    = 0;
            CURLcode rc = curl_easy_recv(curl, buf, sizeof(buf), &n);
            if (rc == CURLE_OK)
            {
                if (n == 0)
                {
                    peerClosed = true;
                    break;
                }
                rxBuf.append(buf, n);
                WsFrame frame;
                WsDecodeStatus st;
                while ((st = wsTryDecodeFrame(rxBuf, frame)) == WsDecodeStatus::Frame)
                {
                    if (frame.opcode == 0x08)
                    {
                        peerClosed = true;
                        break;
                    }
                    if (frame.opcode == 0x09)
                    {
                        enqueueSessionFrame(sess, makeEncodedWsControlFrame(0x0A, frame.payload));
                        continue;
                    }
                    if (frame.opcode == 0x0A) continue;

                    if (frame.opcode == 0x01 || frame.opcode == 0x02)
                    {
                        if (frame.fin)
                        {
                            inFrag = false;
                            fragBuf.clear();
                            if (frame.opcode == 0x01) handleNwsTextMessage(sess, frame.payload);
                        }
                        else
                        {
                            inFrag     = true;
                            fragOpcode = frame.opcode;
                            fragBuf    = std::move(frame.payload);
                        }
                    }
                    else if (frame.opcode == 0x00)
                    {
                        if (!inFrag || fragBuf.size() + frame.payload.size() > kMaxWsFrameBytes)
                        {
                            err      = "Invalid WebSocket continuation";
                            rxFailed = true;
                            break;
                        }
                        fragBuf.append(frame.payload);
                        if (frame.fin)
                        {
                            inFrag = false;
                            if (fragOpcode == 0x01) handleNwsTextMessage(sess, fragBuf);
                            fragBuf.clear();
                        }
                    }
                }
                if (st == WsDecodeStatus::Error)
                {
                    err      = "Invalid WebSocket frame";
                    rxFailed = true;
                    break;
                }
                if (peerClosed || rxFailed) break;
            }
            else if (rc == CURLE_AGAIN)
            {
                gotAgain = true;
                break;
            }
            else
            {
                err      = curl_easy_strerror(rc);
                rxFailed = true;
                break;
            }
        }

        if (peerClosed || rxFailed) break;

        if (gotAgain)
        {
            bool hasTx = false;
            {
                std::lock_guard<std::mutex> g(sess->mu);
                hasTx = !sess->txQueue.empty() || sess->stopRequested;
            }
            if (!hasTx) waitSocket(sock, false, 50);
        }
    }

    curl_easy_cleanup(curl);
    {
        std::lock_guard<std::mutex> g(sess->mu);
        if (!sess->registered && sess->lastError.empty())
            sess->lastError = err.empty() ? "WebSocket closed before registration" : err;
        sess->dead = true;
    }
    mgr().cv.notify_all();
    brls::Logger::info("[rch] WebSocket closed for {} ({})", sess->baseUrl, err.empty() ? "clean" : err);
}

#endif // !ONLINE_NO_UI

} // namespace

LampacRchChallenge parseLampacRchChallenge(const std::string& body)
{
    LampacRchChallenge res;
    if (trimRch(body).empty()) return res;
    if (!json::boolean(body, "rch", false)) return res;
    if (!json::objects(body, "data").empty()) return res;
    if (!json::objects(body, "streams").empty()) return res;
    res.isRch  = true;
    res.nwsUrl = json::str(body, "nws");
    return res;
}

bool parseNwsMessage(const std::string& text,
                     std::string& methodOut,
                     std::vector<std::string>& rawArgsOut)
{
    methodOut.clear();
    rawArgsOut.clear();
    methodOut = json::str(text, "method");
    if (methodOut.empty()) return false;

    size_t k = text.find("\"args\"");
    if (k == std::string::npos) return true;
    size_t colon = text.find(':', k + 6);
    if (colon == std::string::npos) return true;
    size_t open = colon + 1;
    while (open < text.size() && std::isspace((unsigned char)text[open])) open++;
    if (open >= text.size() || text[open] != '[') return true;

    int depth       = 0;
    bool inStr      = false;
    size_t elemFrom = open + 1;
    for (size_t i = open + 1; i < text.size(); i++)
    {
        char c = text[i];
        if (inStr)
        {
            if (c == '\\')
            {
                i++;
                continue;
            }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"')
        {
            inStr = true;
            continue;
        }
        if (c == '{' || c == '[')
        {
            depth++;
            continue;
        }
        if (c == '}')
        {
            if (depth > 0) depth--;
            continue;
        }
        if (c == ']')
        {
            if (depth == 0)
            {
                std::string elem = trimRch(text.substr(elemFrom, i - elemFrom));
                if (!elem.empty()) rawArgsOut.push_back(std::move(elem));
                break;
            }
            depth--;
            continue;
        }
        if (c == ',' && depth == 0)
        {
            std::string elem = trimRch(text.substr(elemFrom, i - elemFrom));
            rawArgsOut.push_back(std::move(elem));
            elemFrom = i + 1;
        }
    }
    return true;
}

bool parseRchClientCommand(const std::vector<std::string>& rawArgs,
                           RchClientCommand& out)
{
    out = RchClientCommand();
    if (rawArgs.size() < 2) return false;
    if (!decodeJsonStringToken(rawArgs[0], out.rchId) || out.rchId.empty()) return false;
    if (!decodeJsonStringToken(rawArgs[1], out.url) || out.url.empty()) return false;

    if (rawArgs.size() >= 3)
    {
        std::string d = trimRch(rawArgs[2]);
        if (!d.empty() && d != "null" && d != "undefined")
        {
            std::string decoded;
            if (decodeJsonStringToken(d, decoded))
            {
                if (!decoded.empty())
                {
                    out.hasData = true;
                    out.data    = std::move(decoded);
                }
            }
            else if (d.front() == '{' || d.front() == '[')
            {
                out.hasData = true;
                out.data    = std::move(d);
            }
        }
    }

    if (rawArgs.size() >= 4)
    {
        std::string h = trimRch(rawArgs[3]);
        if (!h.empty() && h.front() == '{')
            out.headers = json::stringMap(h);
    }

    if (rawArgs.size() >= 5)
    {
        std::string rh = toLowerRch(trimRch(rawArgs[4]));
        out.returnHeaders = (rh == "true" || rh == "1");
    }

    return true;
}

std::string buildRchRegistryMessage(const std::string& host)
{
    return "{\"method\":\"RchRegistry\",\"args\":[{\"host\":\"" + json::escape(host) +
           "\",\"rchtype\":\"apk\",\"apkVersion\":500,\"player\":\"\"}]}";
}

std::string buildRchHeadersEnvelope(
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& respHeaders,
    const std::string& currentUrl)
{
    std::vector<std::pair<std::string, std::string>> dedup;
    dedup.reserve(respHeaders.size());
    for (const auto& kv : respHeaders)
    {
        if (kv.first.empty()) continue;
        std::string lk = toLowerRch(kv.first);
        bool replaced  = false;
        for (auto& existing : dedup)
        {
            if (toLowerRch(existing.first) == lk)
            {
                existing.second = kv.second;
                replaced        = true;
                break;
            }
        }
        if (!replaced) dedup.push_back(kv);
    }

    std::string out = "{\"body\":\"" + json::escape(body) + "\",\"headers\":{";
    for (size_t i = 0; i < dedup.size(); i++)
    {
        if (i > 0) out += ',';
        out += "\"" + json::escape(dedup[i].first) + "\":\"" + json::escape(dedup[i].second) + "\"";
    }
    out += "},\"currentUrl\":\"" + json::escape(currentUrl) + "\"}";
    return out;
}

bool isSafeRchFetchUrl(const std::string& targetUrl,
                       const std::string& serverBaseUrl)
{
    if (targetUrl.empty()) return false;
    for (unsigned char c : targetUrl)
    {
        if (c <= 0x20 || c == 0x7F) return false;
    }
    std::string low = toLowerRch(targetUrl);
    if (low.rfind("http://", 0) != 0 && low.rfind("https://", 0) != 0)
        return false;

    std::string targetHost = extractHostOnly(targetUrl);
    if (targetHost.empty()) return false;

    if (isLocalOrPrivateHost(targetHost))
    {
        std::string serverHost = extractHostOnly(serverBaseUrl);
        return !serverHost.empty() && isLocalOrPrivateHost(serverHost);
    }
    return true;
}

std::string wsBuildUpgradeRequest(const std::string& hostHeader,
                                  const std::string& pathAndQuery,
                                  const std::string& secKeyB64)
{
    std::string path = pathAndQuery.empty() ? "/" : pathAndQuery;
    return "GET " + path + " HTTP/1.1\r\n"
           "Host: " + hostHeader + "\r\n"
           "Upgrade: websocket\r\n"
           "Connection: Upgrade\r\n"
           "Sec-WebSocket-Key: " + secKeyB64 + "\r\n"
           "Sec-WebSocket-Version: 13\r\n"
           "User-Agent: NX-torrent-player\r\n"
           "\r\n";
}

bool wsParseUpgradeResponse(std::string& rxBuf, bool& okOut)
{
    okOut      = false;
    size_t end = rxBuf.find("\r\n\r\n");
    if (end == std::string::npos) return false;

    size_t lineEnd        = rxBuf.find("\r\n");
    std::string statusLine = rxBuf.substr(0, lineEnd == std::string::npos ? end : lineEnd);
    okOut                  = (statusLine.find(" 101 ") != std::string::npos ||
             statusLine.find(" 101\r") != std::string::npos);
    rxBuf.erase(0, end + 4);
    return true;
}

std::string wsEncodeFrame(uint8_t opcode,
                          const std::string& payload,
                          const uint8_t maskKey[4])
{
    std::string out;
    size_t len = payload.size();
    out.reserve(14 + len);
    out.push_back((char)(0x80 | (opcode & 0x0F)));

    if (len < 126)
    {
        out.push_back((char)(0x80 | (uint8_t)len));
    }
    else if (len <= 0xFFFFu)
    {
        out.push_back((char)(0x80 | 126));
        out.push_back((char)((len >> 8) & 0xFF));
        out.push_back((char)(len & 0xFF));
    }
    else
    {
        out.push_back((char)(0x80 | 127));
        uint64_t l64 = (uint64_t)len;
        for (int shift = 56; shift >= 0; shift -= 8)
            out.push_back((char)((l64 >> shift) & 0xFF));
    }

    for (int i = 0; i < 4; i++) out.push_back((char)maskKey[i]);
    for (size_t i = 0; i < len; i++)
        out.push_back((char)((uint8_t)payload[i] ^ maskKey[i & 3]));
    return out;
}

WsDecodeStatus wsTryDecodeFrame(std::string& rxBuf, WsFrame& out)
{
    out = WsFrame();
    if (rxBuf.size() < 2) return WsDecodeStatus::NeedMore;

    uint8_t b0 = (uint8_t)rxBuf[0];
    uint8_t b1 = (uint8_t)rxBuf[1];
    if ((b0 & 0x70) != 0) return WsDecodeStatus::Error;

    out.fin    = (b0 & 0x80) != 0;
    out.opcode = b0 & 0x0F;
    bool masked = (b1 & 0x80) != 0;
    uint64_t plen = b1 & 0x7F;

    size_t pos = 2;
    if (plen == 126)
    {
        if (rxBuf.size() < pos + 2) return WsDecodeStatus::NeedMore;
        plen = ((uint64_t)(uint8_t)rxBuf[pos] << 8) | (uint64_t)(uint8_t)rxBuf[pos + 1];
        pos += 2;
    }
    else if (plen == 127)
    {
        if (rxBuf.size() < pos + 8) return WsDecodeStatus::NeedMore;
        if (((uint8_t)rxBuf[pos] & 0x80) != 0) return WsDecodeStatus::Error;
        plen = 0;
        for (int i = 0; i < 8; i++)
            plen = (plen << 8) | (uint64_t)(uint8_t)rxBuf[pos + (size_t)i];
        pos += 8;
    }

    if (plen > kMaxWsFrameBytes) return WsDecodeStatus::Error;

    size_t maskLen = masked ? 4 : 0;
    if (rxBuf.size() < pos + maskLen + (size_t)plen) return WsDecodeStatus::NeedMore;

    uint8_t maskKey[4] = { 0, 0, 0, 0 };
    if (masked)
    {
        for (int i = 0; i < 4; i++) maskKey[i] = (uint8_t)rxBuf[pos + (size_t)i];
        pos += 4;
    }

    out.payload.assign(rxBuf, pos, (size_t)plen);
    if (masked)
    {
        for (size_t i = 0; i < out.payload.size(); i++)
            out.payload[i] = (char)((uint8_t)out.payload[i] ^ maskKey[i & 3]);
    }
    rxBuf.erase(0, pos + (size_t)plen);
    return WsDecodeStatus::Frame;
}

#ifndef ONLINE_NO_UI

std::string currentLampacRchId(const std::string& baseUrl)
{
    std::string key = normalizeBaseKey(baseUrl);
    if (key.empty()) return "";
    auto& m = mgr();
    std::lock_guard<std::mutex> g(m.mu);
    auto it = m.sessions.find(key);
    if (it == m.sessions.end() || !it->second) return "";
    std::shared_ptr<RchSession> sess = it->second;
    std::lock_guard<std::mutex> sg(sess->mu);
    if (sess->dead || !sess->registered) return "";
    sess->lastActivity = std::chrono::steady_clock::now();
    return sess->connectionId;
}

bool ensureLampacRchConnected(const std::string& baseUrl,
                              const std::string& nwsUrl,
                              std::string& connectionIdOut,
                              std::string& errOut)
{
    connectionIdOut.clear();
    errOut.clear();
    std::string key = normalizeBaseKey(baseUrl);
    if (key.empty())
    {
        errOut = "Empty base URL";
        return false;
    }
    if (http::isStopping() || mgr().aborting)
    {
        errOut = "cancelled";
        return false;
    }

    auto& m = mgr();
    std::shared_ptr<RchSession> sess;
    std::shared_ptr<RchSession> oldToJoin;

    {
        std::lock_guard<std::mutex> g(m.mu);
        auto it = m.sessions.find(key);
        if (it != m.sessions.end() && it->second)
        {
            std::lock_guard<std::mutex> sg(it->second->mu);
            if (!it->second->dead)
            {
                it->second->lastActivity = std::chrono::steady_clock::now();
                if (it->second->registered && !it->second->connectionId.empty())
                {
                    connectionIdOut = it->second->connectionId;
                    return true;
                }
                sess = it->second;
            }
            else
            {
                it->second->stopRequested = true;
                oldToJoin = std::move(it->second);
                m.sessions.erase(it);
            }
        }
    }

    if (oldToJoin && oldToJoin->wsThread.joinable())
        oldToJoin->wsThread.join();

    if (!sess)
    {
        auto created        = std::make_shared<RchSession>();
        created->baseUrl    = key;
        created->nwsId      = randomHex32();
        created->wsUrl      = buildWsConnectUrl(key, nwsUrl, created->nwsId);
        created->hostHeader = extractAuthority(created->wsUrl);
        if (created->hostHeader.empty()) created->hostHeader = extractAuthority(key);

        std::shared_ptr<RchSession> raceOld;
        {
            std::lock_guard<std::mutex> g(m.mu);
            if (m.aborting || http::isStopping())
            {
                errOut = "cancelled";
                return false;
            }
            auto it = m.sessions.find(key);
            if (it != m.sessions.end() && it->second)
            {
                std::lock_guard<std::mutex> sg(it->second->mu);
                if (!it->second->dead)
                {
                    sess = it->second;
                }
                else
                {
                    it->second->stopRequested = true;
                    raceOld = std::move(it->second);
                    m.sessions.erase(it);
                }
            }
            if (!sess)
            {
                created->wsThread = std::thread(runSessionThread, created);
                m.sessions[key]   = created;
                sess              = created;
            }
        }
        if (raceOld && raceOld->wsThread.joinable())
            raceOld->wsThread.join();
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kRchConnectTimeoutSec);
    std::unique_lock<std::mutex> lk(m.mu);
    for (;;)
    {
        if (m.aborting || http::isStopping())
        {
            errOut = "cancelled";
            return false;
        }
        {
            std::lock_guard<std::mutex> sg(sess->mu);
            if (sess->registered && !sess->dead && !sess->connectionId.empty())
            {
                sess->lastActivity = std::chrono::steady_clock::now();
                connectionIdOut    = sess->connectionId;
                return true;
            }
            if (sess->dead)
            {
                errOut = sess->lastError.empty() ? "RCH connection closed" : sess->lastError;
                return false;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            errOut = "RCH registration timeout";
            return false;
        }
        m.cv.wait_for(lk, std::chrono::milliseconds(200));
    }
}

void abortLampacRch()
{
    auto& m = mgr();
    {
        std::lock_guard<std::mutex> g(m.mu);
        m.aborting = true;
        for (auto& kv : m.sessions)
        {
            if (kv.second)
            {
                std::lock_guard<std::mutex> sg(kv.second->mu);
                kv.second->stopRequested = true;
            }
        }
    }
    m.cv.notify_all();
    {
        std::lock_guard<std::mutex> fg(m.fetchMu);
        m.fetchStopping = true;
        m.fetchQueue.clear();
    }
    m.fetchCv.notify_all();
}

void shutdownLampacRch()
{
    abortLampacRch();
    auto& m = mgr();

    std::vector<std::shared_ptr<RchSession>> toJoin;
    {
        std::lock_guard<std::mutex> g(m.mu);
        for (auto& kv : m.sessions)
            if (kv.second) toJoin.push_back(std::move(kv.second));
        m.sessions.clear();
        for (auto& s : m.retired)
            if (s) toJoin.push_back(std::move(s));
        m.retired.clear();
    }
    for (auto& s : toJoin)
    {
        if (s->wsThread.joinable()) s->wsThread.join();
    }

    std::vector<std::thread> workers;
    {
        std::lock_guard<std::mutex> fg(m.fetchMu);
        workers.swap(m.fetchWorkers);
        m.fetchStarted = false;
    }
    for (auto& w : workers)
    {
        if (w.joinable()) w.join();
    }
}

#else

std::string currentLampacRchId(const std::string&) { return ""; }
bool ensureLampacRchConnected(const std::string&, const std::string&, std::string&, std::string& errOut)
{
    errOut = "ONLINE_NO_UI";
    return false;
}
void abortLampacRch() {}
void shutdownLampacRch() {}

#endif // !ONLINE_NO_UI

} // namespace online
