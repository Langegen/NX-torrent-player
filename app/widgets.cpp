#include "widgets.hpp"

#include "i18n.hpp"
#include "platform_ui.hpp"
#include "stremio.hpp"  // fetchPosterAsync / fetchHqArtAsync: the shared art cache
#include "theme.hpp"
#include "tmdb.hpp"
#include "workers.hpp"

#include <borealis/core/cache_helper.hpp>  // TextureCache
#include <stb_image.h>

#include <cmath>
#include <deque>

namespace ui
{

void paintField(NVGcontext* vg, float x, float y, float w, float h)
{
    // Top right -> bottom left, as tabBgAt() reads it back (the strips' edge
    // fades must land on exactly this colour).
    nvgSave(vg);
    nvgBeginPath(vg);
    nvgRect(vg, x, y, w, h);
    nvgFillPaint(vg, nvgLinearGradient(vg, x + w, y, x, y + h, theme::gradTop(),
                                       theme::gradBottom()));
    nvgFill(vg);
    nvgRestore(vg);
}

FieldFrame::FieldFrame() : brls::AppletFrame()
{
    initMobile();
}

FieldFrame::FieldFrame(brls::View* contentView) : brls::AppletFrame(contentView)
{
    initMobile();
}

FieldFrame::~FieldFrame()
{
    if (resizeSubscribed)
    {
        brls::Application::getWindowSizeChangedEvent()->unsubscribe(resizeSub);
        resizeSubscribed = false;
    }
}

void FieldFrame::draw(NVGcontext* vg, float x, float y, float w, float h,
                      brls::Style style, brls::FrameContext* ctx)
{
    paintField(vg, x, y, w, h);
    brls::AppletFrame::draw(vg, x, y, w, h, style, ctx);
}

void FieldFrame::initMobile()
{
    if (!platform_ui::isMobile()) return;

    if (auto* header = this->getHeader())
    {
        const auto& kids = header->getChildren();
        if (!kids.empty())
        {
            if (auto* leftBox = dynamic_cast<brls::Box*>(kids[0]))
            {
                leftBox->setAlignItems(brls::AlignItems::CENTER);
                leftBox->setPadding(0.0f, 0.0f, 0.0f, 0.0f);
                leftBox->setGrow(1.0f);
                leftBox->setShrink(1.0f);

                auto* backBtn = mobileBackButton([this]() { this->popContentView(); });
                backBtn->setMarginRight(12.0f);
                leftBox->addView(backBtn, 0);
            }
        }
        if (auto* title = dynamic_cast<brls::Label*>(this->getView("brls/applet_frame/title_label")))
        {
            title->setMarginTop(0.0f);
            title->setSingleLine(true);
            title->setShrink(1.0f);
            title->setClipsToBounds(true);
        }
    }

    updateHeaderLayout();
    resizeSub = brls::Application::getWindowSizeChangedEvent()->subscribe(
        [this]() { updateHeaderLayout(); });
    resizeSubscribed = true;
}

void FieldFrame::updateHeaderLayout()
{
    if (!platform_ui::isMobile()) return;
    bool portrait = platform_ui::isPortrait();
    float st, sr, sb, sl;
    platform_ui::safeInsets(st, sr, sb, sl);
    if (auto* header = this->getHeader())
    {
        float sidePad = portrait ? 12.0f : 16.0f;
        header->setMargins(0.0f, portrait ? 0.0f : 12.0f, 0.0f, portrait ? 0.0f : 12.0f);
        header->setPadding(st, sidePad + sr, 0.0f, sidePad + sl);
        header->setHeight((portrait ? 72.0f : 78.0f) + st);
    }
    if (auto* title = dynamic_cast<brls::Label*>(this->getView("brls/applet_frame/title_label")))
        title->setFontSize(portrait ? 22.0f : 26.0f);
}

namespace
{
class MobileIconLabel : public brls::Label
{
  public:
    MobileIconLabel()
    {
        int f = brls::Application::getFont(brls::FONT_MATERIAL_ICONS);
        if (f >= 0) this->font = f;
    }
};

constexpr float kRadius = 8.0f;

void makeFocusable(brls::Box* card, std::function<void()> onClick)
{
    card->setFocusable(true);
    card->setHighlightCornerRadius(
        kRadius + brls::Application::getStyle()["brls/highlight/stroke_width"] / 2);
    // "A Open" in the hint bar, as the mock-ups have it (the stock click
    // action says "OK"). A tap fires any A action, so touch still works.
    card->registerAction(
        tr("Open"), brls::BUTTON_A,
        [onClick](brls::View*) {
            if (onClick) onClick();
            return true;
        },
        false, false, brls::SOUND_CLICK);
    card->addGestureRecognizer(new brls::TapGestureRecognizer(card));
}

// The artwork filling a card, cropped to it.
brls::Image* fillImage(float w, float h)
{
    auto* img = new brls::Image();
    img->setDimensions(w, h);
    img->setScalingType(brls::ImageScalingType::FILL);
    img->setClipsToBounds(true);
    img->setCornerRadius(kRadius);
    img->setPositionType(brls::PositionType::ABSOLUTE);
    img->setPositionTop(0.0f);
    img->setPositionLeft(0.0f);
    return img;
}

// A dark band across the bottom of a card with the title (and optional
// secondary subtitle) on it, so text reads cleanly over any artwork.
brls::Box* titleBand(const std::string& title, float w, float h, float fontSize,
                     const std::string& subtitle = "")
{
    auto* band = new ShadeBox(false, nvgRGBA(0, 0, 0, 0), nvgRGBA(0, 0, 0, 220), 0.7f);
    band->setWidth(w);
    band->setHeight(h);
    band->setCornerRadius(kRadius);
    band->setPositionType(brls::PositionType::ABSOLUTE);
    band->setPositionBottom(0.0f);
    band->setPositionLeft(0.0f);
    band->setAxis(brls::Axis::COLUMN);
    band->setJustifyContent(brls::JustifyContent::FLEX_END);
    band->setPadding(0.0f, 12.0f, subtitle.empty() ? 12.0f : 9.0f, 12.0f);

    auto* name = new brls::Label();
    name->setText(title);
    name->setFontSize(fontSize);
    name->setTextColor(nvgRGBA(255, 255, 255, 245));
    name->setSingleLine(true);
    name->setWidth(w - 24.0f);
    band->addView(name);

    if (!subtitle.empty())
    {
        auto* sub = new brls::Label();
        sub->setText(subtitle);
        sub->setFontSize(fontSize > 15.0f ? fontSize - 3.0f : 12.0f);
        sub->setTextColor(nvgRGBA(255, 255, 255, 190));
        sub->setSingleLine(true);
        sub->setWidth(w - 24.0f);
        sub->setMarginTop(2.0f);
        band->addView(sub);
    }
    return band;
}
} // namespace

namespace
{
// The texture TextureCache holds for `path`, or 0 -- without the lookup
// counting as a reference (getCache does count one).
int cachedTexture(const std::string& path)
{
    auto& cache = brls::TextureCache::instance();
    int tex     = cache.getCache(path);
    if (tex > 0) cache.removeCache(tex);
    return tex;
}

struct PendingTexture
{
    brls::Image* img;
    std::string path;
    std::shared_ptr<bool> alive;
    unsigned char* rgba;
    int w, h;
};

static std::deque<PendingTexture> s_pendingUploads;
static bool s_uploadPumpScheduled = false;
static bool s_exitSubscribed = false;

static void pumpUploads();

static void ensureExitSubscribed()
{
    if (s_exitSubscribed) return;
    s_exitSubscribed = true;
    brls::Application::getExitEvent()->subscribe([]() {
        for (auto& item : s_pendingUploads)
        {
            if (item.rgba) stbi_image_free(item.rgba);
        }
        s_pendingUploads.clear();
        s_uploadPumpScheduled = false;
    });
}

static void pumpUploads()
{
    s_uploadPumpScheduled = false;
#ifdef __SWITCH__
    constexpr int kMaxUploadsPerTick = 2;
#else
    constexpr int kMaxUploadsPerTick = 4;
#endif
    int processed = 0;

    while (!s_pendingUploads.empty() && processed < kMaxUploadsPerTick)
    {
        PendingTexture item = std::move(s_pendingUploads.front());
        s_pendingUploads.pop_front();

        if (!item.rgba) continue;

        if (!item.alive || !*item.alive)
        {
            stbi_image_free(item.rgba);
            continue;
        }

        if (cachedTexture(item.path) > 0)
        {
            stbi_image_free(item.rgba);
            item.img->setImageFromFile(item.path);
            continue;
        }

        processed++;

        if (item.img->getTexture() > 0 && !item.img->getFreeTexture())
            brls::TextureCache::instance().removeCache(item.img->getTexture());
        item.img->setFreeTexture(false);

        int tex = nvgCreateImageRGBA(brls::Application::getNVGContext(), item.w, item.h, 0,
                                     item.rgba);
        stbi_image_free(item.rgba);

        if (tex > 0)
        {
            item.img->innerSetImage(tex);
            brls::TextureCache::instance().addCache(item.path, tex);
        }
    }

    if (!s_pendingUploads.empty())
    {
        s_uploadPumpScheduled = true;
        brls::delay(1, pumpUploads);
    }
}
} // namespace

void prunePendingUploads()
{
    std::deque<PendingTexture> kept;
    while (!s_pendingUploads.empty())
    {
        PendingTexture item = std::move(s_pendingUploads.front());
        s_pendingUploads.pop_front();
        if (!item.alive || !*item.alive)
        {
            if (item.rgba) stbi_image_free(item.rgba);
            continue;
        }
        kept.push_back(std::move(item));
    }
    s_pendingUploads = std::move(kept);
}

void loadImageAsync(brls::Image* img, const std::string& path, std::shared_ptr<bool> alive)
{
    if (!img || path.empty()) return;
    if (cachedTexture(path) > 0)
    {
        img->setImageFromFile(path);  // a cache hit: no decoding
        return;
    }
    uint64_t gen = workers::lowGeneration();
    workers::run(
        [img, path, alive, gen]() {
            if (workers::lowGeneration() != gen) return;
            int w = 0, h = 0, n = 0;
            unsigned char* rgba = stbi_load(path.c_str(), &w, &h, &n, 4);
            if (rgba && workers::lowGeneration() != gen)
            {
                stbi_image_free(rgba);
                return;
            }
            if (rgba && (w > 512 || h > 768))
            {
                int scale = 1;
                while ((w / (scale * 2) >= 300) && (h / (scale * 2) >= 450))
                    scale *= 2;
                if (scale > 1)
                {
                    int nw = w / scale;
                    int nh = h / scale;
                    unsigned char* downsampled = (unsigned char*)malloc(nw * nh * 4);
                    if (downsampled)
                    {
                        for (int dy = 0; dy < nh; dy++)
                        {
                            const unsigned char* srcRow = rgba + (dy * scale) * (w * 4);
                            unsigned char* dstRow = downsampled + dy * (nw * 4);
                            for (int dx = 0; dx < nw; dx++)
                            {
                                const unsigned char* sp = srcRow + (dx * scale) * 4;
                                unsigned char* dp = dstRow + dx * 4;
                                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
                            }
                        }
                        stbi_image_free(rgba);
                        rgba = downsampled;
                        w = nw;
                        h = nh;
                    }
                }
            }

            brls::sync([img, path, alive, rgba, w, h]() {
                if (!*alive || !rgba)
                {
                    if (rgba) stbi_image_free(rgba);
                    return;
                }
                ensureExitSubscribed();
                s_pendingUploads.push_back({ img, path, alive, rgba, w, h });
                if (!s_uploadPumpScheduled)
                {
                    s_uploadPumpScheduled = true;
                    brls::delay(1, pumpUploads);
                }
            });
        },
        workers::Priority::Low);
}

void attachArt(brls::Image* img, const std::string& id, const std::string& url,
               std::shared_ptr<bool> alive, bool hq, const std::string& localPath)
{
    if (!localPath.empty())
    {
        loadImageAsync(img, localPath, alive);
        return;
    }
    if (id.empty() || url.empty()) return;
    std::string effectiveUrl = url;
    if (effectiveUrl.find("tmdb-img.rootu.top") != std::string::npos)
        effectiveUrl = tmdb::rewriteLegacyImageUrl(effectiveUrl, tmdb::settings().imageBase);
    // The file is decoded off the UI thread: a screen of cards decoded a few
    // dozen JPEGs (a w1280 backdrop is 3.6 MB of pixels) in a single frame.
    auto done = [img, alive](std::string path) {
        if (!*alive || path.empty()) return;
        loadImageAsync(img, path, alive);
    };
    if (hq)
        stremio::fetchHqArtAsync(id, effectiveUrl, done);
    else
        stremio::fetchPosterAsync(id, effectiveUrl, done);
}

brls::Label* heading(const std::string& text, float inset)
{
    auto* l = new brls::Label();
    l->setText(text);
    l->setFontSize(21.0f);
    l->setTextColor(theme::text());
    l->setMargins(14.0f, 0.0f, 4.0f, inset);
    return l;
}

brls::View* NearestStrip::getDefaultFocus()
{
    brls::View* cur = brls::Application::getCurrentFocus();
    const auto& kids = getChildren();
    if (!cur || kids.empty()) return brls::HScrollingFrame::getDefaultFocus();
    // Inside already (moving along the row, or the frame scrolling to its
    // focused card): borealis' own answer.
    for (brls::View* v = cur; v; v = v->getParent())
        if (v == this) return brls::HScrollingFrame::getDefaultFocus();

    auto* row = dynamic_cast<brls::Box*>(kids[0]);
    if (!row) return brls::HScrollingFrame::getDefaultFocus();
    // Frames include the scroll translation, so this compares what is on
    // screen: the card under (or above) the one being left.
    const float cx   = cur->getFrame().getMidX();
    brls::View* best = nullptr;
    float bestD      = 0.0f;
    for (brls::View* c : row->getChildren())
    {
        if (c->getVisibility() != brls::Visibility::VISIBLE) continue;
        brls::View* f = c->getDefaultFocus();
        if (!f) continue;
        float d = std::fabs(c->getFrame().getMidX() - cx);
        if (!best || d < bestD)
        {
            best  = f;
            bestD = d;
        }
    }
    return best ? best : brls::HScrollingFrame::getDefaultFocus();
}

NearestRow::NearestRow()
{
    setAxis(brls::Axis::ROW);
}

brls::View* NearestRow::getDefaultFocus()
{
    brls::View* cur = brls::Application::getCurrentFocus();
    const auto& kids = getChildren();
    if (!cur || kids.empty()) return brls::Box::getDefaultFocus();

    // Inside already: normal borealis behavior.
    for (brls::View* v = cur; v; v = v->getParent())
        if (v == this) return brls::Box::getDefaultFocus();

    const float cx   = cur->getFrame().getMidX();
    brls::View* best = nullptr;
    float bestD      = 0.0f;
    for (brls::View* c : kids)
    {
        if (c->getVisibility() != brls::Visibility::VISIBLE) continue;
        brls::View* f = c->getDefaultFocus();
        if (!f) continue;
        float d = std::fabs(c->getFrame().getMidX() - cx);
        if (!best || d < bestD)
        {
            best  = f;
            bestD = d;
        }
    }
    return best ? best : brls::Box::getDefaultFocus();
}

brls::View* strip(brls::Box* row, float height, bool fade)
{
    row->setAxis(brls::Axis::ROW);
    row->setAlignItems(brls::AlignItems::CENTER);
    // CENTERED: card by card, the focused one kept in view (NATURAL hands focus
    // to the frame and slides a card half out of sight -- see StremioTab).
    brls::HScrollingFrame* s = fade ? new FadeStrip() : new NearestStrip();
    s->setHeight(height);
    s->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    s->setContentView(row);
    // Only the cards take the focus. A focusable frame catches it whenever
    // the row is empty (still loading, nothing found, a hidden section) and
    // strands it on a view with nothing to show.
    s->setFocusable(false);
    return s;
}

brls::Button* mobileBackButton(std::function<void()> onBack, bool floating)
{
    auto* b = new brls::Button();
    b->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
    b->setDimensions(44.0f, 44.0f);
    b->setCornerRadius(22.0f);
    b->setHighlightCornerRadius(22.0f);
    b->setPadding(0.0f);
    b->setShrink(0.0f);
    b->setJustifyContent(brls::JustifyContent::CENTER);
    b->setAlignItems(brls::AlignItems::CENTER);
    b->setBackgroundColor(floating ? nvgRGBA(0, 0, 0, 150) : theme::scrim(22));
    if (auto* stockLbl = b->getView("brls/button/label"))
        stockLbl->setVisibility(brls::Visibility::GONE);

    auto* ic = new MobileIconLabel();
    ic->setText("\xEE\x97\x84");
    ic->setFontSize(24.0f);
    ic->setTextColor(floating ? nvgRGB(255, 255, 255) : theme::text());
    ic->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    ic->setVerticalAlign(brls::VerticalAlign::CENTER);
    b->addView(ic, 0);

    b->registerClickAction([onBack](brls::View*) {
        if (onBack) onBack();
        return true;
    });
    return b;
}

brls::HScrollingFrame* pillStrip(brls::Box* row, float height)
{
    row->setAxis(brls::Axis::ROW);
    row->setAlignItems(brls::AlignItems::CENTER);
    auto* s = new brls::HScrollingFrame();
    s->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    s->setScrollingIndicatorVisible(false);
    s->setFocusable(false);
    s->setHeight(height);
    s->setContentView(row);
    return s;
}

brls::Box* posterCard(const std::string& title, const std::string& artId,
                      const std::string& artUrl, std::shared_ptr<bool> alive,
                      std::function<void()> onClick, float w,
                      const std::string& badge)
{
    const float h = w * 1.5f;
    auto* card = new brls::Box();
    card->setWidth(w);
    card->setHeight(h);
    card->setCornerRadius(kRadius);
    card->setBackgroundColor(theme::scrim(20));
    card->setMargins(0.0f, 16.0f, 0.0f, 0.0f);
    makeFocusable(card, std::move(onClick));

    auto* img = fillImage(w, h);
    attachArt(img, artId, artUrl, alive);
    card->addView(img);
    card->addView(titleBand(title, w, h * 0.42f, w < 170.0f ? 15.0f : 17.0f));

    if (!badge.empty())
    {
        auto* b = new brls::Box();
        b->setPositionType(brls::PositionType::ABSOLUTE);
        b->setPositionTop(8.0f);
        b->setPositionLeft(8.0f);
        b->setCornerRadius(5.0f);
        b->setBackgroundColor(nvgRGBA(0, 0, 0, 160));
        b->setPadding(5.0f, 7.0f, 3.0f, 7.0f);
        auto* t = new brls::Label();
        t->setText(badge);
        t->setFontSize(13.0f);
        t->setTextColor(nvgRGBA(255, 255, 255, 240));
        b->addView(t);
        card->addView(b);
    }
    return card;
}

brls::Box* personCard(const std::string& name, const std::string& role,
                      const std::string& artId, const std::string& artUrl,
                      std::shared_ptr<bool> alive,
                      std::function<void()> onClick, float w)
{
    const float imgH = w * 1.35f;
    const float h = imgH + 52.0f;

    auto* card = new brls::Box();
    card->setAxis(brls::Axis::COLUMN);
    card->setWidth(w);
    card->setHeight(h);
    card->setCornerRadius(kRadius);
    card->setBackgroundColor(theme::scrim(25));
    card->setMargins(0.0f, 14.0f, 0.0f, 0.0f);
    card->setClipsToBounds(true);
    makeFocusable(card, std::move(onClick));

    auto* imgBox = new brls::Box();
    imgBox->setWidth(w);
    imgBox->setHeight(imgH);
    imgBox->setCornerRadius(kRadius);
    imgBox->setClipsToBounds(true);
    imgBox->setBackgroundColor(theme::scrim(40));

    auto* img = new brls::Image();
    img->setDimensions(w, imgH);
    img->setScalingType(brls::ImageScalingType::FILL);
    img->setClipsToBounds(true);
    if (!artUrl.empty())
        attachArt(img, artId, artUrl, alive);
    imgBox->addView(img);
    card->addView(imgBox);

    auto* text = new brls::Box();
    text->setAxis(brls::Axis::COLUMN);
    text->setPadding(4.0f, 6.0f, 4.0f, 6.0f);

    auto* nameLbl = new brls::Label();
    nameLbl->setText(name);
    nameLbl->setFontSize(13.0f);
    nameLbl->setTextColor(nvgRGBA(255, 255, 255, 245));
    nameLbl->setSingleLine(true);
    text->addView(nameLbl);

    if (!role.empty())
    {
        auto* roleLbl = new brls::Label();
        roleLbl->setText(role);
        roleLbl->setFontSize(11.0f);
        roleLbl->setTextColor(nvgRGBA(255, 255, 255, 150));
        roleLbl->setSingleLine(true);
        text->addView(roleLbl);
    }
    card->addView(text);

    return card;
}

brls::Box* wideCard(const std::string& title, const std::string& artId,
                    const std::string& artUrl, const std::string& localPath,
                    double progress, std::shared_ptr<bool> alive,
                    std::function<void()> onClick, float w,
                    const std::string& subtitle,
                    const std::string& badge)
{
    const float h = w * 9.0f / 16.0f;
    auto* card = new brls::Box();
    card->setWidth(w);
    card->setHeight(h);
    card->setCornerRadius(kRadius);
    card->setBackgroundColor(theme::scrim(20));
    card->setMargins(0.0f, 16.0f, 0.0f, 0.0f);
    makeFocusable(card, std::move(onClick));

    auto* img = fillImage(w, h);
    attachArt(img, artId, artUrl, alive, false, localPath);
    card->addView(img);
    card->addView(titleBand(title, w, h * (subtitle.empty() ? 0.55f : 0.64f),
                            w < 280.0f ? 16.0f : 18.0f, subtitle));

    if (!badge.empty())
    {
        auto* b = new brls::Box();
        b->setPositionType(brls::PositionType::ABSOLUTE);
        b->setPositionTop(8.0f);
        b->setPositionRight(8.0f);
        b->setCornerRadius(5.0f);
        b->setBackgroundColor(nvgRGBA(38, 118, 210, 215));
        b->setPadding(4.0f, 8.0f, 3.0f, 8.0f);
        auto* t = new brls::Label();
        t->setText(badge);
        t->setFontSize(12.0f);
        t->setTextColor(nvgRGBA(255, 255, 255, 245));
        t->setSingleLine(true);
        b->addView(t);
        card->addView(b);
    }

    if (progress >= 0.0)
    {
        auto* track = new brls::Box();
        track->setPositionType(brls::PositionType::ABSOLUTE);
        track->setPositionBottom(0.0f);
        track->setPositionLeft(0.0f);
        track->setWidth(w);
        track->setHeight(5.0f);
        track->setBackgroundColor(nvgRGBA(255, 255, 255, 50));
        auto* fill = new theme::AccentBox();
        fill->setHeight(5.0f);
        fill->setWidth(w * (float)(progress > 1.0 ? 1.0 : progress));
        track->addView(fill);
        card->addView(track);
    }
    return card;
}

brls::Box* moreTile(const std::string& text, float w, std::function<void()> onClick)
{
    auto* card = new brls::Box();
    card->setWidth(w);
    card->setHeight(w * 1.5f);
    card->setCornerRadius(kRadius);
    card->setBackgroundColor(theme::scrim(22));
    card->setMargins(0.0f, 16.0f, 0.0f, 0.0f);
    card->setAxis(brls::Axis::COLUMN);
    card->setJustifyContent(brls::JustifyContent::CENTER);
    card->setAlignItems(brls::AlignItems::CENTER);
    makeFocusable(card, std::move(onClick));

    auto* arrow = new brls::Label();
    arrow->setText(">");
    arrow->setFontSize(34.0f);
    arrow->setTextColor(theme::textDim());
    card->addView(arrow);
    auto* l = new brls::Label();
    l->setText(text);
    l->setFontSize(17.0f);
    l->setTextColor(theme::text());
    l->setMarginTop(8.0f);
    l->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    card->addView(l);
    return card;
}

brls::Box* chip(const std::string& text, NVGcolor bg, NVGcolor fg)
{
    auto* c = new brls::Box();
    c->setShrink(0.0f);
    c->setCornerRadius(6.0f);
    c->setPadding(6.0f, 10.0f, 3.0f, 10.0f);
    c->setMarginRight(10.0f);
    c->setBackgroundColor(bg);
    auto* l = new brls::Label();
    l->setText(text);
    l->setFontSize(17.0f);
    l->setTextColor(fg);
    l->setSingleLine(true);
    c->addView(l);
    return c;
}

brls::Box* chip(const std::string& text, bool strong)
{
    auto* c = new brls::Box();
    c->setShrink(0.0f);
    c->setCornerRadius(6.0f);
    c->setPadding(6.0f, 10.0f, 3.0f, 10.0f);
    c->setMarginRight(10.0f);
    c->setBackgroundColor(strong ? nvgRGB(0x2f, 0x7d, 0x22) : nvgRGBA(255, 255, 255, 28));
    auto* l = new brls::Label();
    l->setText(text);
    l->setFontSize(17.0f);
    l->setTextColor(nvgRGBA(255, 255, 255, strong ? 255 : 225));
    l->setSingleLine(true);
    c->addView(l);
    return c;
}

brls::Button* actionButton(const std::string& text, bool primary,
                           std::function<void()> onClick, bool onImage)
{
    auto* b = new brls::Button();
    b->setShrink(0.0f);
    b->setText(text);
    if (auto* l = dynamic_cast<brls::Label*>(b->getView("brls/button/label")))
        l->setSingleLine(true);
    // The mock-ups' pills: smaller than borealis' stock button, the main one
    // in the accent, the others a translucent fill rather than an outline.
    b->setStyle(primary ? &brls::BUTTONSTYLE_PRIMARY : &brls::BUTTONSTYLE_BORDERLESS);
    // On a picture the text is white whatever the theme: the light theme's
    // dark label vanished on the darkened artwork. Before the fill:
    // setTextColor re-applies the style, which resets the background.
    if (!primary && onImage) b->setTextColor(nvgRGB(255, 255, 255));
    if (!primary)
        b->setBackgroundColor(onImage ? nvgRGBA(255, 255, 255, 34) : theme::scrim(26));
    b->setFontSize(17.0f);
    b->setPadding(9.0f, 20.0f, 9.0f, 20.0f);
    b->setCornerRadius(8.0f);
    b->setHighlightCornerRadius(8.0f +
                                brls::Application::getStyle()["brls/highlight/stroke_width"] / 2);
    b->setMarginRight(12.0f);
    b->registerClickAction([onClick](brls::View*) {
        if (onClick) onClick();
        return true;
    });
    return b;
}

void setPillActive(brls::Button* b, bool active, bool onImage)
{
    // setStyle() paints the style's own background (the accent for PRIMARY);
    // only the plain pill needs its fill set on top. Overriding the active one
    // too (with transparent) made a selected filter or season look unselected.
    b->setStyle(active ? &brls::BUTTONSTYLE_PRIMARY : &brls::BUTTONSTYLE_BORDERLESS);
    if (!active)
    {
        if (onImage) b->setTextColor(nvgRGB(255, 255, 255));  // before: it resets the fill
        b->setBackgroundColor(onImage ? nvgRGBA(255, 255, 255, 34) : theme::scrim(26));
    }
}

bool isOnTop(brls::View* v)
{
    if (!v) return false;
    auto stack = brls::Application::getActivitiesStack();
    return !stack.empty() && stack.back() == v->getParentActivity();
}

void safeClearViews(brls::Box* container, brls::View* fallbackFocus)
{
    if (!container) return;
    for (brls::View* v = brls::Application::getCurrentFocus(); v; v = v->getParent())
    {
        if (v == container)
        {
            if (fallbackFocus && fallbackFocus->isFocusable())
                brls::Application::giveFocus(fallbackFocus);
            break;
        }
    }
    container->clearViews();
}

} // namespace ui
