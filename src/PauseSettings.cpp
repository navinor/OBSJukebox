#include "PauseSettings.hpp"
#include <Geode/Geode.hpp>
#include <Geode/ui/Style.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/async.hpp>

using namespace geode::prelude;

namespace separate_song::pause_settings {
namespace {
constexpr float popupWidth = 364.f;
constexpr float waveLeft = 58.f;
constexpr float waveWidth = 282.f;
constexpr float waveRight = waveLeft + waveWidth;
constexpr float waveCenter = waveLeft + waveWidth / 2.f;
constexpr float waveMidY = 102.f;
constexpr float waveHalfH = 22.f;

class PauseSettings final : public GeodePopup {
    std::vector<SettingNodeV3*> m_settings;
    SongPreview m_songs;
    geode::Label* m_hint = nullptr;
    Button* m_apply = nullptr;
    Slider* m_slider = nullptr;
    TextInput* m_input = nullptr;
    Button* m_reset = nullptr;
    CCDrawNode* m_waves = nullptr;
    geode::Label* m_gameStatus = nullptr;
    geode::Label* m_obsStatus = nullptr;
    using Waves = std::pair<Waveform, Waveform>;
    async::TaskHolder<Waves> m_load;
    Waveform m_game, m_obs;
    float m_settingsBottom = 0;
    double m_offset = 0;
    double m_savedOffset = 0;
    double m_sliderCenter = 0;
    std::optional<double> m_origin;

    geode::Label* label(std::string text, float x, float y, float scale) {
        auto node = geode::Label::create(std::move(text), "bigFont.fnt");
        node->setScale(scale);
        node->setPosition({x, y});
        m_mainLayer->addChild(node);
        return node;
    }

    bool init() override {
        m_songs = pausedSongs();
        bool expanded = m_songs.status == ReplacementStatus::Separate ||
            m_songs.status == ReplacementStatus::Checking;
        float height = expanded ? 256.f : 176.f;
        if (!GeodePopup::init(popupWidth, height, GeodePopupStyle::Default, true)) return false;
        setCloseButtonSpr(CCSprite::createWithSpriteFrameName("GJ_closeBtn_001.png"), .72f);
        setTitle("Settings for OBS Jukebox", "goldFont.fnt", .58f, 15.f);

        constexpr float settingScale = .86f;
        constexpr float settingWidth = 388.f;
        float const startTop = height - 29.f;
        float top = startTop;
        for (auto const& key : Mod::get()->getSettingKeys()) {
            auto node = Mod::get()->getSetting(key)->createNode(settingWidth);
            node->setDefaultBGColor(ccc4(0, 0, 0, m_settings.size() % 2 ? 90 : 120));
            node->setScale(settingScale);
            float h = node->getContentHeight() * settingScale;
            node->setPosition({popupWidth / 2.f, top - h / 2.f});
            top -= h;
            m_mainLayer->addChild(node);
            m_settings.push_back(node);
        }
        m_settingsBottom = top;

        float rows = (startTop - top) / settingScale;
        auto border = createGeodeListBorders({settingWidth, rows}, true);
        border->setScale(settingScale);
        border->setPosition({popupWidth / 2.f, top + rows * settingScale / 2.f});
        m_mainLayer->addChild(border);

        m_apply = Button::createWithNode(
            createGeodeButton("Apply", true, GeodeButtonSprite::Default, true), [this](auto) {
                if (m_input && !parseOffset(m_input->getString())) {
                    FLAlertLayer::create("OBS Offset", "Enter a number in seconds.", "OK")->show();
                    return;
                }
                for (auto node : m_settings)
                    if (node->hasUncommittedChanges()) node->commit();
                if (m_input) {
                    saveOffset(m_offset);
                    m_savedOffset = m_offset;
                }
                if (auto saved = Mod::get()->saveData(); !saved)
                    log::error("Could not save OBS Jukebox settings: {}", saved.unwrapErr());
                onClose(nullptr);
            }
        );
        m_apply->setScale(.56f);
        m_apply->setPosition({popupWidth / 2.f, 22.f});
        m_mainLayer->addChild(m_apply);
        if (m_songs.status == ReplacementStatus::Checking) {
            m_hint = label("Checking songs...", popupWidth / 2.f, (top + 32.f) / 2.f, .33f);
            schedule(schedule_selector(PauseSettings::checkSongs), .05f);
        }
        else {
            showSongs();
        }
        return true;
    }

    void checkSongs(float) {
        m_songs = pausedSongs();
        if (m_songs.status == ReplacementStatus::Checking) return;
        unschedule(schedule_selector(PauseSettings::checkSongs));
        m_hint->removeFromParent();
        showSongs();
    }

    void showSongs() {
        if (m_songs.status == ReplacementStatus::Separate) {
            m_apply->setPositionX(316.f);
            addAlignment();
            return;
        }
        auto message = m_songs.status == ReplacementStatus::Missing ?
            "OBS song unavailable. Check the download in Jukebox." :
            "Choose a different OBS song in Jukebox to adjust timing.";
        label(message, popupWidth / 2.f, (m_settingsBottom + 32.f) / 2.f, .3f)->setOpacity(205);
    }

    void addAlignment() {
        auto panel = CCLayerColor::create(ccc4(0, 0, 0, 115), 334, 66);
        panel->setPosition({15.f, 73.f});
        m_mainLayer->addChild(panel);

        auto left = label("-0.5s", waveLeft, 133.f, .24f);
        left->setAnchorPoint({0, .5f});
        left->setOpacity(165);
        auto zero = label("0s", waveCenter, 133.f, .24f);
        zero->setOpacity(165);
        auto right = label("+0.5s", waveRight, 133.f, .24f);
        right->setAnchorPoint({1, .5f});
        right->setOpacity(165);

        auto gameLabel = label("Game", 36.5f, waveMidY + 11.5f, .32f);
        gameLabel->setColor(ccc3(255, 200, 105));
        auto obsLabel = label("OBS", 36.5f, waveMidY - 11.5f, .32f);
        obsLabel->setColor(ccc3(255, 135, 65));

        auto midline = CCLayerColor::create(ccc4(255, 255, 255, 45), waveWidth, 1);
        midline->setPosition({waveLeft, waveMidY - .5f});
        m_mainLayer->addChild(midline);

        m_waves = CCDrawNode::create();
        m_waves->setPosition({waveLeft, waveMidY});
        m_mainLayer->addChild(m_waves);

        auto marker = CCLayerColor::create(ccc4(255, 255, 255, 80), 1, 48);
        marker->setPosition({waveCenter - .5f, waveMidY - 24.f});
        m_mainLayer->addChild(marker);

        m_gameStatus = label("Loading...", waveCenter, waveMidY + 11.5f, .3f);
        m_obsStatus = label("Loading...", waveCenter, waveMidY - 11.5f, .3f);

        m_slider = Slider::create(this, menu_selector(PauseSettings::onSlider));
        m_slider->setAnchorPoint({0, 0});
        m_slider->setPosition({waveCenter, 51.f});
        m_slider->setScale(.92f);
        m_slider->setLiveDragging(true);
        m_mainLayer->addChild(m_slider);

        label("OBS offset (s)", 18.f, 22.f, .33f)->setAnchorPoint({0, .5f});
        m_input = TextInput::create(104, "Seconds");
        m_input->setCommonFilter(CommonFilter::Float);
        m_input->setScale(.66f);
        m_input->setPosition({waveCenter, 22.f});
        m_input->setCallback([this](std::string const& text) {
            if (auto parsed = parseOffset(text)) setOffset(*parsed, true);
        });
        m_mainLayer->addChild(m_input);

        for (int direction : {-1, 1}) {
            auto arrow = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
            arrow->setFlipX(direction == 1);
            auto button = Button::createWithNode(arrow, [this, direction](auto) {
                setOffset(std::round((m_offset + direction * .01) * 100000.) / 100000.);
            });
            button->setScale(.45f);
            button->setPosition({waveCenter + direction * 114.f, 51.f});
            m_mainLayer->addChild(button);
        }

        m_reset = Button::createWithSpriteFrameName("geode.loader/reset-gold.png", [this](auto) {
            setOffset(0);
        });
        m_reset->setScale(.52f);
        m_reset->setPosition({waveCenter + 50.f, 22.f});
        m_mainLayer->addChild(m_reset);

        m_savedOffset = offset();
        setOffset(m_savedOffset);
    }

    void onSlider(CCObject*) {
        double seconds = m_sliderCenter + (m_slider->getValue() * 2. - 1.) * Waveform::sliderRange;
        setOffset(std::round(seconds * 200.) / 200., false, true);
    }

    void setOffset(double value, bool typing = false, bool fromSlider = false) {
        m_offset = value;
        if (!fromSlider) {
            if (std::abs(value) <= Waveform::sliderRange) m_sliderCenter = 0;
            else if (std::abs(value - m_sliderCenter) > Waveform::sliderRange)
                m_sliderCenter = value;
        }
        m_reset->setVisible(value != 0);
        if (!typing) {
            auto rounded = std::abs(value) < 1e10 ? std::round(value * 100000.) / 100000. : value;
            m_input->setString(numToString(rounded == 0 ? 0. : rounded));
        }
        double pos = .5 + (value - m_sliderCenter) / (2 * Waveform::sliderRange);
        m_slider->getThumb()->setValue(float(std::clamp(pos, 0., 1.)));
        m_slider->updateBar();
        if (!m_load.isPending()) updateWaves();
    }

    void updateWaves() {
        double const total = m_offset + m_songs.baseOffset;
        if (m_origin && std::abs(total - *m_origin) <= Waveform::range) {
            drawWaves();
            return;
        }
        m_origin = std::abs(total) <= Waveform::range ? 0. : total;
        m_waves->clear();
        for (auto status : {m_gameStatus, m_obsStatus}) {
            status->setText("Loading...");
            status->setVisible(true);
        }
        auto task = async::runtime().spawnBlocking<Waves>(
            [songs = m_songs, origin = *m_origin, game = std::move(m_game)]() mutable {
                if (game.peaks.empty()) game = readWaveform(songs.game, 0, 0);
                return Waves{std::move(game), readWaveform(songs.obs, origin, Waveform::range)};
            }
        );
        m_load.spawn(std::move(task), [this](Waves waves) {
            m_game = std::move(waves.first);
            m_obs = std::move(waves.second);
            updateWaves();
        });
    }

    void drawWaves() {
        m_waves->clear();
        auto draw =
            [this](
                std::span<float const> samples, float direction, ccColor4F color, geode::Label* status
            ) {
                status->setVisible(samples.empty());
                if (samples.empty()) {
                    status->setText("Preview unavailable");
                    return;
                }
                float peak = .1f;
                for (float s : samples)
                    peak = std::max(peak, s);
                float const scale = waveHalfH / peak;
                float const step = waveWidth / float(Waveform::columns);
                float const halfW = step * .55f;
                float const base = direction * .5f;
                for (size_t i = 0; i < samples.size(); ++i) {
                    float const h = std::min(samples[i] * scale, waveHalfH);
                    if (h < .4f) continue;
                    float const x = (float(i) + .5f) * step;
                    m_waves->drawSegment({x, base}, {x, base + direction * h}, halfW, color);
                }
            };
        draw(m_game.window(0), 1.f, {1.f, .68f, .18f, 1.f}, m_gameStatus);
        draw(
            m_obs.window(m_offset + m_songs.baseOffset - *m_origin), -1.f, {1.f, .38f, .08f, 1.f}, m_obsStatus
        );
    }

public:
    void onClose(CCObject* sender) override {
        bool uncommitted = std::any_of(m_settings.begin(), m_settings.end(), [](auto node) {
            return node->hasUncommittedChanges();
        });
        if (m_offset != m_savedOffset || uncommitted) {
            auto self = WeakRef(this);
            createQuickPopup(
                "Unsaved Changes",
                "You have <cr>unsaved changes</c>! Are you sure you want to exit?",
                "Cancel",
                "Discard",
                [self = std::move(self)](FLAlertLayer*, bool discard) {
                    if (discard)
                        if (auto popup = self.lock()) popup->GeodePopup::onClose(nullptr);
                }
            );
            return;
        }
        GeodePopup::onClose(sender);
    }

    static PauseSettings* create() {
        auto popup = new PauseSettings();
        if (popup->init()) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};
} // namespace

void show() {
    if (auto popup = PauseSettings::create()) popup->show();
}
} // namespace separate_song::pause_settings
