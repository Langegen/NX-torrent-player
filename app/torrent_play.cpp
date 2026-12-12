#include "torrent_play.hpp"

#include <borealis.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <strings.h>
#include <vector>

#include "browse.hpp"   // ListActivity, Row, naturalCompare, pickerNames
#include "downloads.hpp"
#include "i18n.hpp"
#include "release.hpp"  // matchEpisode
#include "sources.hpp"  // episodeHint
#include "torrserver.hpp"
#include "workers.hpp"

extern "C" {
#include "torrent.h"
}

namespace
{

using VideoFileInfo = VideoFile;

bool isVideoExtension(const std::string& path)
{
    static const char* kExt[] = { ".mkv", ".mp4", ".avi", ".m4v",  ".mov",
                                  ".webm", ".ts", ".m2ts", ".mpg", ".mpeg",
                                  ".wmv", ".flv", ".ogv" };
    for (const char* e : kExt)
    {
        size_t n = std::strlen(e);
        if (path.size() > n &&
            strcasecmp(path.c_str() + path.size() - n, e) == 0)
            return true;
    }
    return false;
}

// The video files of a loaded torrent, sorted naturally by their labels.
std::vector<VideoFileInfo> videosOf(const torrent_meta* m)
{
    std::vector<VideoFile> all;
    for (int i = 0; i < m->file_count; i++)
    {
        VideoFile f;
        f.index  = i;
        f.path   = m->files[i].path;
        f.length = m->files[i].length;
        all.push_back(f);
    }
    return videoFilesOf(all);
}

std::vector<VideoFileInfo> parseTorrentVideos(const std::string& path)
{
    std::vector<VideoFileInfo> out;
    torrent_meta* m = (torrent_meta*)std::calloc(1, sizeof(torrent_meta));
    if (!m) return out;
    char err[128] = { 0 };
    if (torrent_load(m, path.c_str(), err, sizeof(err)) == 0)
    {
        out = videosOf(m);
        torrent_unload(m);
    }
    std::free(m);
    return out;
}

// The loading dialog's body. Its destruction (the dialog closed by B or by
// Cancel) marks the job cancelled, so a late result is dropped.
class LoadingBox : public brls::Box
{
  public:
    std::shared_ptr<bool> cancelled;
    explicit LoadingBox(std::shared_ptr<bool> c) : cancelled(std::move(c)) {}
    ~LoadingBox() override
    {
        if (cancelled) *cancelled = true;
    }
};

struct Job
{
    PlayHint hint;
    brls::Dialog* loading  = nullptr;
    LoadingBox* box        = nullptr;
    brls::Label* statusLbl = nullptr;
    std::shared_ptr<bool> cancelled;
    std::shared_ptr<bool> done;
    bool usingTorrServer = false;
    bool downloadMode    = false;
};

void errorDialog(const std::string& msg)
{
    auto* d = new brls::Dialog(msg);
    d->addButton("OK", []() {});
    d->open();
}

void pumpJobStatus(const std::shared_ptr<Job>& job)
{
    brls::delay(250, [job]() {
        if (*job->cancelled || *job->done || !job->statusLbl) return;
        std::string txt;
        if (job->usingTorrServer)
        {
            txt = std::string(tr("Preparing torrent...")) + " (TorrServer)";
        }
        else
        {
            int st    = torrent_meta_state;
            int total = torrent_meta_peers_total;
            int tried = torrent_meta_peers_tried;
            int conn  = torrent_meta_connected;
            if (st == META_ANNOUNCE && total == 0)
            {
                txt = tr("Searching peers...");
            }
            else if (total > 0)
            {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "%s (%d/%d, %s: %d)",
                              tr("Fetching metadata..."), tried, total,
                              tr("connected"), conn);
                txt = buf;
            }
            else if (st == META_BUILD)
            {
                txt = tr("Loading file list...");
            }
            else
            {
                txt = tr("Preparing torrent...");
            }
        }
        job->statusLbl->setText(txt);
        pumpJobStatus(job);
    });
}

std::shared_ptr<Job> openJob(const PlayHint& hint)
{
    auto job       = std::make_shared<Job>();
    job->hint      = hint;
    job->cancelled = std::make_shared<bool>(false);
    job->done      = std::make_shared<bool>(false);

    job->box = new LoadingBox(job->cancelled);
    job->box->setAxis(brls::Axis::COLUMN);
    job->box->setAlignItems(brls::AlignItems::CENTER);
    job->box->setJustifyContent(brls::JustifyContent::CENTER);
    job->box->setPadding(24.0f);
    job->box->addView(new brls::ProgressSpinner());
    auto* lbl = new brls::Label();
    lbl->setText(tr("Preparing torrent..."));
    lbl->setFontSize(20.0f);
    lbl->setMarginTop(20.0f);
    job->statusLbl = lbl;
    job->box->addView(lbl);

    job->loading = new brls::Dialog(job->box);
    auto cancelled = job->cancelled;
    job->loading->addButton(tr("Cancel"), [cancelled]() { *cancelled = true; });
    job->loading->setCancelable(true);
    job->loading->open();
    return job;
}

// Closes the dialog, then runs `then` (dialogs animate out before the next
// screen can be pushed).
void finish(const std::shared_ptr<Job>& job, std::function<void()> then)
{
    *job->done          = true;
    job->statusLbl      = nullptr;
    job->box->cancelled = nullptr;  // closing is not cancelling
    job->loading->close(std::move(then));
}

void start(const PlayHint& h, const std::string& source, const VideoFileInfo& v)
{
    WatchInfo w = h.watch;
    if (w.displayTitle.empty()) w.displayTitle = h.title;
    startPlaybackPrompt(source, h.art, h.title.empty() ? v.name : h.title, v.index, w,
                        h.sourceType);
}

void enqueueVideoDownload(const PlayHint& h, const std::string& source, const VideoFileInfo& v)
{
    downloads::Request req;
    req.kind          = downloads::SourceKind::Torrent;
    req.title         = !v.name.empty() ? v.name : h.title;
    req.source        = source;
    req.fileIndex     = v.index;
    req.suggestedName = !v.path.empty() ? v.path : v.name;
    req.expectedSize  = v.length;
    std::string err;
    if (!downloads::enqueue(req, err))
    {
        errorDialog(err);
        return;
    }
    brls::Application::notify(tr("Added to downloads"));
}

void actWithVideos(const PlayHint& h, const std::string& source,
                   const std::vector<VideoFileInfo>& vids, bool downloadMode)
{
    if (vids.empty())
    {
        errorDialog(tr("This torrent has no video file to stream."));
        return;
    }
    if (vids.size() == 1)
    {
        if (downloadMode) enqueueVideoDownload(h, source, vids[0]);
        else start(h, source, vids[0]);
        return;
    }
    // A season pack opened for one episode: find its file.
    if (h.season > 0 && h.episode > 0)
    {
        std::vector<std::string> paths;
        for (const auto& v : vids) paths.push_back(v.path);
        int i = release::matchEpisode(paths, h.season, h.episode);
        if (i >= 0)
        {
            brls::Logger::info("[play] episode S{}E{} -> file {}", h.season, h.episode,
                               vids[i].index);
            if (downloadMode) enqueueVideoDownload(h, source, vids[i]);
            else start(h, source, vids[i]);
            return;
        }
    }

    std::vector<Row> rows;
    for (const auto& v : vids)
    {
        Row r;
        r.label  = v.name;
        r.detail = jackett::formatSize(v.length);
        rows.push_back(r);
    }
    PlayHint hint = h;
    brls::Application::pushActivity(new ListActivity(
        h.title, downloadMode ? tr("Pick a file to download") : tr("Pick a file"), rows,
        [hint, source, vids, downloadMode](int i) {
            if (downloadMode)
            {
                enqueueVideoDownload(hint, source, vids[i]);
                return;
            }
            // A file picked by hand: its own name is the better title.
            PlayHint picked = hint;
            if (hint.episode <= 0) picked.title = vids[i].name;
            // This list stays under the player: the next episode closes it too.
            picked.watch.nextPop = hint.watch.nextPop + 1;
            const content::Item& show = hint.watch.content;
            int s = 0, e = 0;
            if (show.tmdbId > 0 && show.isSeries() && hint.episode <= 0 &&
                release::episodeOfFile(vids[i].path, hint.season, s, e))
            {
                brls::Logger::info("[play] picked file {} is S{}E{}", vids[i].index, s, e);
                PlayHint ep   = episodeHint(show, s, e, picked.watch.nextPop);
                ep.sourceType = hint.sourceType;
                ep.art        = hint.art;
                picked        = ep;
            }
            start(picked, source, vids[i]);
        }));
}

void resolveMagnet(const std::shared_ptr<Job>& job, const std::string& magnet)
{
    std::string tsBase = torrserver::base();
    job->usingTorrServer = !tsBase.empty();
    pumpJobStatus(job);

    workers::run([job, magnet, tsBase]() {
        std::vector<VideoFileInfo> vids;
        int rc = -1;
        char err[128] = { 0 };

        // When TorrServer is configured, let it resolve the file list directly
        // so Switch NAT/peer limits never block opening a magnet.
        if (!tsBase.empty() && !*job->cancelled)
        {
            auto tsFiles = torrserver::listFiles(tsBase, magnet);
            if (!tsFiles.empty())
            {
                std::vector<VideoFile> all;
                all.reserve(tsFiles.size());
                for (const auto& f : tsFiles)
                {
                    VideoFile v;
                    v.index  = f.index;
                    v.path   = f.path;
                    v.length = f.length;
                    all.push_back(std::move(v));
                }
                vids = videoFilesOf(all);
                rc   = 0;
                brls::Logger::info("[startup] magnet file list resolved via TorrServer ({} video(s))",
                                   vids.size());
            }
            else if (!*job->cancelled)
            {
                brls::Logger::warning("[startup] TorrServer listFiles empty; falling back to local BEP 9");
                job->usingTorrServer = false;
            }
        }

        if (rc != 0 && !*job->cancelled)
        {
            torrent_meta* m = (torrent_meta*)std::calloc(1, sizeof(torrent_meta));
            if (m)
            {
                // The first half of a magnet's start: its file list. The metadata
                // and the peers found here are cached by info-hash, so the player
                // opening it next starts from them instead of the network.
                auto t0 = std::chrono::steady_clock::now();
                // Cancel (B on the loading box, or its destruction on exit)
                // stops the fetch instead of letting it run to its deadline.
                rc = torrent_load_magnet_cancel(
                    m, magnet.c_str(), (const volatile bool*)job->cancelled.get(), err,
                    sizeof(err));
                brls::Logger::info(
                    "[startup] magnet resolved in {} ms ({})",
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count(),
                    rc == 0 ? "ok" : err);
                if (rc == 0)
                {
                    vids = videosOf(m);
                    torrent_unload(m);
                }
                std::free(m);
            }
        }
        std::string e = err;
        brls::sync([job, magnet, vids, rc, e]() {
            if (*job->cancelled) return;
            finish(job, [job, magnet, vids, rc, e]() {
                if (rc != 0)
                {
                    // The engine's reasons are in the table too (i18n_ru.cpp).
                    errorDialog(tr("Could not resolve torrent metadata: ") +
                                std::string(tr(e.c_str())));
                    return;
                }
                actWithVideos(job->hint, magnet, vids, job->downloadMode);
            });
        });
    });
}

} // namespace

std::vector<VideoFile> videoFilesOf(const std::vector<VideoFile>& files)
{
    std::vector<const VideoFile*> vids;
    std::vector<std::string> paths;
    for (const auto& f : files)
    {
        if (!isVideoExtension(f.path)) continue;
        vids.push_back(&f);
        paths.push_back(f.path);
    }
    std::vector<std::string> names = pickerNames(paths);
    std::vector<VideoFile> out;
    for (size_t k = 0; k < vids.size(); k++)
    {
        VideoFile v = *vids[k];
        v.name      = names[k];
        out.push_back(v);
    }
    std::sort(out.begin(), out.end(), [](const VideoFile& a, const VideoFile& b) {
        return naturalCompare(a.name, b.name);
    });
    return out;
}

void runJackettItem(const jackett::Item& item, const PlayHint& hint, bool downloadMode)
{
    std::string link   = item.link;
    std::string magnet = (!link.empty() && link.rfind("magnet:", 0) == 0) ? link
                                                                          : item.magnetUri;
    bool isHttp = !link.empty() && link.rfind("magnet:", 0) != 0;

    if (!isHttp && magnet.empty())
    {
        errorDialog(tr("No playable link or magnet URI found for this torrent."));
        return;
    }

    PlayHint h = hint;
    if (h.title.empty()) h.title = item.title;
    auto job          = openJob(h);
    job->downloadMode = downloadMode;
    if (!isHttp)
    {
        resolveMagnet(job, magnet);
        return;
    }

    // One file per link: history entries resume from this path later, so it
    // must not be overwritten by the next result played.
    std::string tempPath = jackett::cachedTorrentPath(link);
    {
        auto vids = parseTorrentVideos(tempPath);
        if (!vids.empty())
        {
            brls::Logger::info("[play] using the cached {}", tempPath);
            brls::sync([job, tempPath, vids]() {
                if (*job->cancelled) return;
                finish(job, [job, tempPath, vids]() {
                    actWithVideos(job->hint, tempPath, vids, job->downloadMode);
                });
            });
            return;
        }
    }
    jackett::downloadTorrentAsync(link, tempPath, [job, tempPath, magnet](
                                                      bool ok, const std::string& err,
                                                      const std::string& redirected) {
        if (*job->cancelled) return;
        if (ok && !redirected.empty())
        {
            resolveMagnet(job, redirected);
            return;
        }
        if (ok)
        {
            auto vids = parseTorrentVideos(tempPath);
            if (!vids.empty())
            {
                finish(job, [job, tempPath, vids]() {
                    actWithVideos(job->hint, tempPath, vids, job->downloadMode);
                });
                return;
            }
        }
        if (!magnet.empty())
        {
            resolveMagnet(job, magnet);
            return;
        }
        finish(job, [err, ok]() {
            errorDialog(ok ? tr("This torrent has no video file to stream.")
                           : tr("Could not download torrent: ") + err);
        });
    });
}

void playMagnet(const std::string& magnet, const PlayHint& hint)
{
    resolveMagnet(openJob(hint), magnet);
}

void playJackettItem(const jackett::Item& item, const PlayHint& hint)
{
    runJackettItem(item, hint, false);
}

void downloadMagnet(const std::string& magnet, const PlayHint& hint)
{
    auto job          = openJob(hint);
    job->downloadMode = true;
    resolveMagnet(job, magnet);
}

void downloadJackettItem(const jackett::Item& item, const PlayHint& hint)
{
    runJackettItem(item, hint, true);
}

void downloadTorrentFile(const std::string& path, const PlayHint& hint)
{
    auto vids = parseTorrentVideos(path);
    actWithVideos(hint, path, vids, true);
}
