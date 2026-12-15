// Offline tests for app/downloads.cpp (compiled with DOWNLOADS_TEST_ONLY):
// FAT32 vs exFAT size validation, free space checks, UTF-8/FAT32 filename
// sanitization, local video detection, and task queue JSON round-trip.

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "downloads.hpp"

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "      FAILED %s:%d: %s\n", __FILE__,       \
                         __LINE__, #cond);                                   \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

static void test_storage_validation()
{
    std::printf("[1/4] FAT32 4 GB limit, exFAT large files, free-space checks...\n");
    downloads::StorageInfo fat32;
    fat32.freeBytes          = 32LL * 1024 * 1024 * 1024;
    fat32.totalBytes         = 64LL * 1024 * 1024 * 1024;
    fat32.supportsLargeFiles = false;
    fat32.maxSingleFileBytes = downloads::kFat32MaxFileSize;
    fat32.fsLabel            = "FAT32";

    std::string err;
    // 3.9 GiB fits on FAT32.
    CHECK(downloads::validateForDownload(3900LL * 1024 * 1024, fat32, err));
    CHECK(err.empty());
    // Exact 4 GiB - 1 fits on FAT32.
    CHECK(downloads::validateForDownload(downloads::kFat32MaxFileSize, fat32, err));
    // 4 GiB (0x100000000) exceeds FAT32 limit.
    CHECK(!downloads::validateForDownload(downloads::kFat32MaxFileSize + 1, fat32, err));
    CHECK(err.find("FAT32") != std::string::npos);

    // Same 12 GiB movie succeeds on exFAT with 32 GiB free.
    downloads::StorageInfo exfat = fat32;
    exfat.supportsLargeFiles     = true;
    exfat.maxSingleFileBytes     = -1;
    exfat.fsLabel                = "exFAT";
    CHECK(downloads::validateForDownload(12LL * 1024 * 1024 * 1024, exfat, err));

    // Free space headroom check (64 MiB reserve).
    downloads::StorageInfo low = exfat;
    low.freeBytes              = 500LL * 1024 * 1024;
    CHECK(!downloads::validateForDownload(480LL * 1024 * 1024, low, err));
    CHECK(err.find("free space") != std::string::npos);
    CHECK(downloads::validateForDownload(400LL * 1024 * 1024, low, err));

    // Unknown size (HLS) requires at least 256 MiB free.
    low.freeBytes = 100LL * 1024 * 1024;
    CHECK(!downloads::validateForDownload(0, low, err));
    low.freeBytes = 512LL * 1024 * 1024;
    CHECK(downloads::validateForDownload(0, low, err));
    std::printf("      PASSED\n");
}

static void test_filename_sanitization()
{
    std::printf("[2/4] Filename sanitization (FAT32 chars, long Cyrillic UTF-8, ext)...\n");
    CHECK(downloads::sanitizeFilename("Folder/Dune: Part Two?.mkv") == "Dune_ Part Two_.mkv");
    CHECK(downloads::sanitizeFilename("https://cdn.example/video/movie.mp4?token=123", ".mkv") == "movie.mp4");
    CHECK(downloads::sanitizeFilename("...   ...", ".mkv") == "video.mkv");

    // Long Cyrillic name is clamped without splitting multi-byte UTF-8 and keeps .mkv.
    std::string longRu =
        "Очень Длинное Название Фильма С Множеством Русских Слов Которое Точно "
        "Превышает Сто Двадцать Байт В Кодировке Юникод.mkv";
    std::string out = downloads::sanitizeFilename(longRu);
    CHECK(out.size() <= 126);
    CHECK(out.compare(out.size() - 4, 4, ".mkv") == 0);
    // Verify no truncated UTF-8 lead byte at the stem boundary.
    std::string stem = out.substr(0, out.size() - 4);
    for (size_t i = 0; i < stem.size();)
    {
        unsigned char c = (unsigned char)stem[i];
        size_t len = (c < 0x80) ? 1 : (c >= 0xC0 && c < 0xE0) ? 2
                   : (c >= 0xE0 && c < 0xF0) ? 3 : 4;
        CHECK(i + len <= stem.size());
        i += len;
    }

    CHECK(downloads::isVideoFileName("film.MKV"));
    CHECK(downloads::isVideoFileName("ep01.ts"));
    CHECK(!downloads::isVideoFileName("film.mkv.part"));
    CHECK(!downloads::isVideoFileName("movie.torrent"));
    std::printf("      PASSED\n");
}

static void test_task_serialization()
{
    std::printf("[3/4] Task queue JSON serialize / parse round-trip...\n");
    std::vector<downloads::Task> orig;
    downloads::Task t1;
    t1.id              = "dl_1";
    t1.kind            = downloads::SourceKind::Torrent;
    t1.status          = downloads::Status::Paused;
    t1.title           = "Дюна: Часть вторая";
    t1.source          = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567";
    t1.fileIndex       = 2;
    t1.destPath        = "sdmc:/switch/NX-torrent-player/downloads/Dune.mkv";
    t1.partPath        = t1.destPath + ".part";
    t1.totalBytes      = 6442450944LL;
    t1.downloadedBytes = 1073741824LL;
    t1.createdAt       = 1700000000LL;
    orig.push_back(t1);

    downloads::Task t2;
    t2.id          = "dl_2";
    t2.kind        = downloads::SourceKind::Hls;
    t2.status      = downloads::Status::Queued;
    t2.title       = "Сериал S1E1";
    t2.source      = "https://cdn.example/master.m3u8";
    t2.destPath    = "sdmc:/switch/NX-torrent-player/downloads/ep1.ts";
    t2.partPath    = t2.destPath + ".part";
    t2.httpHeaders = { "Referer: https://site.example/", "User-Agent: TestUA" };
    orig.push_back(t2);

    std::string json = downloads::serializeTasks(orig);
    auto parsed      = downloads::parseTasks(json);
    CHECK(parsed.size() == 2);
    CHECK(parsed[0].id == t1.id && parsed[0].kind == downloads::SourceKind::Torrent);
    CHECK(parsed[0].status == downloads::Status::Paused);
    CHECK(parsed[0].title == t1.title && parsed[0].fileIndex == 2);
    CHECK(parsed[0].totalBytes == t1.totalBytes && parsed[0].downloadedBytes == t1.downloadedBytes);
    CHECK(parsed[1].id == t2.id && parsed[1].kind == downloads::SourceKind::Hls);
    CHECK(parsed[1].httpHeaders.size() == 2 && parsed[1].httpHeaders[0] == t2.httpHeaders[0]);
    std::printf("      PASSED\n");
}

static void test_query_storage()
{
    std::printf("[4/4] Live queryStorage on current workspace...\n");
    downloads::StorageInfo st = downloads::queryStorage(".");
    CHECK(st.freeBytes > 0);
    CHECK(st.totalBytes >= st.freeBytes);
    std::printf("      free=%s total=%s fs=%s\n",
                downloads::formatBytes(st.freeBytes).c_str(),
                downloads::formatBytes(st.totalBytes).c_str(),
                st.fsLabel.empty() ? "(unknown)" : st.fsLabel.c_str());
    std::printf("      PASSED\n");
}

int main()
{
    std::printf("=========================================\n");
    std::printf(" NX TORRENT PLAYER: DOWNLOADS TESTS      \n");
    std::printf("=========================================\n\n");
    test_storage_validation();
    test_filename_sanitization();
    test_task_serialization();
    test_query_storage();
    std::printf("\nALL TESTS PASSED\n");
    return 0;
}
