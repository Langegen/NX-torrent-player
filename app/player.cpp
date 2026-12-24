#include "player.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>


#ifdef __SWITCH__
#include <switch.h>  // appletSetMediaPlaybackState (keep the screen awake)
#endif

#ifdef __SDL2__
#include <SDL.h>
#ifdef USE_GLES2
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#elif defined(USE_GLES3)
#include <GLES3/gl3.h>
#endif
#else
#include <glad/glad.h>
#include <GLFW/glfw3.h>
#endif

#ifdef ABSOLUTE
#undef ABSOLUTE
#endif
#ifdef RELATIVE
#undef RELATIVE
#endif

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <borealis/views/dialog.hpp>
#include <borealis/views/header.hpp>
#include <borealis/views/cells/cell_selector.hpp>

#include <algorithm>
#include <cctype>
#include <ctime>

#include "appdata.hpp"
#if defined(__ANDROID__) || defined(ANDROID)
#include "android_bridge.hpp"
#endif
#include "browse.hpp"  // openEpisodeById, for the next-episode card
#include "config.hpp"
#include "downloads.hpp"
#include "history.hpp"
#include "library.hpp"
#include "platform_ui.hpp"
#include "sources.hpp"  // openNextEpisode
#include "http.hpp"
#include "torrserver.hpp"
#include "stremio.hpp"  // cached artwork -> blurred background
#include "theme.hpp"    // muted text for the in-menu hints
#include "player_widgets.hpp"
#include "widgets.hpp"
#include "release.hpp"  // episodeOfFile: which episode a file of a pack is
#include "torrent_play.hpp"  // videoFilesOf, for the episode list
#include "online/online_manager.hpp"
#include "sync/sync_manager.hpp"

extern "C" {
#include "torrentfs.h"
#include "httpsrc.h"
#include "hlssrc.h"
#include "hls_proxy.h"
#include "stream.h"
#include "torrent.h"  // magnet metadata-fetch progress counters
#include "engine_services.h"
}

#include "i18n.hpp"
#include "workers.hpp"

#include <mutex>

// An engine open in flight. `t` is set by the open task when it finishes and
// taken by whoever gets there first: the UI callback (normal case) or the
// destructor (Back pressed meanwhile). With `gone` set, the task closes what
// it opened itself -- also on app exit, where no brls::sync runs any more.
struct MpvView::EngineOpen
{
    std::mutex m;
    bool gone          = false;
    torrentfs* t       = nullptr;
    volatile bool cancel = false;  // torrentfs_open_file_cancel polls it
};

// See setMagnetResolvedHook (player.hpp): fired with the played magnet and its
// resolved name so the Local tab can save a name it did not have yet.
static std::function<void(const std::string&, const std::string&)>
    g_magnetResolvedHook;
void setMagnetResolvedHook(
    std::function<void(const std::string&, const std::string&)> hook)
{
    g_magnetResolvedHook = std::move(hook);
}

namespace
{
void* getProcAddress(void*, const char* name)
{
#ifdef __SDL2__
    return SDL_GL_GetProcAddress(name);
#else
    glfwGetCurrentContext();
    return (void*)glfwGetProcAddress(name);
#endif
}

// Seconds of video mpv must buffer before playback starts (and the loading
// screen reaches 100% / hands over to the video). From Options -> Buffer
// size: more for smoother playback on scarce swarms, at the cost of a longer
// wait.
double bufferSecs() { return config::bufferPreset().startSecs; }

// The shortest buffer playback may start on: a fast swarm still gets a few
// seconds of slack for the first stalls of a fresh connection.
constexpr double kMinStartSecs = 3.0;
// The download must beat the bitrate by this much to start on kMinStartSecs.
constexpr double kStartRateMargin = 1.3;
// Seconds of shortfall the start buffer covers when the download is slower
// than that: (bitrate * margin / rate - 1) of a second is lost per second.
constexpr double kStartDeficitSecs = 60.0;

// Constant volume / volume leveling (Options & Player -> Audio). Smooths
// sudden volume swings between quiet dialogue and loud action scenes.
//   0 = Off
//   1 = Standard (YouTube Stable Volume style: gentle gain, smooth window)
//   2 = Strong (Night / tight dynamic range for noisy environments)
const char* audioLevelingFilter(int mode)
{
    switch (mode)
    {
        case 1: return "dynaudnorm=f=150:g=15:p=0.9:m=8:s=12:r=0.8";
        case 2: return "dynaudnorm=f=100:g=7:p=0.92:m=15:s=6:r=0.9";
        default: return "";
    }
}

std::string audioLevelingLabel(int mode)
{
    switch (mode)
    {
        case 1: return tr("Standard");
        case 2: return tr("Strong");
        default: return tr("Off");
    }
}

// How long before the end the "next episode" card comes up.
constexpr double kNextCardSecs = 30.0;

// "tt1234567:1:4" -> "Season 1 \xC2\xB7 Episode 4", or "" when the id does not
// carry the pair (a film, or a catalog whose ids are shaped differently).
std::string episodeLabelOf(const std::string& videoId)
{
    size_t c1 = videoId.find(':');
    if (c1 == std::string::npos) return "";
    size_t c2 = videoId.find(':', c1 + 1);
    if (c2 == std::string::npos) return "";
    std::string s = videoId.substr(c1 + 1, c2 - c1 - 1);
    std::string e = videoId.substr(c2 + 1);
    if (s.empty() || e.empty()) return "";
    if (s.find_first_not_of("0123456789") != std::string::npos) return "";
    if (e.find_first_not_of("0123456789") != std::string::npos) return "";
    return tr("Season ") + s + " \xC2\xB7 " + tr("Episode ") + e;
}

// The playback speeds offered, in order. L/R in the player step through this
// list and the panel's Speed row lists it -- one definition so the two cannot
// disagree. mpv resamples the audio to keep the pitch at any of them.
const std::vector<double> kSpeeds = { 0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0 };
// A function, not a table: a static table was filled before the UI language
// was chosen, and "Normal" stayed in English.
std::string speedLabel(size_t i)
{
    static const char* const l[] = { "0.5x", "0.75x", nullptr, "1.25x", "1.5x", "1.75x", "2x" };
    if (i >= sizeof(l) / sizeof(l[0])) return "";
    return l[i] ? l[i] : tr("Normal");
}

// Volume leveling mode active right now (works in both handheld and docked).
int audioLevelingWanted()
{
    int m = config::get().audioLeveling;
    return (m < 0 || m > 2) ? 0 : m;
}

// Analog scrubbing. Rate is (tilt^2) * base, so a light push creeps and a full
// push flies, then ramps by up to kSeekAccelMax the longer it's held -- an hour
// of video is unreachable at a fixed rate, but a fixed *fast* rate makes it
// impossible to land on a scene.
constexpr float kStickDeadzone   = 0.15f;
constexpr double kSeekBaseRate   = 30.0;  // seconds of video per second, full tilt
constexpr double kSeekAccelMax   = 12.0;  // held-down multiplier ceiling
constexpr double kSeekAccelSecs  = 4.0;   // seconds of holding to reach it
// The stick as a D-pad: how far it has to go before it counts as a press, and
// how a held one repeats along the buttons.
constexpr float kStickStep     = 0.5f;
constexpr int kStickRepeatMs   = 420;  // first repeat
constexpr int kStickRepeatNext = 160;  // then every

// Double-tap-to-seek (Android player style): left/right 35% zones jump -/+10s,
// rapid taps chain and commit in one seek after input settles.
constexpr double kDoubleTapStepSecs = 10.0;
constexpr int kDoubleTapWindowMs    = 280;
constexpr int kDoubleTapCommitMs    = 650;
constexpr int kDoubleTapFadeMs      = 250;
constexpr float kDoubleTapZoneFrac  = 0.35f;

// Material Icons padlock glyphs (present in the bundled MaterialIcons-Regular.ttf,
// same font as the Options gear): the control-lock pill shows the open one as a
// hint / while unlocked, the closed one while locked.
constexpr const char* kGlyphLockOpen   = "\xEE\xA2\x98";  // U+E898 lock_open
constexpr const char* kGlyphLockClosed = "\xEE\xA2\x97";  // U+E897 lock

namespace
{
// The centre play/pause button, drawn directly with nanovg (two bars while
// playing, a triangle while paused) rather than a font glyph -- the Material
// play/pause codepoints rendered as the wrong/garbled glyph in a Label here.
// Reads the live pause flag through a pointer, so it always shows the right icon.
class PlayPauseButton : public brls::Box
{
  public:
    const bool* paused = nullptr;
    void draw(NVGcontext* vg, float x, float y, float w, float h,
              brls::Style style, brls::FrameContext* ctx) override
    {
        brls::Box::draw(vg, x, y, w, h, style, ctx);  // the circular background
        float cx = x + w / 2.0f, cy = y + h / 2.0f;
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 240));
        if (paused && *paused)
        {
            // Play: a right-pointing triangle.
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - 15.0f, cy - 27.0f);
            nvgLineTo(vg, cx + 28.0f, cy);
            nvgLineTo(vg, cx - 15.0f, cy + 27.0f);
            nvgClosePath(vg);
            nvgFill(vg);
        }
        else
        {
            // Pause: two rounded bars.
            const float bw = 13.0f, bh = 52.0f, gap = 16.0f;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, cx - gap / 2 - bw, cy - bh / 2, bw, bh, 3.0f);
            nvgRoundedRect(vg, cx + gap / 2, cy - bh / 2, bw, bh, 3.0f);
            nvgFill(vg);
        }
    }
};
} // namespace

inline void setMpvPropAsync(mpv_handle* m, const char* name, const char* val)
{
    if (!m || !name) return;
    const char* v = val ? val : "";
    mpv_set_property_async(m, 0, name, MPV_FORMAT_STRING, (void*)&v);
}

// The OS's "a video is playing" flag, counted per live player: switching
// episodes builds the next player before the previous one's destructor runs,
// and a plain true/false pair turned the flag off under the new episode.
void keepAwake(int delta)
{
    static int players = 0;  // UI thread only
    int before = players;
    players += delta;
    if (players < 0) players = 0;
    if ((before > 0) != (players > 0))
    {
        const bool active = players > 0;
#ifdef __SWITCH__
        appletSetMediaPlaybackState(active);
#else
        if (auto* p = brls::Application::getPlatform())
            p->disableScreenDimming(active, "video playback", "NX-torrent-player");
#endif
        // Keep video playback locked at full refresh; re-enable idle throttling in menus.
        brls::Application::setAutomaticDeactivation(!active);
    }
}

// Pops `n` activities back-to-back, then runs `then`. A free function, not a
// member: the first pop destroys the player view, so `this` cannot drive the
// rest. Each pop completes asynchronously, so the next one (and `then`) hangs
// off the last one's callback rather than running straight after the call.
void popActivitiesThen(int n, std::function<void()> then)
{
    if (n <= 0)
    {
        if (then) then();
        return;
    }
    brls::Application::popActivity(brls::TransitionAnimation::NONE, [n, then]() {
        popActivitiesThen(n - 1, then);
    });
}

// Leaves the player whose activity is `player`, then pops `n - 1` more and
// runs `then`. Whatever sits above the player goes first: the settings panel
// is translucent, so the player keeps drawing (and reaching the end of the
// file) under it, and a count that assumed the player on top closed only the
// panel -- or pushed the next episode over a still-running player.
void popPlayerThen(brls::Activity* player, int n, std::function<void()> then)
{
    auto stack = brls::Application::getActivitiesStack();
    int above  = -1;
    for (int i = (int)stack.size() - 1; i >= 0; i--)
        if (stack[i] == player)
        {
            above = (int)stack.size() - 1 - i;
            break;
        }
    if (above < 0)
    {
        brls::Logger::warning("[player] already closed, nothing to pop");
        return;
    }
    popActivitiesThen(above + n, then);
}

// The sleep timer, in minutes; 0 off, -1 "at the end of the video". The
// session's, not one player's: the next episode is a new MpvView, and the
// timer runs on through it. UI thread only.
const int kSleepMinutes[] = { 0, 15, 30, 45, 60, 90, 120, -1 };
constexpr int kSleepChoices = (int)(sizeof(kSleepMinutes) / sizeof(kSleepMinutes[0]));
int g_sleepChoice = 0;
std::chrono::steady_clock::time_point g_sleepAt;
bool g_sleepWarned = false;

void setSleepChoice(int i)
{
    g_sleepChoice = i;
    g_sleepWarned = false;
    if (kSleepMinutes[i] > 0)
        g_sleepAt = std::chrono::steady_clock::now() + std::chrono::minutes(kSleepMinutes[i]);
    brls::Logger::info("[player] sleep timer: {}", kSleepMinutes[i]);
}

std::string sleepLabel()
{
    int m = kSleepMinutes[g_sleepChoice];
    if (m == 0) return tr("Off");
    if (m < 0) return tr("End of the video");
    // What is left of it, once it runs: the row says when, not what was set.
    auto left = std::chrono::duration_cast<std::chrono::seconds>(
                    g_sleepAt - std::chrono::steady_clock::now())
                    .count();
    long mins = left > 0 ? (long)((left + 59) / 60) : 0;
    return std::to_string(mins) + tr(" min");
}

// Puts the console to sleep, as its power button would. The app is suspended
// where it is and picks up from there on waking.
void sleepConsole()
{
#ifdef __SWITCH__
    Result rc = appletRequestToSleep();
    if (R_FAILED(rc)) brls::Logger::error("[player] sleep request failed: 0x{:x}", rc);
#else
    brls::Logger::info("[player] sleep requested (the console only)");
#endif
}

} // namespace

// Seconds -> "M:SS" (or "H:MM:SS" past an hour).
std::string fmtTime(double s)
{
    if (s < 0 || s != s)  // clamp negatives / NaN
        s = 0;
    int t = (int)s, h = t / 3600, m = (t % 3600) / 60, sec = t % 60;
    char buf[16];
    if (h > 0)
        std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, sec);
    else
        std::snprintf(buf, sizeof(buf), "%d:%02d", m, sec);
    return buf;
}

bool isDirectUrl(const std::string& source)
{
    if (source.rfind("http://", 0) != 0 && source.rfind("https://", 0) != 0)
        return false;
    std::string path = source.substr(0, source.find_first_of("?#"));
    return !(path.size() >= 8 &&
             path.compare(path.size() - 8, 8, ".torrent") == 0);
}

bool isLocalMediaPath(const std::string& source)
{
    if (source.empty()) return false;
    if (source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0 ||
        source.rfind("magnet:", 0) == 0)
        return false;
    if (source.size() >= 8 &&
        source.compare(source.size() - 8, 8, ".torrent") == 0)
        return false;
    return downloads::isVideoFileName(source);
}

void playerKeepAwake(int delta)
{
    keepAwake(delta);
}

namespace
{
// "https://host:8090/a/b/Film.2024.mkv?x=1" -> "host:8090". For the loading
// screen and the ZR panel: where the bytes come from, without the token-laden
// query a debrid link carries.
std::string urlHost(const std::string& url)
{
    size_t b = url.find("://");
    b = (b == std::string::npos) ? 0 : b + 3;
    size_t e = url.find_first_of("/?#", b);
    return url.substr(b, e == std::string::npos ? std::string::npos : e - b);
}

// What TorrServer is given for a source: a magnet or an http link to a
// .torrent as is; a .torrent on the SD card -- which the server cannot reach --
// as a magnet built from its info hash and trackers. "" on failure (err set).
std::string torrServerLink(const std::string& source, std::string& err)
{
    if (source.rfind("magnet:", 0) == 0 || source.rfind("http://", 0) == 0 ||
        source.rfind("https://", 0) == 0)
        return source;

    torrent_meta t;
    char e[256] = { 0 };
    if (torrent_load(&t, source.c_str(), e, sizeof(e)) != 0)
    {
        err = e;
        return "";
    }
    static const char* hex = "0123456789abcdef";
    std::string m = "magnet:?xt=urn:btih:";
    for (int i = 0; i < 20; i++)
    {
        m += hex[t.info_hash[i] >> 4];
        m += hex[t.info_hash[i] & 0xF];
    }
    if (t.name[0]) m += "&dn=" + http::urlEncode(t.name);
    for (int i = 0; i < t.tracker_count && i < 12; i++)
        m += "&tr=" + http::urlEncode(t.trackers[i]);
    torrent_unload(&t);
    return m;
}
} // namespace

MpvView::MpvView(const std::string& source, const PlayerArt& art,
                 const std::string& titleOverride, int fileIndex,
                 WatchInfo watchInfo, const std::string& sourceType)
    : art(art)
    , watch(std::move(watchInfo))
    , currentSource(source)
    , currentFileIndex(fileIndex)
    , currentTitle(titleOverride)
    , currentSourceType(sourceType)
{
    localFile = isLocalMediaPath(source);
    direct    = localFile || isDirectUrl(source);
    if (direct)
        playUrl = source;
    else
        viaTorrServer = !torrserver::base().empty();
    if (currentSourceType.empty())
    {
        if (localFile)
            currentSourceType = "Local";
        else if (this->watch.online.active)
            currentSourceType = "Online";
        else if (!this->watch.itemId.empty())
            currentSourceType = "Stremio";
        else if (direct)
            currentSourceType = "Link";
        else if (source.find(".torrent") != std::string::npos)
            currentSourceType = "Torrent";
        else if (source.rfind("magnet:", 0) == 0)
            currentSourceType = "Torrent";
        else if (source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0)
            currentSourceType = "Jackett";
        else
            currentSourceType = "Local";
    }

    // Tell the OS a video is playing, so it does not dim the screen or sleep
    // during a long film -- there is no controller input while watching, which
    // is exactly what the idle timer counts. Cleared in the destructor.
    keepAwake(+1);
    // Pause any active background download while streaming/playing so Switch
    // keeps full Wi-Fi/SD/RAM/BSD-socket headroom for smooth playback.
    downloads::setPlaybackActive(true);

    this->setGrow(1.0f);
    this->setBackgroundColor(nvgRGB(0, 0, 0));
    // Take focus off the browser (so its selection highlight stops drawing over
    // the video) but show no highlight box on the video itself.
    this->setFocusable(true);
    this->setHideHighlight(true);

    // Build the UI BEFORE touching the engine. torrentfs_open used to run right
    // here and return early on failure, leaving a view with no children at all
    // -- a plain black screen with nothing to say what went wrong.
    {
        // A caller that knows the real name (Stremio) passes it in: a magnet
        // carries none until its metadata lands, so this is the only way to show
        // it during the wait.
        std::string title = titleOverride;
        if (title.empty()) title = source;
        if (!titleOverride.empty())
        {
            // already the display name
        }
        else if (title.rfind("magnet:", 0) == 0)
        {
            title = tr("Torrent");
        }
        else
        {
            // A URL's query is a token, not a name.
            if (direct) title = title.substr(0, title.find_first_of("?#"));
            size_t slash = title.find_last_of("/\\");
            if (slash != std::string::npos) title = title.substr(slash + 1);
            if (title.size() > 8 &&
                title.compare(title.size() - 8, 8, ".torrent") == 0)
                title = title.substr(0, title.size() - 8);
        }
        lastSample = std::chrono::steady_clock::now();
        // What the pause overlay shows: the caller's episode/film title when it
        // gave one, otherwise the name derived above.
        pauseTitle = watch.displayTitle.empty() ? title : watch.displayTitle;
        buildLoadingOverlay(title);
    }
    registerPlayerActions();

#if defined(__ANDROID__) || defined(ANDROID) || defined(__SWITCH__)
    focusSub = brls::Application::getWindowFocusChangedEvent()->subscribe(
        [this, live = alive](bool focused) {
            if (!*live || focused || !mpv) return;
            if (!userPaused)
            {
                userPaused = true;
                setMpvPropAsync(mpv, "pause", "yes");
                setControlsVisible(true);
            }
            if (ready)
            {
                maybePushWatchState(true);
                maybeUpdateHistory(true);
            }
        });
    focusSubscribed = true;
#endif

    startEngine(source, fileIndex);
}

// Opens the torrent off the UI thread. For a magnet this announces to trackers
// and pulls the metadata from peers (BEP 9) -- seconds of blocking work. Doing
// it inline froze the whole app on a black screen until it finished or failed.
void MpvView::startEngine(const std::string& source, int fileIndex)
{
    if (watch.online.active)
    {
        if (!watch.online.subtitles.empty())
        {
            for (size_t i = 0; i < watch.online.subtitles.size(); i++)
            {
                const auto& s = watch.online.subtitles[i];
                stremio::Subtitle sub;
                sub.id    = "online_" + std::to_string(i);
                sub.lang  = s.lang.empty() ? s.label : s.lang;
                sub.addon = watch.online.balancerId.empty() ? "Online" : watch.online.balancerId;
                sub.url   = s.url;
                onlineSubs.push_back(std::move(sub));
            }
            if (watch.authKey.empty() || watch.videoId.empty())
                onlineSubState = SubFetch::Done;
        }
        if (watch.online.episodes.size() >= 2)
        {
            playlist.clear();
            for (size_t i = 0; i < watch.online.episodes.size(); i++)
            {
                const auto& ep = watch.online.episodes[i];
                PlaylistItem p;
                p.fileIndex = (int)i;
                if (ep.episode > 0)
                    p.label = tr("Episode ") + std::to_string(ep.episode) +
                              (ep.title.empty() ? "" : (" \xC2\xB7 " + ep.title));
                else
                    p.label = ep.title;
                p.path = ep.url;
                playlist.push_back(std::move(p));
            }
            playlistCur      = watch.online.currentEpisodeIdx;
            playlistEpisodic = true;
            if (barSubtitle && playlistCur >= 0 && playlistCur < (int)playlist.size())
            {
                barSubtitle->setText(playlist[(size_t)playlistCur].label);
                barSubtitle->setVisibility(brls::Visibility::VISIBLE);
            }
            refreshButtons();
        }
    }

    // A URL or local video needs no engine: mpv opens it itself.
    if (direct)
    {
        if (statusLabel) statusLabel->setText(localFile ? tr("Opening file...") : tr("Connecting..."));
        if (!startMpv())
        {
            openFailed = true;   // keep the reason on screen
            if (statusLabel) statusLabel->setText(tr("Player initialisation failed"));
        }
        return;
    }

    // TorrServer streams it: ask the server for the file's URL (for a
    // magnet without a file index it first waits for the metadata), then
    // play that like any other link.
    if (viaTorrServer)
    {
        if (statusLabel) statusLabel->setText(tr("Waiting for TorrServer..."));
        auto liveFlag = this->alive;
        std::string base = torrserver::base();
        // On the worker pool, not brls::async's single thread: the resolve
        // can wait up to two minutes, and library/history saves queue there.
        // http::abortAll (app exit) ends it.
        workers::run([this, liveFlag, source, fileIndex, base]() {
            std::string url, err;
            std::string link = torrServerLink(source, err);
            bool ok = !link.empty() &&
                      torrserver::resolve(base, link, fileIndex, url, err);
            brls::sync([this, liveFlag, ok, url, err, link]() {
                if (!*liveFlag) return;
                if (!ok)
                {
                    brls::Logger::error("[torrserver] {}", err);
                    if (statusLabel)
                        statusLabel->setText(std::string(tr("Failed: ")) + err);
                    openFailed = true;
                    return;
                }
                brls::Logger::info("[torrserver] playing through {}", urlHost(url));
                playUrl = url;
                direct  = true;
                if (statusLabel) statusLabel->setText(tr("Connecting..."));
                if (!startMpv())
                {
                    openFailed = true;   // keep the reason on screen
                    if (statusLabel) statusLabel->setText(tr("Player initialisation failed"));
                }
                // The torrent's other files, for the episode list.
                fetchTorrServerPlaylist(link);
            });
        });
        return;
    }

    if (statusLabel)
        statusLabel->setText(source.rfind("magnet:", 0) == 0
                                 ? tr("Fetching metadata...")
                                 : tr("Opening torrent..."));
    startupMark(source.rfind("magnet:", 0) == 0 ? "engine open (magnet)"
                                                 : "engine open (.torrent)");

    auto liveFlag = this->alive;
    auto job      = std::make_shared<EngineOpen>();
    engineOpen    = job;
    // Latched into the engine at open; read from config here, on the UI thread.
    // Applet mode only has ~440 MB total RAM, so RAM streaming would starve
    // nvtegra NVDEC surface pools or OOM during playback.
    bool applet       = config::isAppletMode();
    int ramStream     = (config::get().ramStream && !applet) ? 1 : 0;
    if (config::get().ramStream && applet)
        brls::Logger::warning("[player] applet mode: disabling RAM streaming to avoid OOM");
    int64_t streamWin = (int64_t)config::bufferPreset().streamWindowMiB * 1024 * 1024;
    // On the worker pool: a magnet open is tens of seconds, and on
    // brls::async it held up every save and the next player's open behind it.
    workers::run([this, liveFlag, job, source, fileIndex, ramStream, streamWin]() {
        char err[256] = { 0 };
        torrentfs_set_ram_stream(ramStream);
        torrentfs_set_stream_window(streamWin);
        // Cancellable: Back (the destructor) stops a magnet's metadata fetch
        // instead of letting it run to its deadline.
        torrentfs* t = torrentfs_open_file_cancel(source.c_str(), APPDATA_CACHE,
                                                  fileIndex, &job->cancel, err,
                                                  sizeof(err));
        std::string e = err;
        bool orphan;
        {
            std::lock_guard<std::mutex> g(job->m);
            orphan = job->gone;
            if (!orphan) job->t = t;
        }
        if (orphan)
        {
            // The view is gone (or going): nobody else will close it.
            if (t) torrentfs_close(t);
            return;
        }

        brls::sync([this, liveFlag, job, e, source]() {
            torrentfs* t;
            {
                std::lock_guard<std::mutex> g(job->m);
                t      = job->t;   // null if the destructor took it
                job->t = nullptr;
            }
            if (!*liveFlag)
            {
                if (t) torrentfs_close(t);
                return;
            }
            if (!t)
            {
                brls::Logger::error("torrentfs_open failed: {}", e);
                if (statusLabel) statusLabel->setText(std::string(tr("Failed: ")) + tr(e.c_str()));
                openFailed = true;   // keep the reason on screen
                return;
            }
            tfs = t;
            // Strict SHA-1 verification: never feed unverified peer blocks or
            // assembling piece buffers to mpv in RAM mode. Corrupt reference
            // frames in HEVC cause grey macroblocks/chroma smears and nvtegra hangs.
            torrentfs_set_strict_verify(t, 1);
            // Incoming peers (the listen port) are routed to it from now on.
            engine_register_torrent(t);
            startupMark("torrent open: metadata ready, dialing peers");
            // A magnet from the Local list may have had no name -- now that its
            // metadata resolved, hand the real name back so it can be saved.
            if (g_magnetResolvedHook && source.compare(0, 7, "magnet:") == 0)
                g_magnetResolvedHook(source, torrentfs_name(t));
            // The torrent's files: a season pack is its own episode list.
            {
                const auto* m = (const torrent_meta*)torrentfs_meta(t);
                std::vector<PlaylistItem> files;
                for (int i = 0; i < m->file_count; i++)
                {
                    PlaylistItem p;
                    p.fileIndex = i;
                    p.path      = m->files[i].path;
                    p.length    = m->files[i].length;
                    files.push_back(p);
                }
                setPlaylistFiles(files);
            }
            if (!startMpv())
            {
                openFailed = true;   // keep the reason on screen
                if (statusLabel) statusLabel->setText(tr("Player initialisation failed"));
            }
        });
    });
}

// Brings mpv up against the now-open engine. False if anything failed.
bool MpvView::startMpv()
{
    mpv = mpv_create();
    if (!mpv)
    {
        brls::Logger::error("mpv_create failed");
        return false;
    }

    mpv_set_option_string(mpv, "vo", "libmpv");
    // Hardware decode by default (Options -> Hardware decoding). Software decode
    // ("no") sidesteps the nvtegra/GPU path -- a way to test whether the random
    // freezes come from it. Note: switch-ffmpeg's nvtegra backend allocates
    // its HW frames pool dynamically (initial_pool_size == 0), so
    // hwdec-extra-frames has no effect on Switch and is omitted.
    bool hwDec = config::get().hwDecode;
#if defined(__ANDROID__) || defined(ANDROID)
    mpv_set_option_string(mpv, "hwdec", hwDec ? "auto-copy" : "no");
#else
    mpv_set_option_string(mpv, "hwdec", hwDec ? "auto" : "no");
#endif
    // Force 8-bit RGBA for intermediate FBOs. mpv defaults to rgba16hf
    // (64 bits per pixel), which costs 16.6 MB per 1080p frame and starves the
    // Tegra X1 memory bus when docked. The display output is 8-bit RGBA anyway.
    mpv_set_option_string(mpv, "fbo-format", "rgba8");
    mpv_set_option_string(mpv, "config", "no");
#if defined(__ANDROID__) || defined(ANDROID)
    // Prefer native NDK AAudio on Android 8.1+ (avoids AudioTrack JNI stalls),
    // falling back to AudioTrack/OpenSL ES on older devices.
    mpv_set_option_string(mpv, "ao", "aaudio,audiotrack,opensles");
    mpv_set_option_string(mpv, "config-dir", androidStoragePath());
    mpv_set_option_string(mpv, "sub-fonts-dir", "/system/fonts");
#endif
    mpv_set_option_string(mpv, "terminal", "no");
#ifdef __SWITCH__
    // Switch audio output is strictly 48kHz stereo; resample all audio to 48kHz
    // upfront to eliminate clock drift between media stream and the hardware audio driver.
    mpv_set_option_string(mpv, "audio-samplerate", "48000");
    mpv_set_option_string(mpv, "audio-channels", "stereo");
    // Larger audio ring buffer prevents ao_hos underruns/stuttering during
    // transient CPU/Wi-Fi/IO spikes or live audio filter transitions.
    mpv_set_option_string(mpv, "audio-buffer", "0.5");
    mpv_set_option_string(mpv, "audio-stream-silence", "yes");
#else
    mpv_set_option_string(mpv, "audio-channels",
                          platform_ui::isMobile() ? "stereo" : "auto-safe");
#endif
    // Do NOT normalize the downmix: "yes" scales the 5.1->stereo matrix down to
    // avoid clipping, which was one reason 5.1 tracks played quiet. "no" keeps the
    // standard downmix levels so the centre (dialogue) folds in at full strength.
    mpv_set_option_string(mpv, "audio-normalize-downmix", "no");
    // Time video strictly to audio, smoothly adjusting A/V sync over 30 frames
    // to compensate for delay jitter without sudden freezes or frame drops.
    // framedrop=vo drops frames at VO stage only, never dropping decoder reference frames.
    mpv_set_option_string(mpv, "video-sync", "audio");
    mpv_set_option_string(mpv, "autosync", "30");
    mpv_set_option_string(mpv, "framedrop", "vo");
    // Never let FFmpeg drop frames inside the decoder: skipping non-ref/B
    // frames can still break HEVC temporal MV prediction on reference frames.
    mpv_set_option_string(mpv, "vd-lavc-framedrop", "none");
#ifdef __SWITCH__
    // Match the Switch's 3 application CPU cores for software decode/fallback
    // so FFmpeg does not oversubscribe alongside the torrent engine and UI.
    mpv_set_option_string(mpv, "vd-lavc-threads", "3");
#endif
    // Non-blocking libmpv render (paired with MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME=0):
    // Borealis drives the 60 Hz swap loop; letting mpv sleep for target time
    // stalls the UI/render thread.
    mpv_set_option_string(mpv, "video-timing-offset", "0");
    // Constant volume / volume leveling (0=Off, 1=Standard, 2=Strong). Kept in
    // sync from pumpEvents so changes in Options or the player panel apply live.
    levelingApplied = audioLevelingWanted();
    mpv_set_option_string(mpv, "af", audioLevelingFilter(levelingApplied));

    // Preferred track languages (Options). mpv falls back to the file's default
    // track when nothing matches, so a wrong guess costs nothing.
    std::string alang = config::mpvLangList(config::get().audioLang);
    if (!alang.empty()) mpv_set_option_string(mpv, "alang", alang.c_str());
    std::string slang = config::mpvLangList(config::get().subLang);
    if (!slang.empty()) mpv_set_option_string(mpv, "slang", slang.c_str());
    // "no" means: load no subtitle track at all, rather than pick one and hide
    // it -- which also saves decoding them.
    mpv_set_option_string(mpv, "sid", config::get().subtitles ? "auto" : "no");

    // Subtitle look. mpv's defaults are a 55pt face with a hard 3.0 black border,
    // no shadow and no blur -- heavy, and the outline reads as a sticker cut out
    // of the picture. This is the streaming-service treatment instead: a slightly
    // smaller semibold face, a thinner outline softened by a touch of blur, and a
    // real drop shadow to lift it off bright scenes.
    //
    // NOT setting sub-font: this toolchain's libass (0.17.3) is built without
    // fontconfig, so there is no font provider to resolve a family name against.
    // Naming one risks losing subtitle rendering altogether, which is far worse
    // than a face we did not choose.
    //
    // Colours are opaque on purpose. mpv takes #AARRGGBB, but ASS stores alpha
    // inverted and it is not worth betting the look on which convention wins
    // here -- the softness comes from blur and shadow offset, not from alpha.
    mpv_set_option_string(mpv, "sub-font-size", "46");
    mpv_set_option_string(mpv, "sub-bold", "yes");
    mpv_set_option_string(mpv, "sub-color", "#FFFFFF");
    mpv_set_option_string(mpv, "sub-border-color", "#000000");
    mpv_set_option_string(mpv, "sub-border-size", "2.6");
    mpv_set_option_string(mpv, "sub-shadow-color", "#000000");
    mpv_set_option_string(mpv, "sub-shadow-offset", "1.4");
    mpv_set_option_string(mpv, "sub-blur", "0.35");
    // A little tracking: bold sans at this size sets too tight otherwise.
    mpv_set_option_string(mpv, "sub-spacing", "0.4");
    // Off the very bottom edge (mpv default 34), clear of the seek bar.
    mpv_set_option_string(mpv, "sub-margin-y", "50");
    // The one debatable line: without it none of the above reaches ASS/SSA subs,
    // which keep whatever the release baked in. "yes" restyles them for a
    // consistent look but flattens hand-styled signs (typical in anime rips);
    // "scale" -- mpv's default -- would leave those alone. Border names are the
    // 0.37 spelling; they became sub-outline-* in 0.38.
    mpv_set_option_string(mpv, "sub-ass-override", "yes");
    // Subtitles pulled from an addon are frequently CP1252, not UTF-8 (that is
    // what OpenSubtitles has on file for most European languages), and this
    // toolchain's mpv is built without uchardet -- so "auto" cannot detect
    // anything and every accented character came out mangled. Naming a codepage
    // without a "+" means "use it only if the text is not valid UTF-8", so a
    // UTF-8 file is still read as UTF-8. CP1252 is the right guess for the
    // languages this app offers; a Cyrillic or Greek subtitle would still need
    // its own, which is a setting nobody has asked for yet.
    mpv_set_option_string(mpv, "sub-codepage",
                          (i18n::lang() == "ru" || i18n::lang() == "uk" || config::preferredSubLang() == "ru")
                              ? "cp1251"
                              : "cp1252");
    mpv_set_option_string(mpv, "cache", "yes");
    // Initial buffering is still controlled by our loading overlay (we start
    // paused until startTargetSecs()), so cache-pause-initial stays off.
    // Mid-playback underruns cleanly pause and rebuffer 2 s instead of
    // starving the decoder/audio pipeline into freezes and A/V desync.
    mpv_set_option_string(mpv, "cache-pause", "yes");
    mpv_set_option_string(mpv, "cache-pause-initial", "no");
    mpv_set_option_string(mpv, "cache-pause-wait", "2");
    mpv_set_option_string(mpv, "pause", "yes");
    // Give the demuxer enough headroom to buffer bufferSecs() before we
    // unpause. The sizes come from Options -> Buffer size.
    const config::BufferPreset buf = config::bufferPreset();
#if defined(__ANDROID__) || defined(ANDROID)
    int demuxMiB = std::min(buf.demuxerMaxMiB, sizeof(void*) == 4 ? 128 : 256);
    mpv_set_option_string(mpv, "demuxer-max-bytes",
                          (std::to_string(demuxMiB) + "MiB").c_str());
#else
    mpv_set_option_string(mpv, "demuxer-max-bytes",
                          (std::to_string(buf.demuxerMaxMiB) + "MiB").c_str());
#endif
    mpv_set_option_string(mpv, "demuxer-readahead-secs",
                          std::to_string(buf.readaheadSecs).c_str());
    // With cache=yes, mpv's cache-secs (default 10) *overrides*
    // demuxer-readahead-secs, so the demuxer stopped at exactly 10 s of
    // readahead. The start threshold was 15, so "buffered enough" could never
    // become true and the loading screen hung forever no matter how much was
    // downloaded. Must stay comfortably above bufferSecs().
    mpv_set_option_string(mpv, "cache-secs", std::to_string(buf.cacheSecs).c_str());
    // What was already played stays in the demuxer cache (mpv's default 50 MiB
    // is ~40 s of 1080p): a rewind inside it is instant, and for a direct link
    // it is the only copy -- the engine's back window covers torrents beyond it.
#if defined(__ANDROID__) || defined(ANDROID)
    mpv_set_option_string(mpv, "demuxer-max-back-bytes",
                          sizeof(void*) == 4 ? "48MiB" : "96MiB");
#else
    mpv_set_option_string(mpv, "demuxer-max-back-bytes",
                          config::isAppletMode() ? "32MiB" : "128MiB");
#endif
#if !defined(__ANDROID__) && !defined(ANDROID)
    // On Switch the hardware decoder's GPU work is async; without a glFinish
    // after mpv's render, glfwSwapBuffers can present before the video is drawn
    // (black frame). This is what the other Switch mpv players set too.
    mpv_set_option_string(mpv, "opengl-glfinish", "yes");
#endif
    // Disable direct rendering: in libmpv without MPV_RENDER_PARAM_ADVANCED_CONTROL,
    // vd-lavc-dr causes buffer reuse conflicts, macroblock corruption and artifacts
    // during software decoding or decoder fallback.
    mpv_set_option_string(mpv, "vd-lavc-dr", "no");
    // Rendering sized for the Switch's GPU. Since 0.37 mpv's defaults are its
    // old "gpu-hq": downscaling in linear light with a kernel widened to the
    // scale factor, sigmoidal upscaling, and an HDR peak measured by a compute
    // pass every frame. Each is an extra full-size pass, and over a 4K frame
    // they are more than the Tegra has -- 4K stuttered. These are the parts of
    // mpv's own "fast" profile that cost the most and show the least; the
    // scalers themselves drop to bilinear only for video above 1080p (see
    // applyRenderLoad).
    mpv_set_option_string(mpv, "correct-downscaling", "no");
    mpv_set_option_string(mpv, "linear-downscaling", "no");
    mpv_set_option_string(mpv, "sigmoid-upscaling", "no");
    mpv_set_option_string(mpv, "hdr-compute-peak", "no");
    // A dead host should fail the open with a reason, not hang on the
    // loading screen (FFmpeg's http has no timeout of its own by default).
    if (direct && !localFile)
        mpv_set_option_string(mpv, "network-timeout", "30");

    if (mpv_initialize(mpv) < 0)
    {
        brls::Logger::error("mpv_initialize failed");
        return false;
    }

    mpv_opengl_init_params glInit{ getProcAddress, nullptr };
    mpv_render_param params[] = {
        { MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL },
        { MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit },
        { MPV_RENDER_PARAM_INVALID, nullptr },
    };
    if (mpv_render_context_create(&renderCtx, mpv, params) < 0)
    {
        brls::Logger::error("mpv_render_context_create failed");
        renderCtx = nullptr;
        return false;
    }
    brls::Logger::info("mpv render context created OK");

    // Capture mpv's internal log so we can see vo/render/hwdec state -- in
    // full only with the log file on: at "v" mpv formats a few hundred lines
    // a minute, each drained and turned into strings here every frame, to be
    // dropped by the logger anyway. Warnings and errors always.
    mpv_request_log_messages(mpv, config::get().logging ? "v" : "warn");

    // Resume where the Stremio account left off: mpv seeks there right after
    // the open, and the engine's playhead (stream.c seek_cb) follows, so the
    // download window re-centres on the resume point instead of the start.
    if (watch.resumeSec > 1.0)
    {
        char st[32];
        std::snprintf(st, sizeof(st), "%.1f", watch.resumeSec);
        mpv_set_option_string(mpv, "start", st);
        brls::Logger::info("[player] resuming at {}s (Stremio watch state)",
                           (int)watch.resumeSec);
    }

    // Buffered-seconds feed for the engine's calm mode, as an async observe:
    // a synchronous mpv_get_property from draw() waits on the mpv core, and
    // when the core is wedged behind a blocking stream read (playhead piece
    // not downloaded yet) that froze the RENDER thread with it -- the "small"
    // lag spikes. Property-change events arrive through pumpEvents instead.
    mpv_observe_property(mpv, 0, "demuxer-cache-duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 0, "demuxer-cache-idle", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv, 0, "paused-for-cache", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv, 0, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 0, "duration", MPV_FORMAT_DOUBLE);
    // The decoded picture's width: above 1080p the scalers go cheap.
    mpv_observe_property(mpv, 0, "width", MPV_FORMAT_INT64);
    mpv_observe_property(mpv, 0, "height", MPV_FORMAT_INT64);
    mpv_observe_property(mpv, 0, "container-fps", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 0, "frame-drop-count", MPV_FORMAT_INT64);
    mpv_observe_property(mpv, 0, "decoder-frame-drop-count", MPV_FORMAT_INT64);
    mpv_observe_property(mpv, 0, "hwdec-current", MPV_FORMAT_STRING);
    mpv_observe_property(mpv, 0, "video-codec", MPV_FORMAT_STRING);
    mpv_observe_property(mpv, 0, "video-format", MPV_FORMAT_STRING);
    mpv_observe_property(mpv, 0, "video-params/pixelformat", MPV_FORMAT_STRING);
    mpv_observe_property(mpv, 0, "volume", MPV_FORMAT_DOUBLE);
    // The subtitle track, for the subtitles chip's on/off.
    mpv_observe_property(mpv, 0, "sid", MPV_FORMAT_STRING);

    if (direct)
    {
        mpv_observe_property(mpv, 0, "cache-speed", MPV_FORMAT_DOUBLE);
        mpv_observe_property(mpv, 0, "file-size", MPV_FORMAT_INT64);
#ifdef __SWITCH__
        stream_register_http(mpv, &httpAbort);
        stream_register_hls(mpv, &httpAbort);
#endif
        loadDirectUrl(playUrl);
        return true;
    }

    // Wire our torrent:// stream (source/stream.c) and start playback.
    stream_register(mpv, tfs);
    const char* cmd[] = { "loadfile", "torrent://stream", nullptr };
    mpv_command(mpv, cmd);
    brls::Logger::info("loadfile torrent://stream issued");
    return true;
}

void MpvView::loadDirectUrl(const std::string& rawUrl, double seekToSec)
{
    if (!mpv) return;
    if (localFile)
    {
        if (seekToSec >= 0.0)
        {
            char st[32];
            std::snprintf(st, sizeof(st), "%.1f", seekToSec);
            mpv_set_property_string(mpv, "start", st);
        }
        mpvUrl = rawUrl;
        const char* cmd[] = { "loadfile", rawUrl.c_str(), nullptr };
        mpv_command(mpv, cmd);
        brls::Logger::info("loadfile local video: {}", rawUrl);
        return;
    }
    std::string url   = rawUrl;
    std::string proxy = http::proxyFor(url);

    auto lowerStr = [](std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    auto looksLikeHls = [&](const std::string& u) {
        std::string low = lowerStr(u);
        std::string path = low.substr(0, low.find_first_of("?#"));
        if (path.size() >= 5 && path.compare(path.size() - 5, 5, ".m3u8") == 0) return true;
        if (low.find("m3u8") != std::string::npos) return true;
        return false;
    };

    bool useHlsProxy   = false;
    bool useCurlStream = false;
    bool isHttps       = (url.rfind("https://", 0) == 0);
    bool isHttp        = (url.rfind("http://", 0) == 0);
    bool isSocks       = (proxy.rfind("socks", 0) == 0);

#ifdef __SWITCH__
    // Never use 127.0.0.1 loopback (hls_proxy) on Switch: Horizon OS bsd:u
    // stalls/deadlocks on loopback sockets and Applet Mode caps bsd sessions.
    // All HTTPS streams, online streams, custom-header streams, and
    // SOCKS-proxied HTTP streams run in-process through curl (httpsrc/hlssrc)
    // on mpv's demuxer thread with instant abort on Back.
    if (isHttps || (isHttp && (isSocks || watch.online.active || !watch.online.httpHeaders.empty())))
        useCurlStream = true;
#else
    // PC & Android libmpv natively handle https:// and HLS; use hls_proxy only
    // when routing through a SOCKS proxy (FFmpeg http-proxy only speaks HTTP).
    (void)looksLikeHls;
    if ((isHttps || isHttp) && isSocks) useHlsProxy = true;
#endif

    if (useHlsProxy)
    {
        hls_proxy_set_proxy(proxy.c_str());
        if (!hlsProxy)
        {
            std::vector<const char*> hdrPtrs;
            for (const auto& h : watch.online.httpHeaders) hdrPtrs.push_back(h.c_str());
            char err[160] = { 0 };
            hlsProxy = hls_proxy_start(hdrPtrs.empty() ? nullptr : hdrPtrs.data(),
                                       (int)hdrPtrs.size(), err, sizeof(err));
            if (!hlsProxy)
                brls::Logger::warning("[player] hls_proxy_start failed: {}", err);
        }
        if (hlsProxy)
        {
            char proxied[4096] = { 0 };
            if (hls_proxy_make_url(hlsProxy, url.c_str(), proxied, sizeof(proxied)) == 0)
            {
                url = proxied;
                mpv_set_property_string(mpv, "http-proxy", "");
            }
        }
    }
    else if (useCurlStream)
    {
        std::vector<const char*> hdrPtrs;
        for (const auto& h : watch.online.httpHeaders) hdrPtrs.push_back(h.c_str());
        httpsrc_set_proxy(proxy.c_str());
        httpsrc_set_headers(hdrPtrs.empty() ? nullptr : hdrPtrs.data(), (int)hdrPtrs.size());
        hlssrc_set_proxy(proxy.c_str());
        hlssrc_set_headers(hdrPtrs.empty() ? nullptr : hdrPtrs.data(), (int)hdrPtrs.size());
        hlssrc_set_quality(config::get().onlinePreferQuality, config::get().hide4k);
        std::string prefLang = config::get().audioLang == "auto"
                                   ? config::consoleLang()
                                   : config::get().audioLang;
        hlssrc_set_audio_lang(prefLang.c_str());
        stream_hls_audio_clear();
        hlsAudioAttached = false;
        mpv_set_property_string(mpv, "http-proxy", "");
        if (isHttps)
            url = (looksLikeHls(url) ? "nxhls://" : "nxhttps://") + url.substr(8);
        else
            url = (looksLikeHls(url) ? "nxhlshttp://" : "nxhttp://") + url.substr(7);
    }
    else if (proxy.rfind("http://", 0) == 0)
    {
        mpv_set_property_string(mpv, "http-proxy", proxy.c_str());
    }
    else if (!proxy.empty())
    {
        brls::Logger::warning("[player] a socks proxy cannot carry an http:// "
                              "stream; connecting directly");
    }

    if (!useHlsProxy && !useCurlStream && !watch.online.httpHeaders.empty())
    {
        // Forward custom Referer / User-Agent / headers natively to libmpv.
        std::vector<std::string> extra;
        for (const auto& h : watch.online.httpHeaders)
        {
            size_t col = h.find(':');
            if (col == std::string::npos) continue;
            std::string k = lowerStr(h.substr(0, col));
            std::string v = h.substr(col + 1);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
            if (k == "user-agent")
                mpv_set_property_string(mpv, "user-agent", v.c_str());
            else if (k == "referer" || k == "referrer")
                mpv_set_property_string(mpv, "referrer", v.c_str());
            else
                extra.push_back(h);
        }
        if (!extra.empty())
        {
            std::vector<const char*> ptrs;
            for (const auto& e : extra) ptrs.push_back(e.c_str());
            ptrs.push_back(nullptr);
            mpv_node arr;
            arr.format = MPV_FORMAT_NODE_ARRAY;
            mpv_node_list list;
            std::vector<mpv_node> vals(extra.size());
            for (size_t i = 0; i < extra.size(); i++)
            {
                vals[i].format   = MPV_FORMAT_STRING;
                vals[i].u.string = const_cast<char*>(extra[i].c_str());
            }
            list.num    = (int)vals.size();
            list.values = vals.data();
            list.keys   = nullptr;
            arr.u.list  = &list;
            mpv_set_property(mpv, "http-header-fields", MPV_FORMAT_NODE, &arr);
        }
    }

    if (seekToSec >= 0.0)
    {
        char st[32];
        std::snprintf(st, sizeof(st), "%.1f", seekToSec);
        mpv_set_property_string(mpv, "start", st);
    }

    mpvUrl = url;
    const char* cmd[] = { "loadfile", url.c_str(), nullptr };
    mpv_command(mpv, cmd);
    const char* via = useHlsProxy                    ? " (via hls_proxy)"
                    : (url.rfind("nxhls", 0) == 0)   ? " (via nxhls)"
                    : (url.rfind("nxhttp", 0) == 0)  ? " (via nxhttps)"
                                                     : "";
    brls::Logger::info("loadfile direct stream from {}{}", urlHost(rawUrl), via);
}

void MpvView::switchOnlineQuality(int idx)
{
    if (!mpv || !watch.online.active) return;
    if (idx < 0 || idx >= (int)watch.online.qualities.size()) return;
    const auto& q = watch.online.qualities[(size_t)idx];
    if (q.url.empty() || q.label == watch.online.currentQuality) return;

    playUrl = q.url;
    watch.online.currentQuality = q.label;
    streamRetries = 0;
    double pos = obsPos > 0.0 ? obsPos : lastPosSec;
    loadDirectUrl(playUrl, pos);
    flashPill(tr("Quality  ") + q.label);
}

namespace
{
// A navigation press that came from a keyboard -- or from a remote the console
// takes for one (a 2.4 GHz air remote's USB dongle in the dock, a keyboard
// remote): on the Switch those arrows arrive only as BUTTON_NAV_*. The D-pad
// also sends its own BUTTON_UP.. twin, which is handled there, and the sticks
// are polled per frame (updateStickSeek) -- neither may act a second time.
bool navFromKeys(brls::ControllerButton dpadTwin)
{
    brls::ControllerState st {};
    brls::Application::getPlatform()->getInputManager()->updateUnifiedControllerState(&st);
    if (st.buttons[dpadTwin]) return false;
    // The same threshold the per-frame stick handler counts as a push, so
    // there is no tilt at which both act.
    for (int a = 0; a < brls::_AXES_MAX; a++)
        if (st.axes[a] <= -kStickDeadzone || st.axes[a] >= kStickDeadzone) return false;
    return true;
}
} // namespace

// Controls. Registered from the constructor, not from startMpv: the engine may
// still be resolving a magnet (or may have failed outright), and Back has to
// work the whole time -- that is the only way out of a stuck load.
//
// Every button is only a name for a command (see Cmd): the player keeps the
// borealis focus itself and runs its own cursor over the panel (see Btn /
// Zone), so every direction is a command too.
void MpvView::registerPlayerActions()
{
    struct Bind
    {
        brls::ControllerButton button;
        Cmd cmd;
        const char* hint;
        bool repeat;
        brls::Sound sound;
    };
    const Bind binds[] = {
        // Lock first, and never gated (see command): the way out of itself.
        { brls::BUTTON_Y, Cmd::Lock, tr("Lock"), false, brls::SOUND_CLICK },
        { brls::BUTTON_B, Cmd::Back, tr("Back"), false, brls::SOUND_BACK },
        { brls::BUTTON_A, Cmd::Ok, tr("Pause"), false, brls::SOUND_CLICK },
        { brls::BUTTON_LEFT, Cmd::Left, tr("Seek -"), true, brls::SOUND_NONE },
        { brls::BUTTON_RIGHT, Cmd::Right, tr("Seek +"), true, brls::SOUND_NONE },
        { brls::BUTTON_UP, Cmd::Up, "Up", false, brls::SOUND_NONE },
        { brls::BUTTON_DOWN, Cmd::Down, "Down", false, brls::SOUND_NONE },
        { brls::BUTTON_LB, Cmd::Slower, tr("Slower"), false, brls::SOUND_NONE },
        { brls::BUTTON_RB, Cmd::Faster, tr("Faster"), false, brls::SOUND_NONE },
        { brls::BUTTON_LT, Cmd::Episodes, tr("Episodes"), false, brls::SOUND_CLICK },
        { brls::BUTTON_RT, Cmd::Info, tr("Info"), false, brls::SOUND_NONE },
        { brls::BUTTON_X, Cmd::Menu, tr("Options"), false, brls::SOUND_CLICK },
        // + and -: where a controller's Start / Select land, and the Menu key
        // of most remotes once mapped to a controller.
        { brls::BUTTON_START, Cmd::Menu, tr("Options"), false, brls::SOUND_CLICK },
        { brls::BUTTON_BACK, Cmd::Info, tr("Info"), false, brls::SOUND_NONE },
    };
    for (const Bind& b : binds)
    {
        Cmd c = b.cmd;
        this->registerAction(
            b.hint, b.button, [this, c](brls::View*) { return command(c); }, false, b.repeat,
            b.sound);
    }

    // The same presses also arrive as borealis' navigation buttons -- the
    // D-pad, the sticks, and alone the arrows of a keyboard or a remote. There
    // is nothing for borealis to navigate to from here, so all are swallowed
    // (else every press shook the hidden highlight and played the "cannot go
    // there" sound); only the keyboard's are commands.
    struct Nav
    {
        brls::ControllerButton nav, twin;
        Cmd cmd;
    };
    const Nav navs[] = {
        { brls::BUTTON_NAV_UP, brls::BUTTON_UP, Cmd::Up },
        { brls::BUTTON_NAV_DOWN, brls::BUTTON_DOWN, Cmd::Down },
        { brls::BUTTON_NAV_LEFT, brls::BUTTON_LEFT, Cmd::Left },
        { brls::BUTTON_NAV_RIGHT, brls::BUTTON_RIGHT, Cmd::Right },
    };
    for (const Nav& n : navs)
        this->registerAction(
            "", n.nav,
            [this, n](brls::View*) {
                if (navFromKeys(n.twin)) command(n.cmd);
                return true;
            },
            true, true, brls::SOUND_NONE);

    // A keyboard's own keys (on the console, Enter and Esc are already A and
    // B). The media keys of a remote are not passed on by the console's HID
    // service, so these are what is left: the ones a keyboard remote has.
    const std::pair<brls::BrlsKeyboardScancode, Cmd> keys[] = {
        { brls::BRLS_KBD_KEY_SPACE, Cmd::PlayPause },
        { brls::BRLS_KBD_KEY_PAUSE, Cmd::PlayPause },
        { brls::BRLS_KBD_KEY_BACKSPACE, Cmd::Back },
        { brls::BRLS_KBD_KEY_PAGE_UP, Cmd::PrevEpisode },
        { brls::BRLS_KBD_KEY_PAGE_DOWN, Cmd::NextEpisode },
        { brls::BRLS_KBD_KEY_MENU, Cmd::Menu },
    };
    for (const auto& k : keys)
    {
        Cmd c = k.second;
        this->registerAction(brls::BrlsKeyCombination(k.first),
                             [this, c](brls::View*) { return command(c); });
    }
}

bool MpvView::hasOverlay() const
{
    return overlayDepth > 0 || !ui::isOnTop(const_cast<MpvView*>(this));
}

bool MpvView::command(Cmd c)
{
    if (hasOverlay()) return true;
    if (c == Cmd::Lock)
    {
        toggleLock();
        return true;
    }
    // Locked: only Y (above) or a tap on the padlock pill gets out. The lock is
    // for handheld play; a remote is used docked, where nothing needs locking.
    if (controlsLocked)
    {
        flashLock();
        return true;
    }
    // Back always works, loaded or not: it is the way out of a stuck load.
    if (c == Cmd::Back)
    {
        onBack();
        return true;
    }
    if (c == Cmd::Info)
    {
        toggleInfo();
        return true;
    }
    if (!ready || !mpv) return true;

    // Anything else called off a "Back again to exit": that press was not
    // the start of leaving after all.
    if (backArmed)
    {
        backArmed      = false;
        pillFlashUntil = std::chrono::steady_clock::now();
    }

    switch (c)
    {
        case Cmd::Ok:
            if (controlsShown && zone == Zone::SubChip)
            {
                pokeControls();
                toggleSubtitles();
            }
            // The buttons first: rewind pressed again while its jump is still
            // pending adds to it rather than doing it.
            else if (controlsShown && zone == Zone::Buttons)
            {
                pokeControls();
                activateButton(focusBtn);
            }
            else if (seeking)
                commitSeek();
            else if (controlsShown)  // on the timeline
            {
                pokeControls();
                onPlayPause();
            }
            // While the next-episode card is up and the video is running, OK
            // takes it -- that is what the card is asking for. Paused, OK
            // still resumes: the card stays put.
            else if (nextCardShown && !userPaused)
                goToEpisode(+1);
            else
            {
                focusBtn = BTN_PLAY;
                zone     = Zone::Buttons;
                onPlayPause();
            }
            break;

        // Left/right. On the buttons they move the cursor; on the timeline,
        // or with the panel down, they seek in steps (Lampa's rewind): the
        // cursor jumps 10 s a press, more when held, and the seek happens once
        // they stop.
        case Cmd::Left:
        case Cmd::Right:
        {
            int dir = c == Cmd::Left ? -1 : 1;
            if (controlsShown && zone == Zone::SubChip)
            {
                zone = Zone::Buttons;  // off the chip, along the row
                moveFocus(dir);
            }
            else if (controlsShown && zone == Zone::Buttons)
                moveFocus(dir);
            else
                stepSeek(dir, true);
            break;
        }

        // Up/down bring the panel up; with it up they move between the
        // timeline (up) and the buttons (down).
        case Cmd::Up:
        case Cmd::Down:
            if (!controlsShown)
            {
                zone = Zone::Buttons;
                setControlsVisible(true);
                break;
            }
            pokeControls();
            // From the subtitles button, up is its chip first; the timeline
            // is one more press.
            if (c == Cmd::Up && zone == Zone::Buttons && focusBtn == BTN_SUBS && subChip)
                setZone(Zone::SubChip);
            else if (c == Cmd::Up && (zone == Zone::Buttons || zone == Zone::SubChip))
                setZone(Zone::Timeline);
            else if (c == Cmd::Down && zone == Zone::SubChip)
                setZone(Zone::Buttons);
            else if (c == Cmd::Down && zone == Zone::Timeline)
            {
                if (seeking) commitSeek();
                setZone(Zone::Buttons);
            }
            break;

        case Cmd::PlayPause:
            if (!controlsShown)
            {
                focusBtn = BTN_PLAY;
                zone     = Zone::Buttons;
            }
            onPlayPause();
            break;

        case Cmd::Menu:
            openTrackMenu();
            break;

        case Cmd::Episodes:
            if (playlist.size() > 1) openEpisodesPanel();
            break;

        case Cmd::PrevEpisode:
            if (hasPrevEpisode()) goToEpisode(-1);
            break;

        case Cmd::NextEpisode:
            if (hasNextEpisode()) goToEpisode(+1);
            break;

        case Cmd::Slower:
        case Cmd::Faster:
            nudgeSpeed(c == Cmd::Slower ? -1 : 1);
            break;

        default:
            break;
    }
    return true;
}

// Back steps out one thing at a time: a seek being aimed, then the panel, then
// the player -- that last one only on a second press while a video plays.
void MpvView::onBack()
{
    singleTapPending = false;
    if (seeking)
    {
        cancelSeek();
        return;
    }
    if (platform_ui::isMobile())
    {
        backArmed = false;
        brls::Logger::info("[teardown] Back (mobile) -> popActivity()");
        bool ok = brls::Application::popActivity();
        brls::Logger::info("[teardown] popActivity() returned {}", ok);
        return;
    }
    if (controlsShown && ready)
    {
        setControlsVisible(false);
        return;
    }
    // Still loading, failed or over: nothing to lose, so no second press.
    auto now   = std::chrono::steady_clock::now();
    bool leave = !ready || ended || openFailed || (backArmed && now < backArmedUntil);
    if (!leave)
    {
        backArmed      = true;
        backArmedUntil = now + std::chrono::milliseconds(2500);
        flashPill(tr("Press Back again to exit"), 2500);
        return;
    }
    backArmed = false;
    brls::Logger::info("[teardown] Back -> popActivity()");
    bool ok = brls::Application::popActivity();
    brls::Logger::info("[teardown] popActivity() returned {}", ok);
}

void MpvView::toggleInfo()
{
    infoShown = !infoShown;
    brls::Logger::info("[player] info toggle -> {}", infoShown);
    if (infoOverlay)
        infoOverlay->setVisibility(infoShown ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
}

void MpvView::setControlsVisible(bool show)
{
    controlsShown = show;
    brls::Visibility v = show ? brls::Visibility::VISIBLE : brls::Visibility::GONE;
    if (topBar) topBar->setVisibility(v);
    if (bottomBar) bottomBar->setVisibility(v);
    if (subChip && !show) subChip->setVisibility(brls::Visibility::GONE);
    // The big centre button is for a paused picture; over a playing one the
    // row below has the same button.
    if (pauseOverlay)
        pauseOverlay->setVisibility(show && userPaused ? brls::Visibility::VISIBLE
                                                       : brls::Visibility::GONE);
    if (show)
    {
        refreshButtons();
        clockValid = false;  // the clock and "ends at" redo themselves now
        updateControls();
        pokeControls();
    }
}

void MpvView::pokeControls()
{
    controlsHideAt = std::chrono::steady_clock::now() + std::chrono::seconds(5);
}

void MpvView::toggleLock()
{
    controlsLocked = !controlsLocked;
    brls::Logger::info("[player] controls {}",
                       controlsLocked ? "LOCKED" : "unlocked");
    if (controlsLocked)
    {
        // Locking: leave any scrub/pause state and hide the panel so the video
        // runs undisturbed. A blocked input then only flashes the lock pill.
        singleTapPending = false;
        if (seeking) cancelSeek();
        if (userPaused && mpv)
        {
            mpv_set_property_string(mpv, "pause", "no");
            userPaused = false;
        }
        setControlsVisible(false);
    }
    flashLock();  // confirm the new state ("Locked" / "Unlocked")
}

// Show the lock pill for a moment: on a blocked input while locked, and to
// confirm a toggle. updateLockHint hides it again.
void MpvView::flashLock()
{
    if (!lockHint) return;
    if (lockLabel)
        lockLabel->setText(controlsLocked ? kGlyphLockClosed : kGlyphLockOpen);
    // In words, next to the Y glyph: the state, so Y reads as the way out.
    if (lockText) lockText->setText(controlsLocked ? tr("Locked") : tr("Unlocked"));
    lockHint->setVisibility(brls::Visibility::VISIBLE);
    lockFlashActive = true;
    lockFlashUntil =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(1400);
}

void MpvView::updateControlsAutoHide()
{
    // Only while actually playing (paused keeps the panel up), and not while a
    // seek is being aimed. Every input on the panel pushes controlsHideAt out.
    if (!controlsShown || userPaused || seeking)
        return;
    if (std::chrono::steady_clock::now() >= controlsHideAt)
        setControlsVisible(false);
}

void MpvView::updateLockHint()
{
    if (!lockFlashActive) return;
    if (std::chrono::steady_clock::now() < lockFlashUntil) return;
    lockFlashActive = false;
    if (lockHint) lockHint->setVisibility(brls::Visibility::GONE);
}

void MpvView::onPlayPause()
{
    if (!ready || !mpv)
        return;
    singleTapPending = false;
    if (seeking)
    {
        commitSeek();
        return;
    }
    userPaused = !userPaused;
    mpv_set_property_string(mpv, "pause", userPaused ? "yes" : "no");
    if (userPaused)
        setControlsVisible(true);  // paused: the panel stays up
    else if (controlsShown)
    {
        // Resumed from the panel: it stays a moment, then hides itself.
        if (pauseOverlay) pauseOverlay->setVisibility(brls::Visibility::GONE);
        pokeControls();
    }
}

void MpvView::commitSeek()
{
    if (!seeking || !mpv)
        return;
    seeking   = false;
    seekHold  = false;
    dtSeeking = false;
    char t[32];
    std::snprintf(t, sizeof(t), "%.3f", seekTarget);
    const char* cmd[] = { "seek", t, "absolute", nullptr };
    mpv_command_async(mpv, 0, cmd);
    obsPos = seekTarget;  // the bar shows the landing at once (obsPos is async)
    // And it is where playback is now: the samplers only take a position
    // above 0, so a seek back to the start used to save the old one.
    lastPosSec = seekTarget;
    brls::Logger::info("[player] seek -> {}s", (int)seekTarget);
    // A scrub that paused the picture to aim resumes it; the D-pad steps never
    // touched the play state, so it stays whatever the user had.
    if (seekPaused)
    {
        userPaused = false;
        mpv_set_property_string(mpv, "pause", "no");
    }
    seekPaused = false;
    if (controlsShown)
    {
        if (pauseOverlay && !userPaused)
            pauseOverlay->setVisibility(brls::Visibility::GONE);
        pokeControls();
    }
}

void MpvView::cancelSeek()
{
    dtSeeking = false;
    if (seekRipple) seekRipple->clear();
    if (!seeking)
        return;
    seeking  = false;
    seekHold = false;
    // Nothing was sent to mpv while aiming: put the play state back.
    if (mpv && seekPaused)
        mpv_set_property_string(mpv, "pause", userPaused ? "yes" : "no");
    seekPaused = false;
    if (controlsShown) pokeControls();
}

void MpvView::stepSeek(int dir, bool toTimeline)
{
    dtSeeking = false;
    if (seekRipple) seekRipple->clear();
    if (!seeking)
    {
        beginSeek(false);
        seekSteps = 0;
    }
    seekSteps++;
    double step = seekSteps <= 6 ? 10.0 : (seekSteps <= 16 ? 30.0 : 60.0);
    seekTarget += dir * step;
    if (seekTarget < 0.0) seekTarget = 0.0;
    if (seekDur > 0.0 && seekTarget > seekDur) seekTarget = seekDur;
    seekLastInput = std::chrono::steady_clock::now();
    if (!controlsShown)
    {
        if (toTimeline) zone = Zone::Timeline;
        setControlsVisible(true);
    }
    else if (toTimeline && zone != Zone::Timeline)
        setZone(Zone::Timeline);
    pokeControls();
}

void MpvView::seekToFraction(double frac)
{
    if (!ready || !mpv || obsDur <= 0.0)
        return;
    singleTapPending = false;
    dtSeeking        = false;
    if (seekRipple) seekRipple->clear();
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    if (!seeking) beginSeek(false);
    seekTarget = frac * obsDur;
    commitSeek();
}

// ---- the panel --------------------------------------------------------------

bool MpvView::buttonAvailable(int b)
{
    switch (b)
    {
        case BTN_PREV:     return hasPrevEpisode();
        case BTN_NEXT:     return hasNextEpisode();
        case BTN_EPISODES: return playlist.size() > 1;
        default:           return true;
    }
}

void MpvView::refreshButtons()
{
    if (!buttons[BTN_PLAY]) return;
    // Previous / next / episodes only show up when there is somewhere to go:
    // a film's row is just the five it can use.
    for (int b = 0; b < BTN_COUNT; b++)
    {
        auto vis = buttonAvailable(b) ? brls::Visibility::VISIBLE : brls::Visibility::GONE;
        if (buttons[b]->getVisibility() != vis) buttons[b]->setVisibility(vis);
    }
    if (!buttonAvailable(focusBtn)) focusBtn = BTN_PLAY;
    buttons[BTN_PLAY]->icon = userPaused ? player_ui::Icon::Play : player_ui::Icon::Pause;
    buttons[BTN_PLAY]->caption = userPaused ? tr("Play") : tr("Pause");
    buttons[BTN_LOCK]->icon =
        controlsLocked ? player_ui::Icon::LockClosed : player_ui::Icon::LockOpen;
    if (zone == Zone::SubChip && focusBtn != BTN_SUBS) zone = Zone::Buttons;
    // The chip, while the cursor is on the subtitles button or on the chip.
    // It takes the place of that button's caption, and says it anyway.
    bool chip = subChip && controlsShown &&
                (zone == Zone::SubChip || (zone == Zone::Buttons && focusBtn == BTN_SUBS));
    if (subChip)
    {
        if (chip)
        {
            subChip->text    = !subsOn() ? tr("Turn subtitles on") : tr("Turn subtitles off");
            subChip->focused = zone == Zone::SubChip;
            chip = placeSubChip();
        }
        auto vis = chip ? brls::Visibility::VISIBLE : brls::Visibility::GONE;
        if (subChip->getVisibility() != vis)
        {
            subChip->setVisibility(vis);
            if (vis == brls::Visibility::GONE)
            {
                subChipLeft = -1.0f;
                subChipTop  = -1.0f;
            }
        }
    }
    for (int b = 0; b < BTN_COUNT; b++)
    {
        buttons[b]->focused     = zone == Zone::Buttons && b == focusBtn;
        buttons[b]->showCaption = buttons[b]->focused && !(chip && b == BTN_SUBS);
    }
    if (timeline) timeline->focused = zone == Zone::Timeline;
}

// Centres the chip over the subtitles button, a little above it (where the
// button's caption would be). From the laid-out frames, pushed only when they
// moved: a position change re-runs the layout.
bool MpvView::placeSubChip()
{
    player_ui::Button* b = buttons[BTN_SUBS];
    // Not laid out yet (the panel was just shown): updateControls retries.
    if (!subChip || !b || b->getWidth() <= 0.0f) return false;
    float chipW = subChip->measureWidth();
    float chipH = 32.0f;
    subChip->setWidth(chipW);
    subChip->setHeight(chipH);

    float left = b->getX() + b->getWidth() / 2.0f - chipW / 2.0f - getX();
    float top  = b->getY() - chipH - 8.0f - getY();
    constexpr float kScreenMargin = 16.0f;
    float maxLeft = getWidth() - chipW - kScreenMargin;
    if (left > maxLeft) left = maxLeft;
    if (left < kScreenMargin) left = kScreenMargin;
    if (left == subChipLeft && top == subChipTop) return true;
    subChipLeft = left;
    subChipTop  = top;
    subChip->setPositionLeft(left);
    subChip->setPositionTop(top);
    return true;
}

// "auto" is what mpv reads back while no track is picked yet: off too.
bool MpvView::subsOn() const
{
    char* end    = nullptr;
    long long id = std::strtoll(obsSid.c_str(), &end, 10);
    return end && end != obsSid.c_str() && *end == '\0' && id > 0;
}

// Off: remember the track and drop it. On: that track again, else the first
// one there is; with none at all, the subtitles list (addons may have some).
void MpvView::toggleSubtitles()
{
    if (!ready || !mpv) return;
    singleTapPending = false;
    if (subsOn())
    {
        lastSid = std::strtoll(obsSid.c_str(), nullptr, 10);
        mpv_set_property_string(mpv, "sid", "no");
        obsSid = "no";  // at once: the observed value follows
        flashPill(tr("Subtitles off"));
    }
    else
    {
        TrackList t = readTracks();
        int64_t want = -1;
        for (size_t i = 1; i < t.sIds.size(); i++)
            if (t.sIds[i] == lastSid) want = lastSid;
        if (want < 0 && t.sIds.size() > 1) want = t.sIds[1];
        if (want < 0)
        {
            openSubtitlesPanel();
            return;
        }
        char v[24];
        std::snprintf(v, sizeof(v), "%lld", (long long)want);
        mpv_set_property_string(mpv, "sid", v);
        obsSid = v;
        size_t at = 0;
        for (size_t i = 1; i < t.sIds.size(); i++)
            if (t.sIds[i] == want) at = i;
        flashPill(std::string(tr("Subtitles")) + ": " + t.sLabels[at]);
    }
    refreshButtons();
}

void MpvView::moveFocus(int dir)
{
    pokeControls();
    for (int b = focusBtn + dir; b >= 0 && b < BTN_COUNT; b += dir)
        if (buttonAvailable(b))
        {
            focusBtn = b;
            brls::Application::getAudioPlayer()->play(brls::SOUND_FOCUS_CHANGE);
            refreshButtons();
            return;
        }
}

void MpvView::setZone(Zone z)
{
    if (zone != z)
        brls::Application::getAudioPlayer()->play(brls::SOUND_FOCUS_CHANGE);
    zone = z;
    refreshButtons();
}

void MpvView::activateButton(int b)
{
    singleTapPending = false;
    switch (b)
    {
        case BTN_PREV:     goToEpisode(-1); break;
        case BTN_NEXT:     goToEpisode(+1); break;
        case BTN_REWIND:   stepSeek(-1, false); break;
        case BTN_FORWARD:  stepSeek(+1, false); break;
        case BTN_PLAY:     onPlayPause(); break;
        case BTN_EPISODES: openEpisodesPanel(); break;
        case BTN_AUDIO:    openAudioPanel(); break;
        case BTN_SUBS:     openSubtitlesPanel(); break;
        case BTN_SETTINGS: openTrackMenu(); break;
        case BTN_LOCK:     toggleLock(); break;
        default: break;
    }
    refreshButtons();
}

namespace
{
// A one-choice list a level above the settings panel (defined below, with
// the panel's frame). `under` is hidden while it is up; onPick runs once it
// has closed, and only while `underAlive`.
void openListPanel(const std::string& title, const std::vector<std::string>& labels,
                   int current, brls::View* under, std::shared_ptr<bool> underAlive,
                   std::function<void(int)> onPick);

// A row whose value (the track name) truncates to the cell width instead of
// wrapping and overflowing the panel, and marquee-scrolls while the cell is
// focused -- same idea as the source cards' lines. OK opens the choices as a
// side list (openListPanel), not borealis' Dropdown: its RecyclerFrame broke
// and stopped scrolling on a release with dozens of dubs or subtitles.
class TrackCell : public brls::DetailCell
{
  public:
    // `under` is the settings panel this row is in, `underAlive` its flag.
    void init(const std::string& name, std::vector<std::string> values, int current,
              std::function<void(int)> onPick, brls::View* under,
              std::shared_ptr<bool> underAlive)
    {
        setText(name);
        labels   = std::move(values);
        selected = current;
        showSelected();
        auto pick = std::make_shared<std::function<void(int)>>(std::move(onPick));
        registerClickAction([this, name, pick, under, underAlive](brls::View*) {
            openListPanel(name, labels, selected, under, underAlive,
                          [this, pick, underAlive](int i) {
                              if (!*underAlive || i < 0 || i >= (int)labels.size()) return;
                              selected = i;
                              showSelected();
                              (*pick)(i);
                          });
            return true;
        });
    }

    TrackCell()
    {
        // The value label ships with shrink=0, so a long track name forced its
        // full content width -- overflowing the 720-wide dialog and spilling left
        // over the title. Let the VALUE shrink (and truncate) while the TITLE
        // holds its width, so the row fits and onLayout clips the value with an
        // ellipsis. It marquees on focus (below). The strings are also clamped in
        // openTrackMenu as a floor.
        title->setShrink(0.0f);
        detail->setSingleLine(true);
        detail->setShrink(1.0f);
        // No cap of its own: the row's width is the limit (the panel's).
        detail->setMaxWidth(2000.0f);
        // The same right edge as the stepper rows' values (their chevron room).
        detail->setMarginRight(30.0f);
        // Left-align is REQUIRED for the marquee: Label::setAnimated is a no-op
        // unless the alignment is LEFT. It also gives the natural "start...end"
        // truncation. (The value was right-aligned by default.)
        detail->setHorizontalAlign(brls::HorizontalAlign::LEFT);
    }
    void onFocusGained() override
    {
        brls::DetailCell::onFocusGained();
        detail->setAnimated(true);
    }
    void onFocusLost() override
    {
        brls::DetailCell::onFocusLost();
        detail->setAnimated(false);
    }

  private:
    void showSelected()
    {
        bool ok = selected >= 0 && selected < (int)labels.size();
        setDetailText(ok ? labels[(size_t)selected] : "");
        setDetailTextColor(theme::accentText());
    }
    std::vector<std::string> labels;
    int selected = 0;
};

using player_ui::StepperCell;

// The settings panel's own activity. Translucent, so borealis keeps drawing the
// player underneath -- which is the whole point of a side panel: the picture
// stays on screen while you change what is drawn over it. (PlayerActivity is
// opaque, so the stack drawn is exactly those two; the panel's nanovg calls
// flush after MpvView::draw has rendered mpv, so they land on top of the video
// rather than under it.)
class PlayerSettingsActivity : public brls::Activity
{
  public:
    PlayerSettingsActivity(brls::View* content, std::function<void()> onGone)
        : content(content), onGone(std::move(onGone))
    {
    }
    ~PlayerSettingsActivity() override
    {
        if (onGone) onGone();
    }
    bool isTranslucent() override { return true; }
    brls::View* createContentView() override { return content; }

  private:
    brls::View* content;
    std::function<void()> onGone;
};

// How wide the panel is, in the logical space borealis lays out in: about half
// the screen. At a fixed 560 a track name beside "Subtitles" got ~330 px and
// most names ("RUS - Dub, Movie Dubbing [Netflix]") were cut to a stub.
float panelWidth()
{
    float w = brls::Application::contentWidth * 0.5f;
    return w < 640.0f ? 640.0f : w > 900.0f ? 900.0f : w;
}

// The subtitle delay as it is shown, everywhere it is shown. Two decimals, so a
// 0.1 step off a preset reads as "+0.10 s" rather than being rounded away into
// the nearest preset -- which is what the old dropdown did.
std::string subDelayText(double d)
{
    if (d == 0.0) return tr("None");
    char b[32];
    std::snprintf(b, sizeof(b), "%+.2f s", d);
    return b;
}

// A section heading inside the panel: the label in the accent, over a hairline.
// brls::Header would do, but it is sized for a full-width settings list and its
// rule runs the whole way across -- too heavy repeated three times in 560px.
brls::Box* panelSection(const char* title, float marginTop)
{
    auto* box = new brls::Box();
    box->setAxis(brls::Axis::COLUMN);
    box->setMargins(marginTop, 0.0f, 6.0f, 0.0f);

    auto* l = new brls::Label();
    l->setText(title);
    l->setFontSize(17.0f);
    l->setTextColor(theme::accentText());
    l->setMarginBottom(6.0f);
    box->addView(l);

    auto* rule = new brls::Box();
    rule->setHeight(1.0f);
    rule->setBackgroundColor(theme::scrim(38));
    box->addView(rule);
    return box;
}
} // namespace

// Kicks off the one subtitle-addon lookup this playback makes. Safe to call
// more than once: only the first attempt goes anywhere.
void MpvView::fetchOnlineSubs()
{
    if (onlineSubState != SubFetch::Idle) return;
    // A local .torrent has no Stremio identity, so there is nothing to ask
    // about. Left Idle: the menu tells the user why the row is empty.
    if (watch.authKey.empty() || watch.videoId.empty()) return;

    onlineSubState = SubFetch::Busy;
    // "movie" unless we were told otherwise -- a WatchInfo built before this
    // field existed, or any path that forgot it, still gets a useful answer for
    // a film, and an episode id would not resolve as a movie anyway.
    std::string type = watch.type.empty() ? "movie" : watch.type;

    auto live = this->alive;
    stremio::fetchSubtitlesAsync(
        watch.authKey, type, watch.videoId,
        [this, live](stremio::SubtitlesResult r) {
            // The player can be gone: B during the buffering wait tears the
            // view down while this is still in flight.
            if (!*live) return;
            onlineSubs     = r.subs;
            onlineSubErr   = r.error;
            onlineSubState = r.ok ? SubFetch::Done : SubFetch::Failed;
            brls::Logger::info("[player] addon subtitles: {} ({})",
                               onlineSubs.size(),
                               r.ok ? "ok" : onlineSubErr.c_str());
        });
}

// Downloads onlineSubs[index] and hands the file to mpv, selected.
void MpvView::loadOnlineSub(int index)
{
    if (index < 0 || index >= (int)onlineSubs.size() || !mpv) return;

    const stremio::Subtitle& sub = onlineSubs[index];
    std::string title = config::langLabelFor(sub.lang);
    if (title.empty()) title = tr("Subtitle");
    if (!sub.addon.empty()) title += " - " + sub.addon;

    brls::Application::notify(tr("Downloading ") + title + "...");

    auto live = this->alive;
    stremio::downloadSubtitleAsync(
        sub, [this, live, index, title, lang = sub.lang](std::string path) {
            if (!*live) return;
            if (path.empty() || !mpv)
            {
                brls::Application::notify(tr("Subtitle download failed"));
                return;
            }
            // "cached" rather than "select": picking the same subtitle twice
            // then re-selects the track already loaded instead of adding a
            // duplicate. The title and language are what the Subtitles row
            // will show for it from here on.
            const char* cmd[] = { "sub-add",      path.c_str(), "cached",
                                  title.c_str(),  lang.c_str(), nullptr };
            if (mpv_command(mpv, cmd) < 0)
            {
                brls::Application::notify(tr("Subtitle could not be loaded"));
                return;
            }
            loadedSubs.insert(index);
            brls::Application::notify(title + tr(" loaded"));
            brls::Logger::info("[player] loaded subtitle {}", path);
        });
}

// Clamps, pushes to mpv and shows the readout pill. The single point where the
// delay changes -- the menu and the L/R shortcut both come through here.
void MpvView::setSubDelay(double seconds)
{
    // Past ten seconds either way it is not a sync problem any more, it is the
    // wrong subtitle file.
    constexpr double kMax = 10.0;
    if (seconds < -kMax) seconds = -kMax;
    if (seconds > kMax) seconds = kMax;
    // Snap: the shortcut steps by 0.1 and floating point drift would otherwise
    // show up in the readout.
    subDelay = std::round(seconds * 100.0) / 100.0;

    if (mpv)
    {
        char v[24];
        std::snprintf(v, sizeof(v), "%.2f", subDelay);
        mpv_set_property_string(mpv, "sub-delay", v);
    }

    // The panel's own row while it is open -- it shows the exact figure, which
    // is the whole point of stepping by 0.1 -- and the pill otherwise.
    if (subDelaySink)
        subDelaySink(subDelay);
    else
        flashPill(tr("Subtitles  ") + subDelayText(subDelay));
}

// Steps through kSpeeds. Clamped at both ends rather than wrapping: running
// into 2x and coming out at 0.5x is never what a press meant.
bool MpvView::nudgeSpeed(int dir, bool pill)
{
    if (!mpv) return false;
    int cur   = 0;
    double bd = 1e18;
    for (size_t i = 0; i < kSpeeds.size(); i++)
    {
        double d = playSpeed > kSpeeds[i] ? playSpeed - kSpeeds[i]
                                          : kSpeeds[i] - playSpeed;
        if (d < bd) { bd = d; cur = (int)i; }
    }
    int next = cur + dir;
    if (next < 0 || next >= (int)kSpeeds.size()) return false;

    playSpeed = kSpeeds[(size_t)next];
    char v[24];
    std::snprintf(v, sizeof(v), "%.4g", playSpeed);
    mpv_set_property_string(mpv, "speed", v);
    if (pill) flashPill(tr("Speed  ") + speedLabel((size_t)next));
    return true;
}

// 10% steps, up to mpv's own ceiling (volume-max, 130 by default): past 100 it
// amplifies, which is what a quiet dub needs.
bool MpvView::nudgeVolume(int dir)
{
    if (!mpv) return false;
    double v = std::round(volume / 10.0) * 10.0 + dir * 10.0;
    if (v < 0.0) v = 0.0;
    if (v > 130.0) v = 130.0;
    if (v == volume) return false;
    volume = v;
    char s[24];
    std::snprintf(s, sizeof(s), "%.0f", volume);
    mpv_set_property_string(mpv, "volume", s);
    return true;
}

void MpvView::flashPill(const std::string& text, int ms)
{
    if (!hintPill || !pillLabel) return;
    pillLabel->setText(text);
    hintPill->setVisibility(brls::Visibility::VISIBLE);
    pillFlashActive = true;
    pillFlashUntil =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
}

// Shows the card over the last kNextCardSecs, and only when there is somewhere
// to go. obsPos/obsDur are the asynchronously observed properties -- this runs
// every frame, and mpv_get_property on this path is what once froze the render
// thread.
void MpvView::updateNextCard()
{
    if (!nextCard) return;

    double left = obsDur - obsPos;
    bool want   = ready && !ended && !switching && !hasOverlay() && isEpisodic() && hasNextEpisode()
                && obsDur > 0.0 && left > 0.0 && left <= kNextCardSecs;
    // Ride above the panel while it is up, so the two never overlap.
    if (want)
    {
        float b = controlsShown ? 250.0f : 70.0f;
        if (nextCardBottom != b)
        {
            nextCardBottom = b;
            nextCard->setPositionBottom(b);
        }
    }
    if (want == nextCardShown) return;

    nextCardShown = want;
    if (want && nextCardSub) nextCardSub->setText(nextEpisodeLabel());
    nextCard->setVisibility(want ? brls::Visibility::VISIBLE
                                 : brls::Visibility::GONE);
}

// Per frame: the sleep timer's last-minute warning, then at its time the
// video paused where it is, the progress saved, and the console to sleep.
void MpvView::updateSleepTimer()
{
    if (kSleepMinutes[g_sleepChoice] <= 0 || !ready || !mpv || ended || switching) return;
    auto now = std::chrono::steady_clock::now();
    if (!g_sleepWarned && now >= g_sleepAt - std::chrono::seconds(60))
    {
        g_sleepWarned = true;
        flashPill(tr("Sleep timer: one minute left"), 5000);
    }
    if (now < g_sleepAt) return;
    setSleepChoice(0);
    brls::Logger::info("[player] sleep timer ran out: pause and sleep");
    if (seeking) cancelSeek();
    if (!userPaused)
    {
        userPaused = true;
        mpv_set_property_string(mpv, "pause", "yes");
    }
    if (!hasOverlay()) setControlsVisible(true);
    maybePushWatchState(true);
    maybeUpdateHistory(true);
    // After this frame: the pause and the panel are drawn before it sleeps.
    brls::sync([]() { sleepConsole(); });
}

// "Season 1 · Episode 5" (or the file's name) for what "next" would open.
std::string MpvView::nextEpisodeLabel()
{
    if (watch.online.active && playlistCur >= 0 &&
        playlistCur + 1 < (int)watch.online.episodes.size())
    {
        const auto& ep = watch.online.episodes[(size_t)playlistCur + 1];
        int s = ep.season > 0 ? ep.season : watch.season;
        if (s > 0 && ep.episode > 0)
            return tr("Season ") + std::to_string(s) + " \xC2\xB7 " + tr("Episode ") +
                   std::to_string(ep.episode);
        return ep.title;
    }
    if (playlistCur >= 0 && playlistCur + 1 < (int)playlist.size())
    {
        const PlaylistItem& p = playlist[(size_t)playlistCur + 1];
        int s = 0, e = 0;
        if (release::episodeOfFile(p.path, watch.season, s, e))
            return tr("Season ") + std::to_string(s) + " \xC2\xB7 " + tr("Episode ") +
                   std::to_string(e);
        return p.label;
    }
    std::string sub = episodeLabelOf(watch.nextVideoId);
    if (sub.empty() && watch.content.tmdbId > 0 && watch.season > 0)
        sub = tr("Season ") + std::to_string(watch.season) + " \xC2\xB7 " + tr("Episode ") +
              std::to_string(watch.episode + 1);
    return sub.empty() ? tr("Up next") : sub;
}

bool MpvView::isEpisodic()
{
    return playlistEpisodic || watch.episode > 0 || !watch.nextVideoId.empty() ||
           !watch.prevVideoId.empty();
}

bool MpvView::hasNextEpisode()
{
    if (playlistCur >= 0 && playlistCur + 1 < (int)playlist.size()) return true;
    return !watch.nextVideoId.empty();
}

bool MpvView::hasPrevEpisode()
{
    if (playlistCur > 0) return true;
    if (watch.content.tmdbId > 0) return watch.season > 0 && watch.episode > 1;
    return !watch.prevVideoId.empty();
}

// Previous / next: the neighbouring file of the torrent when it has them,
// otherwise the episode through the catalog or the Stremio series.
void MpvView::goToEpisode(int dir)
{
    if (ended || switching) return;
    if (playlistCur >= 0)
    {
        int j = playlistCur + dir;
        if (j >= 0 && j < (int)playlist.size())
        {
            playPlaylistItem(j);
            return;
        }
    }
    if (dir > 0)
    {
        goToNextEpisode();
        return;
    }
    if (!hasPrevEpisode()) return;

    switching     = true;  // the EOF handler must not pop under the pops below
    nextCardShown = false;
    if (nextCard) nextCard->setVisibility(brls::Visibility::GONE);

    if (watch.content.tmdbId > 0)
    {
        content::Item item = watch.content;
        int season = watch.season, episode = watch.episode - 1;
        int pops   = watch.nextPop;
        brls::Logger::info("[player] previous episode -> S{}E{} (pop {})", season, episode,
                           pops);
        brls::sync([act = getParentActivity(), pops, item, season, episode]() {
            popPlayerThen(act, pops, [item, season, episode]() {
                openNextEpisode(item, season, episode);
            });
        });
        return;
    }

    std::string authKey = watch.authKey, series = watch.itemId, prev = watch.prevVideoId;
    PlayerArt showArt   = art;
    int pops            = watch.endPop;
    brls::Logger::info("[player] previous episode -> {} (pop {})", prev, pops);
    brls::sync([act = getParentActivity(), pops, authKey, series, prev, showArt]() {
        popPlayerThen(act, pops, [authKey, series, prev, showArt]() {
            openEpisodeById(authKey, series, prev, showArt);
        });
    });
}

// Leaves the player and opens the next episode's sources. Everything it needs
// is copied out first: popping frees this view long before the push happens.
void MpvView::goToNextEpisode()
{
    if (ended || switching || watch.nextVideoId.empty()) return;
    // Also stops the EOF handler from popping underneath us if the file runs
    // out while the pops are in flight.
    switching = true;
    nextCardShown = false;
    if (nextCard) nextCard->setVisibility(brls::Visibility::GONE);

    std::string authKey = watch.authKey;
    std::string series  = watch.itemId;
    std::string next    = watch.nextVideoId;
    PlayerArt showArt   = art;
    int pops            = watch.endPop;
    if (watch.content.tmdbId > 0) pops = watch.nextPop;

    // A catalog title: the next episode comes from the library -- the same
    // season pack when the last one came from one, else its sources screen.
    if (watch.content.tmdbId > 0)
    {
        content::Item item = watch.content;
        int season = watch.season, episode = watch.episode + 1;
        brls::Logger::info("[player] next episode -> S{}E{} (pop {})", season, episode, pops);
        brls::sync([act = getParentActivity(), pops, item, season, episode]() {
            popPlayerThen(act, pops, [item, season, episode]() {
                openNextEpisode(item, season, episode);
            });
        });
        return;
    }

    brls::Logger::info("[player] next episode -> {} (pop {})", next, pops);
    // Deferred: we are inside draw()'s update pass (or a tap handler), and
    // popping -- which frees this view -- mid-draw is not safe.
    brls::sync([act = getParentActivity(), pops, authKey, series, next, showArt]() {
        popPlayerThen(act, pops, [authKey, series, next, showArt]() {
            openEpisodeById(authKey, series, next, showArt);
        });
    });
}

// Every file of the torrent -> the episode list: its videos in natural order
// (samples dropped), and which one is playing. Fewer than two leaves none.
void MpvView::setPlaylistFiles(const std::vector<PlaylistItem>& files)
{
    // What plays when no file was named: the engine's pick, the largest file.
    int playing = currentFileIndex;
    if (playing < 0)
    {
        int64_t best = -1;
        for (const auto& f : files)
            if (f.length > best) { best = f.length; playing = f.fileIndex; }
    }

    std::vector<VideoFile> in;
    for (const auto& f : files)
    {
        std::string low = f.path;
        for (auto& c : low) c = (char)std::tolower((unsigned char)c);
        if (low.find("sample") != std::string::npos && f.fileIndex != playing) continue;
        VideoFile v;
        v.index  = f.fileIndex;
        v.path   = f.path;
        v.length = f.length;
        in.push_back(v);
    }
    std::vector<VideoFile> vids = videoFilesOf(in);

    playlist.clear();
    playlistCur      = -1;
    playlistEpisodic = false;
    if (vids.size() >= 2)
    {
        int eps = 0;
        for (const auto& v : vids)
        {
            PlaylistItem p;
            p.fileIndex = v.index;
            p.label     = v.name;
            p.path      = v.path;
            p.length    = v.length;
            if (v.index == playing) playlistCur = (int)playlist.size();
            int s = 0, e = 0;
            if (release::episodeOfFile(v.path, watch.season, s, e)) eps++;
            playlist.push_back(p);
        }
        playlistEpisodic = eps >= 2;
        brls::Logger::info("[player] {} videos in the torrent, playing #{}{}",
                           playlist.size(), playlistCur,
                           playlistEpisodic ? " (episodes)" : "");
    }

    if (barSubtitle && playlistCur >= 0)
    {
        barSubtitle->setText(playlist[(size_t)playlistCur].label);
        barSubtitle->setVisibility(brls::Visibility::VISIBLE);
    }
    refreshButtons();
}

void MpvView::fetchTorrServerPlaylist(const std::string& link)
{
    auto live        = this->alive;
    std::string base = torrserver::base();
    brls::async([this, live, base, link]() {
        std::vector<PlaylistItem> items;
        for (const auto& f : torrserver::listFiles(base, link))
        {
            PlaylistItem p;
            p.fileIndex = f.index;
            p.path      = f.path;
            p.length    = f.length;
            items.push_back(p);
        }
        brls::sync([this, live, items]() {
            if (!*live) return;
            setPlaylistFiles(items);
        });
    });
}

// Plays another file of the same torrent: the player is replaced by a fresh
// one on that file, at the same depth in the stack (so B and the end of the
// episode still return where they did). The watch context follows the file:
// which episode it is, by its name.
void MpvView::playPlaylistItem(int i)
{
    if (i < 0 || i >= (int)playlist.size() || i == playlistCur || ended || switching) return;

    if (watch.online.active && i < (int)watch.online.episodes.size())
    {
        const PlayerOnlineEpisode ep = watch.online.episodes[(size_t)i];
        switching     = true;
        nextCardShown = false;
        if (nextCard) nextCard->setVisibility(brls::Visibility::GONE);

        auto launchEp = [this, i](const PlayerOnlineEpisode& resolvedEp) {
            const auto& cfg = config::get();
            std::string chosenLabel;
            std::string chosenUrl;
            if (!resolvedEp.qualities.empty())
            {
                std::vector<online::OnlineQuality> qs;
                for (const auto& q : resolvedEp.qualities)
                    qs.push_back({ q.label, q.url, q.height });
                int qIdx = online::pickBestQualityIndex(qs, cfg.onlinePreferQuality, cfg.hide4k);
                if (qIdx >= 0 && qIdx < (int)qs.size())
                {
                    chosenLabel = qs[(size_t)qIdx].label;
                    chosenUrl   = qs[(size_t)qIdx].url;
                }
            }
            if (chosenUrl.empty()) chosenUrl = resolvedEp.url;

            int s = resolvedEp.season > 0 ? resolvedEp.season : watch.season;
            int e = resolvedEp.episode;
            PlayHint h = episodeHint(watch.content, s, e, watch.nextPop);
            WatchInfo w = h.watch;
            w.endPop    = watch.endPop;
            w.resumeSec = 0.0;
            w.online    = watch.online;
            w.online.currentEpisodeIdx = i;
            w.online.currentQuality    = chosenLabel;
            if (!resolvedEp.qualities.empty()) w.online.qualities = resolvedEp.qualities;
            if (!resolvedEp.subtitles.empty()) w.online.subtitles = resolvedEp.subtitles;
            if (!resolvedEp.headers.empty()) w.online.httpHeaders = resolvedEp.headers;
            if (i + 1 < (int)w.online.episodes.size())
            {
                const auto& nx = w.online.episodes[(size_t)(i + 1)];
                int ns = nx.season > 0 ? nx.season : s;
                if (nx.episode > 0)
                    w.nextVideoId = watch.content.key() + ":" + std::to_string(ns) + ":" +
                                    std::to_string(nx.episode);
            }

            PlayerArt a      = art;
            std::string t    = h.title;
            brls::sync([act = getParentActivity(), chosenUrl, a, t, w]() {
                popPlayerThen(act, 1, [chosenUrl, a, t, w]() {
                    startPlaybackPrompt(chosenUrl, a, t, -1, w, "Online");
                });
            });
        };

        if (ep.isCall)
        {
            flashPill(tr("Fetching stream link..."), 5000);
            online::OnlineEntry hint;
            hint.season    = ep.season > 0 ? ep.season : watch.season;
            hint.episode   = ep.episode;
            hint.voiceName = !ep.voiceName.empty() ? ep.voiceName : watch.online.voiceName;
            hint.title     = ep.title;
            hint.url       = ep.url;
            auto live = this->alive;
            online::resolveCallAsync(watch.online.pluginId, ep.url, hint,
                                     [this, live, ep, launchEp](online::ResolveResult rr) {
                                         if (!*live) return;
                                         if (!rr.ok)
                                         {
                                             switching = false;
                                             flashPill(tr("Failed: ") + rr.error, 3000);
                                             return;
                                         }
                                         PlayerOnlineEpisode resolved = ep;
                                         resolved.isCall              = false;
                                         resolved.url                 = rr.entry.url;
                                         resolved.qualities.clear();
                                         for (const auto& q : rr.entry.qualities)
                                             resolved.qualities.push_back({ q.label, q.url, q.height });
                                         resolved.subtitles.clear();
                                         for (const auto& s : rr.entry.subtitles)
                                             resolved.subtitles.push_back({ s.label, s.lang, s.url });
                                         if (!rr.entry.headers.empty()) resolved.headers = rr.entry.headers;
                                         launchEp(resolved);
                                     });
        }
        else
        {
            launchEp(ep);
        }
        return;
    }

    const PlaylistItem f = playlist[(size_t)i];

    // The same source: a magnet reopens from the metadata the engine kept when
    // it first resolved it (torrent_set_meta_cache), so this costs no fetch,
    // and the history stays keyed on the one source for every episode.
    std::string src = currentSource;

    WatchInfo w = watch;
    w.resumeSec = 0.0;
    w.prevVideoId.clear();
    w.nextVideoId.clear();
    std::string title = f.label;
    w.displayTitle    = f.label;

    int s = 0, e = 0;
    bool ep = release::episodeOfFile(f.path, watch.season, s, e);
    // Whether the torrent also has (s, e + d): the Stremio ids of the
    // neighbours are only made up when there is a file to back them.
    auto packHas = [this](int season, int episode) {
        for (const auto& p : playlist)
        {
            int ps = 0, pe = 0;
            if (release::episodeOfFile(p.path, watch.season, ps, pe) && ps == season &&
                pe == episode)
                return true;
        }
        return false;
    };

    if (ep && watch.content.tmdbId > 0 && watch.content.isSeries())
    {
        PlayHint h = episodeHint(watch.content, s, e, watch.nextPop);
        w          = h.watch;
        w.endPop   = watch.endPop;
        title      = h.title;
    }
    else if (ep && !watch.itemId.empty() && watch.type == "series")
    {
        auto vid  = [&](int ep2) {
            return watch.itemId + ":" + std::to_string(s) + ":" + std::to_string(ep2);
        };
        w.videoId = vid(e);
        if (packHas(s, e + 1)) w.nextVideoId = vid(e + 1);
        if (e > 1 && packHas(s, e - 1)) w.prevVideoId = vid(e - 1);
        title          = tr("Season ") + std::to_string(s) + " \xC2\xB7 " + tr("Episode ") +
                         std::to_string(e);
        w.displayTitle = title;
    }
    else
    {
        // Not an episode we can name (an extra, a sample, a file of a film's
        // torrent): it plays as a plain file, tracked by source and file
        // index in the history. Keeping the previous episode's identity
        // wrote this file's position over that episode's progress, in the
        // library and on the Stremio account, and offered to resume it here.
        w.itemId.clear();
        w.videoId.clear();
        w.type.clear();
        w.content = content::Item();
        w.season  = 0;
        w.episode = 0;
    }

    switching     = true;  // the EOF handler must not pop under the swap
    nextCardShown = false;
    if (nextCard) nextCard->setVisibility(brls::Visibility::GONE);

    PlayerArt a      = art;
    std::string type = currentSourceType;
    int idx          = f.fileIndex;
    brls::Logger::info("[player] episode list -> file {} ({})", idx, f.label);
    brls::sync([act = getParentActivity(), src, a, title, idx, w, type]() {
        popPlayerThen(act, 1, [src, a, title, idx, w, type]() {
            startPlaybackPrompt(src, a, title, idx, w, type);
        });
    });
}

void MpvView::updatePill()
{
    if (!pillFlashActive) return;
    if (std::chrono::steady_clock::now() < pillFlashUntil) return;
    pillFlashActive = false;
    if (hintPill) hintPill->setVisibility(brls::Visibility::GONE);
}

// Walks mpv's track-list once, splitting audio and subtitle tracks and noting
// which is selected. Subtitles get an "Off" entry first so the one selector
// both switches and disables them.
MpvView::TrackList MpvView::readTracks()
{
    TrackList t;
    t.sLabels = { tr("Off") };
    t.sIds    = { -1 };
    if (!mpv) return t;

    // Human label for a track: uppercased language, then its title, else "Track N".
    auto label = [](const std::string& lang, const std::string& title, int64_t id) {
        std::string s = lang;
        for (auto& c : s) c = (char)std::toupper((unsigned char)c);
        // A title that only repeats the language ("rus" / "Russian") adds
        // nothing but width.
        std::string tl, ll = config::langLabelFor(lang), lc;
        for (char c : title) tl += (char)std::tolower((unsigned char)c);
        for (auto& c : ll) c = (char)std::tolower((unsigned char)c);
        for (char c : lang) lc += (char)std::tolower((unsigned char)c);
        bool same = !lang.empty() && (tl == ll || tl == lc);
        if (!title.empty() && !same) s += (s.empty() ? "" : " - ") + title;
        if (s.empty()) s = tr("Track ") + std::to_string(id);
        return s;  // full name kept: the cell truncates/marquees it
    };

    mpv_node node;
    if (mpv_get_property(mpv, "track-list", MPV_FORMAT_NODE, &node) < 0) return t;
    if (node.format == MPV_FORMAT_NODE_ARRAY && node.u.list)
        for (int i = 0; i < node.u.list->num; i++)
        {
            mpv_node& tn = node.u.list->values[i];
            if (tn.format != MPV_FORMAT_NODE_MAP || !tn.u.list) continue;

            std::string type, lang, title;
            int64_t id = 0;
            bool sel   = false;
            for (int k = 0; k < tn.u.list->num; k++)
            {
                const char* key = tn.u.list->keys[k];
                mpv_node& v     = tn.u.list->values[k];
                if (!std::strcmp(key, "type") && v.format == MPV_FORMAT_STRING)
                    type = v.u.string;
                else if (!std::strcmp(key, "id") && v.format == MPV_FORMAT_INT64)
                    id = v.u.int64;
                else if (!std::strcmp(key, "lang") && v.format == MPV_FORMAT_STRING)
                    lang = v.u.string;
                else if (!std::strcmp(key, "title") && v.format == MPV_FORMAT_STRING)
                    title = v.u.string;
                else if (!std::strcmp(key, "selected") && v.format == MPV_FORMAT_FLAG)
                    sel = v.u.flag;
            }

            if (type == "audio")
            {
                if (sel) t.aCur = (int)t.aIds.size();
                t.aLabels.push_back(label(lang, title, id));
                t.aIds.push_back(id);
            }
            else if (type == "sub")
            {
                if (sel) t.sCur = (int)t.sIds.size();
                t.sLabels.push_back(label(lang, title, id));
                t.sIds.push_back(id);
            }
        }
    mpv_free_node_contents(&node);
    return t;
}

// ---- subtitles: one list, wherever they come from --------------------------
// The tracks muxed into the file and the ones the account's Stremio subtitle
// addons offer are the same choice to whoever is watching, so they are one
// list. What differs is only what picking costs: an mpv track switches
// instantly, an addon entry is fetched first (loadOnlineSub) and then joins
// the track list -- which is why a loaded one is skipped in the addon section
// rather than being listed twice.
void MpvView::subtitleChoices(const TrackList& t, std::vector<SubPick>& picks,
                              std::vector<std::string>& labels, int& cur)
{
    constexpr int64_t kNoteSid = -2;
    picks.clear();
    labels.clear();
    cur = 0;

    for (size_t i = 0; i < t.sIds.size(); i++)
    {
        picks.push_back({ t.sIds[i], -1 });
        labels.push_back(t.sLabels[i]);
        if ((int)i == t.sCur) cur = (int)labels.size() - 1;
    }

    // The addon ones we have not pulled yet. A loaded one is already an mpv
    // track above, carrying the title and language sub-add was given.
    for (size_t i = 0; i < onlineSubs.size(); i++)
    {
        if (loadedSubs.count((int)i)) continue;
        std::string l = config::langLabelFor(onlineSubs[i].lang);
        if (l.empty()) l = tr("Unknown");
        if (!onlineSubs[i].addon.empty()) l += " - " + onlineSubs[i].addon;
        picks.push_back({ -1, (int)i });
        labels.push_back(l);
    }

    // A last, inert entry when the lookup has something to say for itself.
    // Picking it does nothing -- it is there so an empty-looking list is
    // explained rather than just empty.
    const char* note = nullptr;
    if (watch.authKey.empty() || watch.videoId.empty())
        note = nullptr;  // local torrent: no addons were ever in play
    else if (onlineSubState == SubFetch::Busy || onlineSubState == SubFetch::Idle)
        note = tr("Searching addons...");
    else if (onlineSubState == SubFetch::Failed)
        note = tr("Addons unavailable");
    if (note)
    {
        picks.push_back({ kNoteSid, -1 });
        labels.push_back(note);
    }
}

void MpvView::applySubPick(const SubPick& p)
{
    if (!mpv || p.sid == -2) return;  // the status entry: not a choice
    if (p.sub >= 0)
    {
        loadOnlineSub(p.sub);
        return;
    }
    if (p.sid < 0)
    {
        mpv_set_property_string(mpv, "sid", "no");
        return;
    }
    char v[24];
    std::snprintf(v, sizeof(v), "%lld", (long long)p.sid);
    mpv_set_property_string(mpv, "sid", v);
}

namespace
{
const std::vector<std::string>& videoSizeLabels()
{
    static const std::vector<std::string> l = { tr("Default"), tr("Fill the screen"),
                                                tr("Stretch"), tr("Zoom 115%"),
                                                tr("Zoom 130%") };
    return l;
}

// The side panel's frame: the clear rest of the screen (a tap there closes
// it), the panel itself with its title, and a scrolling column for the rows.
// B closes it from anywhere inside.
brls::Box* sidePanel(const std::string& titleText, brls::Box* content,
                     brls::Box*& panelOut, float width)
{
    auto* root = new brls::Box();
    root->setAxis(brls::Axis::ROW);
    root->setJustifyContent(brls::JustifyContent::FLEX_END);
    root->setGrow(1.0f);

    auto* rest = new brls::Box();
    rest->setGrow(1.0f);
    rest->setHeightPercentage(100.0f);
    rest->addGestureRecognizer(new brls::TapGestureRecognizer(
        rest, []() { brls::Application::popActivity(); }));
    root->addView(rest);

    auto* panel = new brls::Box();
    panel->setAxis(brls::Axis::COLUMN);
    panel->setWidth(width);
    panel->setHeightPercentage(100.0f);
    panel->setPadding(40.0f, 32.0f, 24.0f, 32.0f);
    // Near-opaque: this sits over moving video, and anything lighter makes
    // every label fight the frame behind it.
    panel->setBackgroundColor(theme::isLight() ? nvgRGBA(246, 246, 250, 242)
                                               : nvgRGBA(18, 18, 22, 238));
    root->addView(panel);

    panel->registerAction(
        tr("Close"), brls::BUTTON_B,
        [](brls::View*) {
            brls::Application::popActivity();
            return true;
        },
        false, false, brls::SOUND_BACK);
    // Absorb D-pad left/right on non-stepper rows (e.g. "Reset all") so
    // background player actions never see them.
    panel->registerAction("", brls::BUTTON_LEFT, [](brls::View*) { return true; }, true, true,
                          brls::SOUND_NONE);
    panel->registerAction("", brls::BUTTON_RIGHT, [](brls::View*) { return true; }, true, true,
                          brls::SOUND_NONE);

    auto* title = new brls::Label();
    title->setText(titleText);
    title->setFontSize(28.0f);
    title->setTextColor(theme::text());
    // Room under it: a scrolled list's rows stop short of the title.
    title->setMarginBottom(14.0f);
    panel->addView(title);

    auto* scroll = new brls::ScrollingFrame();
    scroll->setGrow(1.0f);
    // CENTERED, like every other list in the app: one cell per press.
    scroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    content->setAxis(brls::Axis::COLUMN);
    scroll->setContentView(content);
    panel->addView(scroll);
    panelOut = panel;
    return root;
}

// The rows of a one-choice list: the current one marked, `details` beside
// each. OK on a row closes the list, then hands its index to onPick.
void fillChoiceList(brls::Box* content, const std::vector<std::string>& labels,
                    const std::vector<std::string>& details, int current,
                    std::function<void(int)> onPick)
{
    // Opens on the current choice: borealis focuses a box's last focused child
    // first and keeps it up to date as the cursor moves -- which is also what
    // the CENTERED scroll follows. (A box that always named the current row
    // pinned the list on it while the cursor walked off the screen.)
    auto pick = std::make_shared<std::function<void(int)>>(std::move(onPick));
    for (size_t i = 0; i < labels.size(); i++)
    {
        auto* cell = new brls::DetailCell();
        cell->title->setSingleLine(true);
        cell->setText(((int)i == current ? "\xE2\x97\x8F  " : "     ") + labels[i]);
        if ((int)i == current) cell->setTextColor(theme::accentText());
        std::string d = i < details.size() ? details[i] : "";
        cell->setDetailText(d);
        cell->setDetailTextColor(theme::textMuted());
        // An empty detail label still claims its width and cuts the title.
        if (d.empty()) cell->detail->setVisibility(brls::Visibility::GONE);
        int idx = (int)i;
        cell->registerClickAction([pick, idx](brls::View*) {
            auto p = pick;  // the pop frees the cell, and this lambda with it
            brls::Application::popActivity(brls::TransitionAnimation::FADE,
                                           [p, idx]() { (*p)(idx); });
            return true;
        });
        content->addView(cell);
        if ((int)i == current) content->setLastFocusedView(cell);
    }
    if (labels.empty())
    {
        auto* cell = new brls::DetailCell();
        cell->setText(tr("None"));
        cell->setFocusable(true);
        content->addView(cell);
    }
}

void openListPanel(const std::string& title, const std::vector<std::string>& labels,
                   int current, brls::View* under, std::shared_ptr<bool> underAlive,
                   std::function<void(int)> onPick)
{
    brls::Box* panel = nullptr;
    auto* content    = new brls::Box();
    auto* root       = sidePanel(title, content, panel, panelWidth());
    fillChoiceList(content, labels, {}, current, std::move(onPick));

    // Same place as the settings panel under it, which is translucent too:
    // hidden, or its rows show through (as for the picture rows).
    under->setVisibility(brls::Visibility::INVISIBLE);
    brls::Application::pushActivity(new PlayerSettingsActivity(root, [under, underAlive]() {
        if (*underAlive) under->setVisibility(brls::Visibility::VISIBLE);
    }));
}
} // namespace

void MpvView::applyVideoSize(int mode)
{
    if (!mpv) return;
    videoSize = mode;
    // Back to neutral first, then the one change the mode is.
    mpv_set_property_string(mpv, "panscan", "0");
    mpv_set_property_string(mpv, "video-zoom", "0");
    mpv_set_property_string(mpv, "video-aspect-override", "no");
    switch (mode)
    {
        case 1:  // fill: crop the bars away
            mpv_set_property_string(mpv, "panscan", "1.0");
            break;
        case 2:  // stretch: the picture takes the screen's own shape
            mpv_set_property_string(mpv, "video-aspect-override", "16:9");
            break;
        case 3:  // video-zoom is log2 of the scale
            mpv_set_property_string(mpv, "video-zoom", "0.2016");
            break;
        case 4:
            mpv_set_property_string(mpv, "video-zoom", "0.3785");
            break;
        default:
            break;
    }
}

void MpvView::openChoicePanel(const std::string& titleText,
                              const std::vector<std::string>& labels,
                              const std::vector<std::string>& details, int current,
                              std::function<void(int)> onPick)
{
    if (hasOverlay()) return;
    singleTapPending = false;
    if (seeking) cancelSeek();
    controlsBeforePanel = controlsShown;
    setControlsVisible(false);
    overlayDepth++;

    brls::Box* panel = nullptr;
    auto* content    = new brls::Box();
    auto* root       = sidePanel(titleText, content, panel, panelWidth());
    fillChoiceList(content, labels, details, current, std::move(onPick));

    auto liveFlag = this->alive;
    brls::Application::pushActivity(new PlayerSettingsActivity(root, [this, liveFlag]() {
        if (!*liveFlag) return;
        if (overlayDepth > 0) overlayDepth--;
        if (controlsBeforePanel) setControlsVisible(true);
    }));
}

void MpvView::openAudioPanel()
{
    if (!ready || !mpv) return;
    TrackList t = readTracks();
    std::vector<int64_t> ids = t.aIds;
    auto live = this->alive;
    openChoicePanel(tr("Audio track"), t.aLabels, {}, t.aCur, [this, live, ids](int sel) {
        if (!*live || !mpv || sel < 0 || sel >= (int)ids.size()) return;
        char v[24];
        std::snprintf(v, sizeof(v), "%lld", (long long)ids[(size_t)sel]);
        mpv_set_property_string(mpv, "aid", v);
    });
}

void MpvView::openSubtitlesPanel()
{
    if (!ready || !mpv) return;
    TrackList t = readTracks();
    std::vector<SubPick> picks;
    std::vector<std::string> labels;
    int cur = 0;
    subtitleChoices(t, picks, labels, cur);
    auto live = this->alive;
    openChoicePanel(tr("Subtitles"), labels, {}, cur, [this, live, picks](int sel) {
        if (!*live || sel < 0 || sel >= (int)picks.size()) return;
        applySubPick(picks[(size_t)sel]);
    });
}

void MpvView::openEpisodesPanel()
{
    if (!ready || playlist.size() < 2) return;
    std::vector<std::string> labels, details;

    if (watch.online.active && watch.online.episodes.size() == playlist.size())
    {
        library::Entry lib;
        bool haveLib = library::find(watch.content.key(), lib);
        for (size_t i = 0; i < playlist.size(); i++)
        {
            const auto& ep = watch.online.episodes[i];
            std::string l = ep.episode > 0
                                ? (tr("Episode ") + std::to_string(ep.episode) +
                                   (ep.title.empty() || ep.title == tr("Episode ") + std::to_string(ep.episode)
                                        ? ""
                                        : (" \xC2\xB7 " + ep.title)))
                                : playlist[i].label;
            labels.push_back(l);
            std::string d;
            if ((int)i == playlistCur)
                d = tr("Now playing");
            else if (haveLib && ep.episode > 0)
            {
                int s = ep.season > 0 ? ep.season : watch.season;
                if (const library::EpisodeProgress* p = lib.episode(s, ep.episode))
                {
                    if (p->done)
                        d = tr("Watched");
                    else if (p->pos >= 15.0)
                        d = fmtTime(p->pos);
                }
            }
            details.push_back(d);
        }
        auto live = this->alive;
        openChoicePanel(tr("Episodes"), labels, details, playlistCur, [this, live](int sel) {
            if (!*live) return;
            playPlaylistItem(sel);
        });
        return;
    }

    // "Episode 16 · April in Quahog" rather than the file's name: in a pack
    // every name starts with the same "Family.Guy.S08...", and that was all
    // the row had room for. A pack of several seasons says which one.
    std::vector<int> seasons(playlist.size(), 0), episodes(playlist.size(), 0);
    int firstSeason = 0;
    bool manySeasons = false;
    for (size_t i = 0; i < playlist.size(); i++)
    {
        int s = 0, e = 0;
        if (!release::episodeOfFile(playlist[i].path, watch.season, s, e)) continue;
        seasons[i]  = s;
        episodes[i] = e;
        if (firstSeason == 0) firstSeason = s;
        else if (s != firstSeason) manySeasons = true;
    }

    for (size_t i = 0; i < playlist.size(); i++)
    {
        const PlaylistItem& p = playlist[i];
        std::string name = release::episodeTitleOfFile(p.path);
        std::string l;
        if (episodes[i] > 0)
        {
            if (manySeasons)
            {
                char se[24];
                std::snprintf(se, sizeof(se), "S%02dE%02d", seasons[i], episodes[i]);
                l = se;
            }
            else
                l = tr("Episode ") + std::to_string(episodes[i]);
            if (!name.empty()) l += " \xC2\xB7 " + name;
        }
        else
            l = name.empty() ? p.label : name;
        labels.push_back(l);
        // Where each one stands, from the watch history: done, or where it
        // was left.
        std::string d;
        if ((int)i == playlistCur)
            d = tr("Now playing");
        else
        {
            history::Item h;
            // By source and file only: matching the playing episode's
            // videoId too gave every unplayed file its progress.
            if (history::find(currentSource, p.fileIndex, "", h))
            {
                if (h.completed)
                    d = tr("Watched");
                else if (h.positionSec >= 15.0)
                    d = fmtTime(h.positionSec);
            }
        }
        details.push_back(d);
    }
    auto live = this->alive;
    openChoicePanel(tr("Episodes"), labels, details, playlistCur, [this, live](int sel) {
        if (!*live) return;
        playPlaylistItem(sel);
    });
}

void MpvView::openTrackMenu()
{
    if (!ready || !mpv || hasOverlay())
        return;

    // Playback is deliberately NOT paused here. The panel leaves the picture
    // on screen, and every control in it -- the subtitle timing above all --
    // can only be judged against moving video. The control panel does come
    // down, though: it would be clutter over the very frame this exists to
    // let you watch.
    singleTapPending = false;
    if (seeking) cancelSeek();
    controlsBeforePanel = controlsShown;
    setControlsVisible(false);
    overlayDepth++;

    TrackList tracks = readTracks();

    brls::Box* panel   = nullptr;
    auto* content      = new brls::Box();
    auto* root         = sidePanel(tr("Playback"), content, panel, panelWidth());
    // Lets the lists a level above (tracks, picture) know this one is gone
    // (both close at once when the player leaves).
    auto panelAlive = std::make_shared<bool>(true);

    // The index whose value sits closest to `x`: these are doubles read back from
    // mpv, so matching them by equality would fail on the first rounding.
    auto nearest = [](const std::vector<double>& v, double x) {
        int best   = 0;
        double bd  = 1e18;
        for (size_t i = 0; i < v.size(); i++)
        {
            double d = x > v[i] ? x - v[i] : v[i] - x;
            if (d < bd) { bd = d; best = (int)i; }
        }
        return best;
    };
    // Reads a double property, falling back to 1.0 -- the neutral value for both
    // of the ones below.
    auto getScale = [this](const char* prop) {
        double d = 1.0;
        mpv_get_property(mpv, prop, MPV_FORMAT_DOUBLE, &d);
        return d;
    };
    auto setScale = [this](const char* prop, double value) {
        char v[24];
        std::snprintf(v, sizeof(v), "%.4g", value);
        mpv_set_property_string(mpv, prop, v);
    };

    // What is set now, read once: the rows step from here.
    playSpeed = getScale("speed");
    {
        double v = 100.0;
        mpv_get_property(mpv, "volume", MPV_FORMAT_DOUBLE, &v);
        volume = v;
    }
    auto pct = [](double v) {
        char b[16];
        std::snprintf(b, sizeof(b), "%.0f%%", v);
        return std::string(b);
    };

    content->addView(panelSection(tr("AUDIO"), 8.0f));

    // Always show the track, even when there is only one -- it tells you what
    // is playing (language/title).
    if (!tracks.aLabels.empty())
    {
        auto* a = new TrackCell();
        std::vector<int64_t> aIds = tracks.aIds;
        a->init(tr("Track"), tracks.aLabels, tracks.aCur, [this, aIds](int sel) {
            char v[24];
            std::snprintf(v, sizeof(v), "%lld", (long long)aIds[sel]);
            mpv_set_property_string(mpv, "aid", v);
        }, panel, panelAlive);
        content->addView(a);
    }

    // The steppers below: left/right change the value, OK puts a number back
    // to its default and moves a choice on to the next one.
    content->addView(new StepperCell(
        tr("Volume"), [this, pct]() { return pct(volume); },
        [this](int d) { return nudgeVolume(d); },
        [this]() {
            volume = 100.0;
            mpv_set_property_string(mpv, "volume", "100");
        }));

    content->addView(new StepperCell(
        tr("Volume leveling"),
        []() { return audioLevelingLabel(audioLevelingWanted()); },
        [this](int d) {
            int cur = audioLevelingWanted();
            int nxt = cur + d;
            if (nxt < 0 || nxt > 2) return false;
            config::get().audioLeveling = nxt;
            config::get().audioBoost    = nxt > 0;
            config::save();
            levelingApplied = nxt;
            setMpvPropAsync(mpv, "af", audioLevelingFilter(nxt));
            brls::Logger::info("[audio] volume leveling -> {}", nxt);
            return true;
        },
        [this]() {
            int nxt = (audioLevelingWanted() + 1) % 3;
            config::get().audioLeveling = nxt;
            config::get().audioBoost    = nxt > 0;
            config::save();
            levelingApplied = nxt;
            setMpvPropAsync(mpv, "af", audioLevelingFilter(nxt));
            brls::Logger::info("[audio] volume leveling -> {}", nxt);
        }));

    // Playback speed. Also on L/R in the player itself (see nudgeSpeed), which
    // steps through this same list -- hence the shared kSpeeds.
    content->addView(new StepperCell(
        tr("Speed"),
        [this, nearest]() { return speedLabel((size_t)nearest(kSpeeds, playSpeed)); },
        [this](int d) { return nudgeSpeed(d, false); },
        [this, setScale]() {
            playSpeed = 1.0;
            setScale("speed", 1.0);
        }));

    content->addView(panelSection(tr("VIDEO"), 18.0f));

    if (watch.online.active && watch.online.qualities.size() > 1)
    {
        std::vector<std::string> qLabels;
        int qCur = 0;
        for (size_t i = 0; i < watch.online.qualities.size(); i++)
        {
            qLabels.push_back(watch.online.qualities[i].label);
            if (watch.online.qualities[i].label == watch.online.currentQuality) qCur = (int)i;
        }
        auto* qCell = new TrackCell();
        qCell->init(tr("Quality"), qLabels, qCur, [this](int sel) {
            switchOnlineQuality(sel);
        }, panel, panelAlive);
        content->addView(qCell);
    }

    // Video size (Lampa's "Размер видео"): how the picture meets the screen.
    content->addView(new StepperCell(
        tr("Video size"), [this]() { return videoSizeLabels()[(size_t)videoSize]; },
        [this](int d) {
            int n = videoSize + d;
            if (n < 0 || n >= (int)videoSizeLabels().size()) return false;
            applyVideoSize(n);
            return true;
        }));

    // Live hardware decoding toggle: lets users immediately test/switch to
    // software decode on problematic HEVC streams without leaving the player.
    auto setHwDecode = [this](bool on) {
        if (config::get().hwDecode == on) return;
        config::get().hwDecode = on;
        config::save();
        if (mpv)
        {
#if defined(__ANDROID__) || defined(ANDROID)
            mpv_set_property_string(mpv, "hwdec", on ? "auto-copy" : "no");
#else
            mpv_set_property_string(mpv, "hwdec", on ? "auto" : "no");
#endif
        }
        brls::Logger::info("[player] hardware decoding -> {}", on ? "auto" : "no");
    };
    content->addView(new StepperCell(
        tr("Hardware decoding"),
        []() { return std::string(config::get().hwDecode ? tr("On") : tr("Off")); },
        [setHwDecode](int d) {
            bool want = d > 0;
            if (config::get().hwDecode == want) return false;
            setHwDecode(want);
            return true;
        },
        [setHwDecode]() { setHwDecode(!config::get().hwDecode); }));

    // The picture on the console's own screen (picture.hpp): one row here,
    // the four settings a level below (openPicturePanel), so they do not
    // crowd this list. Handheld only: docked the TV sets the picture, so the
    // row just says so.
    if (picture::handheld())
    {
        auto* pic = new brls::DetailCell();
        pic->setText(tr("Picture"));
        pic->detail->setMarginRight(30.0f);  // in line with the rows around it
        auto showValue = [pic]() {
            bool changed = false;
            for (int p = 0; p < picture::PROP_COUNT; p++)
                if (picture::value(p) != 0) changed = true;
            pic->setDetailText(changed ? tr("Adjusted") : tr("Default"));
            pic->setDetailTextColor(changed ? theme::accentText() : theme::textMuted());
        };
        showValue();
        pic->registerClickAction([this, panel, panelAlive, showValue](brls::View*) {
            openPicturePanel(panel, panelAlive, showValue);
            return true;
        });
        content->addView(pic);
    }
    else
    {
        auto* pic = new brls::DetailCell();
        pic->setText(tr("Picture"));
        pic->setDetailText(tr("Set by the TV"));
        pic->setDetailTextColor(theme::textMuted());
        pic->detail->setMarginRight(30.0f);  // in line with the rows around it
        content->addView(pic);
    }

    content->addView(panelSection(tr("SUBTITLES"), 18.0f));

    {
        std::vector<SubPick> picks;
        std::vector<std::string> labels;
        int cur = 0;
        subtitleChoices(tracks, picks, labels, cur);

        if (labels.size() > 1)  // something besides "Off"
        {
            auto* s = new TrackCell();
            s->init(tr("Subtitles"), labels, cur, [this, picks](int sel) {
                applySubPick(picks[(size_t)sel]);
            }, panel, panelAlive);
            content->addView(s);
        }
        else  // nothing anywhere: say so rather than offering a bare "Off"
        {
            auto* s = new brls::DetailCell();
            s->setText(tr("Subtitles"));
            s->setDetailText(tr("None"));
            s->setDetailTextColor(theme::textMuted());
            s->detail->setMarginRight(30.0f);  // in line with the rows around it
            content->addView(s);
        }
    }

    bool anySubs = tracks.sIds.size() > 1 || !onlineSubs.empty();

    // Subtitle size, as a percentage of the size the app configures at startup
    // (sub-font-size): sub-scale multiplies it, so 100% is that baseline rather
    // than mpv's own default. Only offered when there is something to scale --
    // including a subtitle only an addon has yet, since picking it is one step
    // away in the row above.
    if (anySubs)
    {
        static const std::vector<double> scales = { 0.75, 0.9, 1.0, 1.15, 1.3, 1.5 };
        auto idx = std::make_shared<int>(nearest(scales, getScale("sub-scale")));
        content->addView(new StepperCell(
            tr("Subtitle size"), [idx, pct]() { return pct(scales[(size_t)*idx] * 100.0); },
            [idx, setScale](int d) {
                int n = *idx + d;
                if (n < 0 || n >= (int)scales.size()) return false;
                *idx = n;
                setScale("sub-scale", scales[(size_t)n]);
                return true;
            },
            [idx, setScale]() {
                *idx = 2;  // 100%
                setScale("sub-scale", 1.0);
            }));
    }

    // Subtitle timing, by 0.1 s: offered whenever there is any subtitle to
    // shift -- including one just pulled from an addon, which is where a
    // release that does not match the rip usually comes from. L/R step it too
    // while the panel is open.
    if (anySubs)
    {
        auto* sd = new StepperCell(
            tr("Subtitle delay"), [this]() { return subDelayText(subDelay); },
            [this](int d) {
                double before = subDelay;
                setSubDelay(subDelay + d * 0.1);
                return subDelay != before;
            },
            [this]() { setSubDelay(0.0); });
        content->addView(sd);

        // Fed by setSubDelay for as long as the panel is up (the L/R nudge).
        subDelaySink = [sd](double) { sd->refresh(); };

        // L/R belong to the delay in here. The player registers the same two
        // buttons for the speed, but those never fire while the panel has the
        // cursor -- actions are dispatched up the focused view's own tree.
        auto nudge = [this](double delta) {
            setSubDelay(subDelay + delta);
            return true;
        };
        panel->registerAction(
            tr("Subtitles earlier"), brls::BUTTON_LB,
            [nudge](brls::View*) { return nudge(-0.1); }, false, true,
            brls::SOUND_NONE);
        panel->registerAction(
            tr("Subtitles later"), brls::BUTTON_RB,
            [nudge](brls::View*) { return nudge(0.1); }, false, true,
            brls::SOUND_NONE);
    }

    content->addView(panelSection(tr("OTHER"), 18.0f));

    // The stream's numbers (ZR / - in the player): here as well, for a remote.
    content->addView(new StepperCell(
        tr("Stream info"), [this]() { return std::string(infoShown ? tr("On") : tr("Off")); },
        [this](int d) {
            if (infoShown == (d > 0)) return false;
            toggleInfo();
            return true;
        },
        [this]() { toggleInfo(); }));

    // The sleep timer: pauses, saves and puts the console to sleep after so
    // many minutes, or at the end of the video. Runs on into the next episode.
    content->addView(new StepperCell(
        tr("Sleep timer"), []() { return sleepLabel(); },
        [](int d) {
            int n = g_sleepChoice + d;
            if (n < 0 || n >= kSleepChoices) return false;
            setSleepChoice(n);
            return true;
        },
        []() { setSleepChoice(0); }));

    // What happens when a video plays to its end (also in Options).
    content->addView(new StepperCell(
        tr("When it ends"),
        []() { return config::endActionLabels()[(size_t)config::get().endAction]; },
        [](int d) {
            int n = config::get().endAction + d;
            if (n < 0 || n >= config::END_ACTION_COUNT) return false;
            config::get().endAction = n;
            config::save();
            return true;
        }));

    // How the player is driven, for whoever picks up a remote: everything
    // works with the arrows, OK and Back. One short line a key.
    content->addView(panelSection(tr("CONTROLS"), 18.0f));
    {
        auto* help = new brls::Label();
        help->setText(tr("\xE2\x86\x90 \xE2\x86\x92 in this list \xE2\x80\x94 change a value, OK resets it\n"
                         "OK \xE2\x80\x94 pause, or the button under the cursor\n"
                         "\xE2\x86\x90 \xE2\x86\x92 \xE2\x80\x94 seek, hold to go faster\n"
                         "\xE2\x86\x91 \xE2\x86\x93 \xE2\x80\x94 show the panel\n"
                         "Back twice \xE2\x80\x94 leave the player"));
        help->setFontSize(16.0f);
        help->setTextColor(theme::textMuted());
        help->setLineHeight(1.5f);
        help->setMargins(4.0f, 12.0f, 8.0f, 12.0f);
        content->addView(help);
    }

    auto liveFlag = this->alive;
    brls::Application::pushActivity(
        new PlayerSettingsActivity(root, [this, liveFlag, panelAlive]() {
            *panelAlive = false;
            if (!*liveFlag) return;
            if (overlayDepth > 0) overlayDepth--;
            subDelaySink = nullptr;  // the row it fed is about to be freed
            if (pictureDirty)
            {
                pictureDirty = false;
                config::save();
            }
            // Back to what the panel was doing: up if it was (or while paused,
            // where it lives).
            if (controlsBeforePanel || userPaused || seeking) setControlsVisible(true);
        }));
}

void MpvView::openPicturePanel(brls::View* under, std::shared_ptr<bool> underAlive,
                               std::function<void()> onClose)
{
    brls::Box* panel = nullptr;
    auto* content    = new brls::Box();
    auto* root       = sidePanel(tr("Picture"), content, panel, panelWidth());

    // pumpEvents brings mpv to a new value on the next frame; the settings
    // panel saves them as it closes.
    auto rows = std::make_shared<std::vector<StepperCell*>>();
    for (int p = 0; p < picture::PROP_COUNT; p++)
    {
        auto* row = new StepperCell(
            picture::label(p), [p]() { return picture::valueText(picture::value(p)); },
            [this, p](int d) {
                if (!picture::step(p, d)) return false;
                pictureDirty = true;
                return true;
            },
            [this, p]() {
                picture::value(p) = 0;
                pictureDirty      = true;
            });
        rows->push_back(row);
        content->addView(row);
    }

    auto* reset = new brls::DetailCell();
    reset->setText(tr("Reset all"));
    // No value: an empty detail label still claims its width and cuts the title.
    reset->detail->setVisibility(brls::Visibility::GONE);
    reset->registerClickAction([this, rows](brls::View*) {
        for (int p = 0; p < picture::PROP_COUNT; p++) picture::value(p) = 0;
        for (StepperCell* r : *rows) r->refresh();
        pictureDirty = true;
        return true;
    });
    content->addView(reset);

    overlayDepth++;
    auto liveFlag = this->alive;
    // The settings panel sits right under this one at the same place, and is
    // translucent: hidden, or its rows show through.
    under->setVisibility(brls::Visibility::INVISIBLE);
    brls::Application::pushActivity(
        new PlayerSettingsActivity(root, [this, liveFlag, under, underAlive, onClose]() {
            if (*liveFlag && overlayDepth > 0) overlayDepth--;
            if (!*underAlive) return;
            under->setVisibility(brls::Visibility::VISIBLE);
            if (onClose) onClose();
        }));
}

MpvView::~MpvView()
{
    brls::Logger::info("[teardown] ~MpvView enter");

    if (focusSubscribed)
    {
        brls::Application::getWindowFocusChangedEvent()->unsubscribe(focusSub);
        focusSubscribed = false;
    }
    if (resizeSubscribed)
    {
        brls::Application::getWindowSizeChangedEvent()->unsubscribe(resizeSub);
        resizeSubscribed = false;
    }

    // Playback is ending: let the OS dim/sleep on idle again -- unless the
    // next episode's player, built before this one is destroyed, is up.
    keepAwake(-1);
    downloads::setPlaybackActive(false);

    // Last chance to tell Stremio where playback stopped. Uses the position
    // sampled during playback (see logStats) -- mpv is about to be destroyed,
    // and the push itself runs on a background thread with no reference to us.
    maybePushWatchState(true);
    maybeUpdateHistory(true);
    cloud_sync::triggerAutoSync();
    if (pictureDirty) config::save();  // the panel closes with the player

    // Tell any in-flight startEngine() that we are gone, so it closes the engine
    // it opened instead of writing into a destroyed view.
    *alive = false;
    if (engineOpen)
    {
        torrentfs* orphan;
        {
            std::lock_guard<std::mutex> g(engineOpen->m);
            engineOpen->gone   = true;
            engineOpen->cancel = true;   // a magnet stops fetching metadata
            orphan             = engineOpen->t;  // opened, callback not run yet
            engineOpen->t      = nullptr;
        }
        if (orphan) torrentfs_close(orphan);
    }

    // Cancel first so the mpv demuxer's parked read returns (~20 ms); mpv's
    // shutdown touches GL, so it MUST stay on this (UI/GL) thread -- doing it on
    // a background thread crashed. This part is fast.
    if (tfs)
    {
        // Before anything else: the listener must not hand it a peer while
        // it is being torn down (the push runs under the same lock).
        engine_unregister_torrent(tfs);
        torrentfs_cancel(tfs);
    }
    // An nxhttps:// open still connecting: mpv_terminate_destroy would wait
    // it out on this (UI) thread.
    httpAbort = true;
    if (hlsProxy) hls_proxy_abort(hlsProxy);
    if (renderCtx)
        mpv_render_context_free(renderCtx);
    if (mpv)
        mpv_terminate_destroy(mpv);
    if (hlsProxy)
    {
        hls_proxy_stop(hlsProxy);
        hlsProxy = nullptr;
    }

    // Close the engine synchronously (~1 s: it joins the acceptors/workers).
    //
    // This used to be handed to a detached std::thread so the menu came back
    // instantly, which is what crashed on B: std::thread's constructor throws
    // std::system_error when the thread can't be created, and a throw out of a
    // destructor (implicitly noexcept) is an immediate std::terminate/abort.
    // abort() then runs libnx's exit path -> userAppExit -> socketExit(), which
    // tears down the BSD socket layer while the engine's workers are still
    // live -- their next socket call dereferences a NULL devoptab and data
    // aborts. Joining here keeps the engine's lifetime strictly inside this
    // destructor, so nothing can outlive it.
    torrentfs* t = tfs;
    tfs          = nullptr;
    mpv          = nullptr;
    renderCtx    = nullptr;
    if (t)
        torrentfs_close(t);

    brls::Logger::info("[teardown] ~MpvView leave (engine closed)");
}

void MpvView::pumpEvents()
{
    if (!mpv)
        return;

    // Pause when the console takes focus away (HOME menu / overlay), so the video
    // does not keep playing -- and its audio blaring -- in the background. Left
    // paused; the user resumes with A or a tap when they come back.
#ifdef __SWITCH__
    if (ready && !userPaused && appletGetFocusState() != AppletFocusState_InFocus)
    {
        userPaused = true;
        mpv_set_property_string(mpv, "pause", "yes");
        setControlsVisible(true);
    }
#endif

    // Keep the volume leveling filter in sync with config changes.
    if (int want = audioLevelingWanted(); want != levelingApplied)
    {
        levelingApplied = want;
        setMpvPropAsync(mpv, "af", audioLevelingFilter(want));
        brls::Logger::info("[audio] volume leveling -> {}", want);
    }

    // Scalers follow the dock state too: docked, 1080p output needs bilinear
    // to avoid overloading the GPU.
    if (lastVideoWidth > 0)
        applyRenderLoad(lastVideoWidth);

    // The picture settings, the same way: the user's in handheld, neutral
    // docked, and whatever a panel row just changed.
    picture::sync(mpv, eqApplied);

    while (true)
    {
        mpv_event* ev = mpv_wait_event(mpv, 0);
        if (ev->event_id == MPV_EVENT_NONE)
            break;
        switch (ev->event_id)
        {
            case MPV_EVENT_FILE_LOADED:
                // Header downloaded and demuxed: we're now buffering, not
                // connecting.
                fileLoaded = true;
                brls::Logger::info("[mpv event] file loaded");
                startupMark("mpv opened the file (header + index read)");
#ifdef __SWITCH__
                // Attach external #EXT-X-MEDIA:TYPE=AUDIO tracks discovered by
                // hlssrc when opening an HLS master playlist with demuxed audio.
                if (direct && !hlsAudioAttached && stream_hls_audio_count() > 0)
                {
                    hlsAudioAttached = true;
                    int cnt = stream_hls_audio_count();
                    for (int i = 0; i < cnt; i++)
                    {
                        char u[2048] = { 0 }, ttl[128] = { 0 }, lng[32] = { 0 };
                        if (stream_hls_audio_get(i, u, sizeof(u), ttl, sizeof(ttl),
                                                 lng, sizeof(lng)) && u[0])
                        {
                            const char* flag = (i == 0) ? "select" : "auto";
                            const char* cmd[] = {
                                "audio-add", u, flag,
                                ttl[0] ? ttl : "Audio",
                                lng[0] ? lng : nullptr,
                                nullptr
                            };
                            mpv_command_async(mpv, 0, cmd);
                        }
                    }
                    brls::Logger::info("[player] attached {} external HLS audio track(s)", cnt);
                }
#endif
                // Ask the subtitle addons now: the buffering wait is dead time
                // for the network anyway, and the list has to be there before
                // the first X press for the menu to be worth anything.
                fetchOnlineSubs();
                break;
            case MPV_EVENT_END_FILE:
            {
                // Played to the end (not stop/error): close the player and
                // return. B is handled separately and pops only one level.
                auto* ef = (mpv_event_end_file*)ev->data;
                // The open itself failed (a direct URL that is dead, refused,
                // or not a video). Say why on the loading screen; B leaves.
                if (ef && ef->reason == MPV_END_FILE_REASON_ERROR && !fileLoaded &&
                    statusLabel)
                {
                    std::string why = stream_http_err[0] ? stream_http_err
                                                         : mpv_error_string(ef->error);
                    brls::Logger::error("[mpv event] open failed: {}", why);
                    statusLabel->setText(std::string(tr("Failed: ")) + why);
                    if (statsLabel) statsLabel->setText("");
                    openFailed = true;
                    break;
                }
                // The stream died mid-file: a link that stopped answering
                // reaches mpv as the end of the file (or an error), and it
                // used to count as watched to the end -- marked finished,
                // the next episode started. Near the end it is the end;
                // anywhere else, reconnect where it stopped, a few times.
                if (ef && fileLoaded && !ended && !switching &&
                    (ef->reason == MPV_END_FILE_REASON_EOF ||
                     ef->reason == MPV_END_FILE_REASON_ERROR))
                {
                    double dur  = obsDur > 0 ? obsDur : lastDurSec;
                    double pos  = obsPos > 0 ? obsPos : lastPosSec;
                    bool nearEnd = dur <= 0 || pos >= dur - 15.0;
                    if (!nearEnd && direct && !localFile && !mpvUrl.empty() && streamRetries < 3)
                    {
                        streamRetries++;
                        brls::Logger::warning(
                            "[mpv event] stream ended at {:.0f}/{:.0f}s -> reconnect {}",
                            pos, dur, streamRetries);
                        flashPill(tr("Connection lost, reconnecting..."), 3000);
                        std::string start = std::to_string((long long)pos);
                        mpv_set_property_string(mpv, "start", start.c_str());
                        const char* cmd[] = { "loadfile", mpvUrl.c_str(), nullptr };
                        mpv_command_async(mpv, 0, cmd);
                        break;
                    }
                    if (!nearEnd)
                    {
                        brls::Logger::error(
                            "[mpv event] stream ended at {:.0f}/{:.0f}s, giving up", pos,
                            dur);
                        flashPill(tr("Playback stopped: the connection was lost"), 600000);
                        openFailed = true;  // B leaves at once; not marked watched
                        break;
                    }
                }
                if (ef && ef->reason == MPV_END_FILE_REASON_EOF && !ended && !switching)
                {
                    // Options -> "When a video ends", unless the sleep timer
                    // was set to the end of this one.
                    int action = config::get().endAction;
                    if (kSleepMinutes[g_sleepChoice] < 0)
                    {
                        action = config::END_SLEEP;
                        setSleepChoice(0);
                    }
                    // An episode with one after it goes on to it, as Lampa
                    // does: the next file of the pack plays straight away, or
                    // the next episode's page / sources come up.
                    if (action == config::END_NEXT_EPISODE && isEpisodic() && hasNextEpisode())
                    {
                        brls::Logger::info("[mpv event] EOF -> next episode");
                        goToEpisode(+1);
                        if (switching)
                        {
                            ended = true;  // played to the end: it is finished
                            break;
                        }
                    }
                    ended   = true;
                    int pops = watch.endPop;
                    brls::Logger::info("[mpv event] EOF -> pop {} (end action {})", pops,
                                       action);
                    // Once back at the menu: to sleep, or out of the app. The
                    // player is gone by then, its progress saved.
                    std::function<void()> then;
                    if (action == config::END_SLEEP)
                        then = []() { sleepConsole(); };
                    else if (action == config::END_QUIT)
                        then = []() { brls::Application::quit(); };
                    // Deferred: we are inside draw()'s pumpEvents, and popping
                    // (which frees this view) mid-draw is unsafe.
                    brls::sync([act = getParentActivity(), pops, then]() {
                        popPlayerThen(act, pops, then);
                    });
                }
                break;
            }
            case MPV_EVENT_PLAYBACK_RESTART:
            {
                // First frame is decoded (or decoder restarted after seek/hwdec switch):
                // use async-observed properties so pumpEvents never blocks on mpv core.
                bool sw = (obsHwdec.empty() || obsHwdec == "no");
                softwareDecode = sw;
                if (lastVideoWidth > 0)
                    applyRenderLoad(lastVideoWidth);
#ifdef __SWITCH__
                if (sw && config::get().hwDecode && !swDecodeWarned && !obsVideoFormat.empty())
                    swDecodeWarnPending = true;
#endif
                brls::Logger::info("[mpv event] playback restart (hwdec={}, codec={}, pixfmt={})",
                                   obsHwdec.empty() ? "none" : obsHwdec,
                                   obsVideoCodec.empty() ? "-" : obsVideoCodec,
                                   obsPixFmt.empty() ? "-" : obsPixFmt);
                break;
            }
            case MPV_EVENT_LOG_MESSAGE:
            {
                auto* m = (mpv_event_log_message*)ev->data;
                if (m->log_level <= MPV_LOG_LEVEL_ERROR)
                    brls::Logger::error("[mpv:{}] {}: {}", m->level, m->prefix, m->text);
                else if (m->log_level <= MPV_LOG_LEVEL_WARN)
                    brls::Logger::warning("[mpv:{}] {}: {}", m->level, m->prefix, m->text);
                else
                    brls::Logger::debug("[mpv:{}] {}: {}", m->level, m->prefix, m->text);
                break;
            }
            case MPV_EVENT_PROPERTY_CHANGE:
            {
                auto* p = (mpv_event_property*)ev->data;
                if (!p || !p->data)
                    break;
                if (p->format == MPV_FORMAT_DOUBLE)
                {
                    double v = *(double*)p->data;
                    if (std::strcmp(p->name, "demuxer-cache-duration") == 0)
                    {
                        obsCacheSecs = v;
                        if (tfs)
                            torrentfs_set_backlog(tfs, (int)(v * 1000.0));
                    }
                    else if (std::strcmp(p->name, "time-pos") == 0)
                        obsPos = v;
                    else if (std::strcmp(p->name, "duration") == 0)
                    {
                        obsDur = v;
                        applyBackWindow();
                    }
                    else if (std::strcmp(p->name, "cache-speed") == 0)
                        obsCacheSpeed = v;
                    else if (std::strcmp(p->name, "container-fps") == 0)
                        obsFps = v;
                    else if (std::strcmp(p->name, "volume") == 0)
                        volume = v;
                }
                else if (p->format == MPV_FORMAT_FLAG &&
                         std::strcmp(p->name, "demuxer-cache-idle") == 0)
                    obsCacheIdle = *(int*)p->data != 0;
                else if (p->format == MPV_FORMAT_FLAG &&
                         std::strcmp(p->name, "paused-for-cache") == 0)
                    obsPausedForCache = *(int*)p->data != 0;
                else if (p->format == MPV_FORMAT_INT64)
                {
                    int64_t iv = *(int64_t*)p->data;
                    if (std::strcmp(p->name, "file-size") == 0)
                        obsFileSize = iv;
                    else if (std::strcmp(p->name, "width") == 0)
                    {
                        obsWidth = iv;
                        applyRenderLoad(iv);
                    }
                    else if (std::strcmp(p->name, "height") == 0)
                        obsHeight = iv;
                    else if (std::strcmp(p->name, "frame-drop-count") == 0)
                        obsFrameDrops = iv;
                    else if (std::strcmp(p->name, "decoder-frame-drop-count") == 0)
                        obsDecDrops = iv;
                }
                else if (p->format == MPV_FORMAT_STRING)
                {
                    const char* s = *(const char**)p->data;
                    if (std::strcmp(p->name, "sid") == 0)
                        obsSid = s ? s : "no";
                    else if (std::strcmp(p->name, "hwdec-current") == 0)
                        obsHwdec = s ? s : "";
                    else if (std::strcmp(p->name, "video-codec") == 0)
                        obsVideoCodec = s ? s : "";
                    else if (std::strcmp(p->name, "video-format") == 0)
                        obsVideoFormat = s ? s : "";
                    else if (std::strcmp(p->name, "video-params/pixelformat") == 0)
                        obsPixFmt = s ? s : "";
                }
                break;
            }
            default:
                brls::Logger::info("[mpv event] {}",
                                   mpv_event_name(ev->event_id));
                break;
        }
    }
}

// The engine's back window, once the duration gives the stream's bitrate. A
// rewind after a resume or a seek lands behind everything read so far, where
// neither mpv's back cache nor the engine had anything: the engine now fetches
// kRewindSecs behind its playhead too. Its playhead is mpv's READ position,
// which runs ahead of the picture by the demuxer cache, so the window covers
// that stretch as well.
void MpvView::applyBackWindow()
{
    if (!tfs || obsDur < 60.0 || config::isAppletMode()) return;
    constexpr double kRewindSecs = 150.0;
    const double rate = (double)torrentfs_size(tfs) / obsDur;   // bytes/s
    const config::BufferPreset buf = config::bufferPreset();
    double ahead = rate * buf.cacheSecs;
    const double aheadMax = (double)buf.demuxerMaxMiB * 1024.0 * 1024.0;
    if (ahead > aheadMax) ahead = aheadMax;
    torrentfs_set_back_window(tfs, (int64_t)(ahead + rate * kRewindSecs));
}

namespace
{
std::string shortCodecLabel(const std::string& fmt, const std::string& pixFmt)
{
    std::string out;
    if (fmt == "av1") out = "AV1";
    else if (fmt == "h264") out = "H.264";
    else if (fmt == "hevc") out = "HEVC";
    else if (fmt == "vp9") out = "VP9";
    else if (fmt == "vp8") out = "VP8";
    else
    {
        out = fmt;
        for (char& c : out) c = (char)std::toupper((unsigned char)c);
    }
    if (!out.empty() &&
        (pixFmt.find("p10") != std::string::npos || pixFmt.find("010") != std::string::npos))
        out += " 10-bit";
    return out;
}
} // namespace

// The scalers for a picture `width` pixels wide. Up to 1080p mpv's own
// (lanczos / hermite) cost little: the frame is at most the screen's size.
// Above it -- 4K -- every one of them is a separable two-pass filter over the
// full frame, chroma included, and bilinear is one texture fetch done by the
// GPU's sampler: the difference between keeping up and dropping frames, for a
// picture that is shrunk to 1080p or 720p anyway.
void MpvView::applyRenderLoad(int64_t width)
{
    if (!mpv || width <= 0) return;
    lastVideoWidth = width;
    bool docked = brls::Application::windowWidth >= 1920;
#ifdef __SWITCH__
    docked = docked || appletGetOperationMode() == AppletOperationMode_Console;
#endif
    // 4K video is always too heavy for Lanczos.
    // Docked mode (1080p output): 2.25x the pixels of handheld; Lanczos upscaling
    // (for <= 720p) or chroma scaling (for 1080p YUV 4:2:0) over 2 million pixels
    // chokes the Tegra X1 GPU. Bilinear is hardware-accelerated for free.
    // Software decode also switches to bilinear to spare shared LPDDR4 bandwidth.
    bool light = (width > 1920) || docked || softwareDecode;
    if (light == lightScalers) return;
    lightScalers = light;
    brls::Logger::info("[player] {}px wide video (docked: {}, sw: {}): {} scalers", width,
                       docked ? "yes" : "no", softwareDecode ? "yes" : "no",
                       light ? "bilinear" : "default");
    const char* up   = light ? "bilinear" : "lanczos";
    const char* down = light ? "bilinear" : "hermite";
    setMpvPropAsync(mpv, "scale", up);
    setMpvPropAsync(mpv, "cscale", up);
    setMpvPropAsync(mpv, "dscale", down);
}

// Paints `path` as the background, blurring it first when the artwork is a
// poster (see PlayerArt::blurBg).
void MpvView::setBackgroundArt(const std::string& path)
{
    if (!bgImage || path.empty()) return;
    bgImage->setImageFromFile(path);
    if (!art.blurBg) return;
    workers::run([this, live = alive, path]() {
        std::string use = stremio::blurredPosterPath(path);
        if (use.empty()) return;
        brls::sync([this, live, use]() {
            if (*live && bgImage) bgImage->setImageFromFile(use);
        });
    });
}

void MpvView::buildLoadingOverlay(const std::string& title)
{
    brls::Theme theme = brls::Application::getTheme();

    // The dark theme's text_disabled is RGB(80,80,80) -- it is meant for a
    // disabled control on a flat background, and over the artwork it is barely
    // there. Secondary text here is dimmer than the title but still readable.
    const NVGcolor dimText = nvgRGB(190, 190, 195);

    // Full-screen centred column over the (black) video.
    loadingOverlay = new brls::Box();
    // Carries NO padding of its own: a percentage-sized child resolves against
    // the content box while an absolute one is placed against the padding box,
    // so the full-bleed background below came out 120px short (a black strip
    // down the right edge). The padding lives on the inner column instead.
    loadingOverlay->setAxis(brls::Axis::COLUMN);
    loadingOverlay->setGrow(1.0f);
    loadingOverlay->setBackgroundColor(theme.getColor("brls/background"));

    // Full-screen artwork behind everything else. Absolute so it is out of the
    // column's flow, and added first so the column draws on top of it.
    if (!art.bgId.empty() || !art.posterPath.empty())
    {
        bgImage = new brls::Image();
        bgImage->setPositionType(brls::PositionType::ABSOLUTE);
        bgImage->setPositionTop(0.0f);
        bgImage->setPositionLeft(0.0f);
        bgImage->setWidthPercentage(100.0f);
        bgImage->setHeightPercentage(100.0f);
        // FILL, not FIT: a poster is 2:3 and the screen is 16:9, so fitting it
        // would letterbox the "background" into a strip down the middle.
        bgImage->setScalingType(brls::ImageScalingType::FILL);
        // Faint enough that the text over it stays readable.
        bgImage->setAlpha(0.18f);
        loadingOverlay->addView(bgImage);

        // Show the thumbnail we already have right away, then swap in the
        // full-size art when it lands -- rather than a black screen for as long
        // as the download takes.
        setBackgroundArt(art.posterPath);
        if (!art.bgId.empty())
        {
            auto liveFlag = this->alive;
            stremio::fetchHqArtAsync(art.bgId, art.bgUrl,
                                     [this, liveFlag](std::string path) {
                                         if (!*liveFlag || path.empty()) return;
                                         setBackgroundArt(path);
                                     });
        }
    }

    // Everything the user actually reads, centred over the background.
    loadingColumn = new brls::Box();
    loadingColumn->setAxis(brls::Axis::COLUMN);
    loadingColumn->setJustifyContent(brls::JustifyContent::CENTER);
    loadingColumn->setAlignItems(brls::AlignItems::CENTER);
    loadingColumn->setGrow(1.0f);
    loadingOverlay->addView(loadingColumn);

    // The poster when the caller knows what we're playing, otherwise a vector
    // app mark on mobile or the bundled logo on Switch/desktop.
    if (!art.posterPath.empty())
    {
        auto* logo = new brls::Image();
        logo->setImageFromFile(art.posterPath);
        logo->setCornerRadius(8.0f);           // rounded poster corners
        logo->setScalingType(brls::ImageScalingType::FIT);
        loadingColumn->addView(logo);
        loadingArt         = logo;
        loadingArtIsPoster = true;
    }
    else if (platform_ui::isMobile())
    {
        struct AppMarkBox : public brls::Box
        {
            void draw(NVGcontext* vg, float x, float y, float w, float h,
                      brls::Style, brls::FrameContext*) override
            {
                theme::drawAppMark(vg, x, y, std::min(w, h));
            }
        };
        auto* mark = new AppMarkBox();
        loadingColumn->addView(mark);
        loadingArt         = mark;
        loadingArtIsPoster = false;
    }
    else
    {
        auto* logo = new brls::Image();
        logo->setImageFromRes("NX-torrent-player-bg-rounded.png");
        logo->setScalingType(brls::ImageScalingType::FIT);
        loadingColumn->addView(logo);
        loadingArt         = logo;
        loadingArtIsPoster = false;
    }

    loadingTitle = new brls::Label();
    loadingTitle->setText(title);
    loadingTitle->setTextColor(theme.getColor("brls/text"));
    loadingTitle->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    loadingColumn->addView(loadingTitle);

    statusLabel = new brls::Label();
    statusLabel->setText(tr("Connecting to peers..."));
    statusLabel->setTextColor(theme.getColor("brls/text"));
    statusLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    loadingColumn->addView(statusLabel);

    // Progress bar: a rounded track holding an accent-coloured fill.
    loadingBarTrack = new brls::Box();
    loadingBarTrack->setAxis(brls::Axis::ROW);
    loadingBarTrack->setAlignItems(brls::AlignItems::CENTER);
    loadingBarTrack->setHeight(10.0f);
    loadingBarTrack->setCornerRadius(5.0f);
    loadingBarTrack->setBackgroundColor(nvgRGBA(255, 255, 255, 38));

    barFill = new brls::Box();
    barFill->setHeight(10.0f);
    barFill->setWidthPercentage(0.0f);
    barFill->setCornerRadius(5.0f);
    barFill->setBackgroundColor(theme.getColor("brls/accent"));
    loadingBarTrack->addView(barFill);
    loadingColumn->addView(loadingBarTrack);

    percentLabel = new brls::Label();
    percentLabel->setText("0%");
    percentLabel->setTextColor(theme.getColor("brls/text"));
    percentLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    loadingColumn->addView(percentLabel);

    statsLabel = new brls::Label();
    statsLabel->setText("");
    statsLabel->setTextColor(dimText);
    statsLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    loadingColumn->addView(statsLabel);

    // Animated spinner so it's clear the app is working even when the swarm is
    // slow to feed us.
    loadingSpinner = new brls::ProgressSpinner(brls::ProgressSpinnerSize::LARGE);
    loadingSpinner->animate(true);
    loadingColumn->addView(loadingSpinner);

    // Hint that B cancels and returns to the list (clickable button on mobile).
    if (platform_ui::isMobile())
    {
        loadingBackView = ui::actionButton(tr("Back"), false, [this]() { onBack(); });
        loadingColumn->addView(loadingBackView);
    }
    else
    {
        auto* backHint = new brls::Label();
        backHint->setText(tr("Press B to go back"));
        backHint->setFontSize(18);
        backHint->setTextColor(dimText);
        backHint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        loadingColumn->addView(backHint);
        loadingBackView = backHint;
    }

    updateLoadingOverlayLayout();
    this->addView(loadingOverlay);

    // Separate, small buffering badge shown over the video when playback stalls
    // (the swarm can't keep up). Hidden by default.
    bufferOverlay = new brls::Box();
    bufferOverlay->setAxis(brls::Axis::ROW);
    bufferOverlay->setAlignItems(brls::AlignItems::CENTER);
    bufferOverlay->setPositionType(brls::PositionType::ABSOLUTE);
    // Below the top-right controls cluster (Options + lock pills reach ~104px), so
    // the buffering badge no longer sits on top of it, and right-aligned to the
    // lock pill (the cluster sits at right:60).
    bufferOverlay->setPositionTop(124.0f);
    bufferOverlay->setPositionRight(60.0f);
    bufferOverlay->setPadding(12.0f, 20.0f, 12.0f, 20.0f);
    bufferOverlay->setCornerRadius(8.0f);
    bufferOverlay->setBackgroundColor(nvgRGBA(0, 0, 0, 170));
    bufferOverlay->setVisibility(brls::Visibility::GONE);

    bufSpinner =
        new brls::ProgressSpinner(brls::ProgressSpinnerSize::NORMAL);
    bufSpinner->setDimensions(28.0f, 28.0f);
    bufSpinner->animate(false);
    bufferOverlay->addView(bufSpinner);

    auto* bufLabel = new brls::Label();
    bufLabel->setText(tr("Buffering..."));
    bufLabel->setFontSize(18);
    bufLabel->setTextColor(nvgRGB(255, 255, 255));
    bufLabel->setMargins(0, 0, 0, 12);
    bufferOverlay->addView(bufLabel);

    this->addView(bufferOverlay);

    // Double-tap seek feedback overlay (click-through via SeekRipple::hitTest).
    seekRipple = new player_ui::SeekRipple();
    seekRipple->setPositionType(brls::PositionType::ABSOLUTE);
    seekRipple->setPositionTop(0.0f);
    seekRipple->setPositionLeft(0.0f);
    seekRipple->setWidthPercentage(100.0f);
    seekRipple->setHeightPercentage(100.0f);
    this->addView(seekRipple);

    // Centre play/pause button, shown with the controls overlay. The overlay box
    // spans the screen (to centre the button) but is NOT tappable itself -- only
    // the bounded button below is, so a tap anywhere else falls through to the
    // video's show/hide-overlay tap.
    pauseOverlay = new brls::Box();
    pauseOverlay->setAxis(brls::Axis::ROW);
    pauseOverlay->setJustifyContent(brls::JustifyContent::CENTER);
    pauseOverlay->setAlignItems(brls::AlignItems::CENTER);
    pauseOverlay->setGrow(1.0f);
    pauseOverlay->setPositionType(brls::PositionType::ABSOLUTE);
    pauseOverlay->setPositionTop(0.0f);
    pauseOverlay->setPositionLeft(0.0f);
    pauseOverlay->setWidthPercentage(100.0f);
    pauseOverlay->setHeightPercentage(100.0f);
    pauseOverlay->setVisibility(brls::Visibility::GONE);
    {
        auto* btn = new PlayPauseButton();
        btn->paused = &userPaused;  // draws play vs pause from the live flag
        btn->setDimensions(140.0f, 140.0f);
        btn->setCornerRadius(70.0f);
        btn->setBackgroundColor(nvgRGBA(0, 0, 0, 90));
        // Tap the centre button to play/pause (works like the A button). Bounded,
        // so taps elsewhere toggle the overlay instead.
        btn->addGestureRecognizer(
            new brls::TapGestureRecognizer(btn, [this]() {
                if (controlsLocked) { flashLock(); return; }
                onPlayPause();
            }));
        pauseOverlay->addView(btn);
    }
    this->addView(pauseOverlay);

    // Top-right: the padlock pill, flashed when the lock is toggled and when an
    // input is blocked by it (the panel's own lock button is the hint now).
    auto* topRight = new brls::Box();
    topRight->setPositionType(brls::PositionType::ABSOLUTE);
    topRight->setPositionTop(48.0f);
    topRight->setPositionRight(60.0f);
    topRight->setAxis(brls::Axis::ROW);
    topRight->setAlignItems(brls::AlignItems::CENTER);
    this->addView(topRight);

    // The Y button glyph + a padlock: closed while locked, open on unlocking
    // (see flashLock).
    lockHint = new brls::Box();
    lockHint->setHeight(56.0f);
    lockHint->setPadding(4.0f, 20.0f, 0.0f, 20.0f);
    lockHint->setCornerRadius(8.0f);
    lockHint->setBackgroundColor(nvgRGBA(0, 0, 0, 140));
    lockHint->setAxis(brls::Axis::ROW);
    lockHint->setAlignItems(brls::AlignItems::CENTER);
    lockHint->setVisibility(brls::Visibility::GONE);
    {
        if (!platform_ui::isMobile())
        {
            auto* y = new brls::Label();
            y->setText("\xEE\x83\xA3");  // borealis font: the Y button glyph (U+E0E3)
            y->setFontSize(26.0f);
            y->setTextColor(nvgRGB(255, 255, 255));
            y->setMargins(0.0f, 12.0f, 0.0f, 0.0f);
            lockHint->addView(y);
        }

        // Padlock glyph (Material Icons): open = a hint that Y locks; closed =
        // locked. Nudged down a touch like the gear, which sits high in its box.
        lockLabel = new brls::Label();
        lockLabel->setText(kGlyphLockOpen);
        lockLabel->setFontSize(26.0f);
        lockLabel->setTextColor(nvgRGB(255, 255, 255));
        lockLabel->setMargins(4.0f, 0.0f, 0.0f, 0.0f);
        lockHint->addView(lockLabel);

        lockText = new brls::Label();
        lockText->setText("");
        lockText->setFontSize(20.0f);
        lockText->setTextColor(nvgRGB(255, 255, 255));
        lockText->setMargins(0.0f, 0.0f, 0.0f, platform_ui::isMobile() ? 10.0f : 14.0f);
        lockHint->addView(lockText);
    }
    topRight->addView(lockHint);

    // The L/R readout, top centre: shown for a moment on a speed or a
    // subtitle-delay change and hidden again by updatePill. Its own absolute,
    // full-width row so centring it does not disturb the pills above -- and
    // away from the bottom, where the subtitles it can be about are drawn.
    {
        auto* row = new brls::Box();
        row->setPositionType(brls::PositionType::ABSOLUTE);
        row->setPositionTop(48.0f);
        row->setPositionLeft(0.0f);
        row->setWidthPercentage(100.0f);
        row->setAxis(brls::Axis::ROW);
        row->setJustifyContent(brls::JustifyContent::CENTER);

        hintPill = new brls::Box();
        hintPill->setHeight(56.0f);
        hintPill->setPadding(0.0f, 24.0f, 0.0f, 24.0f);
        hintPill->setCornerRadius(8.0f);
        hintPill->setBackgroundColor(nvgRGBA(0, 0, 0, 140));
        hintPill->setAxis(brls::Axis::ROW);
        hintPill->setAlignItems(brls::AlignItems::CENTER);
        hintPill->setVisibility(brls::Visibility::GONE);
        {
            // Words, not a glyph. The pill says two different things
            // ("Speed 1.25x", "Subtitles +0.10 s") and no one icon covers both
            // -- and a caption glyph could not be drawn anyway: every Material
            // one lives in U+E000-E152, which the Nintendo Extended shared font
            // claims ahead of Material in the fallback chain.
            pillLabel = new brls::Label();
            pillLabel->setText("");
            pillLabel->setFontSize(24.0f);
            pillLabel->setTextColor(nvgRGB(255, 255, 255));
            hintPill->addView(pillLabel);
        }
        row->addView(hintPill);
        this->addView(row);
    }

    // "Next episode", bottom right, over the last kNextCardSecs of an episode
    // that has one. Above the seek bar so the two never overlap, and on the
    // right so it stays clear of the title pill on the left.
    nextCard = new brls::Box();
    nextCard->setAxis(brls::Axis::COLUMN);
    nextCard->setPositionType(brls::PositionType::ABSOLUTE);
    nextCard->setPositionBottom(132.0f);
    nextCard->setPositionRight(70.0f);
    nextCard->setPadding(14.0f, 22.0f, 16.0f, 22.0f);
    nextCard->setCornerRadius(10.0f);
    nextCard->setBackgroundColor(nvgRGBA(0, 0, 0, 170));
    nextCard->setVisibility(brls::Visibility::GONE);
    {
        // The A button glyph, then the words. Two labels rather than one
        // string so the glyph can carry its own size -- it sits small next to
        // 23pt text otherwise. Same font as the X and Y glyphs on the pills
        // above (Nintendo Extended, which owns U+E000-E152).
        auto* headRow = new brls::Box();
        headRow->setAxis(brls::Axis::ROW);
        headRow->setAlignItems(brls::AlignItems::CENTER);

        auto* glyph = new brls::Label();
        glyph->setText(platform_ui::isMobile() ? "\xE2\x96\xB6" : "\xEE\x83\xA0");
        glyph->setFontSize(platform_ui::isMobile() ? 20.0f : 26.0f);
        glyph->setTextColor(nvgRGB(255, 255, 255));
        glyph->setMarginRight(10.0f);
        headRow->addView(glyph);

        auto* head = new brls::Label();
        head->setText(tr("Next episode"));
        head->setFontSize(23.0f);
        head->setTextColor(nvgRGB(255, 255, 255));
        headRow->addView(head);

        nextCard->addView(headRow);

        nextCardSub = new brls::Label();
        nextCardSub->setText("");
        nextCardSub->setFontSize(18.0f);
        nextCardSub->setTextColor(nvgRGB(186, 186, 192));
        nextCardSub->setMarginTop(4.0f);
        nextCard->addView(nextCardSub);
    }
    // Touch works whatever the playback state, which is the way through while
    // paused (A resumes then).
    nextCard->addGestureRecognizer(
        new brls::TapGestureRecognizer(nextCard, [this]() {
            singleTapPending = false;
            if (controlsLocked) { flashLock(); return; }
            goToEpisode(+1);
        }));
    this->addView(nextCard);

    // The control panel: title bar + timeline + buttons (see buildControls).
    buildControls();

    // Vertical swipe HUD (left = brightness, right = volume), drawn on top of controls.
    gestureHud = new player_ui::GestureHud();
    gestureHud->setPositionType(brls::PositionType::ABSOLUTE);
    gestureHud->setPositionTop(0.0f);
    gestureHud->setPositionLeft(0.0f);
    gestureHud->setWidthPercentage(100.0f);
    gestureHud->setHeightPercentage(100.0f);
    this->addView(gestureHud);

    // --- Touch controls --------------------------------------------------
    // Tap the video to show/hide the panel; double-tap left/right to seek
    // -/+10s. Taps on the children (buttons, timeline, centre play button,
    // lock pill) interrupt this one -- borealis lets a child gesture win over
    // its ancestor -- so they act on their own areas.
    this->addGestureRecognizer(new brls::TapGestureRecognizer(
        [this](brls::TapGestureStatus status, brls::Sound* sound) {
            if (status.state != brls::GestureState::END) return;
            onVideoTap(status.position, sound);
        }));

    if (platform_ui::isMobile())
    {
        this->addGestureRecognizer(new brls::PanGestureRecognizer(
            [this](brls::PanGestureStatus status, brls::Sound*) {
                if (status.state == brls::GestureState::FAILED ||
                    status.state == brls::GestureState::INTERRUPTED)
                {
                    swipeSide = SwipeSide::None;
                    return;
                }
                if (hasOverlay() || !ready || !mpv)
                {
                    swipeSide = SwipeSide::None;
                    return;
                }
                if (controlsLocked)
                {
                    if (status.state == brls::GestureState::START) flashLock();
                    swipeSide = SwipeSide::None;
                    return;
                }
                if (status.state == brls::GestureState::START)
                {
                    singleTapPending = false;
                    if (controlsShown &&
                        ((topBar && topBar->getFrame().pointInside(status.startPosition)) ||
                         (bottomBar && bottomBar->getFrame().pointInside(status.startPosition))))
                    {
                        swipeSide = SwipeSide::None;
                        return;
                    }
                    float w   = getWidth();
                    float rel = (w > 0.0f) ? (status.startPosition.x - getX()) / w : 0.5f;
                    if (rel < 0.5f)
                    {
                        swipeSide         = SwipeSide::Brightness;
                        brls::Platform* p = brls::Application::getPlatform();
                        float b           = p ? p->getBacklightBrightness() : -1.0f;
                        swipeStartVal     = (b >= 0.0f && b <= 1.0f) ? b : 0.5f;
                    }
                    else
                    {
                        swipeSide     = SwipeSide::Volume;
                        swipeStartVal = (float)volume;
                    }
                }
                if (swipeSide == SwipeSide::None) return;

                if (status.state == brls::GestureState::END)
                {
                    swipeSide = SwipeSide::None;
                    return;
                }

                float range = std::max(180.0f, getHeight() * 0.55f);
                float norm  = (status.startPosition.y - status.position.y) / range;

                if (swipeSide == SwipeSide::Brightness)
                {
                    float b = std::clamp(swipeStartVal + norm, 0.02f, 1.0f);
                    if (brls::Platform* p = brls::Application::getPlatform())
                        p->setBacklightBrightness(b);
                    int pct = (int)std::lround(b * 100.0f);
                    if (gestureHud)
                        gestureHud->show(player_ui::GestureHud::Kind::Brightness, b,
                                         std::string(tr("Brightness")) + " " +
                                             std::to_string(pct) + "%");
                }
                else if (swipeSide == SwipeSide::Volume)
                {
                    double v = std::clamp((double)swipeStartVal + (double)norm * 100.0,
                                          0.0, 100.0);
                    double r = std::round(v);
                    if (r != volume)
                    {
                        volume = r;
                        mpv_set_property_async(mpv, 0, "volume", MPV_FORMAT_DOUBLE,
                                               &volume);
                    }
                    int pct = (int)r;
                    if (gestureHud)
                        gestureHud->show(player_ui::GestureHud::Kind::Volume,
                                         (float)(r / 100.0),
                                         std::string(tr("Volume")) + " " +
                                             std::to_string(pct) + "%");
                }
            },
            brls::PanAxis::VERTICAL));
    }

    // Tap the padlock pill to toggle the lock -- like the Y button, and NOT
    // gated, so a tap on it is the way to unlock by touch too. (While locked
    // and idle the pill is hidden; a tap on the video flashes it, and a tap on
    // it then unlocks.)
    if (lockHint)
        lockHint->addGestureRecognizer(
            new brls::TapGestureRecognizer(lockHint, [this]() {
                singleTapPending = false;
                toggleLock();
            }));

    // Semi-transparent network/torrent info panel, toggled with ZR. Two columns:
    // the network/worker counters alone are longer than the screen is tall, so a
    // single column pushed the video section off the bottom where it could never
    // be read.
    infoOverlay = new brls::Box();
    infoOverlay->setAxis(brls::Axis::ROW);
    infoOverlay->setPositionType(brls::PositionType::ABSOLUTE);
    infoOverlay->setPositionTop(40.0f);
    infoOverlay->setPositionLeft(40.0f);
    infoOverlay->setWidth(960.0f);
    // An absolute-positioned box with auto height can lay out to zero size and
    // never render, so pin an explicit height big enough for all the lines.
    infoOverlay->setHeight(660.0f);
    infoOverlay->setPadding(16.0f, 20.0f, 16.0f, 20.0f);
    infoOverlay->setCornerRadius(8.0f);
    infoOverlay->setBackgroundColor(nvgRGBA(0, 0, 0, 150));
    infoOverlay->setVisibility(brls::Visibility::GONE);

    auto makeColumn = [&](float w) {
        auto* l = new brls::Label();
        l->setText("");
        // Small: the WORKERS list alone is ~17 lines and ran off the bottom of
        // the screen at a larger size.
        l->setFontSize(14);
        l->setTextColor(nvgRGB(235, 235, 235));
        l->setIsWrapping(true);
        l->setWidth(w);
        infoOverlay->addView(l);
        return l;
    };
    infoLabel  = makeColumn(520.0f);  // network + workers
    infoLabel2 = makeColumn(380.0f);  // video + source
    infoLabel2->setMarginLeft(20.0f);
    this->addView(infoOverlay);
}

double MpvView::startTargetSecs() const
{
    const double maxSecs = bufferSecs();
    if (!tfs)
    {
        double directCap = maxSecs <= 10.0 ? 2.5 : (maxSecs <= 15.0 ? 3.0 : 4.5);
        return std::min(maxSecs, directCap);
    }
    double torrentCap = maxSecs <= 15.0 ? 8.0 : maxSecs;
    double bytes      = (double)torrentfs_size(tfs);
    double rate       = rateEwma;
    // Until the bitrate and a settled rate are known, the preset decides.
    if (obsDur <= 1.0 || bytes <= 0.0 || rate <= 0.0 || rateSamples < 2)
        return std::min(maxSecs, torrentCap);
    double bitrate = bytes / obsDur;   // average, bytes per second
    double need    = 2.5 +
                  (bitrate * kStartRateMargin / rate - 1.0) * kStartDeficitSecs;
    if (need < 2.5) need = 2.5;
    if (need > torrentCap) need = torrentCap;
    return need;
}

void MpvView::startupMark(const char* what)
{
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - startupT0)
                  .count();
    brls::Logger::info("[startup] +{} ms {}", (long long)ms, what);
    // The short form for the ZR panel: the first word of each phase.
    std::string word(what);
    word = word.substr(0, word.find_first_of(" :("));
    char part[48];
    std::snprintf(part, sizeof(part), "%s%s %.1f", startupLine.empty() ? "" : "  ",
                  word.c_str(), (double)ms / 1000.0);
    startupLine += part;
}

void MpvView::updateLoadingOverlay()
{
    if (!loadingOverlay || openFailed)
        return;
    // Still asking TorrServer: the status line already says so, and the
    // engine's metadata counters below belong to some earlier magnet.
    if (viaTorrServer && !direct)
        return;

    // The engine isn't open yet: for a magnet that means we're walking the
    // swarm for whoever will serve the metadata, one peer at a time. Show that
    // count -- without it the screen looks frozen for a minute and there is no
    // way to tell a slow fetch from a hung one.
    if (!tfs && !direct)
    {
        int tried = torrent_meta_peers_tried;
        int total = torrent_meta_peers_total;
        if (statusLabel)
        {
            if (torrent_meta_state == META_ANNOUNCE && total == 0)
                statusLabel->setText(tr("Announcing to trackers..."));
            else if (total > 0)
                statusLabel->setText(std::string(tr("Metadata: peer ")) +
                                     std::to_string(tried) + " / " + std::to_string(total));
        }
        return;
    }

    // Buffering percent (cheap; refresh every frame so the bar is smooth).
    // The bar tracks how much video mpv has buffered toward the bufferSecs()
    // target; 100% is reached exactly when playback is allowed to start.
    int pct = 0;
    if (fileLoaded && mpv)
    {
        // Async-observed values (pumpEvents): no sync mpv call on this thread.
        double secs = obsCacheSecs;
        if (secs >= 0.0)
        {
            const double need = startTargetSecs();
            pct = (int)(secs / need * 100.0);
            if (secs >= need)
                ready = true;  // buffered enough -> unpause and show video
        }

        // Safety net for short files / a full demuxer cache: if there's nothing
        // left to read, don't wait for the full bufferSecs().
        if (obsCacheIdle && pct > 0)
            ready = true;
    }
    if (pct > 100)
        pct = 100;
    if (pct < 0)
        pct = 0;

    if (pct != shownPct)
    {
        shownPct = pct;
        barFill->setWidthPercentage((float)pct);
        char pb[16];
        std::snprintf(pb, sizeof(pb), "%d%%", pct);
        percentLabel->setText(pb);
    }

    // Text stats: refresh ~twice a second (each setText relayouts).
    auto now  = std::chrono::steady_clock::now();
    double dt = std::chrono::duration<double>(now - lastSample).count();
    if (dt >= 0.5 && direct)
    {
        lastSample = now;
        statusLabel->setText(fileLoaded ? tr("Buffering...") : tr("Connecting..."));
        char sbuf[192];
        std::snprintf(sbuf, sizeof(sbuf), "%s \xC2\xB7 %.1f%s",
                      urlHost(playUrl).c_str(),
                      obsCacheSpeed / (1024.0 * 1024.0), tr(" MB/s"));
        statsLabel->setText(sbuf);
    }
    else if (dt >= 0.5)
    {
        int64_t bytes = tfs ? torrentfs_bytes_recv(tfs) : 0;
        speedBps      = (double)(bytes - lastBytes) / dt;
        if (speedBps < 0)
            speedBps = 0;
        lastBytes  = bytes;
        lastSample = now;

        rateEwma = rateSamples++ == 0 ? speedBps : rateEwma * 0.7 + speedBps * 0.3;

        int peers = tfs ? torrentfs_peer_count(tfs) : 0;
        int64_t piecesDone = 0, piecesTotal = 0, playhead = 0;
        if (tfs)
            torrentfs_stats(tfs, &piecesDone, &piecesTotal, &playhead);
        if (tfs && !markedFirstPeer)
        {
            int live = 0;
            torrentfs_live_peers(tfs, &live, nullptr, nullptr);
            if (live > 0)
            {
                markedFirstPeer = true;
                startupMark("first peer connected");
            }
        }
        if (piecesDone > 0 && !markedFirstPiece)
        {
            markedFirstPiece = true;
            startupMark("first piece verified");
        }

        const char* status;
        if (!fileLoaded)
            status = (peers > 0) ? tr("Downloading header...")
                                 : tr("Connecting to peers...");
        else
            status = tr("Buffering...");
        statusLabel->setText(status);

        char sbuf[192];
        double spd = speedBps / (1024.0 * 1024.0);
        // "Peers: 12" rather than "12 peers": no plural forms to translate.
        std::snprintf(sbuf, sizeof(sbuf),
                      "%s%d \xC2\xB7 %.1f%s \xC2\xB7 %s%lld / %lld",
                      tr("Peers: "), peers, spd, tr(" MB/s"), tr("Pieces: "),
                      (long long)piecesDone, (long long)piecesTotal);
        statsLabel->setText(sbuf);
    }
}

void MpvView::updateBufferIndicator()
{
    if (!bufferOverlay || !mpv)
        return;

    // Show the badge when the demuxer has almost nothing buffered ahead (the
    // stream is struggling); hide it once it recovers. Small hysteresis so it
    // doesn't flicker.
    double secs = obsCacheSecs;  // async-observed; no sync mpv call per frame
    bool stalling = obsPausedForCache || (buffering ? (secs < 1.0) : (secs < 0.25));
    if (stalling != buffering)
    {
        buffering = stalling;
        bufferOverlay->setVisibility(stalling ? brls::Visibility::VISIBLE
                                              : brls::Visibility::GONE);
        if (bufSpinner)
            bufSpinner->animate(stalling);
    }
}

void MpvView::updateInfoOverlay()
{
    if (!infoOverlay || !infoShown)
        return;

    // Refresh ~twice a second (each setText relayouts).
    auto now  = std::chrono::steady_clock::now();
    double dt = std::chrono::duration<double>(now - infoLastSample).count();
    if (dt < 0.5)
        return;

    // A URL or local file: no engine, so what mpv knows is all there is to show.
    if (direct || viaTorrServer)
    {
        infoLastSample = now;
        const char* transport = localFile ? "local file" : "http (FFmpeg)";
        if (hlsProxy)
            transport = "hls_proxy (curl)";
        else if (mpvUrl.rfind("nxhls", 0) == 0)
            transport = "hls (curl)";
        else if (mpvUrl.rfind("nxhttp", 0) == 0)
            transport = "https (curl, range requests)";
        char m[512];
        std::snprintf(m, sizeof(m),
                      "%s\n"
                      "Host: %s\n"
                      "Transport: %s\n"
                      "Speed: %.1f MB/s\n"
                      "Buffered ahead: %.0f s\n"
                      "Last error: %s",
                      localFile      ? "LOCAL FILE"
                      : !viaTorrServer ? "DIRECT STREAM"
                      : direct       ? "TORRSERVER STREAM"
                                     : "TORRSERVER: waiting for the stream URL",
                      localFile ? "SD / Storage" : (playUrl.empty() ? "-" : urlHost(playUrl).c_str()),
                      transport,
                      obsCacheSpeed / (1024.0 * 1024.0), obsCacheSecs,
                      stream_http_err[0] ? stream_http_err : "-");
        infoLabel->setText(m);
        if (infoLabel2) infoLabel2->setText("");
        return;
    }

    // Before torrentfs_open returns there is no engine to report on -- but that
    // is exactly the phase (a magnet's metadata fetch) that used to look hung,
    // so show what IS happening rather than an empty panel.
    if (!tfs)
    {
        infoLastSample = now;
        int state = torrent_meta_state;
        int tried = torrent_meta_peers_tried;
        int total = torrent_meta_peers_total;
        int conn  = torrent_meta_connected;
        int trk   = torrent_meta_trackers;

        // Elapsed in the current fetch, reset when a fresh one starts (state
        // rewinds to parse/announce). Single player at a time, so a static is
        // enough and needs no header field.
        static std::chrono::steady_clock::time_point metaStart = now;
        static int lastState = -1;
        if (state != lastState && state <= META_ANNOUNCE)
            metaStart = now;
        lastState   = state;
        int elapsed = (int)std::chrono::duration<double>(now - metaStart).count();

        char m[512];
        std::snprintf(m, sizeof(m),
                      "METADATA FETCH\n"
                      "State: %s\n"
                      "Elapsed: %d s   Trackers: %d\n"
                      "Peers: tried %d / %d   reachable %d\n"
                      "Last peer error: %s",
                      torrent_meta_state_str(state), elapsed, trk, tried, total,
                      conn,
                      torrent_meta_last_err[0] ? torrent_meta_last_err : "-");
        infoLabel->setText(m);
        if (infoLabel2) infoLabel2->setText("");
        return;
    }

    int64_t bytes = torrentfs_bytes_recv(tfs);
    infoSpeed     = (double)(bytes - infoLastBytes) / dt;
    if (infoSpeed < 0)
        infoSpeed = 0;
    infoLastBytes  = bytes;
    infoLastSample = now;

    int peers    = torrentfs_peer_count(tfs);
    int incoming = torrentfs_incoming_count(tfs);
    int poolReady = 0, poolDropped = 0, poolPex = 0;
    torrentfs_pool_stats(tfs, nullptr, &poolReady, &poolDropped, &poolPex);
    int rotSlow = 0, rotChoked = 0;
    torrentfs_rotation_stats(tfs, &rotSlow, &rotChoked);
    int hedged = 0;
    int64_t dupBytes = 0;
    torrentfs_hedge_stats(tfs, &hedged, &dupBytes);
    int64_t done = 0, total = 0, ph = 0;
    torrentfs_stats(tfs, &done, &total, &ph);
    int pct = total > 0 ? (int)(done * 100 / total) : 0;

    // Worker diagnostics. These are what tell apart "bytes arrive but never
    // become a piece": choked = peers never let us request, sha_fail = pieces
    // complete but fail verification, fetch_fail = sessions die mid-piece.
    int c[10] = { 0 };
    torrentfs_debug_counts(tfs, c);
    int live = 0, peak = 0, connecting = 0;
    torrentfs_live_peers(tfs, &live, &peak, &connecting);
    int sockFail = 0, connTimeouts = 0;
    torrentfs_fail_kinds(tfs, &sockFail, &connTimeouts);
    int claiming = 0, idleUnchoked = 0;
    torrentfs_claim_stats(tfs, &claiming, &idleUnchoked);
    int bfEmpty = 0, bfOk = 0, bfBad = 0;
    torrentfs_bitfield_stats(tfs, &bfEmpty, &bfOk, &bfBad);
    int64_t wph = 0, wlo = 0, whi = 0;
    int claimFail = 0, claimOk = 0, inflight = 0;
    torrentfs_claim_debug(tfs, &wph, &wlo, &whi, &claimFail, &claimOk, &inflight);
    int cacheWrFail = 0, cacheRdShort = 0;
    int64_t cacheTotal = 0;
    torrentfs_cache_stats(tfs, &cacheWrFail, &cacheRdShort, &cacheTotal);
    char lastErr[128] = { 0 };
    torrentfs_last_err(tfs, lastErr, sizeof(lastErr));
    int64_t plen = torrentfs_piece_len(tfs);

    // Playback / decode stats from async property observations so ZR overlay
    // never blocks the render thread on a synchronous mpv_get_property().
    double buf      = obsCacheSecs;
    double fps      = obsFps;
    int64_t w       = obsWidth;
    int64_t h       = obsHeight;
    int64_t drop    = obsFrameDrops;
    int64_t decDrop = obsDecDrops;
    const char* hw =
        (!obsHwdec.empty() && obsHwdec != "no") ? obsHwdec.c_str() : "software";

    // Video buffered in RAM: mpv's demuxer forward cache. Only inspect
    // synchronously when mpv isn't stalled on cache I/O.
    int64_t ramBytes = 0;
    if (mpv && ready && !obsPausedForCache)
    {
        mpv_node node;
        if (mpv_get_property(mpv, "demuxer-cache-state", MPV_FORMAT_NODE, &node) >= 0)
        {
            if (node.format == MPV_FORMAT_NODE_MAP && node.u.list)
                for (int i = 0; i < node.u.list->num; i++)
                    if (std::strcmp(node.u.list->keys[i], "total-bytes") == 0 &&
                        node.u.list->values[i].format == MPV_FORMAT_INT64)
                        ramBytes = node.u.list->values[i].u.int64;
            mpv_free_node_contents(&node);
        }
    }

    // SD-card write rate: how fast verified pieces are landing in the cache.
    // Differentiates the engine's written-bytes counter -- NOT cacheTotal,
    // which is the (constant) size the cache must reach, whose delta showed a
    // permanent 0 here.
    int64_t cacheWritten = torrentfs_cache_written(tfs);
    double sdWrite = (double)(cacheWritten - infoLastCache) / dt;
    if (sdWrite < 0) sdWrite = 0;
    infoLastCache  = cacheWritten;

    // Syscall probes: calls/s (delta of the cumulative counts) plus the worst
    // single call since the last refresh. During a console-wide freeze the
    // panel cannot redraw, but the engine keeps recording -- the first refresh
    // after the freeze shows which call class was stuck, i.e. which OS service
    // (bsd or fs) the console was waiting on.
    uint32_t latN[5];
    uint64_t latUs[5];
    torrentfs_lat_stats(tfs, latN, latUs);
    unsigned latRate[5];
    unsigned long long latMs[5];
    for (int i = 0; i < 5; i++)
    {
        latRate[i]        = (unsigned)((latN[i] - infoLastLatN[i]) / (dt > 0 ? dt : 1));
        infoLastLatN[i]   = latN[i];
        latMs[i]          = latUs[i] / 1000;
    }

    // Thread heartbeats: ms since each engine thread last ran, @ the core it
    // ran on. A freeze with every syscall probe flat (poll/recv/send/sd all
    // low) is a *scheduling* stall, not an OS-service stall -- and only these
    // ages show it: the stalled thread's age balloons while survivors stay near
    // 0, and the cores say who starved whom. rd/wr legitimately idle when the
    // buffer is full (nothing to read/write), so watch net and ui.
    uint32_t hbAge[4];
    int hbCore[4];
    torrentfs_heartbeats(tfs, hbAge, hbCore);

    // Left column: everything about the swarm. Right column: what came out of
    // it -- the video, and the source it is being read from.
    // In RAM mode nothing hits the card, so the "written" rate is a RAM-store
    // rate: label it as such rather than "SD write", which read like disk I/O.
    const char* storeLabel = torrentfs_ram_active(tfs) ? "RAM store" : "SD write";
    char text[2048];
    std::snprintf(text, sizeof(text),
                  "NETWORK\n"
                  "Peers: %d (+%d incoming)\n"
                  "pool: %d ready   %d dropped (full)   %d via PEX\n"
                  "rotated out: %d slow   %d choked\n"
                  "hedged: %d blocks   wasted: %.1f MB\n"
                  "Speed: %.2f MB/s\n"
                  "Downloaded: %.1f MB\n"
                  "Pieces: %lld / %lld (%d%%)  piece=%lld KB\n"
                  "Buffer: %.1f s\n"
                  "\n"
                  "WORKERS\n"
                  "live now: %d   peak: %d   connecting: %d\n"
                  "downloading: %d   idle unchoked: %d\n"
                  "bitfield: %d empty   %d ok   %d bad\n"
                  "claim: ph=%lld win=[%lld,%lld)  ok=%d fail=%d\n"
                  "inflight pieces: %d\n"
                  "cache: %.2f GB  wr fail: %d  rd short: %d\n"
                  "%s: %.2f MB/s\n"
                  "sys calls/s | max ms (calm=%d):\n"
                  "poll %u|%llu  recv %u|%llu  send %u|%llu\n"
                  "sd wr %u|%llu  sd rd %u|%llu\n"
                  "hb(ms@core) net %u@%d wr %u@%d rd %u@%d ui %u@%d\n"
                  "conn ok/fail: %d / %d\n"
                  "fail: %d sock/local   %d timeout\n"
                  "unchoked: %d   choked: %d\n"
                  "piece ok: %d   fetch fail: %d   sha fail: %d\n"
                  "up: %d blocks (%d interested, %d req)\n"
                  "last err: %s",
                  peers, incoming, poolReady, poolDropped, poolPex,
                  rotSlow, rotChoked,
                  hedged, (double)dupBytes / (1024.0 * 1024.0),
                  infoSpeed / (1024.0 * 1024.0),
                  (double)bytes / (1024.0 * 1024.0), (long long)done,
                  (long long)total, pct, (long long)(plen / 1024), buf,
                  live, peak, connecting,
                  claiming, idleUnchoked,
                  bfEmpty, bfOk, bfBad,
                  (long long)wph, (long long)wlo, (long long)whi, claimOk, claimFail,
                  inflight,
                  (double)cacheTotal / (1024.0 * 1024.0 * 1024.0), cacheWrFail,
                  cacheRdShort,
                  storeLabel, sdWrite / (1024.0 * 1024.0),
                  torrentfs_calm(tfs),
                  latRate[0], latMs[0], latRate[1], latMs[1],
                  latRate[2], latMs[2],
                  latRate[3], latMs[3], latRate[4], latMs[4],
                  hbAge[0], hbCore[0], hbAge[1], hbCore[1],
                  hbAge[2], hbCore[2], hbAge[3], hbCore[3],
                  c[0], c[1],
                  sockFail, connTimeouts,
                  c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9],
                  lastErr[0] ? lastErr : "-");
    infoLabel->setText(text);

    // HEADER: the critical head/tail pieces mpv needs before playback -- the
    // ones fetched during "Downloading header..." (the container's moov atom
    // lives at both ends). Shows each one's live status so a stalled start is
    // visible. Counts mirror the engine's CRIT_HEAD / CRIT_TAIL; wlo is the
    // file's first absolute piece, so file-relative index i maps to wlo + i.
    auto pieceStat = [&](int64_t idx) -> std::string {
        int st = -1, have = 0, req = 0, nbtot = 0;
        torrentfs_piece_debug(tfs, idx, &st, &have, &req, &nbtot);
        switch (st)
        {
            case 2: return "ok";     // DONE
            case 3: return "wr";     // WRITING
            case 1:                  // ACTIVE: blocks in hand / total
            {
                char b[16];
                std::snprintf(b, sizeof(b), "%d/%d", have, nbtot);
                return b;
            }
            case 0: return "wait";   // NEEDED
            default: return "-";
        }
    };
    int critHead = 2, critTail = 3;
    torrentfs_crit(tfs, &critHead, &critTail);
    std::string hdr;
    char hb[64];
    for (int i = 0; i < critHead && i < total; i++)
    {
        std::snprintf(hb, sizeof(hb), "%s#%d %s", i ? "  " : "head ", i,
                      pieceStat(wlo + i).c_str());
        hdr += hb;
    }
    hdr += "\n";
    for (int i = 0; i < critTail; i++)
    {
        int64_t rel = total - critTail + i;
        if (rel < critHead) continue;   // tiny file: don't repeat the head
        std::snprintf(hb, sizeof(hb), "%s#%lld %s", i ? "  " : "tail ",
                      (long long)rel, pieceStat(wlo + rel).c_str());
        hdr += hb;
    }

    // DOWNLOADING: the pieces being assembled right now (claimed + in flight),
    // sorted by index, each with blocks-in-hand / total. File-relative indices
    // (idx - wlo) so they line up with the HEADER list above.
    int64_t aidx[16];
    int ahave[16], atot[16];
    int an = torrentfs_active_pieces(tfs, aidx, ahave, atot, 16);
    for (int i = 0; i < an; i++)          // insertion sort by index (<=16)
        for (int j = i + 1; j < an; j++)
            if (aidx[j] < aidx[i])
            {
                int64_t ti = aidx[i]; aidx[i] = aidx[j]; aidx[j] = ti;
                int th = ahave[i]; ahave[i] = ahave[j]; ahave[j] = th;
                int tt = atot[i]; atot[i] = atot[j]; atot[j] = tt;
            }
    std::string dl;
    char db[48];
    for (int i = 0; i < an; i++)
    {
        std::snprintf(db, sizeof(db), "%s#%lld %d/%d", i ? "  " : "",
                      (long long)(aidx[i] - wlo), ahave[i], atot[i]);
        dl += db;
    }
    if (dl.empty()) dl = "-";

    std::string codecLine = obsVideoFormat.empty() ? "-" : obsVideoFormat;
    if (!obsVideoFormat.empty() && !obsPixFmt.empty())
        codecLine += " (" + obsPixFmt + ")";

    char right[1536];
    std::snprintf(right, sizeof(right),
                  "VIDEO\n"
                  "%lldx%lld @ %.3f fps\n"
                  "Codec: %s\n"
                  "Decode: %s\n"
                  "Dropped: %lld (decoder %lld)\n"
                  "RAM buffer: %.0f MB\n"
                  "\n"
                  "SOURCE\n"
                  "%s\n"
                  "%.2f GB  %lld pieces of %lld KB\n"
                  "\n"
                  "METADATA\n"
                  "Peers tried: %d / %d\n"
                  "\n"
                  "STARTUP (s from open)\n"
                  "%s\n"
                  "\n"
                  "HEADER\n"
                  "%s\n"
                  "\n"
                  "DOWNLOADING\n"
                  "%s",
                  (long long)w, (long long)h, fps,
                  codecLine.c_str(),
                  hw, (long long)drop, (long long)decDrop,
                  (double)ramBytes / (1024.0 * 1024.0),
                  torrentfs_name(tfs),
                  (double)torrentfs_size(tfs) / (1024.0 * 1024.0 * 1024.0),
                  (long long)total, (long long)(plen / 1024),
                  torrent_meta_peers_tried, torrent_meta_peers_total,
                  startupLine.empty() ? "-" : startupLine.c_str(),
                  hdr.c_str(), dl.c_str());
    if (infoLabel2) infoLabel2->setText(right);
}

void MpvView::logStats()
{
    auto now = std::chrono::steady_clock::now();

    // A URL has no engine to log, but the Stremio watch-state sync rides on
    // this 2 s cadence too and must keep running.
    if (direct)
    {
        if (!statsStarted)
        {
            statsStarted    = true;
            statsLastSample = now;
            return;
        }
        if (std::chrono::duration<double>(now - statsLastSample).count() < 2.0)
            return;
        statsLastSample = now;
        if (ready && mpv)
        {
            if (obsPos > 0) lastPosSec = obsPos;
            if (obsDur > 0) lastDurSec = obsDur;
            maybePushWatchState(false);
        }
        return;
    }

    if (!tfs)
        return;

    if (!statsStarted)
    {
        statsStarted    = true;
        statsStart      = now;
        statsLastSample = now;
        statsLastBytes  = torrentfs_bytes_recv(tfs);
        return;
    }
    double dt = std::chrono::duration<double>(now - statsLastSample).count();
    if (dt < 2.0)
        return;

    // Piggyback on this 2 s cadence: keep the last known playback position for
    // the Stremio watch-state sync, and push it out every couple of minutes.
    if (ready && mpv)
    {
        // Async-observed (pumpEvents): this runs on the UI thread, which must
        // not block on the mpv core.
        if (obsPos > 0) lastPosSec = obsPos;
        if (obsDur > 0) lastDurSec = obsDur;
        maybePushWatchState(false);
    }

    int64_t bytes  = torrentfs_bytes_recv(tfs);
    int64_t stored = torrentfs_stored_bytes(tfs);
    double kbps    = (double)(bytes - statsLastBytes) / dt / 1024.0;
    statsLastBytes = bytes;
    statsLastSample = now;
    int elapsed = (int)std::chrono::duration<double>(now - statsStart).count();

    int64_t done = 0, total = 0, ph = 0;
    torrentfs_stats(tfs, &done, &total, &ph);
    int live = 0, peak = 0, connecting = 0;
    torrentfs_live_peers(tfs, &live, &peak, &connecting);
    int claiming = 0, idle = 0;
    torrentfs_claim_stats(tfs, &claiming, &idle);
    int bfEmpty = 0, bfOk = 0, bfBad = 0;
    torrentfs_bitfield_stats(tfs, &bfEmpty, &bfOk, &bfBad);
    int64_t wph = 0, wlo = 0, whi = 0;
    int cFail = 0, cOk = 0, infl = 0;
    torrentfs_claim_debug(tfs, &wph, &wlo, &whi, &cFail, &cOk, &infl);
    int wrFail = 0, rdShort = 0;
    int64_t cacheTotal = 0;
    torrentfs_cache_stats(tfs, &wrFail, &rdShort, &cacheTotal);
    int sockFail = 0, tmo = 0;
    torrentfs_fail_kinds(tfs, &sockFail, &tmo);
    int c[10] = { 0 };
    torrentfs_debug_counts(tfs, c);
    char lastErr[128] = { 0 };
    torrentfs_last_err(tfs, lastErr, sizeof(lastErr));

    double buf = obsCacheSecs;  // async-observed; no sync mpv call here

    // The piece the player is blocked on: when ph freezes, this says why.
    int pst = -1, phv = 0, prq = 0, ptot = 0;
    torrentfs_piece_debug(tfs, ph, &pst, &phv, &prq, &ptot);
    static const char* kSt[] = { tr("NEEDED"), tr("INFLIGHT"), tr("DONE"), tr("VERIFYING") };
    const char* pstName = (pst >= 0 && pst <= 3) ? kSt[pst] : "?";

    // Syscall-latency peaks since the last sample: during a console freeze
    // these say which OS service stalled (bsd for poll/recv/send, fs for
    // w/rd) and for how long. Reading clears the peaks, which the ZR panel
    // also does -- with the panel open the two readers split the values, so
    // trust the log only when the panel is closed.
    uint32_t latN[5];
    uint64_t latUs[5];
    torrentfs_lat_stats(tfs, latN, latUs);
    // Calls per interval too (cumulative counts, so panel reads don't skew
    // them): distinguishes "netloop starved" (few calls) from "idle" (few
    // calls, but nothing pending) vs "busy and fast" (many calls, low max).
    uint32_t latC[5];
    for (int i = 0; i < 5; i++)
    {
        latC[i]          = latN[i] - statsLastLatN[i];
        statsLastLatN[i] = latN[i];
    }

    // Thread heartbeats: age (ms since the thread last ran) @ the core it
    // last ran on. During a freeze the stalled threads' ages balloon while
    // the survivors stay near 0 -- and the cores say who shares a starving
    // core with whom. Note: the stats thread itself must be alive to log, so
    // the first line AFTER a freeze carries the peak ages.
    uint32_t hbAge[4];
    int hbCore[4];
    torrentfs_heartbeats(tfs, hbAge, hbCore);

    // One line per sample, fixed field order, so the whole run can be read as a
    // trend (and grepped) instead of guessed at from a screenshot.
    brls::Logger::info(
        "[stats] t={}s spd={:.0f}KB/s dl={:.1f}MB stored={:.1f}MB dup={:.1f}MB "
        "pc={}/{} buf={:.1f}s | "
        "live={} peak={} conn={} dling={} idle={} | bf={}/{}/{} | "
        "claim ph={} win=[{},{}) ok={} fail={} infl={} | "
        "PH-PIECE {} have={}/{} req={} | "
        "cache={:.2f}GB wr_fail={} rd_short={} | "
        "conn_ok={} conn_fail={} sock={} tmo={} | "
        "unchoked={} pok={} ffail={} sha={} | up={} int={} req={} | "
        "lat p={}:{} r={}:{} s={}:{} w={}:{} rd={}:{} maxms:calls | "
        "hb net={}@{} wr={}@{} rd={}@{} ui={}@{} ms@core | "
        "calm={} | err={}",
        elapsed, kbps, (double)bytes / (1024.0 * 1024.0),
        (double)stored / (1024.0 * 1024.0),
        (double)(bytes - stored) / (1024.0 * 1024.0), (long long)done,
        (long long)total, buf,
        live, peak, connecting, claiming, idle,
        bfEmpty, bfOk, bfBad,
        (long long)wph, (long long)wlo, (long long)whi, cOk, cFail, infl,
        pstName, phv, ptot, prq,
        (double)cacheTotal / (1024.0 * 1024.0 * 1024.0), wrFail, rdShort,
        c[0], c[1], sockFail, tmo,
        c[2], c[4], c[5], c[6], c[7], c[8], c[9],
        (unsigned long long)(latUs[0] / 1000), latC[0],
        (unsigned long long)(latUs[1] / 1000), latC[1],
        (unsigned long long)(latUs[2] / 1000), latC[2],
        (unsigned long long)(latUs[3] / 1000), latC[3],
        (unsigned long long)(latUs[4] / 1000), latC[4],
        hbAge[0], hbCore[0], hbAge[1], hbCore[1],
        hbAge[2], hbCore[2], hbAge[3], hbCore[3],
        torrentfs_calm(tfs),
        lastErr[0] ? lastErr : "-");
}

// Reports the watched position to the Stremio API. Rate-limited to one push
// every 2 minutes unless `force` (teardown). Below ~30 s of playback nothing is
// sent: opening a stream and backing out should not rewrite the account's
// "continue watching" position.
void MpvView::maybePushWatchState(bool force)
{
    if (watch.authKey.empty() || watch.itemId.empty())
        return;

    // Finished an episode that has a next one -- reached EOF, or stopped within
    // the last 5% (people press B over the credits instead of waiting for EOF,
    // and >=95% is exactly what Continue Watching filters out). Advance the
    // library pointer to the next episode instead of recording this one at
    // ~100%, which would push the show out of Continue Watching. A ~1% offset
    // keeps it inside the window; resumeFrom() ignores anything under 60 s, so
    // opening it still starts from the beginning.
    bool finished = ended ||
                    (lastDurSec > 0.0 && lastPosSec >= lastDurSec * 0.95);
    if (force && finished && !watch.nextVideoId.empty())
    {
        double dur = lastDurSec > 0.0 ? lastDurSec : 2400.0;
        double off = dur * 0.01;
        if (off > 55.0) off = 55.0;
        stremio::pushWatchStateAsync(watch.authKey, watch.itemId,
                                     watch.nextVideoId, off, dur);
        return;
    }

    if (lastPosSec < 30.0)
        return;
    auto now = std::chrono::steady_clock::now();
    if (!force && watchPushValid &&
        std::chrono::duration<double>(now - watchPushLast).count() < 120.0)
        return;
    watchPushLast  = now;
    watchPushValid = true;
    stremio::pushWatchStateAsync(watch.authKey, watch.itemId, watch.videoId,
                                 lastPosSec, lastDurSec);
}

void MpvView::maybeUpdateHistory(bool force)
{
    // Need at least 15 seconds of playback or finished video
    if (lastPosSec < 15.0 && !ended)
        return;

    auto now = std::chrono::steady_clock::now();
    if (!force && historyUpdateValid &&
        std::chrono::duration<double>(now - historyUpdateLast).count() < 15.0)
        return;
    historyUpdateLast  = now;
    historyUpdateValid = true;

    bool finished = ended || (lastDurSec > 0.0 && lastPosSec >= lastDurSec * 0.95);

    history::Item it;
    if (watch.online.active)
    {
        it.source = online::makeOnlineSourceUri(
            { watch.online.pluginId, watch.online.balancerId, watch.online.voiceName });
        it.sourceType = "Online";
    }
    else
    {
        it.source = currentSource;
        it.sourceType = currentSourceType;
    }
    it.fileIndex = currentFileIndex;
    it.title = !currentTitle.empty() ? currentTitle :
               (!watch.displayTitle.empty() ? watch.displayTitle : currentSource);
    it.posterPath = art.posterPath;
    it.positionSec = finished ? 0.0 : lastPosSec;
    it.durationSec = lastDurSec;
    it.completed = finished;
    it.stremioAuthKey = watch.authKey;
    it.stremioItemId = watch.itemId;
    it.stremioVideoId = watch.videoId;
    it.stremioType = watch.type;
    it.tmdbId  = watch.content.tmdbId;
    it.series  = watch.content.isSeries();
    it.season  = watch.season;
    it.episode = watch.episode;
    it.id = history::makeId(it.source, it.fileIndex, it.stremioVideoId);

    // Only the final write (the player closing) waits for the SD card; the
    // periodic one is handed to a background thread so it cannot drop a frame.
    history::record(it, force);

    // A catalog title: progress against the film / the episode, whatever file
    // it came from (library.cpp writes in the background).
    if (watch.content.tmdbId > 0)
        library::recordProgress(watch.content, watch.season, watch.episode, lastPosSec,
                                lastDurSec, finished, it.source, currentFileIndex,
                                it.sourceType);
}

// Start aiming a seek: the cursor starts where playback is. The stick and a
// drag also pause the picture while they aim (`pause`); D-pad steps do not.
void MpvView::beginSeek(bool pause)
{
    seeking = true;
    // Async-observed values: even this one-shot must not block the UI thread
    // if the user scrubs during an mpv hiccup.
    seekDur    = obsDur;
    seekTarget = obsPos;
    seekPaused = pause;
    if (pause && mpv) mpv_set_property_string(mpv, "pause", "yes");
    seekHeld       = 0.0;
    seekFrameValid = false;
    seekLastInput  = std::chrono::steady_clock::now();
}

// The seek happens once the input has stopped for a moment: a run of D-pad
// presses, a stick sweep, is one seek at the end rather than one per step.
void MpvView::updateSeekCommit()
{
    if (!seeking || seekHold) return;
    auto idle  = std::chrono::steady_clock::now() - seekLastInput;
    int waitMs = seekPaused ? 1200 : (dtSeeking ? kDoubleTapCommitMs : 900);
    if (idle >= std::chrono::milliseconds(waitMs)) commitSeek();
}

void MpvView::onVideoTap(brls::Point pos, brls::Sound* sound)
{
    if (hasOverlay()) return;
    if (platform_ui::isMobile())
    {
        float st = 0.0f, sr = 0.0f, sb = 0.0f, sl = 0.0f;
        platform_ui::safeInsets(st, sr, sb, sl);
        float w = getWidth();
        float x0 = getX();
        float edgeL = std::max(28.0f, sl + 18.0f);
        float edgeR = std::max(28.0f, sr + 18.0f);
        if (pos.x < x0 || pos.x > x0 + w || pos.x - x0 < edgeL || (x0 + w) - pos.x < edgeR)
            return;
    }
    if (controlsLocked)
    {
        singleTapPending = false;
        flashLock();
        return;
    }
    if (!ready || !mpv) return;

    float w  = getWidth();
    float rx = (w > 0.0f) ? (pos.x - getX()) / w : 0.5f;
    int dir  = (rx < kDoubleTapZoneFrac) ? -1 : (rx > 1.0f - kDoubleTapZoneFrac ? 1 : 0);
    if (obsDur <= 0.0) dir = 0;
    // Empty areas of the visible bars should only toggle the panel, not seek.
    if (controlsShown &&
        ((topBar && topBar->getFrame().pointInside(pos)) ||
         (bottomBar && bottomBar->getFrame().pointInside(pos))))
        dir = 0;

    auto now = std::chrono::steady_clock::now();
    if (dtSeeking)
    {
        if (dir != 0 && dir == dtDir)
        {
            singleTapPending = false;
            applyDoubleTapSeek(dir, pos);
            if (sound) *sound = brls::SOUND_FOCUS_CHANGE;
            return;
        }
        if (dir != 0 && dir != dtDir)
        {
            commitSeek();
            // Fall through to arm singleTapPending for the opposite side.
        }
        else
        {
            commitSeek();
            setControlsVisible(!controlsShown);
            return;
        }
    }

    if (singleTapPending)
    {
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - singleTapAt).count();
        if (dir != 0 && dir == singleTapDir && elapsed <= kDoubleTapWindowMs)
        {
            singleTapPending = false;
            dtSeeking        = true;
            dtDir            = dir;
            dtStartPos       = seeking ? seekTarget : obsPos;
            applyDoubleTapSeek(dir, pos);
            if (sound) *sound = brls::SOUND_FOCUS_CHANGE;
            return;
        }
        if (dir == 0)
        {
            singleTapPending = false;
            setControlsVisible(!controlsShown);
            return;
        }
        singleTapPending = true;
        singleTapDir     = dir;
        singleTapAt      = now;
        return;
    }

    if (dir == 0)
    {
        setControlsVisible(!controlsShown);
        return;
    }
    singleTapPending = true;
    singleTapDir     = dir;
    singleTapAt      = now;
}

void MpvView::applyDoubleTapSeek(int dir, brls::Point pos)
{
    if (!seeking)
    {
        beginSeek(false);
        seekSteps  = 0;
        dtStartPos = seekTarget;
    }
    seekTarget += dir * kDoubleTapStepSecs;
    if (seekTarget < 0.0) seekTarget = 0.0;
    if (seekDur > 0.0 && seekTarget > seekDur) seekTarget = seekDur;
    auto now      = std::chrono::steady_clock::now();
    dtLastTapAt   = now;
    seekLastInput = now;
    if (controlsShown) pokeControls();

    double delta = seekTarget - dtStartPos;
    int secs     = (int)std::round(std::fabs(delta));
    std::string dStr =
        (secs > 0)
            ? (std::string(delta >= 0.0 ? "+" : "-") + std::to_string(secs) + tr(" s"))
            : "";
    if (seekRipple)
        seekRipple->trigger(dir, dStr, fmtTime(seekTarget), pos, kDoubleTapCommitMs,
                            kDoubleTapFadeMs);
}

void MpvView::updateDoubleTap()
{
    if (singleTapPending)
    {
        if (hasOverlay() || controlsLocked || !ready)
            singleTapPending = false;
        else if (std::chrono::steady_clock::now() - singleTapAt >=
                 std::chrono::milliseconds(kDoubleTapWindowMs))
        {
            singleTapPending = false;
            setControlsVisible(!controlsShown);
        }
    }
    if (dtSeeking && !seeking) dtSeeking = false;
}

// The sticks, driven every frame from the axes rather than from button events:
// only the axis carries how far it is pushed, which is what makes a slow nudge
// and a fast sweep the same scrub. (borealis' own stick events -- the
// BUTTON_NAV_* ones -- are swallowed in registerPlayerActions.)
//
// A push is either a scrub or a step, decided as it leaves the centre:
//   - sideways on the timeline, or with the panel down: scrub, analog;
//   - sideways on the buttons: a D-pad press, repeating while held;
//   - up / down anywhere: a D-pad press (panel up, timeline <-> buttons).
void MpvView::updateStickSeek()
{
    if (!ready || !mpv)
        return;
    // A side panel has the cursor, but the stick is polled straight off the
    // controller rather than routed through focus -- so without this it would
    // go on scrubbing the video from under an open menu. The push in progress
    // is dropped and the stick must return to centre before acting again.
    if (hasOverlay())
    {
        stickMode        = StickMode::None;
        seekHeld         = 0.0;
        stickWaitNeutral = true;
        return;
    }

    brls::ControllerState st {};
    brls::Application::getPlatform()->getInputManager()->updateUnifiedControllerState(&st);
    // Either stick works -- take whichever is pushed further from centre, so
    // the right Joy-Con's stick works the same as the left one. Y grows
    // downwards (borealis flips the hardware's axis).
    auto stronger = [](float a, float b) { return std::fabs(a) >= std::fabs(b) ? a : b; };
    float x  = stronger(st.axes[brls::ControllerAxis::LEFT_X], st.axes[brls::ControllerAxis::RIGHT_X]);
    float y  = stronger(st.axes[brls::ControllerAxis::LEFT_Y], st.axes[brls::ControllerAxis::RIGHT_Y]);
    float ax = std::fabs(x), ay = std::fabs(y);

    bool pushed = ax >= kStickDeadzone || ay >= kStickDeadzone;

    if (stickWaitNeutral)
    {
        if (!pushed) stickWaitNeutral = false;
        stickWasPushed = pushed;
        stickMode      = StickMode::None;
        seekHeld       = 0.0;
        return;
    }

    // Locked: the stick is a blocked input like any other, so it flashes the
    // pill. Once per push, not once per frame: re-arming the timer every frame
    // would pin the pill on screen for as long as the stick is held.
    if (controlsLocked)
    {
        if (pushed && !stickWasPushed) flashLock();
        stickWasPushed = pushed;
        stickMode      = StickMode::None;
        return;
    }
    stickWasPushed = pushed;

    auto now = std::chrono::steady_clock::now();
    double dt = seekFrameValid
                    ? std::chrono::duration<double>(now - seekLastFrame).count()
                    : 0.0;
    seekLastFrame  = now;
    seekFrameValid = true;
    if (dt > 0.25) dt = 0.25;  // a hitch must not teleport the cursor

    if (!pushed)
    {
        seekHeld  = 0.0;  // released: next push starts slow again
        stickMode = StickMode::None;
        return;
    }

    if (stickMode == StickMode::None)
    {
        bool onButtons = controlsShown && (zone == Zone::Buttons || zone == Zone::SubChip);
        if (ax >= ay && !onButtons)
            stickMode = StickMode::Scrub;
        else if (ax >= ay && ax >= kStickStep)
        {
            stickMode = StickMode::Step;
            stickCmd  = x < 0 ? Cmd::Left : Cmd::Right;
        }
        else if (ay > ax && ay >= kStickStep)
        {
            stickMode = StickMode::Step;
            stickCmd  = y < 0 ? Cmd::Up : Cmd::Down;
        }
        else
            return;  // not far enough yet to tell which

        if (stickMode == StickMode::Step)
        {
            command(stickCmd);
            stickRepeatAt = now + std::chrono::milliseconds(kStickRepeatMs);
            return;
        }
    }

    if (stickMode == StickMode::Step)
    {
        // Held sideways on the buttons: walk along them. Up/down have only
        // two rows to go between, so they do not repeat.
        bool along = (stickCmd == Cmd::Left || stickCmd == Cmd::Right) && controlsShown &&
                     zone == Zone::Buttons && ax >= kStickStep;
        if (along && now >= stickRepeatAt)
        {
            command(stickCmd);
            stickRepeatAt = now + std::chrono::milliseconds(kStickRepeatNext);
        }
        return;
    }

    // Scrub: only the sideways tilt counts.
    if (ax < kStickDeadzone)
    {
        seekHeld = 0.0;
        return;
    }

    if (!seeking)
    {
        beginSeek(true);
        seekFrameValid = true;
        seekLastFrame  = now;
    }
    // The timeline is where the stick works: put the cursor there with it.
    if (!controlsShown)
    {
        zone = Zone::Timeline;
        setControlsVisible(true);
    }
    else if (zone != Zone::Timeline)
        setZone(Zone::Timeline);
    pokeControls();
    seekLastInput = now;  // held: no commit yet

    seekHeld += dt;
    double ramp = 1.0 + (kSeekAccelMax - 1.0) *
                            (seekHeld < kSeekAccelSecs ? seekHeld / kSeekAccelSecs : 1.0);
    // Square the tilt: fine control near centre, full speed at the edge.
    double tilt = (double)x;
    double rate = tilt * (tilt < 0 ? -tilt : tilt) * kSeekBaseRate * ramp;

    seekTarget += rate * dt;
    if (seekTarget < 0.0) seekTarget = 0.0;
    if (seekDur > 0.0 && seekTarget > seekDur) seekTarget = seekDur;
}

namespace
{
// setText relayouts, and these are refreshed every frame: only on a change.
void setIfChanged(brls::Label* l, const std::string& s)
{
    if (l && l->getFullText() != s) l->setText(s);
}
} // namespace

void MpvView::buildControls()
{
    const NVGcolor white = nvgRGB(255, 255, 255);
    const NVGcolor dim   = nvgRGB(196, 196, 202);

    // ---- top: title (+ episode / file) on the left, clock on the right ----
    auto* top = new player_ui::Shade(true, 210);
    top->setPositionType(brls::PositionType::ABSOLUTE);
    top->setPositionTop(0.0f);
    top->setPositionLeft(0.0f);
    top->setWidthPercentage(100.0f);
    top->setHeight(160.0f);
    top->setAxis(brls::Axis::ROW);
    top->setAlignItems(brls::AlignItems::FLEX_START);
    top->setPadding(36.0f, 60.0f, 0.0f, 60.0f);
    top->setVisibility(brls::Visibility::GONE);
    {
#if defined(__ANDROID__) || defined(ANDROID)
        backBtn = new player_ui::Button(player_ui::Icon::Back, tr("Back"), 48.0f);
        backBtn->setMargins(0.0f, 14.0f, 0.0f, -6.0f);
        backBtn->addGestureRecognizer(new brls::TapGestureRecognizer(backBtn, [this]() {
            singleTapPending = false;
            if (controlsLocked) { flashLock(); return; }
            brls::Application::popActivity();
        }));
        top->addView(backBtn);
#endif

        topLeft = new brls::Box();
        topLeft->setAxis(brls::Axis::COLUMN);
        topLeft->setGrow(1.0f);
        topLeft->setShrink(1.0f);
        topLeft->setMarginRight(30.0f);

        barTitle = new brls::Label();
        barTitle->setText(pauseTitle);
        barTitle->setFontSize(28.0f);
        barTitle->setTextColor(white);
        barTitle->setSingleLine(true);
        topLeft->addView(barTitle);

        // The episode, or the file of the pack that is playing.
        barSubtitle = new brls::Label();
        std::string sub = episodeLabelOf(watch.videoId);
        if (sub.empty() && watch.content.tmdbId > 0 && watch.season > 0 && watch.episode > 0)
            sub = tr("Season ") + std::to_string(watch.season) + " \xC2\xB7 " +
                  tr("Episode ") + std::to_string(watch.episode);
        barSubtitle->setText(sub);
        barSubtitle->setFontSize(18.0f);
        barSubtitle->setTextColor(dim);
        barSubtitle->setSingleLine(true);
        barSubtitle->setMarginTop(6.0f);
        barSubtitle->setVisibility(sub.empty() ? brls::Visibility::GONE
                                               : brls::Visibility::VISIBLE);
        topLeft->addView(barSubtitle);
        top->addView(topLeft);

        auto* right = new brls::Box();
        right->setAxis(brls::Axis::COLUMN);
        right->setAlignItems(brls::AlignItems::FLEX_END);

        // The battery, then the clock, on one line.
        auto* clockRow = new brls::Box();
        clockRow->setAxis(brls::Axis::ROW);
        clockRow->setAlignItems(brls::AlignItems::CENTER);

        barBattery = new player_ui::Battery();
        barBattery->setMarginRight(8.0f);
        clockRow->addView(barBattery);

        barBatteryPct = new brls::Label();
        barBatteryPct->setText("");
        barBatteryPct->setFontSize(20.0f);
        barBatteryPct->setTextColor(dim);
        barBatteryPct->setMarginRight(22.0f);
        clockRow->addView(barBatteryPct);

        barClock = new brls::Label();
        barClock->setText("");
        barClock->setFontSize(28.0f);
        barClock->setTextColor(white);
        barClock->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        clockRow->addView(barClock);
        right->addView(clockRow);

        barEnds = new brls::Label();
        barEnds->setText("");
        barEnds->setFontSize(17.0f);
        barEnds->setTextColor(dim);
        barEnds->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        barEnds->setMarginTop(6.0f);
        right->addView(barEnds);
        top->addView(right);
    }
    this->addView(top);
    topBar = top;

    // ---- bottom: the timeline over the row of buttons ---------------------
    auto* bot = new player_ui::Shade(false, 225);
    bot->setPositionType(brls::PositionType::ABSOLUTE);
    bot->setPositionBottom(0.0f);
    bot->setPositionLeft(0.0f);
    bot->setWidthPercentage(100.0f);
    bot->setHeight(236.0f);
    bot->setAxis(brls::Axis::COLUMN);
    bot->setJustifyContent(brls::JustifyContent::FLEX_END);
    bot->setPadding(0.0f, 60.0f, 28.0f, 60.0f);
    bot->setVisibility(brls::Visibility::GONE);

    timeRow = new brls::Box();
    timeRow->setAxis(brls::Axis::ROW);
    timeRow->setAlignItems(brls::AlignItems::CENTER);
    timeRow->setHeight(44.0f);
    timeRow->setMarginBottom(28.0f);
    {
        // Fixed widths, or the bar jitters: a Label sizes to its text, so every
        // "9:59" -> "10:00" would shove the track a few pixels.
        timeCur = new brls::Label();
        timeCur->setText("0:00");
        timeCur->setFontSize(21.0f);
        timeCur->setTextColor(white);
        timeCur->setWidth(100.0f);
        timeCur->setHorizontalAlign(brls::HorizontalAlign::LEFT);
        timeRow->addView(timeCur);

        timeline = new player_ui::Timeline();
        timeline->setMargins(0.0f, 16.0f, 0.0f, 16.0f);
        timeRow->addView(timeline);

        timeTotal = new brls::Label();
        timeTotal->setText("0:00");
        timeTotal->setFontSize(21.0f);
        timeTotal->setTextColor(white);
        timeTotal->setWidth(100.0f);
        timeTotal->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        timeRow->addView(timeTotal);
    }
    bot->addView(timeRow);

    auto* btnRow = new brls::Box();
    btnRow->setAxis(brls::Axis::ROW);
    btnRow->setAlignItems(brls::AlignItems::CENTER);
    btnRow->setHeight(76.0f);
    {
        auto* leftGroup = new brls::Box();
        leftGroup->setAxis(brls::Axis::ROW);
        leftGroup->setAlignItems(brls::AlignItems::CENTER);
        leftGroup->setMarginLeft(-6.0f);  // the first disc's edge on the inset

        auto* spacer = new brls::Box();
        spacer->setGrow(1.0f);

        auto* rightGroup = new brls::Box();
        rightGroup->setAxis(brls::Axis::ROW);
        rightGroup->setAlignItems(brls::AlignItems::CENTER);
        rightGroup->setMarginRight(-6.0f);

        struct Def
        {
            int id;
            player_ui::Icon icon;
            const char* caption;
            float size;
        };
        const Def defs[BTN_COUNT] = {
            { BTN_PREV, player_ui::Icon::Prev, tr("Previous episode"), 60.0f },
            { BTN_REWIND, player_ui::Icon::Rewind, tr("Rewind"), 60.0f },
            { BTN_PLAY, player_ui::Icon::Pause, tr("Pause"), 72.0f },
            { BTN_FORWARD, player_ui::Icon::Forward, tr("Forward"), 60.0f },
            { BTN_NEXT, player_ui::Icon::Next, tr("Next episode"), 60.0f },
            { BTN_EPISODES, player_ui::Icon::Episodes, tr("Episodes"), 60.0f },
            { BTN_AUDIO, player_ui::Icon::Audio, tr("Audio track"), 60.0f },
            { BTN_SUBS, player_ui::Icon::Subtitles, tr("Subtitles"), 60.0f },
            { BTN_SETTINGS, player_ui::Icon::Settings, tr("Settings"), 60.0f },
            { BTN_LOCK, player_ui::Icon::LockOpen, tr("Lock"), 60.0f },
        };
        for (const Def& d : defs)
        {
            auto* b = new player_ui::Button(d.icon, d.caption, d.size);
            int id  = d.id;
            b->addGestureRecognizer(new brls::TapGestureRecognizer(b, [this, id]() {
                singleTapPending = false;
                if (controlsLocked && id != BTN_LOCK) { flashLock(); return; }
                focusBtn = id;
                zone     = Zone::Buttons;
                pokeControls();
                activateButton(id);
            }));
            buttons[id] = b;
            (id <= BTN_NEXT ? leftGroup : rightGroup)->addView(b);
        }
        btnRow->addView(leftGroup);
        btnRow->addView(spacer);
        btnRow->addView(rightGroup);
    }
    bot->addView(btnRow);
    this->addView(bot);
    bottomBar = bot;

    // The subtitles chip (see toggleSubtitles): a child of the player itself,
    // placed over the button once the row is laid out (placeSubChip).
    subChip = new player_ui::Chip();
    subChip->setPositionType(brls::PositionType::ABSOLUTE);
    subChip->setVisibility(brls::Visibility::GONE);
    subChip->addGestureRecognizer(new brls::TapGestureRecognizer(subChip, [this]() {
        singleTapPending = false;
        if (controlsLocked) { flashLock(); return; }
        pokeControls();
        toggleSubtitles();
    }));
    this->addView(subChip);

    // Tap the timeline to jump there; drag along it to aim, the seek is done
    // on release -- one seek instead of one per pixel.
    timeRow->addGestureRecognizer(new brls::TapGestureRecognizer(
        [this](brls::TapGestureStatus status, brls::Sound*) {
            singleTapPending = false;
            if (controlsLocked) { flashLock(); return; }
            if (status.state != brls::GestureState::END || !timeline) return;
            seekToFraction(timeline->fractionAt(status.position.x));
        }));
    timeRow->addGestureRecognizer(new brls::PanGestureRecognizer(
        [this](brls::PanGestureStatus status, brls::Sound*) {
            singleTapPending = false;
            if (controlsLocked) { flashLock(); return; }
            if (!ready || !mpv || !timeline || obsDur <= 0.0) return;
            double frac = timeline->fractionAt(status.position.x);
            if (status.state == brls::GestureState::END)
            {
                seekHold = false;
                seekToFraction(frac);
                return;
            }
            if (status.state == brls::GestureState::FAILED ||
                status.state == brls::GestureState::INTERRUPTED)
            {
                seekHold = false;  // let go some other way: the timer does it
                return;
            }
            dtSeeking = false;
            if (seekRipple) seekRipple->clear();
            // Pause while aiming, like the stick -- without it the video kept
            // playing under the preview and the two fought.
            if (!seeking) beginSeek(true);
            seekHold   = true;
            seekTarget = frac * seekDur;
            zone       = Zone::Timeline;
            if (!controlsShown) setControlsVisible(true);
            refreshButtons();
            pokeControls();
        },
        brls::PanAxis::HORIZONTAL));

    updateControlsLayout();
    resizeSub = brls::Application::getWindowSizeChangedEvent()->subscribe(
        [this]() {
            updateControlsLayout();
            updateLoadingOverlayLayout();
        });
    resizeSubscribed = true;

    refreshButtons();
}

void MpvView::updateControlsLayout()
{
    bool portrait = brls::Application::contentHeight > brls::Application::contentWidth;
    float st = 0.0f, sr = 0.0f, sb = 0.0f, sl = 0.0f;
    platform_ui::safeInsets(st, sr, sb, sl);
    float sideL = (portrait ? 20.0f : 60.0f) + sl;
    float sideR = (portrait ? 20.0f : 60.0f) + sr;
    if (topBar)
    {
        topBar->setPadding((portrait ? 24.0f : 36.0f) + st, sideR, 0.0f, sideL);
        topBar->setHeight((portrait ? 130.0f : 160.0f) + st);
    }
    if (topLeft)
        topLeft->setMarginRight(portrait ? 12.0f : 30.0f);
    if (backBtn)
    {
        float bs = portrait ? 42.0f : 48.0f;
        backBtn->setDimensions(bs, bs);
        backBtn->setMargins(0.0f, portrait ? 10.0f : 14.0f, 0.0f, -6.0f);
    }
    if (barTitle) barTitle->setFontSize(portrait ? 22.0f : 28.0f);
    if (barSubtitle) barSubtitle->setFontSize(portrait ? 15.0f : 18.0f);
    if (barClock) barClock->setFontSize(portrait ? 22.0f : 28.0f);
    if (barBatteryPct)
    {
        barBatteryPct->setFontSize(portrait ? 16.0f : 20.0f);
        barBatteryPct->setMarginRight(portrait ? 10.0f : 22.0f);
    }
    if (barEnds)
        barEnds->setFontSize(portrait ? 14.0f : 17.0f);
    if (bottomBar)
    {
        bottomBar->setPadding(0.0f, sideR, (portrait ? 20.0f : 28.0f) + sb, sideL);
        bottomBar->setHeight((portrait ? 186.0f : 236.0f) + sb);
    }
    if (timeRow)
        timeRow->setMarginBottom(portrait ? 14.0f : 28.0f);
    if (timeCur)
    {
        timeCur->setWidth(portrait ? 72.0f : 100.0f);
        timeCur->setFontSize(portrait ? 17.0f : 21.0f);
    }
    if (timeTotal)
    {
        timeTotal->setWidth(portrait ? 72.0f : 100.0f);
        timeTotal->setFontSize(portrait ? 17.0f : 21.0f);
    }
    if (timeline)
        timeline->setMargins(0.0f, portrait ? 8.0f : 16.0f,
                             0.0f, portrait ? 8.0f : 16.0f);
    for (int i = 0; i < BTN_COUNT; i++)
    {
        if (!buttons[i]) continue;
        float sz = portrait ? (i == BTN_PLAY ? 52.0f : 42.0f)
                            : (i == BTN_PLAY ? 72.0f : 60.0f);
        float mg = portrait ? 2.5f : 6.0f;
        buttons[i]->setDimensions(sz, sz);
        buttons[i]->setMargins(0.0f, mg, 0.0f, mg);
    }
    if (nextCard)
        nextCard->setPositionRight(sideR);
    if (bufferOverlay)
    {
        bufferOverlay->setPositionTop(124.0f + st);
        bufferOverlay->setPositionRight(sideR);
    }
}

void MpvView::updateLoadingOverlayLayout()
{
    if (!loadingColumn) return;

    float cw = brls::Application::contentWidth;
    float ch = brls::Application::contentHeight;
    if (cw <= 0.0f) cw = 1280.0f;
    if (ch <= 0.0f) ch = 720.0f;
    bool portrait = ch > cw;

    float st = 0.0f, sr = 0.0f, sb = 0.0f, sl = 0.0f;
    platform_ui::safeInsets(st, sr, sb, sl);

    float basePadX = portrait ? 28.0f : 48.0f;
    float basePadY = portrait ? 18.0f : 12.0f;
    float padL = basePadX + sl;
    float padR = basePadX + sr;
    float padT = basePadY + st;
    float padB = basePadY + sb;
    loadingColumn->setPadding(padT, padR, padB, padL);

    float availW = std::max(240.0f, cw - padL - padR);
    float availH = std::max(220.0f, ch - padT - padB);
    float maxTextW = std::min(availW, portrait ? availW : 820.0f);
    float barW = std::min(maxTextW, 680.0f);

    const bool veryCompact = !portrait && availH < 460.0f;
    const bool compact     = !portrait && availH < 660.0f && !veryCompact;

    if (loadingArt)
    {
        if (veryCompact)
        {
            loadingArt->setVisibility(brls::Visibility::GONE);
        }
        else if (compact)
        {
            loadingArt->setVisibility(brls::Visibility::VISIBLE);
            if (loadingArtIsPoster)
                loadingArt->setDimensions(76.0f, 114.0f);
            else
                loadingArt->setDimensions(68.0f, 68.0f);
            loadingArt->setMargins(0.0f, 0.0f, 12.0f, 0.0f);
        }
        else
        {
            loadingArt->setVisibility(brls::Visibility::VISIBLE);
            if (loadingArtIsPoster)
                loadingArt->setDimensions(148.0f, 222.0f);
            else if (platform_ui::isMobile())
                loadingArt->setDimensions(112.0f, 112.0f);
            else
                loadingArt->setDimensions(148.0f, 148.0f);
            loadingArt->setMargins(0.0f, 0.0f, 28.0f, 0.0f);
        }
    }

    if (loadingTitle)
    {
        loadingTitle->setMaxWidth(maxTextW);
        loadingTitle->setSingleLine(veryCompact || compact);
        loadingTitle->setFontSize(veryCompact ? 20.0f : (compact ? 22.0f : 28.0f));
        loadingTitle->setMargins(0.0f, 0.0f,
                                 veryCompact ? 10.0f : (compact ? 16.0f : (portrait ? 28.0f : 44.0f)),
                                 0.0f);
    }

    if (statusLabel)
    {
        statusLabel->setMaxWidth(maxTextW);
        statusLabel->setSingleLine(veryCompact);
        statusLabel->setFontSize(veryCompact ? 16.0f : (compact ? 17.0f : 21.0f));
        statusLabel->setMargins(0.0f, 0.0f,
                                veryCompact ? 10.0f : (compact ? 12.0f : 22.0f),
                                0.0f);
    }

    float barH = (veryCompact || compact) ? 8.0f : 10.0f;
    if (loadingBarTrack)
    {
        loadingBarTrack->setWidth(barW);
        loadingBarTrack->setHeight(barH);
        loadingBarTrack->setCornerRadius(barH * 0.5f);
    }
    if (barFill)
    {
        barFill->setHeight(barH);
        barFill->setCornerRadius(barH * 0.5f);
    }

    if (percentLabel)
    {
        percentLabel->setMaxWidth(maxTextW);
        percentLabel->setFontSize(veryCompact ? 15.0f : (compact ? 16.0f : 18.0f));
        percentLabel->setMargins(veryCompact ? 8.0f : (compact ? 10.0f : 16.0f),
                                 0.0f, 0.0f, 0.0f);
    }

    if (statsLabel)
    {
        statsLabel->setMaxWidth(maxTextW);
        statsLabel->setSingleLine(veryCompact || compact);
        statsLabel->setFontSize(veryCompact ? 14.0f : (compact ? 14.0f : 16.0f));
        statsLabel->setMargins(veryCompact ? 10.0f : (compact ? 14.0f : (portrait ? 24.0f : 30.0f)),
                               0.0f, 0.0f, 0.0f);
    }

    if (loadingSpinner)
    {
        float spinSz = veryCompact ? 32.0f : (compact ? 38.0f : 52.0f);
        loadingSpinner->setDimensions(spinSz, spinSz);
        loadingSpinner->setMargins(veryCompact ? 12.0f : (compact ? 16.0f : (portrait ? 28.0f : 34.0f)),
                                   0.0f, 0.0f, 0.0f);
    }

    if (loadingBackView)
    {
        float backMt = veryCompact ? 12.0f
                     : (compact ? 16.0f
                     : (platform_ui::isMobile() ? (portrait ? 28.0f : 34.0f) : 40.0f));
        loadingBackView->setMargins(backMt, 0.0f, 0.0f, 0.0f);
    }
}

// Per frame while the panel is up: the timeline, the times, the clock.
void MpvView::updateControls()
{
    if (!controlsShown || !timeline) return;

    // Async-observed (pumpEvents): this runs every frame and must never block
    // on the mpv core.
    double pos = obsPos, dur = obsDur;
    if (seeking && seekDur > 0.0) dur = seekDur;

    timeline->duration = dur;
    timeline->position = pos;
    timeline->buffered = pos + (obsCacheSecs > 0.0 ? obsCacheSecs : 0.0);
    timeline->cursor   = seekTarget;
    timeline->playing  = pos;
    timeline->seeking  = seeking;

    // The time on the left follows the cursor while aiming: the target is what
    // matters then, not the frozen playback clock.
    setIfChanged(timeCur, fmtTime(seeking ? seekTarget : pos));
    setIfChanged(timeTotal, fmtTime(dur));

    if (buttons[BTN_PLAY])
    {
        player_ui::Icon want = userPaused ? player_ui::Icon::Play : player_ui::Icon::Pause;
        if (buttons[BTN_PLAY]->icon != want) refreshButtons();
    }
    // The subtitles chip: placed once the row has a layout, and following the
    // observed track (a pick from the subtitles list flips on/off).
    if (subChip && (zone == Zone::SubChip || (zone == Zone::Buttons && focusBtn == BTN_SUBS)))
    {
        const char* want = !subsOn() ? tr("Turn subtitles on") : tr("Turn subtitles off");
        if (subChip->getVisibility() != brls::Visibility::VISIBLE || subChip->text != want)
            refreshButtons();
        else
            placeSubChip();
    }

    // The clock, and when the film will end at this speed: once a second.
    auto now = std::chrono::steady_clock::now();
    if (clockValid && now - clockLast < std::chrono::seconds(1)) return;
    clockValid = true;
    clockLast  = now;
    std::time_t t = std::time(nullptr);
    char buf[64];
    if (std::tm* tm = std::localtime(&t))
    {
        std::strftime(buf, sizeof(buf), "%H:%M", tm);
        setIfChanged(barClock, buf);
    }
    updateBattery();
    if (obsDur > 0.0 && obsPos >= 0.0)
    {
        double speed = playSpeed > 0.0 ? playSpeed : 1.0;
        std::time_t end = t + (std::time_t)((obsDur - obsPos) / speed);
        if (std::tm* tm = std::localtime(&end))
        {
            std::strftime(buf, sizeof(buf), "%H:%M", tm);
            setIfChanged(barEnds, std::string(tr("Ends at ")) + buf);
        }
    }
}

// The battery beside the clock, read with it once a second (psm on the
// console). Gone where the platform has none to show (a desktop PC).
void MpvView::updateBattery()
{
    if (!barBattery || !barBatteryPct) return;
    auto now = std::chrono::steady_clock::now();
    if (batteryValid && now - batteryLast < std::chrono::seconds(15)) return;
    batteryValid = true;
    batteryLast  = now;
    brls::Platform* p = brls::Application::getPlatform();
    if (!p || !p->canShowBatteryLevel())
    {
        barBattery->setVisibility(brls::Visibility::GONE);
        barBatteryPct->setVisibility(brls::Visibility::GONE);
        return;
    }
    int level = p->getBatteryLevel();
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    barBattery->level    = level;
    barBattery->charging = p->isBatteryCharging();
    setIfChanged(barBatteryPct, std::to_string(level) + "%");
    barBatteryPct->setTextColor(level <= 15 && !barBattery->charging ? nvgRGB(240, 96, 96)
                                                                     : nvgRGB(196, 196, 202));
}

// Renders mpv's current frame into the framebuffer borealis is drawing, in
// the middle of the nanovg frame (see the comment inside), and reopens that
// frame so whatever is drawn next lands on top of the video.
void renderMpvFrame(NVGcontext* vg, mpv_render_context* rctx)
{
    // nanovg is a *batched* renderer: every nvg* call in this frame (including
    // this view's opaque black background drawn by View::frame just before us,
    // and any lower view) is only submitted to GL at the outer nvgEndFrame --
    // which runs AFTER this draw(). mpv_render_context_render() below draws
    // *immediately*, so without this split the queued black background gets
    // flushed on top of the video -> black screen with working audio, and the
    // video only flashes through on the pop transition when that fill is gone.
    //
    // Flush everything queued so far now (paints the black letterbox UNDER the
    // video), render mpv, then restart the nanovg frame so the red overlay and
    // borealis' outer nvgEndFrame composite ON TOP of the video.
    nvgEndFrame(vg);

    GLint fbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);

    mpv_opengl_fbo mfbo;
    mfbo.fbo              = fbo;
    mfbo.w               = (int)brls::Application::windowWidth;
    mfbo.h               = (int)brls::Application::windowHeight;
    mfbo.internal_format = 0;
    int flip             = 1;
    int block            = 0;
    mpv_render_param params[] = {
        { MPV_RENDER_PARAM_OPENGL_FBO, &mfbo },
        { MPV_RENDER_PARAM_FLIP_Y, &flip },
        { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block },
        { MPV_RENDER_PARAM_INVALID, nullptr },
    };

    // borealis/nanovg leaves scissor/stencil/blend/colormask enabled from the
    // UI pass; mpv's render honors them and its output gets clipped away (black).
    // Reset to a clean full-screen state before handing the framebuffer to mpv.
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, brls::Application::windowWidth, brls::Application::windowHeight);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
#ifdef GL_UNIFORM_BUFFER
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
#endif

    mpv_render_context_update(rctx);
    mpv_render_context_render(rctx, params);

    glActiveTexture(GL_TEXTURE0);
#ifdef GL_PIXEL_UNPACK_BUFFER
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
#endif
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
#ifdef GL_UNPACK_ROW_LENGTH
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
#endif

    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, brls::Application::windowWidth, brls::Application::windowHeight);

    // The Switch compositor honors the framebuffer's alpha channel. mpv leaves
    // the video pixels with alpha 0 -> they composite as transparent (black).
    // Force the whole framebuffer opaque by clearing only the alpha channel to 1
    // (RGB / the video is left untouched via the color mask).
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    // Note: Do NOT call mpv_render_context_report_swap here.
    // In Borealis, draw() runs at 60 Hz regardless of video framerate, and runs
    // before the actual glfwSwapBuffers at endFrame(). Calling report_swap here
    // artificially increments flip_count 60 times/sec, confusing libmpv's vsync
    // pacing and causing cumulative A/V desync during long playback sessions.

    // Resume the nanovg frame that we flushed above, matching the parameters
    // Application::frame() opened it with, so the loading overlay (and the outer
    // nvgEndFrame) draw on top of the video instead of under it.
    double scaleFactor =
        brls::Application::getPlatform()->getVideoContext()->getScaleFactor();
    nvgBeginFrame(vg, brls::Application::windowWidth,
                  brls::Application::windowHeight, (float)scaleFactor);
    nvgScale(vg, brls::Application::windowScale, brls::Application::windowScale);
}

void MpvView::draw(NVGcontext* vg, float x, float y, float width, float height,
                   brls::Style style, brls::FrameContext* ctx)
{
    pumpEvents();  // also feeds the engine's backlog (async property observe)
    if (tfs)
        torrentfs_hb_ui(tfs);  // render-thread heartbeat (ui age in the ZR panel)

    // A touch on the screen flips borealis into TOUCH input mode, and the first
    // gamepad press after that is consumed just to switch back -- so A took two
    // presses to pause/resume once the screen had been tapped. Nothing here uses
    // touch, so keep it in GAMEPAD mode; the next A then acts on the first press.
    // Do not override input mode while an overlay panel is open on top of us.
    // Keep Switch handheld/controller mode snapped back after stray taps, but never
    // fight touch input on phones and tablets.
    if (!platform_ui::isMobile() && !hasOverlay() &&
        brls::Application::getInputType() == brls::InputType::TOUCH)
        brls::Application::setInputType(brls::InputType::GAMEPAD);

    // No render context yet: the engine is still opening (a magnet spends up to
    // a minute finding a peer that will serve its metadata). There is no video
    // to composite, but the loading screen still has to be drawn -- returning
    // here left the whole view blank, which is exactly the black screen the
    // async open was supposed to fix.
    if (!renderCtx)
    {
        updateLoadingOverlay();
        // This IS the metadata-fetch / engine-opening phase -- the one most
        // likely to hang -- so the ZR panel has to be fed here too. The normal
        // update() call is past the early return below and never ran during it,
        // which left the toggled-on overlay an empty transparent box.
        updateInfoOverlay();
        brls::Box::draw(vg, x, y, width, height, style, ctx);
        return;
    }

    renderMpvFrame(vg, renderCtx);

    // Loading screen: keep it fed until the first frame is up, then take it down
    // once so it stops laying out. Drawn via Box::draw (our child views) on top
    // of the freshly rendered video.
    if (!ready)
        updateLoadingOverlay();
    if (ready && !overlayHidden && loadingOverlay)
    {
        // Buffered enough: start playback and take the loading screen down.
        if (mpv)
            setMpvPropAsync(mpv, "pause", "no");
        {
            char what[160];
            std::snprintf(what, sizeof(what),
                          "playback starts (buffered %.1f s of %.1f s target, "
                          "%.2f MB/s)",
                          obsCacheSecs, startTargetSecs(),
                          (tfs ? rateEwma : obsCacheSpeed) / (1024.0 * 1024.0));
            startupMark(what);
        }
        loadingOverlay->setVisibility(brls::Visibility::GONE);
        if (loadingSpinner) loadingSpinner->animate(false);
        if (bufSpinner && !buffering) bufSpinner->animate(false);
        overlayHidden = true;
    }
    if (overlayHidden && swDecodeWarnPending && !swDecodeWarned)
    {
        swDecodeWarnPending = false;
        swDecodeWarned      = true;
        std::string msg = std::string(tr("No HW decode (")) +
                          shortCodecLabel(obsVideoFormat, obsPixFmt) +
                          tr(") \xE2\x80\x94 may lag");
        flashPill(msg, 5000);
    }
    if (overlayHidden)
        updateBufferIndicator();
    if (ready)
        updateStickSeek();  // must run every frame: the stick is an axis, not an event
    updateSeekCommit();    // a seek that has been aimed, once input stops
    updateDoubleTap();     // delayed single-tap toggle after double-tap window
    updateControls();      // the panel's timeline, times and clock
    updateControlsAutoHide();  // hide the panel after a few seconds of playback
    updateLockHint();  // fades the lock flash out after its moment
    updatePill();          // ... and the L/R readout after its own
    updateNextCard();      // "next episode", over the last seconds
    updateSleepTimer();
    updateInfoOverlay();
    logStats();  // always, even with the ZR panel closed

    if (obsPos > 0) lastPosSec = obsPos;
    if (obsDur > 0) lastDurSec = obsDur;
    maybeUpdateHistory(false);

    brls::Box::draw(vg, x, y, width, height, style, ctx);
}

PlayerActivity::PlayerActivity(std::string source, PlayerArt art,
                               std::string title, int fileIndex,
                               WatchInfo watch, std::string sourceType)
    : source(std::move(source))
    , art(std::move(art))
    , title(std::move(title))
    , fileIndex(fileIndex)
    , watch(std::move(watch))
    , sourceType(std::move(sourceType))
{
}

brls::View* PlayerActivity::createContentView()
{
    return new MpvView(source, art, title, fileIndex, watch, sourceType);
}

void startPlaybackPrompt(const std::string& source, const PlayerArt& art,
                         const std::string& title, int fileIndex,
                         WatchInfo watch, const std::string& sourceType)
{
    history::Item item;
    bool known = history::find(source, fileIndex, watch.videoId, item);
    double resumePos = 0.0;
    double resumeDur = 0.0;
    std::string itemTitle = title;

    if (known && history::hasValidResume(item))
    {
        resumePos = item.positionSec;
        resumeDur = item.durationSec;
        if (itemTitle.empty()) itemTitle = item.title;
    }
    else if (watch.resumeSec > 15.0)
    {
        // The account's position: for a file never played here, or one the
        // history has as finished (watched to the end here, then further on
        // another device). Asked about either way -- it used to be applied
        // without a word when the history entry was finished.
        resumePos = watch.resumeSec;
        if (known && itemTitle.empty()) itemTitle = item.title;
    }
    else if (watch.content.tmdbId > 0)
    {
        // A catalog title the history does not know under this file (another
        // release, or a history that dropped it): the library's position for
        // the film / the episode, the same one the card's button shows.
        library::Entry en;
        if (library::find(watch.content.key(), en))
        {
            double pos = en.pos, dur = en.dur;
            bool done  = en.done;
            if (watch.content.isSeries())
            {
                const library::EpisodeProgress* p = en.episode(watch.season, watch.episode);
                pos  = p ? p->pos : 0.0;
                dur  = p ? p->dur : 0.0;
                done = p ? p->done : false;
            }
            if (!done && pos >= 15.0 && (dur <= 0.0 || pos < dur * 0.95))
            {
                resumePos = pos;
                resumeDur = dur;
            }
        }
    }
    // Nothing to offer: from the start, whatever a caller passed in.
    if (resumePos < 15.0) watch.resumeSec = 0.0;

    if (resumePos >= 15.0)
    {
        if (itemTitle.empty()) itemTitle = source;
        std::string posStr = fmtTime(resumePos);
        std::string durStr = resumeDur > 0.0 ? (" / " + fmtTime(resumeDur)) : "";
        std::string msg = std::string(tr("Resume playback?")) + "\n\n" + itemTitle + "\n" + posStr + durStr;

        auto* dialog = new brls::Dialog(msg);
        double targetSec = std::max(0.0, resumePos - 5.0);

        dialog->addButton(tr("Resume"), [source, art, title, fileIndex, watch, sourceType, targetSec]() {
            WatchInfo w = watch;
            w.resumeSec = targetSec;
            brls::Application::pushActivity(new PlayerActivity(source, art, title, fileIndex, w, sourceType));
        });

        dialog->addButton(tr("Start over"), [source, art, title, fileIndex, watch, sourceType]() {
            WatchInfo w = watch;
            w.resumeSec = 0.0;
            brls::Application::pushActivity(new PlayerActivity(source, art, title, fileIndex, w, sourceType));
        });

        dialog->addButton(tr("Cancel"), []() {});
        dialog->open();
        return;
    }

    brls::Application::pushActivity(new PlayerActivity(source, art, title, fileIndex, watch, sourceType));
}
