#include "downloads.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <mutex>
#include <strings.h>
#include <sys/stat.h>
#include <thread>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#elif defined(__SWITCH__)
#include <switch.h>
#else
#include <sys/statvfs.h>
#endif

#include "appdata.hpp"
#include "fsutil.hpp"
#include "json.hpp"

#ifndef DOWNLOADS_TEST_ONLY
#include <borealis.hpp>
#include <curl/curl.h>

#include "config.hpp"
#include "http.hpp"
#include "i18n.hpp"
#include "player.hpp"
#include "torrserver.hpp"

extern "C" {
#include "hlssrc.h"
#include "torrentfs.h"
}
#else
static inline const char* tr(const char* s) { return s; }
#endif

namespace downloads
{

namespace
{

void ensureDir(const std::string& path)
{
    if (path.empty()) return;
    std::string cur;
    size_t i = 0;
    // Preserve leading drive/device prefix (e.g. "sdmc:/" or "C:/").
    size_t colon = path.find(":/");
    if (colon != std::string::npos)
    {
        cur = path.substr(0, colon + 2);
        i   = colon + 2;
    }
    else if (path[0] == '/')
    {
        cur = "/";
        i   = 1;
    }
    while (i <= path.size())
    {
        size_t slash = path.find('/', i);
        std::string part = (slash == std::string::npos) ? path.substr(i)
                                                        : path.substr(i, slash - i);
        if (!part.empty())
        {
            if (!cur.empty() && cur.back() != '/') cur += '/';
            cur += part;
#ifdef _WIN32
            _mkdir(cur.c_str());
#else
            mkdir(cur.c_str(), 0755);
#endif
        }
        if (slash == std::string::npos) break;
        i = slash + 1;
    }
}

std::string jsonEscape(const std::string& s)
{
    std::string out = "\"";
    for (unsigned char c : s)
    {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20) out += (char)c;
    }
    out += '"';
    return out;
}

const char* kindToStr(SourceKind k)
{
    switch (k)
    {
        case SourceKind::Http: return "http";
        case SourceKind::Hls:  return "hls";
        default:               return "torrent";
    }
}

SourceKind strToKind(const std::string& s)
{
    if (s == "http") return SourceKind::Http;
    if (s == "hls")  return SourceKind::Hls;
    return SourceKind::Torrent;
}

const char* statusToStr(Status st)
{
    switch (st)
    {
        case Status::Downloading: return "downloading";
        case Status::Paused:      return "paused";
        case Status::Completed:   return "completed";
        case Status::Failed:      return "failed";
        default:                  return "queued";
    }
}

Status strToStatus(const std::string& s)
{
    if (s == "downloading") return Status::Downloading;
    if (s == "paused")      return Status::Paused;
    if (s == "completed")   return Status::Completed;
    if (s == "failed")      return Status::Failed;
    return Status::Queued;
}

#ifndef DOWNLOADS_TEST_ONLY
int64_t fileSizeOf(const std::string& path)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    return (int64_t)st.st_size;
}

bool fileExists(const std::string& path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

bool looksLikeHlsUrl(const std::string& url)
{
    std::string low = url;
    for (char& c : low) c = (char)std::tolower((unsigned char)c);
    std::string path = low.substr(0, low.find_first_of("?#"));
    if (path.size() >= 5 && path.compare(path.size() - 5, 5, ".m3u8") == 0) return true;
    return low.find("m3u8") != std::string::npos;
}
#endif

#ifdef __SWITCH__
// Cached result of SD filesystem type detection (FAT32 vs exFAT) for the session.
// 0 = unknown, 1 = FAT32, 2 = exFAT.
int s_switchFsKind = 0;
std::mutex s_switchFsMtx;

int detectSwitchSdFs(const std::string& dir, int64_t freeBytes)
{
    std::lock_guard<std::mutex> lk(s_switchFsMtx);
    if (s_switchFsKind != 0) return s_switchFsKind;

    // 1. If HOS does not have the exFAT driver installed, SD is definitely FAT32.
    bool exfatDriver = false;
    if (R_SUCCEEDED(fsIsExFatSupported(&exfatDriver)) && !exfatDriver)
    {
        s_switchFsKind = 1;
        return s_switchFsKind;
    }

    // 2. When the exFAT driver is installed and >= 4 GiB + headroom is free,
    //    test creating a 4 GiB file entry via fsFsCreateFile (on FAT32 Horizon
    //    OS immediately rejects size > 0xFFFFFFFF without allocating anything;
    //    on exFAT we delete the probe entry immediately and cache the result).
    if (freeBytes > kFat32MaxFileSize + kMinFreeHeadroom)
    {
        ensureDir(dir);
        std::string probe = dir + "/.exfat_probe";
        FsFileSystem* dev = nullptr;
        char fsPath[FS_MAX_PATH] = { 0 };
        if (fsdevTranslatePath(probe.c_str(), &dev, fsPath) == 0 && dev)
        {
            fsFsDeleteFile(dev, fsPath);
            Result rc = fsFsCreateFile(dev, fsPath, (s64)0x100000000LL, 0);
            if (R_SUCCEEDED(rc))
            {
                fsFsDeleteFile(dev, fsPath);
                s_switchFsKind = 2;
            }
            else
            {
                s_switchFsKind = 1;
            }
        }
    }
    return s_switchFsKind;
}
#endif

} // namespace

bool isVideoFileName(const std::string& name)
{
    static const char* const kExt[] = {
        ".mkv", ".mp4", ".avi", ".m4v", ".mov", ".webm",
        ".ts",  ".m2ts", ".mpg", ".mpeg", ".wmv", ".flv", ".ogv",
    };
    for (const char* e : kExt)
    {
        size_t n = std::strlen(e);
        if (name.size() > n && strcasecmp(name.c_str() + name.size() - n, e) == 0)
            return true;
    }
    return false;
}

std::string sanitizeFilename(const std::string& raw, const std::string& fallbackExt)
{
    // Only strip URL query/fragment when `raw` is actually an HTTP(S) URL;
    // titles like "What If...?" or "#Alive" legitimately contain '?' or '#'.
    bool isUrl = raw.rfind("http://", 0) == 0 || raw.rfind("https://", 0) == 0;
    std::string trimmedRaw = raw;
    if (isUrl)
    {
        size_t q = trimmedRaw.find_first_of("?#");
        if (q != std::string::npos) trimmedRaw = trimmedRaw.substr(0, q);
    }

    // Take only the basename after the last '/' or '\\'.
    size_t slash = trimmedRaw.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? trimmedRaw : trimmedRaw.substr(slash + 1);

    std::string clean;
    clean.reserve(base.size());
    for (unsigned char c : base)
    {
        if (c < 0x20 || c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|' || c == '/' || c == '\\')
        {
            if (clean.empty() || clean.back() != '_') clean.push_back('_');
        }
        else
        {
            clean.push_back((char)c);
        }
    }
    while (!clean.empty() && (clean.front() == ' ' || clean.front() == '.'))
        clean.erase(0, 1);
    while (!clean.empty() && (clean.back() == ' ' || clean.back() == '.'))
        clean.pop_back();

    // Separate extension so length clamping never chops off ".mkv"/".mp4".
    std::string stem = clean;
    std::string ext;
    size_t dot = clean.rfind('.');
    if (dot != std::string::npos && dot > 0 && clean.size() - dot <= 6)
    {
        std::string cand = clean.substr(dot);
        if (isVideoFileName("x" + cand))
        {
            stem = clean.substr(0, dot);
            ext  = cand;
        }
    }
    if (ext.empty()) ext = fallbackExt.empty() ? ".mkv" : fallbackExt;
    if (stem.empty()) stem = "video";

    // Clamp stem to 120 UTF-8 bytes without splitting a multi-byte character.
    constexpr size_t kMaxStemBytes = 120;
    if (stem.size() > kMaxStemBytes)
    {
        size_t cut = kMaxStemBytes;
        while (cut > 0 && ((unsigned char)stem[cut] & 0xC0) == 0x80) cut--;
        stem.resize(cut);
        while (!stem.empty() && (stem.back() == ' ' || stem.back() == '.'))
            stem.pop_back();
        if (stem.empty()) stem = "video";
    }
    return stem + ext;
}

bool validateForDownload(int64_t expectedSize, const StorageInfo& st, std::string& errOut)
{
    errOut.clear();
    if (expectedSize > 0)
    {
        if (!st.supportsLargeFiles && st.maxSingleFileBytes > 0 &&
            expectedSize > st.maxSingleFileBytes)
        {
            errOut = tr("File exceeds the 4 GB FAT32 limit. Format the SD card "
                        "as exFAT to download files larger than 4 GB.");
            return false;
        }
        if (st.freeBytes >= 0 && expectedSize + kMinFreeHeadroom > st.freeBytes)
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "%s (%s / %s)",
                          tr("Not enough free space on storage"),
                          formatBytes(expectedSize).c_str(),
                          formatBytes(st.freeBytes).c_str());
            errOut = buf;
            return false;
        }
    }
    else
    {
        // Unknown size (e.g. HLS VOD before segment download): require 256 MiB free.
        if (st.freeBytes >= 0 && st.freeBytes < 256LL * 1024 * 1024)
        {
            errOut = tr("Not enough free space on storage");
            return false;
        }
    }
    return true;
}

std::string formatBytes(int64_t bytes)
{
    if (bytes < 0) return "?";
    char buf[48];
    const double kb = 1024.0;
    const double mb = kb * 1024.0;
    const double gb = mb * 1024.0;
    if (bytes >= (int64_t)gb)
        std::snprintf(buf, sizeof(buf), "%.2f %s", (double)bytes / gb, tr("GB"));
    else if (bytes >= (int64_t)mb)
        std::snprintf(buf, sizeof(buf), "%.1f %s", (double)bytes / mb, tr("MB"));
    else if (bytes >= (int64_t)kb)
        std::snprintf(buf, sizeof(buf), "%.0f %s", (double)bytes / kb, tr("KB"));
    else
        std::snprintf(buf, sizeof(buf), "%lld %s", (long long)bytes, tr("B"));
    return buf;
}

StorageInfo queryStorage(const std::string& dir)
{
    StorageInfo info;
#ifdef __SWITCH__
    FsFileSystem* fs = fsdevGetDeviceFileSystem("sdmc");
    if (fs)
    {
        s64 freeB = 0, totalB = 0;
        if (R_SUCCEEDED(fsFsGetFreeSpace(fs, "/", &freeB))) info.freeBytes = (int64_t)freeB;
        if (R_SUCCEEDED(fsFsGetTotalSpace(fs, "/", &totalB))) info.totalBytes = (int64_t)totalB;
    }
    int kind = detectSwitchSdFs(dir, info.freeBytes);
    if (kind == 1)
    {
        info.supportsLargeFiles = false;
        info.maxSingleFileBytes = kFat32MaxFileSize;
        info.fsLabel            = "FAT32";
    }
    else if (kind == 2)
    {
        info.supportsLargeFiles = true;
        info.maxSingleFileBytes = -1;
        info.fsLabel            = "exFAT";
    }
    else
    {
        // Unknown (e.g. unprivileged & <4 GiB free): assume FAT32 limit safely.
        info.supportsLargeFiles = false;
        info.maxSingleFileBytes = kFat32MaxFileSize;
        info.fsLabel            = "FAT32";
    }
#elif defined(_WIN32)
    ensureDir(dir);
    ULARGE_INTEGER avail{}, total{}, freeTot{};
    if (GetDiskFreeSpaceExA(dir.c_str(), &avail, &total, &freeTot))
    {
        info.freeBytes  = (int64_t)avail.QuadPart;
        info.totalBytes = (int64_t)total.QuadPart;
    }
    char full[MAX_PATH] = { 0 };
    if (GetFullPathNameA(dir.c_str(), MAX_PATH, full, nullptr) && full[1] == ':')
    {
        char root[4] = { full[0], ':', '\\', '\0' };
        char fsName[64] = { 0 };
        if (GetVolumeInformationA(root, nullptr, 0, nullptr, nullptr, nullptr,
                                  fsName, sizeof(fsName)))
        {
            info.fsLabel = fsName;
            if (strcasecmp(fsName, "FAT32") == 0)
            {
                info.supportsLargeFiles = false;
                info.maxSingleFileBytes = kFat32MaxFileSize;
            }
        }
    }
#else
    ensureDir(dir);
    struct statvfs st;
    if (statvfs(dir.c_str(), &st) == 0)
    {
        info.freeBytes  = (int64_t)st.f_bavail * (int64_t)st.f_frsize;
        info.totalBytes = (int64_t)st.f_blocks * (int64_t)st.f_frsize;
    }
    info.supportsLargeFiles = true;
    info.maxSingleFileBytes = -1;
#endif
    return info;
}

std::vector<LocalVideo> listLocalVideos(const std::string& dir)
{
    std::vector<LocalVideo> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr)
    {
        std::string name = e->d_name;
        if (name.empty() || name[0] == '.') continue;
        if (!isVideoFileName(name)) continue;
        std::string full = dir + "/" + name;
        struct stat st;
        if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_size <= 0) continue;
        LocalVideo v;
        v.name  = name;
        v.path  = full;
        v.size  = (int64_t)st.st_size;
        v.mtime = (int64_t)st.st_mtime;
        out.push_back(std::move(v));
    }
    closedir(d);
    std::sort(out.begin(), out.end(), [](const LocalVideo& a, const LocalVideo& b) {
        if (a.mtime != b.mtime) return a.mtime > b.mtime;
        return a.name < b.name;
    });
    return out;
}

std::string serializeTasks(const std::vector<Task>& tasks)
{
    std::string o = "{\n  \"tasks\": [";
    if (!tasks.empty()) o += "\n";
    for (size_t i = 0; i < tasks.size(); i++)
    {
        const Task& t = tasks[i];
        o += "    {\n";
        o += "      \"id\": " + jsonEscape(t.id) + ",\n";
        o += "      \"kind\": " + jsonEscape(kindToStr(t.kind)) + ",\n";
        o += "      \"status\": " + jsonEscape(statusToStr(t.status)) + ",\n";
        o += "      \"title\": " + jsonEscape(t.title) + ",\n";
        o += "      \"source\": " + jsonEscape(t.source) + ",\n";
        o += "      \"fileIndex\": " + std::to_string(t.fileIndex) + ",\n";
        o += "      \"destPath\": " + jsonEscape(t.destPath) + ",\n";
        o += "      \"partPath\": " + jsonEscape(t.partPath) + ",\n";
        o += "      \"totalBytes\": " + std::to_string(t.totalBytes) + ",\n";
        o += "      \"downloadedBytes\": " + std::to_string(t.downloadedBytes) + ",\n";
        o += "      \"error\": " + jsonEscape(t.error) + ",\n";
        o += "      \"createdAt\": " + std::to_string(t.createdAt) + ",\n";
        o += "      \"headers\": [";
        for (size_t h = 0; h < t.httpHeaders.size(); h++)
        {
            if (h > 0) o += ", ";
            o += jsonEscape(t.httpHeaders[h]);
        }
        o += "]\n    }";
        if (i + 1 < tasks.size()) o += ",";
        o += "\n";
    }
    o += tasks.empty() ? "]\n}\n" : "  ]\n}\n";
    return o;
}

std::vector<Task> parseTasks(const std::string& body)
{
    std::vector<Task> out;
    for (const auto& obj : json::objects(body, "tasks"))
    {
        Task t;
        t.id              = json::str(obj, "id");
        t.kind            = strToKind(json::str(obj, "kind"));
        t.status          = strToStatus(json::str(obj, "status"));
        t.title           = json::str(obj, "title");
        t.source          = json::str(obj, "source");
        t.fileIndex       = (int)json::integer(obj, "fileIndex", -1);
        t.destPath        = json::str(obj, "destPath");
        t.partPath        = json::str(obj, "partPath");
        t.totalBytes      = json::integer(obj, "totalBytes", 0);
        t.downloadedBytes = json::integer(obj, "downloadedBytes", 0);
        t.error           = json::str(obj, "error");
        t.createdAt       = json::integer(obj, "createdAt", 0);
        t.httpHeaders     = json::strings(obj, "headers");
        if (t.id.empty() || t.source.empty() || t.destPath.empty()) continue;
        if (t.partPath.empty()) t.partPath = t.destPath + ".part";
        out.push_back(std::move(t));
    }
    return out;
}

#ifndef DOWNLOADS_TEST_ONLY

namespace
{

constexpr const char* kBrowserUA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36";

std::mutex g_mtx;
std::condition_variable g_cv;
std::vector<Task> g_tasks;
std::atomic<uint32_t> g_gen{ 1 };
std::thread g_worker;
bool g_inited          = false;
bool g_quit            = false;
bool g_playbackActive  = false;
std::string g_activeId;
std::string g_deletePartAfterStop;
volatile bool g_cancelActive = false;
bool g_awakeHeld       = false;

void setAwake(bool want)
{
    if (want == g_awakeHeld) return;
    g_awakeHeld = want;
    brls::sync([want]() { playerKeepAwake(want ? +1 : -1); });
}

void saveLocked()
{
    // Persist non-completed (or recently completed) tasks cleanly. Completed files
    // are also discovered directly from APPDATA_DOWNLOADS by listLocalVideos().
    std::vector<Task> toSave;
    for (const auto& t : g_tasks)
    {
        if (t.status != Status::Completed) toSave.push_back(t);
    }
    fsutil::writeAtomic(APPDATA_DOWNLOADS_DB, serializeTasks(toSave));
}

Task* findLocked(const std::string& id)
{
    for (auto& t : g_tasks)
        if (t.id == id) return &t;
    return nullptr;
}

std::string uniqueDestPath(const std::string& filename)
{
    std::string base = std::string(APPDATA_DOWNLOADS) + "/" + filename;
    auto taken = [&](const std::string& p) {
        if (fileExists(p) || fileExists(p + ".part")) return true;
        for (const auto& t : g_tasks)
            if (t.destPath == p && t.status != Status::Completed) return true;
        return false;
    };
    if (!taken(base)) return base;

    size_t dot = filename.rfind('.');
    std::string stem = (dot == std::string::npos) ? filename : filename.substr(0, dot);
    std::string ext  = (dot == std::string::npos) ? "" : filename.substr(dot);
    for (int i = 2; i < 1000; i++)
    {
        std::string cand = std::string(APPDATA_DOWNLOADS) + "/" + stem +
                           " (" + std::to_string(i) + ")" + ext;
        if (!taken(cand)) return cand;
    }
    return base;
}

bool finalizePartFile(const std::string& partPath, const std::string& destPath)
{
    std::remove(destPath.c_str());
    return std::rename(partPath.c_str(), destPath.c_str()) == 0;
}

void updateProgress(const std::string& id, int64_t done, int64_t total, double bps)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    if (Task* t = findLocked(id))
    {
        t->downloadedBytes = done;
        if (total > 0) t->totalBytes = total;
        t->speedBps = bps;
    }
    g_gen.fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// HTTP(S) sequential download with Range resume
// ---------------------------------------------------------------------------
struct HttpDlCtx
{
    std::string taskId;
    FILE* fp = nullptr;
    int64_t written = 0;
    int64_t expectedTotal = 0;
    int64_t maxFileBytes = -1;
    int64_t resumeBase = 0;
    bool headersChecked = false;
    bool restartedFromZero = false;
    std::string partPath;
    std::string err;
    std::chrono::steady_clock::time_point lastSample;
    int64_t lastBytes = 0;
    double ewmaBps = 0.0;
};

size_t httpDlHeaderCb(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* c = (HttpDlCtx*)ud;
    size_t n = size * nmemb;
    if (n >= 5 && strncasecmp(ptr, "HTTP/", 5) == 0)
    {
        c->headersChecked = false;
        return n;
    }
    if (n > 15 && strncasecmp(ptr, "content-length:", 15) == 0)
    {
        const char* v = ptr + 15;
        while (v < ptr + n && (*v == ' ' || *v == '\t')) v++;
        if (v < ptr + n && std::isdigit((unsigned char)*v))
        {
            int64_t cl = std::strtoll(v, nullptr, 10);
            if (cl > 0) c->expectedTotal = cl;
        }
    }
    else if (n > 14 && strncasecmp(ptr, "content-range:", 14) == 0)
    {
        const char* slash = (const char*)std::memchr(ptr, '/', n);
        if (slash && slash + 1 < ptr + n && std::isdigit((unsigned char)slash[1]))
        {
            int64_t tot = std::strtoll(slash + 1, nullptr, 10);
            if (tot > 0) c->expectedTotal = tot;
        }
    }
    return n;
}

size_t httpDlWriteCb(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* c = (HttpDlCtx*)ud;
    if (g_cancelActive || g_quit) return 0;
    size_t n = size * nmemb;
    if (n == 0) return 0;

    if (!c->headersChecked)
    {
        c->headersChecked = true;
        if (c->maxFileBytes > 0 && c->expectedTotal > c->maxFileBytes)
        {
            c->err = tr("File exceeds the 4 GB FAT32 limit. Format the SD card "
                        "as exFAT to download files larger than 4 GB.");
            return 0;
        }
    }

    if (c->maxFileBytes > 0 && c->written + (int64_t)n > c->maxFileBytes)
    {
        c->err = tr("File exceeds the 4 GB FAT32 limit. Format the SD card "
                    "as exFAT to download files larger than 4 GB.");
        return 0;
    }

    if (std::fwrite(ptr, 1, n, c->fp) != n)
    {
        c->err = (errno == ENOSPC) ? tr("Not enough free space on storage")
                                   : tr("Write error on storage");
        return 0;
    }
    c->written += (int64_t)n;

    auto now = std::chrono::steady_clock::now();
    double dt = std::chrono::duration<double>(now - c->lastSample).count();
    if (dt >= 0.5)
    {
        double inst = (double)(c->written - c->lastBytes) / dt;
        c->ewmaBps  = c->ewmaBps > 0.0 ? (0.3 * inst + 0.7 * c->ewmaBps) : inst;
        c->lastBytes  = c->written;
        c->lastSample = now;
        updateProgress(c->taskId, c->written, c->expectedTotal, c->ewmaBps);
    }
    return n;
}

int httpDlProgressCb(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return (g_cancelActive || g_quit) ? 1 : 0;
}

bool downloadHttpUrl(const std::string& taskId, const std::string& url,
                     const std::vector<std::string>& headers,
                     const std::string& partPath, const std::string& destPath,
                     int64_t knownTotal, const StorageInfo& st,
                     std::string& errOut)
{
    int64_t existing = fileSizeOf(partPath);
    if (knownTotal > 0 && existing >= knownTotal)
    {
        if (finalizePartFile(partPath, destPath)) return true;
    }

    // Attempt resume if existing > 0; if server ignores Range (replies 200),
    // retry cleanly from byte 0.
    for (int pass = 0; pass < 2; pass++)
    {
        bool resuming = (pass == 0 && existing > 0);
        FILE* fp = std::fopen(partPath.c_str(), resuming ? "ab" : "wb");
        if (!fp)
        {
            errOut = tr("Could not open destination file");
            return false;
        }
        std::vector<char> ioBuf(512 * 1024);
        std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

        HttpDlCtx ctx;
        ctx.taskId        = taskId;
        ctx.fp            = fp;
        ctx.written       = resuming ? existing : 0;
        ctx.resumeBase    = ctx.written;
        ctx.expectedTotal = knownTotal;
        ctx.maxFileBytes  = st.supportsLargeFiles ? -1 : st.maxSingleFileBytes;
        ctx.partPath      = partPath;
        ctx.lastSample    = std::chrono::steady_clock::now();
        ctx.lastBytes     = ctx.written;

        CURL* curl = curl_easy_init();
        if (!curl)
        {
            std::fclose(fp);
            errOut = "out of memory";
            return false;
        }

        struct curl_slist* hdrs = nullptr;
        bool hasUa = false;
        for (const auto& h : headers)
        {
            if (strncasecmp(h.c_str(), "user-agent:", 11) == 0) hasUa = true;
            hdrs = curl_slist_append(hdrs, h.c_str());
        }
        if (!hasUa) curl_easy_setopt(curl, CURLOPT_USERAGENT, kBrowserUA);
        if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, httpDlWriteCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, httpDlHeaderCb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, httpDlProgressCb);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
#ifdef __SWITCH__
        curl_easy_setopt(curl, CURLOPT_CAINFO, "romfs:/cacert.pem");
#endif
        std::string proxy = http::proxyFor(url);
        if (!proxy.empty()) curl_easy_setopt(curl, CURLOPT_PROXY, proxy.c_str());
        if (resuming) curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)existing);

        char eb[CURL_ERROR_SIZE] = { 0 };
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, eb);

        CURLcode rc = curl_easy_perform(curl);
        long code   = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        if (hdrs) curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        std::fflush(fp);
        std::fclose(fp);

        updateProgress(taskId, ctx.written, ctx.expectedTotal, 0.0);

        if (g_cancelActive || g_quit) return false;

        // Server rejected Range on resume (200 or 416): restart from byte 0.
        if (resuming && (code == 416 || (rc == CURLE_OK && code == 200)))
        {
            existing = 0;
            continue;
        }
        if (!ctx.err.empty())
        {
            errOut = ctx.err;
            return false;
        }
        if (rc != CURLE_OK)
        {
            errOut = eb[0] ? eb : curl_easy_strerror(rc);
            return false;
        }
        if (code >= 400)
        {
            errOut = "HTTP " + std::to_string(code);
            return false;
        }
        if (!finalizePartFile(partPath, destPath))
        {
            errOut = tr("Could not finalize downloaded file");
            return false;
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// HLS VOD download via in-process hlssrc -> sequential MPEG-TS file
// ---------------------------------------------------------------------------
bool downloadHlsTask(const Task& t, const StorageInfo& st, std::string& errOut)
{
    std::string proxy = http::proxyFor(t.source);
    std::vector<const char*> hdrPtrs;
    for (const auto& h : t.httpHeaders) hdrPtrs.push_back(h.c_str());

#ifdef __SWITCH__
    hlssrc_set_ca("romfs:/cacert.pem");
#endif
    hlssrc_set_proxy(proxy.c_str());
    hlssrc_set_headers(hdrPtrs.empty() ? nullptr : hdrPtrs.data(), (int)hdrPtrs.size());
    hlssrc_set_quality(config::get().onlinePreferQuality, config::get().hide4k);
    std::string prefLang = config::get().audioLang == "auto"
                               ? config::consoleLang()
                               : config::get().audioLang;
    hlssrc_set_audio_lang(prefLang.c_str());

    char err[160] = { 0 };
    hlssrc* hls = hlssrc_open_abortable(t.source.c_str(), &g_cancelActive, err, sizeof(err));
    if (!hls)
    {
        if (!g_cancelActive && !g_quit) errOut = err[0] ? err : "HLS open failed";
        return false;
    }

    int64_t estTotal = hlssrc_size(hls);
    if (estTotal > 0 && !validateForDownload(estTotal, st, errOut))
    {
        hlssrc_close(hls);
        return false;
    }

    FILE* fp = std::fopen(t.partPath.c_str(), "wb");
    if (!fp)
    {
        hlssrc_close(hls);
        errOut = tr("Could not open destination file");
        return false;
    }
    std::vector<char> ioBuf(512 * 1024);
    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

    std::vector<uint8_t> chunk(256 * 1024);
    int64_t written = 0;
    int64_t lastBytes = 0;
    double ewmaBps = 0.0;
    auto lastSample = std::chrono::steady_clock::now();
    bool ok = true;

    for (;;)
    {
        if (g_cancelActive || g_quit) { ok = false; break; }
        int64_t n = hlssrc_read(hls, chunk.data(), (int64_t)chunk.size());
        if (n == 0) break;  // EOF
        if (n < 0)
        {
            if (!g_cancelActive && !g_quit)
                errOut = hlssrc_last_err(hls)[0] ? hlssrc_last_err(hls) : "HLS read error";
            ok = false;
            break;
        }
        if (!st.supportsLargeFiles && st.maxSingleFileBytes > 0 &&
            written + n > st.maxSingleFileBytes)
        {
            errOut = tr("File exceeds the 4 GB FAT32 limit. Format the SD card "
                        "as exFAT to download files larger than 4 GB.");
            ok = false;
            break;
        }
        if (std::fwrite(chunk.data(), 1, (size_t)n, fp) != (size_t)n)
        {
            errOut = (errno == ENOSPC) ? tr("Not enough free space on storage")
                                       : tr("Write error on storage");
            ok = false;
            break;
        }
        written += n;

        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - lastSample).count();
        if (dt >= 0.5)
        {
            double inst = (double)(written - lastBytes) / dt;
            ewmaBps     = ewmaBps > 0.0 ? (0.3 * inst + 0.7 * ewmaBps) : inst;
            lastBytes   = written;
            lastSample  = now;
            int64_t tot = estTotal > written ? estTotal : written;
            updateProgress(t.id, written, tot, ewmaBps);
        }
    }

    std::fflush(fp);
    std::fclose(fp);
    hlssrc_close(hls);

    updateProgress(t.id, written, ok ? written : estTotal, 0.0);
    if (!ok) return false;
    if (!finalizePartFile(t.partPath, t.destPath))
    {
        errOut = tr("Could not finalize downloaded file");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Torrent download (TorrServer HTTP when configured, else on-device torrentfs)
// ---------------------------------------------------------------------------
bool downloadTorrentTask(const Task& t, const StorageInfo& st, std::string& errOut)
{
    // If TorrServer is configured and the source is a magnet/http link, pull via
    // TorrServer's HTTP Range endpoint (faster and much lighter on Switch).
    std::string tsBase = torrserver::base();
    if (!tsBase.empty() &&
        (t.source.rfind("magnet:", 0) == 0 || t.source.rfind("http://", 0) == 0 ||
         t.source.rfind("https://", 0) == 0))
    {
        std::string playUrl, tsErr;
        if (torrserver::resolve(tsBase, t.source, t.fileIndex, playUrl, tsErr))
        {
            brls::Logger::info("[download] pulling torrent via TorrServer: {}", t.title);
            return downloadHttpUrl(t.id, playUrl, {}, t.partPath, t.destPath,
                                   t.totalBytes, st, errOut);
        }
        brls::Logger::warning("[download] TorrServer resolve failed ({}), using on-device engine",
                              tsErr);
    }

    // Keep verified pieces in RAM while streaming sequentially to our .part file
    // so we never write the same bytes twice to the Switch SD card.
    int prevRam = torrentfs_ram_stream();
    torrentfs_set_ram_stream(1);
    char err[160] = { 0 };
    torrentfs* tfs = torrentfs_open_file_cancel(t.source.c_str(), APPDATA_CACHE,
                                                t.fileIndex, &g_cancelActive,
                                                err, sizeof(err));
    torrentfs_set_ram_stream(prevRam);
    if (!tfs)
    {
        if (!g_cancelActive && !g_quit)
            errOut = err[0] ? tr(err) : tr("Could not open torrent");
        return false;
    }

    torrentfs_set_strict_verify(tfs, 1);

    int64_t totalSize = torrentfs_size(tfs);
    if (totalSize <= 0)
    {
        torrentfs_close(tfs);
        errOut = tr("Torrent file size is unknown");
        return false;
    }
    if (!validateForDownload(totalSize, st, errOut))
    {
        torrentfs_close(tfs);
        return false;
    }

    int64_t offset = fileSizeOf(t.partPath);
    if (offset > totalSize) offset = 0;
    if (offset == totalSize)
    {
        torrentfs_close(tfs);
        if (!finalizePartFile(t.partPath, t.destPath))
        {
            errOut = tr("Could not finalize downloaded file");
            return false;
        }
        return true;
    }

    FILE* fp = std::fopen(t.partPath.c_str(), offset > 0 ? "ab" : "wb");
    if (!fp)
    {
        torrentfs_close(tfs);
        errOut = tr("Could not open destination file");
        return false;
    }
    std::vector<char> ioBuf(512 * 1024);
    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

    updateProgress(t.id, offset, totalSize, 0.0);
    torrentfs_set_playhead(tfs, offset);

    std::vector<uint8_t> buf(512 * 1024);
    int64_t lastBytes = offset;
    double ewmaBps = 0.0;
    auto lastSample = std::chrono::steady_clock::now();
    bool ok = true;

    while (offset < totalSize)
    {
        if (g_cancelActive || g_quit) { ok = false; break; }
        int64_t want = totalSize - offset;
        if (want > (int64_t)buf.size()) want = (int64_t)buf.size();
        torrentfs_set_playhead(tfs, offset);
        int64_t n = torrentfs_read_cancel(tfs, offset, (char*)buf.data(), want, &g_cancelActive);
        if (n <= 0)
        {
            if (!g_cancelActive && !g_quit)
                errOut = tr("Torrent download interrupted");
            ok = false;
            break;
        }
        if (std::fwrite(buf.data(), 1, (size_t)n, fp) != (size_t)n)
        {
            errOut = (errno == ENOSPC) ? tr("Not enough free space on storage")
                                       : tr("Write error on storage");
            ok = false;
            break;
        }
        offset += n;

        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - lastSample).count();
        if (dt >= 0.5)
        {
            double inst = (double)(offset - lastBytes) / dt;
            ewmaBps     = ewmaBps > 0.0 ? (0.3 * inst + 0.7 * ewmaBps) : inst;
            lastBytes   = offset;
            lastSample  = now;
            updateProgress(t.id, offset, totalSize, ewmaBps);
        }
    }

    std::fflush(fp);
    std::fclose(fp);
    torrentfs_close(tfs);

    updateProgress(t.id, offset, totalSize, 0.0);
    if (!ok) return false;
    if (!finalizePartFile(t.partPath, t.destPath))
    {
        errOut = tr("Could not finalize downloaded file");
        return false;
    }
    return true;
}

void workerMain()
{
    for (;;)
    {
        Task job;
        {
            std::unique_lock<std::mutex> lk(g_mtx);
            g_cv.wait(lk, []() {
                if (g_quit) return true;
                if (g_playbackActive) return false;
                for (const auto& t : g_tasks)
                    if (t.status == Status::Queued) return true;
                return false;
            });
            if (g_quit) break;
            Task* picked = nullptr;
            for (auto& t : g_tasks)
            {
                if (t.status == Status::Queued) { picked = &t; break; }
            }
            if (!picked) continue;
            picked->status = Status::Downloading;
            picked->error.clear();
            g_activeId     = picked->id;
            g_cancelActive = false;
            job            = *picked;
            saveLocked();
            g_gen.fetch_add(1, std::memory_order_relaxed);
        }

        setAwake(true);
        ensureDir(APPDATA_DOWNLOADS);
        StorageInfo st = queryStorage(APPDATA_DOWNLOADS);

        std::string err;
        bool ok = false;
        if (job.kind == SourceKind::Torrent)
            ok = downloadTorrentTask(job, st, err);
        else if (job.kind == SourceKind::Hls)
            ok = downloadHlsTask(job, st, err);
        else
            ok = downloadHttpUrl(job.id, job.source, job.httpHeaders,
                                 job.partPath, job.destPath, job.totalBytes, st, err);

        std::string partToCleanup;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            g_activeId.clear();
            if (!g_deletePartAfterStop.empty())
            {
                partToCleanup = std::move(g_deletePartAfterStop);
                g_deletePartAfterStop.clear();
            }
            if (Task* cur = findLocked(job.id))
            {
                cur->speedBps = 0.0;
                if (ok)
                {
                    cur->status          = Status::Completed;
                    cur->downloadedBytes = fileSizeOf(cur->destPath);
                    if (cur->totalBytes <= 0) cur->totalBytes = cur->downloadedBytes;
                    cur->error.clear();
                    brls::Logger::info("[download] completed: {}", cur->destPath);
                }
                else if (g_quit)
                {
                    cur->status = Status::Paused;
                }
                else if (g_playbackActive)
                {
                    // Auto-paused by video playback: stays Queued so it resumes
                    // automatically once the player closes.
                    cur->status = Status::Queued;
                }
                else if (cur->status == Status::Paused)
                {
                    // Explicitly paused by user while running.
                }
                else
                {
                    cur->status = Status::Failed;
                    cur->error  = err.empty() ? tr("Download failed") : err;
                    brls::Logger::warning("[download] failed ({}): {}", cur->title, cur->error);
                }
            }
            saveLocked();
            g_gen.fetch_add(1, std::memory_order_relaxed);
        }
        if (!partToCleanup.empty())
            std::remove(partToCleanup.c_str());

        // Release awake hold if nothing else is queued right now.
        bool moreQueued = false;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            if (!g_playbackActive && !g_quit)
            {
                for (const auto& t : g_tasks)
                    if (t.status == Status::Queued) { moreQueued = true; break; }
            }
        }
        if (!moreQueued) setAwake(false);
    }
    setAwake(false);
}

} // namespace

void init()
{
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_inited) return;
    ensureDir(APPDATA_DOWNLOADS);

    std::string body;
    if (fsutil::readFirst(APPDATA_DOWNLOADS_DB, body,
                          [](const std::string& b) { return fsutil::looksComplete(b); }))
    {
        g_tasks = parseTasks(body);
        for (auto& t : g_tasks)
        {
            // Interrupted downloads stay paused on startup so the user decides
            // when to resume them instead of saturating Wi-Fi immediately.
            if (t.status == Status::Downloading || t.status == Status::Queued)
                t.status = Status::Paused;
            if (t.status != Status::Completed)
                t.downloadedBytes = fileSizeOf(t.partPath);
        }
    }
    g_quit   = false;
    g_inited = true;
    g_worker = std::thread(workerMain);
}

void shutdown()
{
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (!g_inited) return;
        g_quit         = true;
        g_cancelActive = true;
    }
    g_cv.notify_all();
    if (g_worker.joinable()) g_worker.join();
    std::lock_guard<std::mutex> lk(g_mtx);
    saveLocked();
    g_inited = false;
}

void setPlaybackActive(bool active)
{
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_playbackActive == active) return;
        g_playbackActive = active;
        if (active && !g_activeId.empty())
            g_cancelActive = true;
    }
    if (!active) g_cv.notify_all();
}

bool enqueue(const Request& req, std::string& errOut)
{
    ensureDir(APPDATA_DOWNLOADS);
    StorageInfo st = queryStorage(APPDATA_DOWNLOADS);
    if (!validateForDownload(req.expectedSize, st, errOut))
        return false;

    std::lock_guard<std::mutex> lk(g_mtx);
    for (auto& existing : g_tasks)
    {
        if (existing.source == req.source && existing.fileIndex == req.fileIndex &&
            existing.status != Status::Completed)
        {
            if (existing.status == Status::Paused || existing.status == Status::Failed)
            {
                existing.status = Status::Queued;
                existing.error.clear();
                saveLocked();
                g_gen.fetch_add(1, std::memory_order_relaxed);
                g_cv.notify_all();
            }
            return true;
        }
    }

    SourceKind kind = req.kind;
    if (kind == SourceKind::Http && looksLikeHlsUrl(req.source))
        kind = SourceKind::Hls;

    std::string fallbackExt = (kind == SourceKind::Hls) ? ".ts"
                            : (kind == SourceKind::Http ? ".mp4" : ".mkv");
    std::string rawName = !req.suggestedName.empty() ? req.suggestedName
                        : (!req.title.empty() ? req.title : "video");
    std::string fname   = sanitizeFilename(rawName, fallbackExt);
    if (kind == SourceKind::Hls)
    {
        // HLS VOD segments concatenate cleanly into MPEG-TS (.ts).
        size_t dot = fname.rfind('.');
        if (dot != std::string::npos) fname = fname.substr(0, dot) + ".ts";
        else fname += ".ts";
    }

    Task t;
    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::system_clock::now().time_since_epoch())
                     .count();
    t.id          = "dl_" + std::to_string(nowMs) + "_" + std::to_string(g_tasks.size());
    t.kind        = kind;
    t.status      = Status::Queued;
    t.title       = req.title.empty() ? fname : req.title;
    t.source      = req.source;
    t.fileIndex   = req.fileIndex;
    t.destPath    = uniqueDestPath(fname);
    t.partPath    = t.destPath + ".part";
    t.totalBytes  = req.expectedSize;
    t.httpHeaders = req.httpHeaders;
    t.createdAt   = (int64_t)std::time(nullptr);

    g_tasks.push_back(std::move(t));
    saveLocked();
    g_gen.fetch_add(1, std::memory_order_relaxed);
    g_cv.notify_all();
    return true;
}

void pause(const std::string& id)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    if (Task* t = findLocked(id))
    {
        if (t->status == Status::Downloading || t->status == Status::Queued)
        {
            t->status = Status::Paused;
            if (g_activeId == id) g_cancelActive = true;
            saveLocked();
            g_gen.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void resume(const std::string& id)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    if (Task* t = findLocked(id))
    {
        if (t->status == Status::Paused || t->status == Status::Failed)
        {
            t->status = Status::Queued;
            t->error.clear();
            saveLocked();
            g_gen.fetch_add(1, std::memory_order_relaxed);
            g_cv.notify_all();
        }
    }
}

void cancelAndRemove(const std::string& id)
{
    std::string partToRemove;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        for (auto it = g_tasks.begin(); it != g_tasks.end(); ++it)
        {
            if (it->id == id)
            {
                if (g_activeId == id)
                {
                    g_deletePartAfterStop = it->partPath;
                    g_cancelActive        = true;
                }
                else
                {
                    partToRemove = it->partPath;
                }
                g_tasks.erase(it);
                saveLocked();
                g_gen.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    }
    if (!partToRemove.empty())
        std::remove(partToRemove.c_str());
}

bool deleteLocalVideo(const std::string& path)
{
    bool ok = std::remove(path.c_str()) == 0;
    if (ok) g_gen.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

std::vector<Task> snapshot()
{
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_tasks;
}

uint32_t generation()
{
    return g_gen.load(std::memory_order_relaxed);
}

int activeCount()
{
    std::lock_guard<std::mutex> lk(g_mtx);
    int c = 0;
    for (const auto& t : g_tasks)
        if (t.status == Status::Downloading || t.status == Status::Queued) c++;
    return c;
}

#endif // !DOWNLOADS_TEST_ONLY

} // namespace downloads
