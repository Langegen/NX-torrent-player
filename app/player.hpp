#pragma once

#include <borealis.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "content.hpp"  // content::Item, a catalog title in WatchInfo
#include "picture.hpp"  // picture::Eq, what the player has applied
#include "stremio.hpp"  // stremio::Subtitle, for the addon subtitle picker

struct mpv_handle;
struct mpv_render_context;
struct torrentfs;

namespace player_ui
{
class Battery;
class Button;
class Chip;
class GestureHud;
class SeekRipple;
class Timeline;
}

// Fired once a magnet's on-device metadata resolves, with the magnet URI played
// and the real torrent name. Lets the Local tab fill in a name it did not have
// yet (a magnet added without a dn=). Set to nullptr to disable.
void setMagnetResolvedHook(
    std::function<void(const std::string& magnet, const std::string& name)> hook);

// A borealis view that streams a torrent (path to a .torrent file, or a magnet:
// URI) through our on-device engine and renders it full-screen with mpv on top
// of the borealis OpenGL context. Until mpv presents its first frame a borealis
// loading screen (buffering bar + torrent stats) is shown on top of the video.
// What the loading screen shows while the torrent opens. Empty = the app logo,
// no background (a local .torrent tells us nothing about what is inside it).
struct PlayerArt
{
    // On-disk image shown in the middle of the loading screen: the film's or the
    // show's poster. The cached thumbnail is enough at that size.
    std::string posterPath;

    // Full-screen background, downloaded at full size when playback starts (the
    // thumbnail is ~100px wide and looks like it when blown up). For a film this
    // is the poster again; for an episode, the episode's own still.
    std::string bgId;   // cache key
    std::string bgUrl;  // where to fetch it

    // Blur the background. A poster is one big image behind text, so it has to
    // be pushed back; an episode still is already a busy, low-contrast frame.
    bool blurBg = false;
};

// Forward-declared for MpvView::hlsProxy
struct hls_proxy;

struct PlayerOnlineQuality
{
    std::string label;
    std::string url;
    int height = 0;
};

struct PlayerOnlineSubtitle
{
    std::string label;
    std::string lang;
    std::string url;
};

struct PlayerOnlineEpisode
{
    int season  = 0;
    int episode = 0;
    std::string title;
    std::string voiceName;
    std::string url;
    bool isCall = false;
    std::vector<PlayerOnlineQuality> qualities;
    std::vector<PlayerOnlineSubtitle> subtitles;
    std::vector<std::string> headers;
};

struct OnlinePlaybackInfo
{
    bool active = false;
    std::string pluginId;
    std::string balancerId;
    std::string voiceName;
    std::string currentQuality;
    std::vector<std::string> httpHeaders;
    std::vector<PlayerOnlineQuality> qualities;
    std::vector<PlayerOnlineSubtitle> subtitles;
    std::vector<PlayerOnlineEpisode> episodes;
    int currentEpisodeIdx = -1;
};

// Ties a playback to its Stremio library entry, so the player can resume where
// the account left off and report the position back (datastorePut). All fields
// empty (the default) = not a Stremio playback, nothing is sent anywhere.
struct WatchInfo
{
    std::string authKey;
    std::string itemId;   // library _id ("tt1234567")
    std::string videoId;  // what is playing: itemId for a film, "tt123:1:3" ep
    // "movie" or "series": the other half of the (type, id) pair every addon
    // resource is addressed by. Only the subtitle lookup needs it -- the stream
    // was already picked by the browser before the player was pushed.
    std::string type;
    // The episode after this one, in series order. When an episode plays to its
    // end, the library pointer is advanced to this so the show stays in Continue
    // Watching on the next episode instead of vanishing. Empty for films and the
    // last episode.
    std::string nextVideoId;
    // The episode before this one, same order: the panel's "previous" button
    // opens it (Stremio). Empty for films and the first episode.
    std::string prevVideoId;
    double resumeSec = 0.0;  // start playback here (0 = from the beginning)
    std::string displayTitle;  // shown top-left on pause; "" falls back to the
                               // name derived from the source

    // Activities to pop when the video plays to its end (not on B). 1 closes
    // just the player (local). A Stremio play sits under the addon + source
    // lists, so 3 returns to the library (film) or the episode list (series).
    int endPop = 1;

    // A catalog title (TMDB card -> sources): progress goes to the library
    // (library.hpp) against the title and the episode, and "next episode"
    // opens from the library instead of through Stremio. tmdbId 0 = not one.
    content::Item content;
    int season  = 0;
    int episode = 0;
    // Activities to pop before opening the next episode: the player, plus the
    // sources screen it was started from (the next episode brings its own).
    int nextPop = 1;

    // Non-torrent online playback context (Lampa/Lampac or NX Online Plugin).
    OnlinePlaybackInfo online;
};

// Formats seconds into "M:SS" or "H:MM:SS"
std::string fmtTime(double s);

// True for an http(s) URL the player streams directly (not a link to a
// .torrent file, which is still a torrent).
bool isDirectUrl(const std::string& source);

// True for a local video file path on storage (e.g. a downloaded .mkv/.mp4/.ts).
bool isLocalMediaPath(const std::string& source);

// Shared ref-counted sleep/idle-dim inhibitor (UI thread only).
void playerKeepAwake(int delta);

// Draws mpv's current frame under the nanovg frame being built (which it
// flushes first and reopens after). For any view that shows mpv: the player,
// the picture calibration screen.
void renderMpvFrame(NVGcontext* vg, mpv_render_context* ctx);

// Prompts the user with a dialog to resume from saved position if valid history exists,
// or starts from the beginning if requested or if no history exists.
void startPlaybackPrompt(const std::string& source, const PlayerArt& art = {},
                         const std::string& title = "", int fileIndex = -1,
                         WatchInfo watch = {}, const std::string& sourceType = "");

class MpvView : public brls::Box
{
  public:
    // `art` is the artwork for the loading screen (see PlayerArt). `title`
    // overrides the name derived from the source, which for a magnet is just
    // "Torrent". `fileIndex` selects which file of a multi-file torrent to
    // stream; -1 (the default) streams the largest one.
    explicit MpvView(const std::string& source, const PlayerArt& art = {},
                     const std::string& title = "", int fileIndex = -1,
                     WatchInfo watch = {}, const std::string& sourceType = "");
    ~MpvView() override;

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

  private:
    void pumpEvents();
    void startEngine(const std::string& source, int fileIndex);
    bool startMpv();
    void loadDirectUrl(const std::string& rawUrl, double seekToSec = -1.0);
    void switchOnlineQuality(int idx);

    // ---- Input ------------------------------------------------------------
    // Every input source -- the Joy-Cons, a Pro controller, a USB or Bluetooth
    // remote that the console sees as a keyboard (arrows, Enter, Esc), the PC
    // keyboard -- is turned into one of these and handled in command(). The
    // whole player works with the arrows, OK and Back alone; the other buttons
    // are shortcuts to things the panel also offers.
    enum class Cmd
    {
        Up,
        Down,
        Left,
        Right,
        Ok,
        Back,
        PlayPause,
        Menu,         // the settings panel
        Info,         // the stream info overlay
        Lock,
        Episodes,
        PrevEpisode,
        NextEpisode,
        Slower,
        Faster,
    };
    void registerPlayerActions();
    bool command(Cmd c);
    void onBack();
    void toggleInfo();

    // Back while the video plays leaves only on a second press: one stray
    // press of a remote's Back must not throw away the film.
    bool backArmed = false;
    std::chrono::steady_clock::time_point backArmedUntil;

    void buildLoadingOverlay(const std::string& title);
    void updateLoadingOverlayLayout();
    void setBackgroundArt(const std::string& path);
    PlayerArt art;
    brls::Image* bgImage = nullptr;  // filled in once the full-size art lands

    // Opening a magnet announces to trackers and pulls the metadata off peers
    // (BEP 9) -- seconds of blocking work. It runs on a background thread, so
    // this guards against the result landing after the view is gone.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    // The engine open in flight (player.cpp): its cancel flag, and the
    // hand-off that makes exactly one of the open task, its UI callback and
    // the destructor close an engine that opened after Back.
    struct EngineOpen;
    std::shared_ptr<EngineOpen> engineOpen;
    std::string pendingSource;
    void updateLoadingOverlay();
    // Seconds of video to buffer before the first frame: the Options preset at
    // most, as little as kMinStartSecs when the download outruns the bitrate.
    double startTargetSecs() const;
    // "[startup] +N ms <what>" in the log, once per phase, from the moment the
    // player was opened -- where the wait before the first frame goes.
    void startupMark(const char* what);
    std::chrono::steady_clock::time_point startupT0 = std::chrono::steady_clock::now();
    bool markedFirstPiece = false, markedFirstPeer = false;
    std::string startupLine;   // the marks so far, for the ZR panel
    void updateBufferIndicator();
    void updateInfoOverlay();

    // X during playback: a modal popup to switch the current video's audio and
    // subtitle track. Pauses playback behind it (it stays paused on close, A
    // resumes), and reads the tracks straight off mpv.
    void openTrackMenu();
    // The picture rows (brightness...), a level below the settings panel:
    // `under` is that panel, hidden while this one is up; `onClose` runs as
    // this one goes, while `under` is still alive (`underAlive`).
    void openPicturePanel(brls::View* under, std::shared_ptr<bool> underAlive,
                          std::function<void()> onClose);

    // Subtitles from the account's Stremio subtitle addons. The list is asked
    // for once, in the background, as soon as mpv has opened the file -- so by
    // the time anyone presses X it is there and the menu can just show it.
    // Needs watch.authKey/type/videoId; a local .torrent has none of those and
    // the row says so instead.
    enum class SubFetch
    {
        Idle,    // not asked (no Stremio context, or the file is not open yet)
        Busy,    // in flight
        Done,    // answered; onlineSubs may still be empty
        Failed,  // every addon errored -- onlineSubErr says why
    };
    void fetchOnlineSubs();
    // Downloads `index` of onlineSubs and hands it to mpv, selected.
    void loadOnlineSub(int index);
    std::vector<stremio::Subtitle> onlineSubs;
    SubFetch onlineSubState = SubFetch::Idle;
    std::string onlineSubErr;
    // Which of onlineSubs have been handed to mpv. They are mpv tracks from
    // then on, so the menu lists them from the track list and skips them here
    // -- the same subtitle must not appear twice in the one Subtitles list.
    std::set<int> loadedSubs;

    // Subtitle timing offset (mpv "sub-delay"), in seconds: positive shows a
    // line later. L/R adjust it, but only while the settings panel is open --
    // in the player itself those two buttons are the speed (see nudgeSpeed).
    double subDelay = 0.0;
    void setSubDelay(double seconds);  // clamps, pushes to mpv, reports
    // Set by the settings panel to its delay row, so an L/R nudge updates the
    // number on screen. Null when the panel is closed.
    std::function<void(double)> subDelaySink;

    // Playback speed, stepped through kSpeeds by L/R in the player.
    double playSpeed = 1.0;
    // false when already at that end of kSpeeds. `pill`: report it on screen
    // (the settings panel shows the value in its own row instead).
    bool nudgeSpeed(int dir, bool pill = true);  // dir -1 slower, +1 faster

    // mpv "volume", percent. On top of the console's own volume: a quiet dub
    // can be brought up without touching the TV.
    double volume = 100.0;
    bool nudgeVolume(int dir);

    // The "next episode" card, shown over the last seconds of an episode that
    // has one. A (while playing) or a tap on it leaves the player and opens the
    // next episode's sources; ignoring it just lets the file end as before.
    void updateNextCard();     // per frame: show/hide against the time left
    void updateSleepTimer();   // per frame: the sleep timer (see kSleepMinutes)
    void goToNextEpisode();    // pop out of the player and open the next one
    brls::Box* nextCard      = nullptr;
    float nextCardBottom     = -1.0f;    // its offset, last pushed to layout
    brls::Label* nextCardSub = nullptr;  // "Season 1 . Episode 4"
    bool nextCardShown       = false;

    // Count of open player side panels (settings, picture, choice panels).
    // Combined with !ui::isOnTop(this) in hasOverlay() so any overlay activity
    // above the player blocks commands, stick scrubbing, and touch-mode forcing.
    int overlayDepth = 0;
    bool hasOverlay() const;

    // A pill, top centre, that shows what an L/R press just did and fades out
    // again. Text only: it says "Subtitles +0.10 s" or "Speed 1.25x", which
    // needs no glyph to be understood.
    void flashPill(const std::string& text, int ms = 1600);
    void updatePill();  // hides it again after its moment
    brls::Box* hintPill      = nullptr;
    brls::Label* pillLabel   = nullptr;
    bool pillFlashActive     = false;
    std::chrono::steady_clock::time_point pillFlashUntil;

    // Touch controls: tap the video to show/hide the panel, double-tap left/right
    // to rewind/forward 10s (Android player style), tap the timeline to jump to
    // that point, tap a button to run it.
    void onPlayPause();                 // toggle pause (or commit a pending seek)
    void setControlsVisible(bool show); // the panel: title bar + timeline + buttons
    void seekToFraction(double frac);   // seek to frac (0..1) of the duration
    void onVideoTap(brls::Point pos, brls::Sound* sound);
    void applyDoubleTapSeek(int dir, brls::Point pos);
    void updateDoubleTap();
    bool singleTapPending = false;
    int singleTapDir      = 0;
    std::chrono::steady_clock::time_point singleTapAt;
    bool dtSeeking        = false;
    int dtDir             = 0;
    double dtStartPos     = 0.0;
    std::chrono::steady_clock::time_point dtLastTapAt;
    player_ui::SeekRipple* seekRipple = nullptr;
    player_ui::GestureHud* gestureHud = nullptr;
    enum class SwipeSide
    {
        None,
        Brightness,
        Volume,
    };
    SwipeSide swipeSide = SwipeSide::None;
    float swipeStartVal = 0.0f;

    // ---- The control panel (modelled on Lampa's player) -------------------
    // A title bar on top (title, episode, clock, when it ends) and at the
    // bottom a timeline over a row of round buttons. The player keeps the
    // borealis focus the whole time and moves its own cursor: through the
    // buttons with left/right, up to the timeline (where left/right seek) and
    // back down. A runs the button, B hides the panel, B again leaves.
    enum Btn
    {
        BTN_PREV,
        BTN_REWIND,
        BTN_PLAY,
        BTN_FORWARD,
        BTN_NEXT,
        BTN_EPISODES,
        BTN_AUDIO,
        BTN_SUBS,
        BTN_SETTINGS,
        BTN_LOCK,
        BTN_COUNT,
    };
    enum class Zone
    {
        Buttons,
        Timeline,
        SubChip,  // the "subtitles off/on" chip over the subtitles button
    };
    void buildControls();
    void updateControlsLayout();
    void updateControls();          // per frame while shown: times, clock, knob
    void refreshButtons();          // which are there, which has the cursor
    bool buttonAvailable(int b);
    void moveFocus(int dir);        // left/right through the buttons
    void setZone(Zone z);
    void activateButton(int b);
    void pokeControls();            // input: push the auto-hide back
    Zone zone    = Zone::Buttons;
    int focusBtn = BTN_PLAY;
    player_ui::Button* buttons[BTN_COUNT] = {};
    player_ui::Button* backBtn            = nullptr;
    player_ui::Timeline* timeline         = nullptr;
    brls::Box* topBar        = nullptr;
    brls::Box* topLeft       = nullptr;
    brls::Box* bottomBar     = nullptr;
    brls::Box* timeRow       = nullptr;
    brls::Label* barTitle    = nullptr;
    brls::Label* barSubtitle = nullptr;
    brls::Label* barClock    = nullptr;
    brls::Label* barEnds     = nullptr;  // "Ends at 23:10"
    player_ui::Battery* barBattery = nullptr;  // left of the clock
    brls::Label* barBatteryPct     = nullptr;  // "87%"
    void updateBattery();
    brls::Label* timeCur     = nullptr;
    brls::Label* timeTotal   = nullptr;
    std::chrono::steady_clock::time_point clockLast;
    bool clockValid = false;
    std::chrono::steady_clock::time_point batteryLast;
    bool batteryValid = false;
    brls::Event<bool>::Subscription focusSub;
    brls::VoidEvent::Subscription resizeSub;
    bool focusSubscribed  = false;
    bool resizeSubscribed = false;

    // Small side panels for one choice each (Lampa opens one per button):
    // the audio track, the subtitles, the episode. The X panel still has
    // everything at once.
    void openChoicePanel(const std::string& title,
                         const std::vector<std::string>& labels,
                         const std::vector<std::string>& details, int current,
                         std::function<void(int)> onPick);
    void openAudioPanel();
    void openSubtitlesPanel();

    // Subtitles off in one press: with the cursor on the subtitles button a
    // chip pops up over it (Up reaches it, OK or a tap runs it). Off remembers
    // the track, so the same chip turns that one back on.
    player_ui::Chip* subChip = nullptr;
    float subChipLeft = -1.0f, subChipTop = -1.0f;  // last pushed to layout
    std::string obsSid = "no";   // mpv "sid", observed: "no", "auto" or a track id
    bool subsOn() const;         // obsSid is a track
    int64_t lastSid    = -1;     // the track the chip turned off
    void toggleSubtitles();
    bool placeSubChip();  // false until the button row is laid out
    void openEpisodesPanel();
    // Whether the panel was up when a side panel opened, to bring it back.
    bool controlsBeforePanel = false;

    // Tracks as mpv lists them, for the pickers. sIds[0] is -1: "Off".
    struct TrackList
    {
        std::vector<std::string> aLabels, sLabels;
        std::vector<int64_t> aIds, sIds;
        int aCur = 0, sCur = 0;
    };
    TrackList readTracks();
    // One entry of the subtitle list: an mpv track (sid; -1 off, -2 a status
    // line that is not a choice) or an addon subtitle still to fetch (sub).
    struct SubPick
    {
        int64_t sid = -1;
        int sub     = -1;
    };
    void subtitleChoices(const TrackList& t, std::vector<SubPick>& picks,
                         std::vector<std::string>& labels, int& cur);
    void applySubPick(const SubPick& p);

    // Video size (Lampa's "Размер видео"): fit, fill (crop), stretch, zoom.
    int videoSize = 0;
    void applyVideoSize(int mode);

    // Bilinear scalers for video above 1080p (4K), docked mode, or software decode.
    bool lightScalers        = false;
    bool softwareDecode      = false;
    bool swDecodeWarned      = false;
    bool swDecodeWarnPending = false;
    std::string obsVideoCodec;   // mpv "video-codec"
    std::string obsVideoFormat;  // mpv "video-format" (e.g. "av1", "h264", "hevc")
    std::string obsPixFmt;       // mpv "video-params/pixelformat" (e.g. "yuv420p10le")
    int64_t lastVideoWidth = 0;
    void applyRenderLoad(int64_t width);
    // Sizes the engine's back window from the stream's bitrate (needs obsDur).
    void applyBackWindow();

    // ---- Episodes -------------------------------------------------------
    // A torrent with several videos (a season pack) is its own playlist, as
    // in Lampa: the episodes are its files, and moving between them reopens
    // the same torrent on another file -- no list to pick from, no new
    // search. Without one, previous/next go through the catalog (TMDB card)
    // or the Stremio series, the way the end-of-episode card always has.
    struct PlaylistItem
    {
        int fileIndex = -1;
        std::string label;
        std::string path;
        int64_t length = 0;
    };
    std::vector<PlaylistItem> playlist;
    int playlistCur       = -1;
    bool playlistEpisodic = false;  // its files name episodes (S01E04...)
    // (index, path, length) of every file in the torrent.
    void setPlaylistFiles(const std::vector<PlaylistItem>& files);
    void fetchTorrServerPlaylist(const std::string& link);
    bool hasPrevEpisode();
    bool hasNextEpisode();
    bool isEpisodic();          // a show: next/prev and the end card make sense
    std::string nextEpisodeLabel();
    void goToEpisode(int dir);  // -1 previous, +1 next
    void playPlaylistItem(int i);

    // Control lock (Y). Blocks every player input -- buttons, the stick and touch
    // -- for the session, so a running video is not disturbed by an accidental
    // press. Y toggles it. While locked, any other input flashes the lock hint
    // (top-right) instead of acting; updateLockHint hides it again after a moment.
    void toggleLock();
    void flashLock();
    void updateLockHint();
    bool controlsLocked  = false;
    bool lockFlashActive = false;
    std::chrono::steady_clock::time_point lockFlashUntil;

    // Dumps every engine counter to the log on a fixed interval, independently
    // of the ZR panel. Single snapshots hide the shape of the problem (a rate
    // read just before it collapses looks healthy); the trend is the evidence.
    void logStats();

    // Volume leveling mode currently pushed to mpv ("af"): 0 = off,
    // 1 = standard, 2 = strong. Tracks changes made in Options or the player
    // panel so pumpEvents only updates mpv on transitions.
    int levelingApplied = -1;
    bool hlsAudioAttached = false;

    // The picture settings mpv has now (picture::sync): handheld they are the
    // user's, docked all zero -- the TV's job.
    picture::Eq eqApplied;
    // A picture row in the panel changed: config is saved when it closes,
    // not on every step of a held button.
    bool pictureDirty = false;

    torrentfs* tfs = nullptr;
    hls_proxy* hlsProxy = nullptr;
    // Set by the destructor: abandons an nxhttps:// open in progress
    // (stream_register_http). Outlives mpv, which is destroyed first.
    volatile bool httpAbort = false;
    // The source is an http(s) URL played as is (a Stremio url stream, a
    // TorrServer link), not a torrent: there is no engine, tfs stays null and
    // mpv reads the URL -- https through our nxhttps:// stream (stream.c),
    // since this FFmpeg has no https of its own.
    bool direct    = false;
    bool localFile = false;
    std::string playUrl;         // what mpv opens when direct
    // A torrent handed to TorrServer (Options -> Network): resolved to the
    // server's HTTP stream in startEngine, then played as direct. History
    // keeps the torrent as the source, so a resume works either way.
    bool viaTorrServer = false;
    double obsCacheSpeed = 0.0;  // mpv "cache-speed", bytes/s (direct only)
    mpv_handle* mpv = nullptr;
    mpv_render_context* renderCtx = nullptr;

    // Loading screen (borealis views drawn as children, hidden once ready).
    brls::Box* loadingOverlay             = nullptr;
    brls::Box* loadingColumn              = nullptr;
    brls::View* loadingArt                = nullptr;
    bool loadingArtIsPoster               = false;
    brls::Label* loadingTitle             = nullptr;
    brls::Box* loadingBarTrack            = nullptr;
    brls::ProgressSpinner* loadingSpinner = nullptr;
    brls::View* loadingBackView           = nullptr;
    brls::Label* statusLabel              = nullptr;
    brls::Label* statsLabel               = nullptr;
    brls::Label* percentLabel             = nullptr;
    brls::Box* barFill                    = nullptr;

    // Small "buffering" spinner shown mid-playback when the stream stalls.
    brls::Box* bufferOverlay          = nullptr;
    brls::ProgressSpinner* bufSpinner = nullptr;
    bool buffering                    = false;

    // Big play button in the middle, shown with the panel while paused (and a
    // touch target for play/pause).
    brls::Box* pauseOverlay  = nullptr;
    std::string pauseTitle;              // the title bar's title
    brls::Box* lockHint      = nullptr;  // padlock pill, flashed far top-right
    brls::Label* lockLabel   = nullptr;  // padlock glyph: open (unlocked) / closed (locked)
    brls::Label* lockText    = nullptr;  // how to unlock, in words
    bool userPaused          = false;
    // Whether the controls overlay is on screen. Decoupled from userPaused: a
    // touch on the video toggles this without changing playback, and the centre
    // button toggles playback. (Gamepad A still does both together.)
    bool controlsShown       = false;
    // Auto-hide: while playing, the overlay hides itself a few seconds after it
    // was shown (paused, it stays up). Reset whenever it is (re)shown.
    void updateControlsAutoHide();
    std::chrono::steady_clock::time_point controlsHideAt;

    // Seeking is aimed first and done once: a cursor moves along the timeline
    // (the D-pad in steps, the stick in a sweep, a finger in a drag) and the
    // seek itself is issued when the input stops -- one seek, not one per
    // step, which matters on a torrent where every seek re-centres the
    // download window (stream.c seek_cb). A does it at once, B drops it.
    bool seeking      = false;
    double seekTarget = 0.0;  // seconds, where the cursor currently points
    double seekDur    = 0.0;  // duration cached when scrubbing started
    // The stick and a drag pause the picture while aiming (and resume after);
    // the D-pad steps leave it playing, as Lampa does.
    bool seekPaused   = false;
    int seekSteps     = 0;    // D-pad steps in this seek: they grow when held
    bool seekHold     = false;  // a finger is still on the timeline
    std::chrono::steady_clock::time_point seekLastInput;
    void stepSeek(int dir, bool toTimeline);
    void commitSeek();
    void updateSeekCommit();  // per frame: the seek, once the input has stopped

    // Analog scrub: driven per-frame from the stick axis, so it needs its own
    // clock and a hold timer to ramp the rate.
    void updateStickSeek();
    void beginSeek(bool pause = true);
    // Abandon an in-progress scrub without committing: the video never left the
    // frame it paused on, so this just drops the seek bar and restores the
    // play/pause the user had. B calls it instead of leaving the stream.
    void cancelSeek();
    double seekHeld = 0.0;  // seconds the stick has been held off-centre
    // Was the stick off-centre last frame? The stick is an axis, not an event, so
    // this is what turns it into one -- needed to flash the lock pill once per
    // push while locked instead of on every frame it is held.
    bool stickWasPushed = false;
    // Set while an overlay panel is open so a stick still held off-centre as
    // the panel closes must return to the deadzone before seeking again.
    bool stickWaitNeutral = false;
    // What the current push of the stick is, decided when it leaves the centre
    // and kept until it returns: a scrub of the timeline, or a D-pad-like step
    // (up/down between the rows, left/right along the buttons) that repeats
    // while held. A diagonal wobble mid-push does not switch between them.
    enum class StickMode
    {
        None,
        Scrub,
        Step,
    };
    StickMode stickMode = StickMode::None;
    Cmd stickCmd        = Cmd::Up;
    std::chrono::steady_clock::time_point stickRepeatAt;
    std::chrono::steady_clock::time_point seekLastFrame;
    bool seekFrameValid = false;

    // Semi-transparent network/torrent info panel, toggled with ZR.
    brls::Box* infoOverlay   = nullptr;
    brls::Label* infoLabel   = nullptr;  // left column
    brls::Label* infoLabel2  = nullptr;  // right column
    bool infoShown           = false;
    int64_t infoLastBytes    = 0;
    double infoSpeed         = 0.0;
    int64_t infoLastCache    = 0;    // cache bytes at the last sample (SD write rate)
    uint32_t infoLastLatN[5] = {};   // syscall counts at the last sample (rates)
    uint32_t statsLastLatN[5] = {};  // same, for the log's [stats] cadence

    // Observed mpv properties (async, updated in pumpEvents): the UI thread
    // must never call mpv_get_property in a per-frame path — a wedged mpv
    // core froze the render thread with it (and, through the engine getters'
    // lock, the whole download).
    double obsPos = 0.0, obsDur = 0.0, obsCacheSecs = 0.0;
    int64_t obsWidth = 0, obsHeight = 0, obsFrameDrops = 0, obsDecDrops = 0;
    double obsFps = 0.0;
    std::string obsHwdec;
    bool obsCacheIdle      = false;
    bool obsPausedForCache = false;
    std::chrono::steady_clock::time_point infoLastSample;

    // Periodic stats dump (see logStats).
    std::chrono::steady_clock::time_point statsLastSample;
    std::chrono::steady_clock::time_point statsStart;
    int64_t statsLastBytes = 0;
    bool statsStarted      = false;

    bool ready         = false;  // mpv has presented the first video frame
    bool fileLoaded    = false;  // mpv opened the stream (header downloaded)
    // A direct stream's URL as given to mpv, and how many times it has been
    // reopened after dying mid-file (MPV_EVENT_END_FILE).
    std::string mpvUrl;
    int streamRetries  = 0;
    bool overlayHidden = false;  // loading screen has been taken down
    bool ended         = false;  // reached EOF; the auto-close is scheduled
    // Leaving for another episode (previous / next / the list): the player is
    // on its way out. Not `ended` -- that would record this one as watched to
    // the end, which going back an episode is not.
    bool switching     = false;
    bool openFailed    = false;  // mpv could not open the source; the reason
                                 // stays on the loading screen
    int shownPct       = -1;     // last buffering % pushed to the bar

    // Download-speed sampling.
    int64_t lastBytes = 0;
    double speedBps   = 0.0;
    double rateEwma   = 0.0;      // smoothed speedBps, the start decision's input
    int rateSamples   = 0;        // speed samples taken since the engine opened
    int64_t obsFileSize = 0;      // mpv "file-size" (direct streams)
    std::chrono::steady_clock::time_point lastSample;

    // Stremio watch-state sync: the position is sampled alongside logStats and
    // pushed to the API every couple of minutes, plus once at teardown -- so
    // "continue watching" on other devices tracks what was watched here.
    void maybePushWatchState(bool force);
    WatchInfo watch;
    double lastPosSec = 0.0, lastDurSec = 0.0;
    std::chrono::steady_clock::time_point watchPushLast;
    bool watchPushValid = false;

    // Local watch history persistence
    void maybeUpdateHistory(bool force);
    std::string currentSource;
    int currentFileIndex = -1;
    std::string currentTitle;
    std::string currentSourceType;
    std::chrono::steady_clock::time_point historyUpdateLast;
    bool historyUpdateValid = false;
};

// Full-screen activity hosting an MpvView. Pops (and tears mpv down) on B.
class PlayerActivity : public brls::Activity
{
  public:
    explicit PlayerActivity(std::string source, PlayerArt art = {},
                            std::string title = "", int fileIndex = -1,
                            WatchInfo watch = {}, std::string sourceType = "");
    brls::View* createContentView() override;

    // Opaque: borealis stops the activity-stack draw here and does NOT composite
    // the browser behind, whose nanovg background/highlight would otherwise be
    // flushed over (and hide) the immediate mpv video render.
    bool isTranslucent() override { return false; }

  private:
    std::string source;
    PlayerArt art;
    std::string title;
    int fileIndex;
    WatchInfo watch;
    std::string sourceType;
};
