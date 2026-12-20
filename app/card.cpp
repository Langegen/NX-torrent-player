#include "card.hpp"

#include <borealis.hpp>

#include <cstdio>
#include <memory>

#include "collection.hpp"
#include "config.hpp"
#include "i18n.hpp"
#include "library.hpp"
#include "online/online_manager.hpp"
#include "online_view.hpp"
#include "platform_ui.hpp"
#include "player.hpp"  // fmtTime
#include "sources.hpp"
#include "stremio.hpp"
#include "theme.hpp"
#include "tmdb.hpp"
#include "widgets.hpp"

namespace
{

// Horizon dark, as in the mock-ups: what the backdrop is darkened towards, so
// the white text on it reads in either theme.
const NVGcolor kInk = nvgRGB(7, 7, 26);

NVGcolor ink(int alpha)
{
    NVGcolor c = kInk;
    c.a        = alpha / 255.0f;
    return c;
}

void note(const std::string& msg)
{
    auto* d = new brls::Dialog(msg);
    d->addButton("OK", []() {});
    d->open();
}

std::string runtimeText(int min)
{
    if (min <= 0) return "";
    if (min < 60) return std::to_string(min) + tr(" min");
    return std::to_string(min / 60) + tr(" h ") + std::to_string(min % 60) + tr(" min");
}

std::string ratingText(double r, bool isKp = false)
{
    char b[16];
    std::snprintf(b, sizeof(b), "%s %.1f", isKp ? "KP" : "TMDB", r);
    return b;
}

void openOnline(const content::Item& it, int season, int episode, int episodesInSeason = 0)
{
    if (!online::hasEnabledPlugins())
    {
        note(tr("No online plugins configured. Add a plugin in Options -> Online."));
        return;
    }
    openOnlineScreen(it, season, episode, episodesInSeason);
}

// The sources screen for a film, a whole show (season 0) or one episode. It
// gathers from Jackett and the Stremio addons both; with neither set up there
// is nothing it could show, so say what would make it work instead.
void openSources(const content::Item& it, int season, int episode, int episodesInSeason = 0)
{
    bool jackettOn = !config::get().jackettUrl.empty();
    bool stremioOn = !stremio::loadAuthKey().empty() && !it.imdbId.empty();
    if (!jackettOn && !stremioOn)
    {
        note(tr("To find sources, set up Jackett in Options (or sign in to Stremio)."));
        return;
    }
    openSourcesScreen(it, season, episode, episodesInSeason);
}

bool hasTorrentSource(const content::Item& it)
{
    return !config::get().jackettUrl.empty() ||
           (!stremio::loadAuthKey().empty() && !it.imdbId.empty());
}

void openWithDefaultMode(const content::Item& it, int season, int episode,
                         int episodesInSeason, bool preferRememberedOnline,
                         bool usePlayEpisodeForTorrent)
{
    bool torrentsOn         = hasTorrentSource(it);
    bool onlineOn           = online::hasEnabledPlugins();
    const std::string& mode = config::get().defaultWatchMode;

    int onlineSeason = (it.isSeries() && season <= 0) ? 1 : season;
    int onlineEp     = (it.isSeries() && episode <= 0) ? 1 : episode;

    auto launchOnline = [it, onlineSeason, onlineEp, episodesInSeason,
                         preferRememberedOnline]() {
        if (preferRememberedOnline && it.isSeries() && onlineEp > 0)
        {
            online::OnlineRef ref;
            if (online::loadChoice(it.key(), ref))
            {
                online::resumeOnlineAsync(it, ref, onlineSeason, onlineEp, -1.0,
                                          episodesInSeason);
                return;
            }
        }
        openOnline(it, onlineSeason, onlineEp, episodesInSeason);
    };

    auto launchTorrents = [it, season, episode, episodesInSeason,
                           usePlayEpisodeForTorrent]() {
        if (usePlayEpisodeForTorrent && it.isSeries() && episode > 0)
            playEpisode(it, season, episode, episodesInSeason);
        else
            openSources(it, season, episode, episodesInSeason);
    };

    if (mode == "ask")
    {
        if (torrentsOn && onlineOn)
        {
            std::vector<std::string> labels = { tr("Online"), tr("Torrents") };
            auto* dd = new brls::Dropdown(
                tr("Choose source"), labels, [](int) {}, -1,
                [launchOnline, launchTorrents](int sel) {
                    if (sel == 0) launchOnline();
                    else if (sel == 1) launchTorrents();
                });
            brls::Application::pushActivity(new brls::Activity(dd));
            return;
        }
        if (onlineOn) { launchOnline(); return; }
        if (torrentsOn) { launchTorrents(); return; }
        openSources(it, season, episode, episodesInSeason);
        return;
    }

    if (mode == "online" && onlineOn)
    {
        launchOnline();
        return;
    }
    if (!torrentsOn && onlineOn)
    {
        launchOnline();
        return;
    }
    launchTorrents();
}

// The card's state, shared by the callbacks that fill it in.
struct CardState
{
    content::Details d;
    bool detailsLoaded = false;
    std::string imdbRating;  // "7.9", from Cinemeta; "" until known
    int seasonIdx      = 0;   // into d.seasons
    int seasonReq      = 0;   // bumps on every switch: late answers are dropped
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    brls::Image* backdrop      = nullptr;
    brls::Image* poster        = nullptr;
    brls::Label* title         = nullptr;
    brls::Box* chips           = nullptr;
    brls::Box* overviewBox     = nullptr;
    brls::Label* overview      = nullptr;
    brls::Label* expandHint    = nullptr;
    bool overviewExpanded      = false;
    brls::Label* director      = nullptr;
    brls::Label* cast          = nullptr;
    brls::Button* playBtn      = nullptr;
    brls::Button* torrentsBtn  = nullptr;
    brls::Button* onlineBtn    = nullptr;
    brls::Button* markBtn      = nullptr;  // the bookmark status
    brls::Button* folderBtn    = nullptr;  // the bookmark folder/category
    brls::Box* seasonsSection  = nullptr;
    brls::Box* seasonBar       = nullptr;
    std::vector<brls::Button*> seasonBtns;
    brls::Box* episodes        = nullptr;
    // The season on show, kept so its cards can be redrawn with fresh
    // progress when the library changes (an episode watched from here).
    std::vector<content::Episode> eps;
    brls::Box* directorsSection = nullptr;
    brls::Box* directorsRow    = nullptr;
    brls::Box* castSection     = nullptr;
    brls::Box* castRow         = nullptr;
    brls::Box* similarSection  = nullptr;  // "More like this"
    brls::Box* similarRow      = nullptr;
};

class CardView : public brls::Box
{
  public:
    explicit CardView(const content::Item& item)
    {
        st = std::make_shared<CardState>();
        st->d.item = item;
        alive      = st->alive;

        setAxis(brls::Axis::COLUMN);
        setGrow(1.0f);

        // The backdrop under everything, then the shade that darkens its left
        // side for the text and its bottom for the episode strip.
        st->backdrop = new brls::Image();
        st->backdrop->setPositionType(brls::PositionType::ABSOLUTE);
        st->backdrop->setPositionTop(0.0f);
        st->backdrop->setPositionLeft(0.0f);
        st->backdrop->setWidthPercentage(100.0f);
        // The whole screen, footer included: the backdrop runs on under the
        // button hints instead of stopping at a grey bar. Not in the light
        // theme, whose dark hint text needs the light field under it.
        if (theme::isLight())
            st->backdrop->setHeightPercentage(100.0f);
        else
            st->backdrop->setHeight(brls::Application::contentHeight);
        st->backdrop->setScalingType(brls::ImageScalingType::FILL);
        st->backdrop->setClipsToBounds(true);
        addView(st->backdrop);

        shadeLeft = new ui::ShadeBox(true, ink(250), ink(60), 0.85f);
        absoluteFill(shadeLeft);
        addView(shadeLeft);
        shadeBottom = new ui::ShadeBox(false, ink(0), ink(235), 1.0f);
        absoluteFill(shadeBottom);
        addView(shadeBottom);

        auto* scroll = new brls::ScrollingFrame();
        scroll->setGrow(1.0f);
        scroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        body = new brls::Box();
        body->setAxis(brls::Axis::COLUMN);
        body->setPadding(34.0f, 60.0f, 40.0f, 60.0f);
        buildTop(body);
        buildSeasons(body);
        buildDirectors(body);
        buildCast(body);
        buildSimilar(body);
        scroll->setContentView(body);
        addView(scroll);

        if (platform_ui::isMobile())
        {
            backBtn = ui::mobileBackButton([]() { brls::Application::popActivity(); }, true);
            backBtn->setPositionType(brls::PositionType::ABSOLUTE);
            backBtn->setPositionTop(14.0f);
            backBtn->setPositionLeft(16.0f);
            addView(backBtn);
        }

        ui::attachArt(st->backdrop, item.key() + "_bd", item.backdropUrl, alive, true);

        updateLayout();
        resizeSub = brls::Application::getWindowSizeChangedEvent()->subscribe(
            [this]() { updateLayout(); });
        resizeSubscribed = true;

        // L / R walk the seasons (the mock-up's hint bar) -- a film has none.
        if (item.isSeries())
        {
            bool hideHint = platform_ui::isMobile();
            registerAction(tr("Previous season"), brls::BUTTON_LB, [this](brls::View*) {
                switchSeason(-1);
                return true;
            }, hideHint);
            registerAction(tr("Next season"), brls::BUTTON_RB, [this](brls::View*) {
                switchSeason(+1);
                return true;
            }, hideHint);
        }

        loadDetails();
    }

    ~CardView() override
    {
        *alive = false;
        if (resizeSubscribed)
        {
            brls::Application::getWindowSizeChangedEvent()->unsubscribe(resizeSub);
            resizeSubscribed = false;
        }
    }

  private:
    std::shared_ptr<CardState> st;
    std::shared_ptr<bool> alive;
    brls::Box* shadeLeft   = nullptr;
    brls::Box* shadeBottom = nullptr;
    brls::Box* body        = nullptr;
    brls::Button* backBtn  = nullptr;
    brls::Box* infoBox     = nullptr;
    brls::Box* actionsRow  = nullptr;
    brls::Box* portraitActions = nullptr;
    brls::Box* pActRow1        = nullptr;
    brls::Box* pActRow2        = nullptr;
    brls::Box* portraitOverviewSlot = nullptr;
    int layoutMode         = -1;
    brls::VoidEvent::Subscription resizeSub;
    bool resizeSubscribed  = false;

    void updateLayout()
    {
        bool portrait = platform_ui::isPortrait();
        bool mobile   = platform_ui::isMobile();
        auto setBgHeight = [](brls::View* v) {
            if (!v) return;
            if (theme::isLight())
                v->setHeightPercentage(100.0f);
            else
                v->setHeight(brls::Application::contentHeight);
        };
        setBgHeight(st->backdrop);
        setBgHeight(shadeLeft);
        setBgHeight(shadeBottom);

        if (backBtn && mobile)
        {
            float st, sr, sb, sl;
            platform_ui::safeInsets(st, sr, sb, sl);
            backBtn->setPositionTop(14.0f + st);
            backBtn->setPositionLeft(16.0f + sl);
        }
        if (body)
        {
            if (mobile)
            {
                float st    = platform_ui::safeInsetTop();
                float inset = platform_ui::sideInset();
                body->setPadding((portrait ? 70.0f : 68.0f) + st, inset,
                                 32.0f + platform_ui::safeInsetBottom(), inset);
            }
            else if (portrait)
                body->setPadding(24.0f, 24.0f, 32.0f, 24.0f);
            else
                body->setPadding(34.0f, 60.0f, 40.0f, 60.0f);
        }
        if (st->poster)
        {
            st->poster->setDimensions(portrait ? 132.0f : 180.0f,
                                      portrait ? 198.0f : 270.0f);
            st->poster->setMarginRight(portrait ? 18.0f : 34.0f);
        }
        if (st->title)
            st->title->setFontSize(portrait ? 26.0f : 36.0f);

        int nextMode = portrait ? 1 : 0;
        if (layoutMode != nextMode)
        {
            layoutMode = nextMode;
            auto moveTo = [](brls::View* v, brls::Box* target) {
                if (!v || !target || v->getParent() == target) return;
                if (v->getParent()) v->getParent()->removeView(v, false);
                target->addView(v);
            };
            if (portrait)
            {
                if (actionsRow) actionsRow->setVisibility(brls::Visibility::GONE);
                if (portraitActions) portraitActions->setVisibility(brls::Visibility::VISIBLE);
                if (portraitOverviewSlot) portraitOverviewSlot->setVisibility(brls::Visibility::VISIBLE);

                moveTo(st->overviewBox, portraitOverviewSlot);
                moveTo(st->director, portraitOverviewSlot);
                moveTo(st->cast, portraitOverviewSlot);
                if (st->overviewBox) st->overviewBox->setMarginLeft(0.0f);

                moveTo(st->playBtn, pActRow1);
                moveTo(st->torrentsBtn, pActRow2);
                moveTo(st->onlineBtn, pActRow2);
                moveTo(st->markBtn, pActRow2);
                moveTo(st->folderBtn, pActRow2);

                auto styleBtn = [](brls::Button* b, float grow, float mr, float h, float padH) {
                    if (!b) return;
                    b->setGrow(grow);
                    b->setMarginRight(mr);
                    b->setHeight(h);
                    b->setPadding(8.0f, padH, 8.0f, padH);
                    b->setJustifyContent(brls::JustifyContent::CENTER);
                };
                styleBtn(st->playBtn, 1.0f, 0.0f, 48.0f, 16.0f);
                styleBtn(st->torrentsBtn, 1.0f, 8.0f, 44.0f, 6.0f);
                styleBtn(st->onlineBtn, 1.0f, 8.0f, 44.0f, 6.0f);
                styleBtn(st->markBtn, 1.0f, 8.0f, 44.0f, 6.0f);
                styleBtn(st->folderBtn, 1.0f, 0.0f, 44.0f, 6.0f);
            }
            else
            {
                if (portraitActions) portraitActions->setVisibility(brls::Visibility::GONE);
                if (portraitOverviewSlot) portraitOverviewSlot->setVisibility(brls::Visibility::GONE);
                if (actionsRow) actionsRow->setVisibility(brls::Visibility::VISIBLE);

                moveTo(st->overviewBox, infoBox);
                moveTo(st->director, infoBox);
                moveTo(st->cast, infoBox);
                if (st->overviewBox) st->overviewBox->setMarginLeft(-8.0f);

                moveTo(st->playBtn, actionsRow);
                moveTo(st->torrentsBtn, actionsRow);
                moveTo(st->onlineBtn, actionsRow);
                moveTo(st->markBtn, actionsRow);
                moveTo(st->folderBtn, actionsRow);
                if (actionsRow && actionsRow->getParent() == infoBox)
                {
                    infoBox->removeView(actionsRow, false);
                    infoBox->addView(actionsRow);
                }

                auto styleLandBtn = [](brls::Button* b) {
                    if (!b) return;
                    b->setGrow(0.0f);
                    b->setHeight(brls::View::AUTO);
                    b->setMarginRight(12.0f);
                    b->setPadding(9.0f, 20.0f, 9.0f, 20.0f);
                    b->setJustifyContent(brls::JustifyContent::FLEX_START);
                };
                styleLandBtn(st->playBtn);
                styleLandBtn(st->torrentsBtn);
                styleLandBtn(st->onlineBtn);
                styleLandBtn(st->markBtn);
                styleLandBtn(st->folderBtn);
            }
            fillChips();
        }
    }

    static void absoluteFill(brls::View* v)
    {
        v->setPositionType(brls::PositionType::ABSOLUTE);
        v->setPositionTop(0.0f);
        v->setPositionLeft(0.0f);
        v->setWidthPercentage(100.0f);
        if (theme::isLight())
            v->setHeightPercentage(100.0f);
        else
            v->setHeight(brls::Application::contentHeight);  // under the footer too
    }

    static brls::Label* whiteLabel(const std::string& text, float size, int alpha)
    {
        auto* l = new brls::Label();
        l->setText(text);
        l->setFontSize(size);
        l->setTextColor(nvgRGBA(255, 255, 255, alpha));
        return l;
    }

    void buildTop(brls::Box* body)
    {
        const content::Item& it = st->d.item;

        auto* top = new brls::Box();
        top->setAxis(brls::Axis::ROW);
        top->setAlignItems(brls::AlignItems::FLEX_START);

        auto* poster = new brls::Image();
        poster->setDimensions(180.0f, 270.0f);
        poster->setScalingType(brls::ImageScalingType::FILL);
        poster->setClipsToBounds(true);
        poster->setCornerRadius(12.0f);
        poster->setMarginRight(34.0f);
        poster->setShadowType(brls::ShadowType::GENERIC);
        poster->setShadowVisibility(true);
        ui::attachArt(poster, it.key(), it.posterUrlLarge, alive);
        st->poster = poster;
        top->addView(poster);

        auto* info = new brls::Box();
        info->setAxis(brls::Axis::COLUMN);
        info->setGrow(1.0f);
        info->setShrink(1.0f);
        infoBox = info;

        st->title = whiteLabel(it.title, 36.0f, 255);
        info->addView(st->title);

        st->chips = new brls::Box();
        st->chips->setAxis(brls::Axis::COLUMN);
        st->chips->setMarginTop(12.0f);
        info->addView(st->chips);
        fillChips();

        st->overviewBox = new brls::Box();
        st->overviewBox->setAxis(brls::Axis::COLUMN);
        st->overviewBox->setMarginTop(14.0f);
        st->overviewBox->setCornerRadius(8.0f);
        st->overviewBox->setPadding(4.0f, 8.0f, 6.0f, 8.0f);
        st->overviewBox->setMarginLeft(-8.0f);
        st->overviewBox->setHighlightCornerRadius(
            8.0f + brls::Application::getStyle()["brls/highlight/stroke_width"] / 2.0f);

        st->overview = whiteLabel("", 17.0f, 225);
        st->overviewBox->addView(st->overview);

        st->expandHint = whiteLabel("", 14.0f, 180);
        st->expandHint->setTextColor(theme::accentText());
        st->expandHint->setMarginTop(6.0f);
        st->overviewBox->addView(st->expandHint);

        auto weakState = std::weak_ptr<CardState>(st);
        st->overviewBox->registerAction(
            tr("Expand"), brls::BUTTON_A,
            [this, weakState](brls::View*) {
                if (auto s = weakState.lock()) toggleOverview(s);
                return true;
            },
            false, false, brls::SOUND_CLICK);
        st->overviewBox->addGestureRecognizer(new brls::TapGestureRecognizer(st->overviewBox));

        info->addView(st->overviewBox);
        updateOverview(st);

        st->director = whiteLabel("", 16.0f, 215);
        st->director->setMarginTop(12.0f);
        st->director->setVisibility(brls::Visibility::GONE);
        info->addView(st->director);

        st->cast = whiteLabel("", 15.0f, 165);
        st->cast->setMarginTop(4.0f);
        st->cast->setVisibility(brls::Visibility::GONE);
        info->addView(st->cast);

        auto* actions = new brls::Box();
        actions->setAxis(brls::Axis::ROW);
        actions->setMarginTop(18.0f);
        actionsRow = actions;

        auto weak = std::weak_ptr<CardState>(st);
        st->playBtn = ui::actionButton(playLabel(), true, [weak]() {
            if (auto s = weak.lock()) watch(*s);
        }, true);
        actions->addView(st->playBtn);

        // Every release of the film, or of the season on screen (packs and
        // single episodes alike).
        st->torrentsBtn = ui::actionButton(tr("Torrents"), false, [weak]() {
            auto s = weak.lock();
            if (!s) return;
            int season = 0;
            if (s->d.item.isSeries() && s->seasonIdx < (int)s->d.seasons.size())
                season = s->d.seasons[s->seasonIdx].number;
            openSources(s->d.item, season, 0);
        }, true);
        actions->addView(st->torrentsBtn);

        st->onlineBtn = ui::actionButton(tr("Online"), false, [weak]() {
            auto s = weak.lock();
            if (!s) return;
            int season = 0, epCount = 0;
            if (s->d.item.isSeries() && s->seasonIdx < (int)s->d.seasons.size())
            {
                season  = s->d.seasons[s->seasonIdx].number;
                epCount = s->d.seasons[s->seasonIdx].episodeCount;
            }
            openOnline(s->d.item, season, 0, epCount);
        }, true);
        actions->addView(st->onlineBtn);

        // Bookmark: a status from the library (Watching / Planned / ...).
        st->markBtn = ui::actionButton(markLabel(), false, [weak]() {
            if (auto s = weak.lock()) pickStatus(s);
        }, true);
        actions->addView(st->markBtn);

        // Folders / categories
        st->folderBtn = ui::actionButton(folderLabel(), false, [weak]() {
            if (auto s = weak.lock()) pickFolder(s);
        }, true);
        actions->addView(st->folderBtn);
        info->addView(actions);

        top->addView(info);
        body->addView(top);

        portraitActions = new brls::Box();
        portraitActions->setAxis(brls::Axis::COLUMN);
        portraitActions->setMarginTop(16.0f);
        portraitActions->setVisibility(brls::Visibility::GONE);
        pActRow1 = new brls::Box();
        pActRow1->setAxis(brls::Axis::ROW);
        portraitActions->addView(pActRow1);
        pActRow2 = new brls::Box();
        pActRow2->setAxis(brls::Axis::ROW);
        pActRow2->setMarginTop(10.0f);
        portraitActions->addView(pActRow2);
        body->addView(portraitActions);

        portraitOverviewSlot = new brls::Box();
        portraitOverviewSlot->setAxis(brls::Axis::COLUMN);
        portraitOverviewSlot->setMarginTop(8.0f);
        portraitOverviewSlot->setVisibility(brls::Visibility::GONE);
        body->addView(portraitOverviewSlot);
    }

    static const size_t kOverviewTrimMax = 300;

    static bool isOverviewLong(const std::string& s)
    {
        return s.size() > kOverviewTrimMax;
    }

    static std::string trimmed(const std::string& s)
    {
        // A synopsis can run to a page; the card has room for a paragraph.
        if (s.size() <= kOverviewTrimMax) return s;
        size_t cut = s.rfind(' ', kOverviewTrimMax);
        if (cut == std::string::npos) cut = kOverviewTrimMax;
        // Don't split a UTF-8 sequence.
        while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
        return s.substr(0, cut) + "...";
    }

    static void updateOverview(std::shared_ptr<CardState> s)
    {
        if (!s || !s->overviewBox || !s->overview || !s->expandHint) return;
        const std::string& full = s->d.item.overview;
        if (full.empty())
        {
            s->overviewBox->setVisibility(brls::Visibility::GONE);
            s->overviewBox->setFocusable(false);
            return;
        }

        s->overviewBox->setVisibility(brls::Visibility::VISIBLE);
        bool isLong = isOverviewLong(full);

        if (!isLong)
        {
            s->overview->setText(full);
            s->expandHint->setVisibility(brls::Visibility::GONE);
            s->overviewBox->setFocusable(false);
            return;
        }

        s->overviewBox->setFocusable(true);
        if (s->overviewExpanded)
        {
            s->overview->setText(full);
            s->expandHint->setText(tr("Collapse \xE2\x86\x91"));
            s->expandHint->setVisibility(brls::Visibility::VISIBLE);
            s->overviewBox->updateActionHint(brls::BUTTON_A, tr("Collapse"));
        }
        else
        {
            s->overview->setText(trimmed(full));
            s->expandHint->setText(tr("Expand \xE2\x86\x93"));
            s->expandHint->setVisibility(brls::Visibility::VISIBLE);
            s->overviewBox->updateActionHint(brls::BUTTON_A, tr("Expand"));
        }
        brls::Application::getGlobalHintsUpdateEvent()->fire();
    }

    static void toggleOverview(std::shared_ptr<CardState> s)
    {
        if (!s) return;
        const std::string& full = s->d.item.overview;
        if (!isOverviewLong(full)) return;
        s->overviewExpanded = !s->overviewExpanded;
        updateOverview(s);
    }

    // The main button says what it will do: continue where the library left
    // off ("Continue S1 E5"), the episode after a finished one, or the start.
    std::string playLabel() const
    {
        const std::string play = "\xE2\x96\xB6  ";
        const content::Details& d = st->d;
        library::Entry en;
        if (library::find(d.item.key(), en))
        {
            library::Next n = library::nextOf(en);
            if (n.kind == library::Next::Kind::Resume)
            {
                // Where it stopped: "Continue from 42:10".
                double pos = en.pos;
                if (d.item.isSeries())
                    if (const library::EpisodeProgress* p = en.episode(n.season, n.episode))
                        pos = p->pos;
                std::string at = pos >= 15.0 ? tr(" from ") + fmtTime(pos) : "";
                return play + (d.item.isSeries()
                                   ? tr("Continue S") + std::to_string(n.season) + tr(" E") +
                                         std::to_string(n.episode) + at
                                   : std::string(tr("Continue")) + at);
            }
            if (n.kind == library::Next::Kind::NextEp)
                return play + tr("Watch S") + std::to_string(n.season) + tr(" E") +
                       std::to_string(n.episode);
        }
        if (d.item.isSeries() && !d.seasons.empty())
            return play + tr("Watch S") + std::to_string(d.seasons[0].number) + tr(" E") + "1";
        return play + tr("Watch");
    }

    std::string markLabel() const
    {
        library::Entry en;
        library::Status s = library::find(st->d.item.key(), en) ? en.status
                                                                 : library::Status::None;
        switch (s)
        {
            case library::Status::Watching:  return tr("Watching");
            case library::Status::Planned:   return tr("Planned");
            case library::Status::Completed: return tr("Completed");
            case library::Status::Dropped:   return tr("Dropped");
            default:                         return std::string("+  ") + tr("Bookmark");
        }
    }

    // The status list, as borealis' own selector shows one.
    static void pickStatus(std::shared_ptr<CardState> s)
    {
        static const library::Status kOrder[] = {
            library::Status::Watching, library::Status::Planned, library::Status::Completed,
            library::Status::Dropped, library::Status::None,
        };
        std::vector<std::string> labels = { tr("Watching"), tr("Planned"), tr("Completed"),
                                            tr("Dropped"), tr("Remove from bookmarks") };
        library::Entry en;
        library::Status cur = library::find(s->d.item.key(), en) ? en.status
                                                                  : library::Status::None;
        int sel = 0;
        for (int i = 0; i < 5; i++)
            if (kOrder[i] == cur) sel = i;
        std::weak_ptr<CardState> weak = s;
        auto* dd = new brls::Dropdown(tr("Bookmark"), labels, [weak](int i) {
            auto c = weak.lock();
            if (!c || i < 0 || i >= 5) return;
            library::setStatus(c->d.item, kOrder[i]);
        }, sel);
        brls::Application::pushActivity(new brls::Activity(dd));
    }

    std::string folderLabel() const
    {
        library::Entry en;
        if (library::find(st->d.item.key(), en) && !en.folders.empty())
        {
            if (en.folders.size() == 1)
                return en.folders[0];
            return en.folders[0] + " (+" + std::to_string(en.folders.size() - 1) + ")";
        }
        return std::string("+  ") + tr("Folder");
    }

    static void pickFolder(std::shared_ptr<CardState> s)
    {
        std::vector<std::string> custom = library::customFolders();
        library::Entry en;
        bool hasEntry = library::find(s->d.item.key(), en);

        std::vector<std::string> labels;
        for (const auto& f : custom)
        {
            bool inThis = hasEntry && en.inFolder(f);
            labels.push_back((inThis ? "[x]  " : "[ ]  ") + f);
        }
        labels.push_back(std::string("+  ") + tr("New folder..."));
        if (hasEntry && !en.folders.empty())
            labels.push_back(tr("Remove from all folders"));

        std::weak_ptr<CardState> weak = s;
        auto* dd = new brls::Dropdown(
            tr("Folders"), labels,
            [weak, custom](int i) {
                auto c = weak.lock();
                if (!c || i < 0) return;
                if (i < (int)custom.size())
                    library::toggleFolder(c->d.item, custom[i]);
                else if (i > (int)custom.size())
                    library::setFolders(c->d.item, {});
            },
            -1,
            [weak, custom](int i) {
                if (i != (int)custom.size()) return;
                brls::Application::getImeManager()->openForText(
                    [weak](std::string text) {
                        auto c2 = weak.lock();
                        if (!c2) return;
                        while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.erase(0, 1);
                        while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
                        if (text.empty()) return;
                        library::createFolder(text);
                        library::toggleFolder(c2->d.item, text);
                        brls::Application::notify(tr("Folder created"));
                    },
                    tr("New folder"), "", 64, "");
            });
        brls::Application::pushActivity(new brls::Activity(dd));
    }

    // Library changes (a status picked, an episode watched): relabel. Polled:
    // the player writes the library from its own screen, on top of this one.
    uint32_t seenGen      = 0;
    bool episodesDirty    = false;
    bool episodesQueued   = false;

    void draw(NVGcontext* vg, float x, float y, float w, float h, brls::Style style,
              brls::FrameContext* ctx) override
    {
        uint32_t gen = library::generation();
        if (gen != seenGen)
        {
            seenGen = gen;
            if (st->playBtn) st->playBtn->setText(playLabel());
            if (st->markBtn) st->markBtn->setText(markLabel());
            if (st->folderBtn) st->folderBtn->setText(folderLabel());
            episodesDirty = true;
        }
        if (episodesDirty && !episodesQueued && ui::isOnTop(this))
        {
            episodesQueued = true;
            auto weak = std::weak_ptr<CardState>(st);
            brls::sync([this, weak]() {
                auto s = weak.lock();
                if (!s || !*s->alive) return;
                episodesQueued = false;
                if (episodesDirty && ui::isOnTop(this))
                {
                    episodesDirty = false;
                    refreshEpisodes();
                }
            });
        }
        brls::Box::draw(vg, x, y, w, h, style, ctx);
    }

    void fillChips()
    {
        st->chips->clearViews();
        const content::Details& d = st->d;
        const content::Item& it   = d.item;

        bool portrait = platform_ui::isPortrait();
        auto* row1 = new brls::Box();
        row1->setAxis(brls::Axis::ROW);
        row1->setAlignItems(brls::AlignItems::CENTER);

        auto* row2 = portrait ? new brls::Box() : row1;
        if (portrait)
        {
            row2->setAxis(brls::Axis::ROW);
            row2->setAlignItems(brls::AlignItems::CENTER);
        }

        if (it.rating > 0.05)
            row1->addView(ui::chip(ratingText(it.rating, content::isKpSyntheticId(it.tmdbId)), true));
        if (!st->imdbRating.empty())
            row1->addView(ui::chip("IMDb " + st->imdbRating, nvgRGB(0xf5, 0xc5, 0x18),
                                   nvgRGB(0x10, 0x10, 0x10)));
        if (!it.year.empty()) row1->addView(ui::chip(it.year));

        for (size_t i = 0; i < it.genres.size() && i < 2; i++)
            row2->addView(ui::chip(it.genres[i]));
        if (it.isSeries())
        {
            int seasons = 0, eps = 0;
            for (const auto& s : d.seasons)
                if (s.number > 0) { seasons++; eps += s.episodeCount; }
            // "Seasons: 1 · Episodes: 8" rather than "1 season": no plural
            // forms to get wrong in any language.
            if (seasons > 0)
                row2->addView(ui::chip(tr("Seasons: ") + std::to_string(seasons) +
                                       " \xC2\xB7 " + tr("Episodes: ") +
                                       std::to_string(eps)));
            if (!it.nextEpAirDate.empty() && it.nextEpSeason > 0 && it.nextEpNumber > 0)
            {
                std::string dt = content::formatAirDate(it.nextEpAirDate, i18n::lang());
                if (!dt.empty())
                {
                    std::string nextTxt = std::string(tr("Next: ")) +
                                          "S" + std::to_string(it.nextEpSeason) +
                                          "E" + std::to_string(it.nextEpNumber) +
                                          " \xC2\xB7 " + dt;
                    row2->addView(ui::chip(nextTxt, nvgRGBA(40, 120, 210, 200),
                                           nvgRGB(255, 255, 255)));
                }
            }
        }
        else if (it.runtimeMin > 0)
            row2->addView(ui::chip(runtimeText(it.runtimeMin)));

        if (!row1->getChildren().empty())
            st->chips->addView(row1);
        else
            delete row1;

        if (portrait)
        {
            if (!row2->getChildren().empty())
            {
                auto* s2 = ui::pillStrip(row2, 34.0f);
                s2->setMarginTop(8.0f);
                st->chips->addView(s2);
            }
            else
            {
                delete row2;
            }
        }
    }

    void buildSeasons(brls::Box* body)
    {
        st->seasonsSection = new brls::Box();
        st->seasonsSection->setAxis(brls::Axis::COLUMN);
        st->seasonsSection->setMarginTop(22.0f);
        st->seasonsSection->setVisibility(brls::Visibility::GONE);

        // Scrolls: twenty seasons squeezed into one row became unreadable
        // squares with the last ones out of reach. A plain frame, not a
        // NearestStrip: coming up from the episodes should land on the
        // season being shown (the last focused button), not the nearest.
        st->seasonBar = new brls::Box();
        st->seasonBar->setAxis(brls::Axis::ROW);
        st->seasonBar->setAlignItems(brls::AlignItems::CENTER);
        auto* seasonScroll = new brls::HScrollingFrame();
        seasonScroll->setHeight(64.0f);
        seasonScroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        seasonScroll->setContentView(st->seasonBar);
        seasonScroll->setFocusable(false);
        seasonScroll->setMarginBottom(6.0f);
        st->seasonsSection->addView(seasonScroll);

        st->episodes = new brls::Box();
        // 300 wide at 16:9, plus room for the focus glow.
        st->seasonsSection->addView(ui::strip(st->episodes, 236.0f * 9.0f / 16.0f + 22.0f, false));
        body->addView(st->seasonsSection);
    }

    static constexpr float kPersonW = 120.0f;
    static constexpr float kPersonH = 120.0f * 1.35f + 52.0f;

    void buildDirectors(brls::Box* body)
    {
        st->directorsSection = new brls::Box();
        st->directorsSection->setAxis(brls::Axis::COLUMN);
        st->directorsSection->setMarginTop(26.0f);
        st->directorsSection->setVisibility(brls::Visibility::GONE);

        auto* h = whiteLabel(st->d.item.isSeries() ? tr("Creators") : tr("Directors"), 20.0f, 235);
        h->setMarginBottom(10.0f);
        st->directorsSection->addView(h);

        st->directorsRow = new brls::Box();
        st->directorsSection->addView(ui::strip(st->directorsRow, kPersonH + 22.0f, false));
        body->addView(st->directorsSection);
    }

    void buildCast(brls::Box* body)
    {
        st->castSection = new brls::Box();
        st->castSection->setAxis(brls::Axis::COLUMN);
        st->castSection->setMarginTop(26.0f);
        st->castSection->setVisibility(brls::Visibility::GONE);

        auto* h = whiteLabel(tr("Actors"), 20.0f, 235);
        h->setMarginBottom(10.0f);
        st->castSection->addView(h);

        st->castRow = new brls::Box();
        st->castSection->addView(ui::strip(st->castRow, kPersonH + 22.0f, false));
        body->addView(st->castSection);
    }

    void showDirectors()
    {
        if (st->d.directors.empty()) return;
        st->directorsRow->clearViews();
        for (const auto& d : st->d.directors)
        {
            std::string role = d.role == "Creator" ? tr("Creator") : tr("Director");
            auto* card = ui::personCard(d.name, role, d.key(), d.profileUrl, alive,
                                        [d, role]() {
                                            openPersonCredits(d.name, role, d.id, true);
                                        }, kPersonW);
            st->directorsRow->addView(card);
        }
        st->directorsSection->setVisibility(brls::Visibility::VISIBLE);
    }

    void showCast()
    {
        if (st->d.cast.empty()) return;
        st->castRow->clearViews();
        for (const auto& c : st->d.cast)
        {
            auto* card = ui::personCard(c.name, c.role, c.key(), c.profileUrl, alive,
                                        [c]() {
                                            openPersonCredits(c.name, tr("Actor"), c.id, false);
                                        }, kPersonW);
            st->castRow->addView(card);
        }
        st->castSection->setVisibility(brls::Visibility::VISIBLE);
    }

    // TMDB's recommendations under everything else, as on the home rows: A
    // opens that title's card on top of this one, Y bookmarks it.
    void buildSimilar(brls::Box* body)
    {
        st->similarSection = new brls::Box();
        st->similarSection->setAxis(brls::Axis::COLUMN);
        st->similarSection->setMarginTop(26.0f);
        st->similarSection->setVisibility(brls::Visibility::GONE);

        auto* h = whiteLabel(tr("More like this"), 20.0f, 235);
        h->setMarginBottom(10.0f);
        st->similarSection->addView(h);

        st->similarRow = new brls::Box();
        st->similarSection->addView(ui::strip(st->similarRow, kSimilarW * 1.5f + 22.0f, false));
        body->addView(st->similarSection);
    }

    static constexpr float kSimilarW = 140.0f;

    void showSimilar()
    {
        if (st->d.similar.empty()) return;
        st->similarRow->clearViews();  // never focused: only filled once
        for (const auto& it : st->d.similar)
            st->similarRow->addView(catalogPoster(it, alive, kSimilarW));
        st->similarSection->setVisibility(brls::Visibility::VISIBLE);
    }

    void loadDetails()
    {
        auto weak = std::weak_ptr<CardState>(st);
        const content::Item& it = st->d.item;
        tmdb::fetchDetailsAsync(it.kind, it.tmdbId, [this, weak](tmdb::DetailsResult r) {
            auto s = weak.lock();
            if (!s || !*s->alive) return;
            if (!r.ok)
            {
                // No TMDB answer (offline, blocked, a hiccup that outlived the
                // retry). The list's title and year are enough to search
                // Jackett, so the buttons work anyway; say why the rest is
                // missing instead of leaving "Still loading" forever.
                brls::Logger::warning("[card] details: {}", r.error);
                s->detailsLoaded = true;
                s->cast->setText(tr("Could not load the details from TMDB. Searching for "
                                    "releases works by the title."));
                s->cast->setTextColor(nvgRGBA(255, 190, 140, 230));
                s->cast->setVisibility(brls::Visibility::VISIBLE);
                return;
            }
            // Keep what the list had where the details are thinner (a list
            // backdrop when the details lack one, say).
            content::Item before = s->d.item;
            s->d = r.details;
            if (s->d.item.backdropUrl.empty()) s->d.item.backdropUrl = before.backdropUrl;
            if (s->d.item.overview.empty()) s->d.item.overview = before.overview;
            if (s->d.item.title.empty()) s->d.item.title = before.title;
            s->detailsLoaded = true;
            // The name in the UI language from TMDB itself: whatever opened
            // the card may have known it only by id, or in another language.
            s->title->setText(s->d.item.title);
            // Opened without artwork (a bookmark from an older version, a
            // link): the details bring it.
            if (before.posterUrlLarge.empty() && !s->d.item.posterUrlLarge.empty())
                ui::attachArt(s->poster, s->d.item.key(), s->d.item.posterUrlLarge, s->alive);
            if (before.backdropUrl.empty() && !s->d.item.backdropUrl.empty())
                ui::attachArt(s->backdrop, s->d.item.key() + "_bd", s->d.item.backdropUrl,
                              s->alive, true);

            fillChips();
            updateOverview(s);

            if (!s->d.directors.empty())
            {
                std::string d = s->d.item.isSeries() ? tr("Creators: ") : tr("Director: ");
                for (size_t i = 0; i < s->d.directors.size() && i < 3; i++)
                    d += (i ? ", " : "") + s->d.directors[i].name;
                s->director->setText(d);
                s->director->setVisibility(brls::Visibility::VISIBLE);
            }

            if (!s->d.cast.empty())
            {
                std::string c = tr("Starring: ");
                for (size_t i = 0; i < s->d.cast.size() && i < 4; i++)
                    c += (i ? ", " : "") + s->d.cast[i].name;
                s->cast->setText(c);
                s->cast->setVisibility(brls::Visibility::VISIBLE);
            }
            s->playBtn->setText(playLabel());
            if (s->d.item.isSeries() && !s->d.seasons.empty()) showSeasons();
            showDirectors();
            showCast();
            showSimilar();
            loadImdbRating();
        });
    }

    // TMDB has no IMDb rating; Cinemeta (Stremio's catalog, keyed on the IMDb
    // id, no account needed) does. Shown next to TMDB's once it lands.
    void loadImdbRating()
    {
        if (st->d.item.imdbId.empty()) return;
        auto weak = std::weak_ptr<CardState>(st);
        stremio::fetchMetaAsync("https://v3-cinemeta.strem.io", st->d.item.stremioType(),
                                st->d.item.imdbId, [this, weak](stremio::MetaResult r) {
            auto s = weak.lock();
            if (!s || !*s->alive || !r.ok || r.imdbRating.empty()) return;
            s->imdbRating = r.imdbRating;
            fillChips();
        });
    }

    void showSeasons()
    {
        st->seasonsSection->setVisibility(brls::Visibility::VISIBLE);
        st->seasonBar->clearViews();
        st->seasonBtns.clear();
        for (size_t i = 0; i < st->d.seasons.size(); i++)
        {
            const content::Season& s = st->d.seasons[i];
            std::string name = s.number == 0 ? tr("Specials")
                                             : tr("Season ") + std::to_string(s.number);
            if (s.number > 0 && s.airDate.size() >= 4)
                name += " (" + s.airDate.substr(0, 4) + ")";
            int idx = (int)i;
            auto* b = ui::actionButton(name, false, [this, idx]() { selectSeason(idx); }, true);
            b->setShrink(0.0f);  // full width each; the bar scrolls instead
            st->seasonBar->addView(b);
            st->seasonBtns.push_back(b);
        }
        // Back where the library left off: the season last watched.
        int start = 0;
        library::Entry en;
        if (library::find(st->d.item.key(), en) && en.lastSeason > 0)
            for (size_t i = 0; i < st->d.seasons.size(); i++)
                if (st->d.seasons[i].number == en.lastSeason) start = (int)i;
        selectSeason(start);
    }

    void switchSeason(int dir)
    {
        if (st->seasonBtns.empty()) return;
        int n = (int)st->seasonBtns.size();
        int idx = st->seasonIdx + dir;
        if (idx < 0 || idx >= n) return;
        // The focus may be on an episode about to be freed: move it to the
        // new season's button first (a freed focused view crashes borealis).
        brls::Application::giveFocus(st->seasonBtns[idx]);
        selectSeason(idx);
    }

    void selectSeason(int idx)
    {
        if (idx < 0 || idx >= (int)st->d.seasons.size()) return;
        // An episode card can hold the focus when a season button is pressed
        // by touch; park it on that button before the strip is emptied.
        brls::View* f = brls::Application::getCurrentFocus();
        for (brls::View* v = f; v; v = v->getParent())
            if (v == st->episodes)
            {
                brls::Application::giveFocus(st->seasonBtns[idx]);
                break;
            }

        st->seasonIdx = idx;
        for (size_t i = 0; i < st->seasonBtns.size(); i++)
            ui::setPillActive(st->seasonBtns[i], (int)i == idx, true);

        st->episodes->clearViews();
        st->eps.clear();
        auto* wait = whiteLabel(tr("Loading..."), 18.0f, 180);
        wait->setMarginLeft(4.0f);
        st->episodes->addView(wait);

        int req    = ++st->seasonReq;
        int number = st->d.seasons[idx].number;
        auto weak  = std::weak_ptr<CardState>(st);
        tmdb::fetchSeasonAsync(st->d.item.tmdbId, number,
                               [this, weak, req](tmdb::SeasonResult r) {
            auto s = weak.lock();
            if (!s || !*s->alive || req != s->seasonReq) return;
            s->episodes->clearViews();  // only the "Loading" label is there
            if (!r.ok || r.episodes.empty())
            {
                s->episodes->addView(whiteLabel(r.ok ? tr("No episodes") : r.error, 18.0f, 180));
                return;
            }
            s->eps = r.episodes;
            fillEpisodes(-1);
        });
    }

    // The episode cards of the season on show, with each one's progress from
    // the library: a part-way bar, a full one when watched. `focus` is the
    // card to hand the focus to afterwards (-1: none).
    void fillEpisodes(int focus)
    {
        st->episodes->clearViews();
        int count = (int)st->eps.size();
        library::Entry lib;
        bool haveLib = library::find(st->d.item.key(), lib);
        auto weak    = std::weak_ptr<CardState>(st);
        for (const auto& e : st->eps)
        {
            double prog = -1.0;
            const library::EpisodeProgress* p =
                haveLib ? lib.episode(e.season, e.number) : nullptr;
            if (p) prog = p->done ? 1.0 : (p->dur > 0 ? p->pos / p->dur : -1.0);
            std::string title = std::to_string(e.number) + ". " +
                                (e.title.empty() ? tr("Episode ") + std::to_string(e.number)
                                                 : e.title);
            // Stopped part-way: where, so the row reads like a history.
            if (p && !p->done && p->pos >= 15.0) title += "  \xC2\xB7  " + fmtTime(p->pos);
            std::string id = st->d.item.key() + "_s" + std::to_string(e.season) + "e" +
                             std::to_string(e.number);
            int season = e.season, number = e.number;
            // A: straight into it when it played before (same release, where
            // it stopped) or the remembered pack holds it; else its releases.
            auto onClick = [weak, season, number, count]() {
                auto c = weak.lock();
                if (!c) return;
                library::Entry en;
                bool hasEpSource = library::find(c->d.item.key(), en) &&
                                   en.episode(season, number) &&
                                   !en.episode(season, number)->source.empty();
                if (hasEpSource)
                {
                    playEpisode(c->d.item, season, number, count);
                    return;
                }
                bool packCovers = library::find(c->d.item.key(), en) &&
                                  (en.packSeason > 0 && season >= en.packSeason &&
                                   season <= en.packSeasonTo);
                if (packCovers && config::get().defaultWatchMode == "torrents")
                {
                    playEpisode(c->d.item, season, number, count);
                    return;
                }
                openWithDefaultMode(c->d.item, season, number, count, true, true);
            };
            std::string epSub = content::formatAirDate(e.airDate, i18n::lang());
            if (e.runtimeMin > 0)
            {
                std::string rt = std::to_string(e.runtimeMin) + " " + tr("min");
                epSub = epSub.empty() ? rt : (epSub + " \xC2\xB7 " + rt);
            }
            std::string epBadge = content::isFutureAirDate(e.airDate) ? tr("Upcoming") : "";
            auto* card = ui::wideCard(title, id, e.stillUrl, "", prog, st->alive, onClick,
                                      236.0f, epSub, epBadge);
            // X: pick another release (or choose source when Ask/Online mode is active).
            card->registerAction(tr("Releases"), brls::BUTTON_X,
                                 [weak, season, number, count](brls::View*) {
                                     if (auto c = weak.lock())
                                         openWithDefaultMode(c->d.item, season, number, count,
                                                             false, false);
                                     return true;
                                 });
            st->episodes->addView(card);
        }
        if (focus >= 0 && focus < (int)st->episodes->getChildren().size())
            brls::Application::giveFocus(st->episodes->getChildren()[focus]);
    }

    // The library changed (an episode played from this card): redraw the
    // cards' progress, keeping the focus on the same episode.
    void refreshEpisodes()
    {
        if (st->eps.empty() || st->seasonBtns.empty()) return;
        int focus = -1;
        const auto& kids = st->episodes->getChildren();
        for (brls::View* v = brls::Application::getCurrentFocus(); v; v = v->getParent())
        {
            for (size_t i = 0; i < kids.size(); i++)
                if (kids[i] == v) focus = (int)i;
            if (focus >= 0) break;
        }
        // Never free the focused card: park the focus on the season first.
        if (focus >= 0) brls::Application::giveFocus(st->seasonBtns[st->seasonIdx]);
        fillEpisodes(focus);
    }

    // The main button: a film's sources, or a series' first episode of the
    // first season (the details have to be in: that is where the IMDb id and
    // the seasons come from).
    static void watch(CardState& s)
    {
        if (!s.detailsLoaded)
        {
            note(tr("Still loading, try again in a moment."));
            return;
        }
        // Something to continue: straight back to it (the file that was
        // playing, or the next episode).
        library::Entry en;
        if (library::find(s.d.item.key(), en) &&
            library::nextOf(en).kind != library::Next::Kind::None)
        {
            en.item = s.d.item;  // the fresher snapshot (IMDb id, artwork)
            continueContent(en);
            return;
        }
        if (!s.d.item.isSeries())
        {
            openWithDefaultMode(s.d.item, 0, 0, 0, false, false);
            return;
        }
        if (s.d.seasons.empty())
        {
            openWithDefaultMode(s.d.item, 0, 0, 0, false, false);
            return;
        }
        openWithDefaultMode(s.d.item, s.d.seasons[0].number, 1, s.d.seasons[0].episodeCount,
                            false, false);
    }
};

class CardActivity : public brls::Activity
{
  public:
    explicit CardActivity(content::Item item) : item(std::move(item)) {}

    brls::View* createContentView() override
    {
        auto* frame = new ui::FieldFrame(new CardView(item));
        frame->setTitle("");
        // The backdrop is the card: no empty title bar across its top.
        frame->setHeaderVisibility(brls::Visibility::GONE);
        return frame;
    }

  private:
    content::Item item;
};

} // namespace

void openContentCard(const content::Item& item)
{
    brls::Application::pushActivity(new CardActivity(item));
}

brls::Box* catalogPoster(const content::Item& item, std::shared_ptr<bool> alive, float w)
{
    auto* card = ui::posterCard(item.title, item.key(), item.posterUrl, alive,
                                [item]() { openContentCard(item); }, w);
    card->registerAction(tr("Bookmark"), brls::BUTTON_Y, [item](brls::View*) {
        library::Entry e;
        bool marked = library::find(item.key(), e) && e.status != library::Status::None;
        library::setStatus(item, marked ? library::Status::None : library::Status::Planned);
        brls::Application::notify(marked ? tr("Removed from bookmarks")
                                         : tr("Added to bookmarks: Planned"));
        return true;
    });
    return card;
}

void watchContent(const content::Item& item)
{
    if (item.isSeries())
    {
        openContentCard(item);
        return;
    }
    if (!item.imdbId.empty())
    {
        openWithDefaultMode(item, 0, 0, 0, false, false);
        return;
    }
    if (stremio::loadAuthKey().empty() && !online::hasEnabledPlugins())
    {
        openWithDefaultMode(item, 0, 0, 0, false, false);
        return;
    }
    // A list item has no IMDb id yet: the details (usually cached) carry it.
    tmdb::fetchDetailsAsync(item.kind, item.tmdbId, [item](tmdb::DetailsResult r) {
        content::Item it = item;
        if (r.ok) it.imdbId = r.details.item.imdbId;
        openWithDefaultMode(it, 0, 0, 0, false, false);
    });
}
