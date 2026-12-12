#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace downloads
{

constexpr int64_t kFat32MaxFileSize = 4294967295LL;           // 4 GiB - 1 byte
constexpr int64_t kMinFreeHeadroom  = 64LL * 1024 * 1024;     // 64 MiB safety margin

enum class SourceKind
{
    Torrent,
    Http,
    Hls,
};

enum class Status
{
    Queued,
    Downloading,
    Paused,
    Completed,
    Failed,
};

struct StorageInfo
{
    int64_t freeBytes          = -1;    // -1 = unknown
    int64_t totalBytes         = -1;    // -1 = unknown
    bool supportsLargeFiles    = true;  // false on FAT32
    int64_t maxSingleFileBytes = -1;    // kFat32MaxFileSize on FAT32, -1 = unlimited
    std::string fsLabel;                // "exFAT", "FAT32", "" if unknown
};

struct Request
{
    SourceKind kind = SourceKind::Torrent;
    std::string title;
    std::string source;             // .torrent path, magnet: URI, or http(s) URL
    int fileIndex = -1;             // multi-file torrent index (-1 = largest)
    std::string suggestedName;      // preferred output filename (with extension)
    int64_t expectedSize = 0;       // bytes, 0 when unknown (e.g. HLS VOD)
    std::vector<std::string> httpHeaders;
};

struct Task
{
    std::string id;
    SourceKind kind = SourceKind::Torrent;
    Status status   = Status::Queued;
    std::string title;
    std::string source;
    int fileIndex = -1;
    std::string destPath;
    std::string partPath;
    int64_t totalBytes      = 0;
    int64_t downloadedBytes = 0;
    double speedBps         = 0.0;
    std::string error;
    std::vector<std::string> httpHeaders;
    int64_t createdAt = 0;
};

struct LocalVideo
{
    std::string name;
    std::string path;
    int64_t size  = 0;
    int64_t mtime = 0;
};

// Pure helpers (unit-tested in pctest).
bool isVideoFileName(const std::string& name);
std::string sanitizeFilename(const std::string& raw, const std::string& fallbackExt = ".mkv");
bool validateForDownload(int64_t expectedSize, const StorageInfo& st, std::string& errOut);
std::string serializeTasks(const std::vector<Task>& tasks);
std::vector<Task> parseTasks(const std::string& json);
std::string formatBytes(int64_t bytes);

// Queries free/total space and FAT32 vs exFAT capability for `dir`.
StorageInfo queryStorage(const std::string& dir);

// Scans `dir` for completed local video files (ignoring .part / .tmp files).
std::vector<LocalVideo> listLocalVideos(const std::string& dir);

#ifndef DOWNLOADS_TEST_ONLY
// Lifecycle (called from main.cpp).
void init();
void shutdown();

// Called by MpvView ctor/dtor: pauses any active background download while a
// video is streaming so Wi-Fi, SD I/O, RAM and libnx BSD sockets stay clear.
void setPlaybackActive(bool active);

// Validates filesystem/free-space and queues a download. Returns false with a
// localized reason in `errOut` if rejected (e.g. >4 GiB on FAT32 or disk full).
bool enqueue(const Request& req, std::string& errOut);

// Task controls.
void pause(const std::string& id);
void resume(const std::string& id);
void cancelAndRemove(const std::string& id);
bool deleteLocalVideo(const std::string& path);

// Thread-safe snapshot & monotonic change counter for UI refreshes.
std::vector<Task> snapshot();
uint32_t generation();
int activeCount();
#endif

} // namespace downloads
