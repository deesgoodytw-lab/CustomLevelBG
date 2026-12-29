#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/PauseLayer.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemToggler.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/async.hpp>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <fcntl.h>
#include <unistd.h>
#include <filesystem>
#include <algorithm>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

using namespace geode::prelude;
namespace fs = std::filesystem;

class CustomBGNode : public CCNode {
protected:
    CCSprite* m_sprite = nullptr;
    std::vector<CCTexture2D*> m_textures;
    float m_timer = 0.f;
    size_t m_idx = 0;

public:
    ~CustomBGNode() override {
        for (auto* t : m_textures) if (t) t->release();
    }

    static CustomBGNode* create(const std::string& pathStr) {
        auto ret = new CustomBGNode();
        if (ret && ret->initWithFile(fs::path(pathStr))) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    void decodeVideoFrames(const fs::path& vidPath) {
        int fd = open(vidPath.string().c_str(), O_RDONLY);
        if (fd < 0) return;
        auto size = lseek(fd, 0, SEEK_END);
        lseek(fd, 0, SEEK_SET);

        AMediaExtractor* ex = AMediaExtractor_new();
        if (AMediaExtractor_setDataSourceFd(ex, fd, 0, size) != AMEDIA_OK) {
            AMediaExtractor_delete(ex);
            close(fd);
            return;
        }

        int numTracks = AMediaExtractor_getTrackCount(ex);
        AMediaFormat* fmt = nullptr;
        const char* mime = nullptr;
        int trackIdx = -1;
        for (int i = 0; i < numTracks; ++i) {
            AMediaFormat* f = AMediaExtractor_getTrackFormat(ex, i);
            const char* m = nullptr;
            if (AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &m) && strncmp(m, "video/", 6) == 0) {
                fmt = f; mime = m; trackIdx = i; break;
            }
            AMediaFormat_delete(f);
        }
        if (trackIdx < 0 || !fmt) {
            AMediaExtractor_delete(ex);
            close(fd);
            return;
        }

        AMediaExtractor_selectTrack(ex, trackIdx);
        AMediaCodec* codec = AMediaCodec_createDecoderByType(mime);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
        AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0);
        AMediaCodec_start(codec);

        bool inEOF = false, outEOF = false;
        float fps = std::max(1.f, static_cast<float>(Mod::get()->getSettingValue<double>("fps")));
        int64_t stepUs = static_cast<int64_t>(1000000.0 / fps);
        int64_t nextUs = 0;
        int vidW = 0, vidH = 0, stride = 0, sliceH = 0, colorFmt = 0;
        const int targetW = 320;

        while (!outEOF && m_textures.size() < 240) {
            if (!inEOF) {
                ssize_t inIdx = AMediaCodec_dequeueInputBuffer(codec, 5000);
                if (inIdx >= 0) {
                    size_t bSize = 0;
                    uint8_t* buf = AMediaCodec_getInputBuffer(codec, inIdx, &bSize);
                    ssize_t sSize = AMediaExtractor_readSampleData(ex, buf, bSize);
                    if (sSize < 0) {
                        AMediaCodec_queueInputBuffer(codec, inIdx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                        inEOF = true;
                    } else {
                        AMediaCodec_queueInputBuffer(codec, inIdx, 0, sSize, AMediaExtractor_getSampleTime(ex), 0);
                        AMediaExtractor_advance(ex);
                    }
                }
            }

            AMediaCodecBufferInfo info;
            ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
            if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                auto* ofmt = AMediaCodec_getOutputFormat(codec);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_WIDTH, &vidW);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_HEIGHT, &vidH);
                if (!AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_STRIDE, &stride)) stride = vidW;
                if (!AMediaFormat_getInt32(ofmt, "slice-height", &sliceH)) sliceH = vidH;
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &colorFmt);
                AMediaFormat_delete(ofmt);
            } else if (outIdx >= 0) {
                if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) outEOF = true;
                if (info.size > 0 && vidW > 0 && vidH > 0 && info.presentationTimeUs >= nextUs) {
                    size_t outSize = 0;
                    uint8_t* data = AMediaCodec_getOutputBuffer(codec, outIdx, &outSize);
                    if (data) {
                        int targetH = std::max(1, (vidH * targetW) / vidW);
                        std::vector<uint8_t> rgba(targetW * targetH * 4);
                        const uint8_t* yPlane = data + info.offset;
                        const uint8_t* uvPlane = yPlane + (stride * sliceH);
                        bool isPlanar = (colorFmt == 19);
                        const uint8_t* uPlane = uvPlane;
                        const uint8_t* vPlane = uvPlane + ((stride / 2) * (sliceH / 2));

                        for (int gy = 0; gy < targetH; ++gy) {
                            int sy = (gy * vidH) / targetH;
                            for (int gx = 0; gx < targetW; ++gx) {
                                int sx = (gx * vidW) / targetW;
                                int Y = yPlane[sy * stride + sx];
                                int U = 128, V = 128;
                                if (isPlanar) {
                                    U = uPlane[(sy / 2) * (stride / 2) + (sx / 2)];
                                    V = vPlane[(sy / 2) * (stride / 2) + (sx / 2)];
                                } else {
                                    size_t uvIdx = (sy / 2) * stride + (sx & ~1);
                                    U = uvPlane[uvIdx];
                                    V = uvPlane[uvIdx + 1];
                                }
                                int c = Y - 16, d = U - 128, e = V - 128;
                                size_t di = (gy * targetW + gx) * 4;
                                rgba[di]     = std::clamp((298 * c + 409 * e + 128) >> 8, 0, 255);
                                rgba[di + 1] = std::clamp((298 * c - 100 * d - 208 * e + 128) >> 8, 0, 255);
                                rgba[di + 2] = std::clamp((298 * c + 516 * d + 128) >> 8, 0, 255);
                                rgba[di + 3] = 255;
                            }
                        }
                        auto* tex = new CCTexture2D();
                        if (tex->initWithData(rgba.data(), kCCTexture2DPixelFormat_RGBA8888, targetW, targetH, CCSize(targetW, targetH))) {
                            m_textures.push_back(tex);
                        } else {
                            tex->release();
                        }
                        nextUs += stepUs;
                    }
                }
                AMediaCodec_releaseOutputBuffer(codec, outIdx, false);
            }
        }

        AMediaCodec_stop(codec);
        AMediaCodec_delete(codec);
        AMediaFormat_delete(fmt);
        AMediaExtractor_delete(ex);
        close(fd);
    }

    bool initWithFile(const fs::path& filePath) {
        if (!CCNode::init() || filePath.empty() || !fs::exists(filePath)) return false;
        auto ext = filePath.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

        if (ext == ".mp4" || ext == ".mov" || ext == ".mkv" || ext == ".webm") {
            decodeVideoFrames(filePath);
        } else if (ext == ".gif") {
            auto bytesRes = file::readBinary(asp::fs::Path(filePath.string()));
            if (bytesRes.isOk()) {
                auto buf = bytesRes.unwrap();
                int* delays = nullptr;
                int w = 0, h = 0, frames = 0, comp = 0;
                uint8_t* data = stbi_load_gif_from_memory(buf.data(), static_cast<int>(buf.size()), &delays, &w, &h, &frames, &comp, 4);
                if (data && frames > 0) {
                    size_t fBytes = static_cast<size_t>(w) * h * 4;
                    int limit = std::min(frames, 240);
                    for (int i = 0; i < limit; ++i) {
                        auto* tex = new CCTexture2D();
                        if (tex->initWithData(data + i * fBytes, kCCTexture2DPixelFormat_RGBA8888, w, h, CCSize(w, h))) m_textures.push_back(tex);
                        else tex->release();
                    }
                }
                if (data) stbi_image_free(data);
                if (delays) free(delays);
            }
        } else {
            int w = 0, h = 0, comp = 0;
            if (uint8_t* px = stbi_load(filePath.string().c_str(), &w, &h, &comp, 4)) {
                auto* tex = new CCTexture2D();
                if (tex->initWithData(px, kCCTexture2DPixelFormat_RGBA8888, w, h, CCSize(w, h))) m_textures.push_back(tex);
                else tex->release();
                stbi_image_free(px);
            }
        }

        if (m_textures.empty()) return false;
        m_sprite = CCSprite::createWithTexture(m_textures[0]);
        if (!m_sprite) return false;

        auto win = CCDirector::sharedDirector()->getWinSize();
        float sx = win.width / std::max(1.f, m_sprite->getContentWidth());
        float sy = win.height / std::max(1.f, m_sprite->getContentHeight());
        m_sprite->setScale(std::max(sx, sy));
cat << 'EOF' >> "$HOME/CustomLevelBG/src/main.cpp"
        m_sprite->setPosition(win / 2.f);
        m_sprite->setOpacity(std::clamp<int>(Mod::get()->getSettingValue<int64_t>("opacity"), 20, 255));
        this->addChild(m_sprite);
        this->scheduleUpdate();
        return true;
    }

    void update(float dt) override {
        if (!m_sprite) return;
        m_sprite->setOpacity(std::clamp<int>(Mod::get()->getSettingValue<int64_t>("opacity"), 20, 255));
        if (m_textures.size() <= 1) return;

        float frameDur = 1.f / std::max(1.f, static_cast<float>(Mod::get()->getSettingValue<double>("fps")));
        m_timer += dt;
        while (m_timer >= frameDur) {
            m_timer -= frameDur;
            m_idx = (m_idx + 1) % m_textures.size();
            auto* tex = m_textures[m_idx];
            m_sprite->setTexture(tex);
            m_sprite->setTextureRect({0.f, 0.f, tex->getContentSize().width, tex->getContentSize().height});
        }
    }
};
static void applyCustomBGToPlayLayer(PlayLayer* pl) {
    if (!pl) return;
    bool en = Mod::get()->getSettingValue<bool>("enabled");
    bool hideGround = Mod::get()->getSettingValue<bool>("hide-ground");

    if (auto existing = pl->getChildByID("custom-level-bg-node")) {
        existing->removeFromParent();
    }

    if (pl->m_background) pl->m_background->setVisible(!en);
    if (pl->m_groundLayer) pl->m_groundLayer->setVisible(!(en && hideGround));
    if (pl->m_groundLayer2) pl->m_groundLayer2->setVisible(!(en && hideGround));
    if (pl->m_middleground) pl->m_middleground->setVisible(!(en && hideGround));

    for (auto* child : CCArrayExt<CCNode*>(pl->getChildren())) {
        if (!child || child == pl->m_objectLayer || child == pl->m_uiLayer) continue;
        if (typeinfo_cast<CCParticleSystem*>(child)) {
            child->setVisible(!(en && hideGround));
        }
    }

    if (!en) return;
    auto pathStr = Mod::get()->getSettingValue<std::string>("media-file");
    if (auto bgNode = CustomBGNode::create(pathStr)) {
        bgNode->setID("custom-level-bg-node");
        pl->addChild(bgNode, -10);
    }
}

class CustomBGPopup : public geode::Popup {
protected:
    CCLabelBMFont* m_statusLbl = nullptr;
    async::TaskHolder<Result<std::optional<asp::fs::Path>>> m_pickTask;

    bool init() {
        if (!Popup::init(410.f, 235.f)) return false;
        this->setTitle("Custom Level Background");
        auto win = m_mainLayer->getContentSize();

        auto makeBox = [&](const char* label, const std::string& val, float x, std::function<void(const std::string&)> cb) {
            auto lbl = CCLabelBMFont::create(label, "goldFont.fnt");
            lbl->setScale(0.45f);
            lbl->setAnchorPoint({1.f, 0.5f});
            lbl->setPosition({x - 36.f, win.height - 58.f});
            m_mainLayer->addChild(lbl);

            auto bg = CCScale9Sprite::create("square02_small.png");
            bg->setContentSize({64.f, 28.f});
            bg->setOpacity(150);
            bg->setPosition({x, win.height - 58.f});
            m_mainLayer->addChild(bg);

            auto inp = TextInput::create(60.f, val);
            inp->setCommonFilter(CommonFilter::Float);
            inp->setString(val);
            inp->setCallback(cb);
            inp->setPosition({x, win.height - 58.f});
            m_mainLayer->addChild(inp);
        };

        makeBox("FPS:", fmt::format("{:.1f}", Mod::get()->getSettingValue<double>("fps")), 135.f, [](const std::string& s) {
            if (auto v = numFromString<double>(s)) Mod::get()->setSettingValue("fps", std::clamp(*v, 1.0, 60.0));
        });
        makeBox("OPACITY:", std::to_string(Mod::get()->getSettingValue<int64_t>("opacity")), 315.f, [](const std::string& s) {
            if (auto v = numFromString<int64_t>(s)) Mod::get()->setSettingValue("opacity", std::clamp<int64_t>(*v, 20, 255));
        });

        auto addTog = [&](const char* text, const char* key, float x, SEL_MenuHandler sel) {
            auto tog = CCMenuItemToggler::createWithStandardSprites(this, sel, 0.7f);
            tog->toggle(Mod::get()->getSettingValue<bool>(key));
            tog->setPosition({x, win.height - 102.f});
            m_buttonMenu->addChild(tog);
            auto lbl = CCLabelBMFont::create(text, "bigFont.fnt");
            lbl->setScale(0.35f);
            lbl->setAnchorPoint({0.f, 0.5f});
            lbl->setPosition({x + 18.f, win.height - 102.f});
            m_mainLayer->addChild(lbl);
        };

        addTog("ENABLE BG", "enabled", 55.f, menu_selector(CustomBGPopup::onTogEn));
        addTog("HIDE GROUND & FX", "hide-ground", 205.f, menu_selector(CustomBGPopup::onTogGround));

        auto b1 = CCMenuItemSpriteExtra::create(ButtonSprite::create("PICK IMAGE / GIF / MP4", "goldFont.fnt", "GJ_button_01.png", 0.72f), this, menu_selector(CustomBGPopup::onPick));
        b1->setPosition({win.width / 2.f, 92.f});
        m_buttonMenu->addChild(b1);

        auto b2 = CCMenuItemSpriteExtra::create(ButtonSprite::create("CLEAR BACKGROUND", "goldFont.fnt", "GJ_button_06.png", 0.65f), this, menu_selector(CustomBGPopup::onClear));
        b2->setPosition({win.width / 2.f, 52.f});
        m_buttonMenu->addChild(b2);

        auto cur = fs::path(Mod::get()->getSettingValue<std::string>("media-file")).filename().string();
        m_statusLbl = CCLabelBMFont::create(cur.empty() ? "No background selected" : fmt::format("Active: {}", cur).c_str(), "chatFont.fnt");
        m_statusLbl->setScale(0.75f);
        m_statusLbl->setPosition({win.width / 2.f, 22.f});
        m_mainLayer->addChild(m_statusLbl);

        return true;
    }
    void onTogEn(CCObject* s) {
        Mod::get()->setSettingValue("enabled", !static_cast<CCMenuItemToggler*>(s)->isToggled());
        applyCustomBGToPlayLayer(PlayLayer::get());
    }

    void onTogGround(CCObject* s) {
        Mod::get()->setSettingValue("hide-ground", !static_cast<CCMenuItemToggler*>(s)->isToggled());
        applyCustomBGToPlayLayer(PlayLayer::get());
    }

    void onPick(CCObject*) {
        file::FilePickOptions opts;
        opts.defaultPath = "/sdcard/Download";
        m_pickTask.spawn(file::pick(file::PickMode::OpenFile, opts), [this](auto res) {
            if (res.isErr()) return;
            auto opt = res.unwrap();
            if (!opt.has_value() || opt->empty()) return;

            std::error_code ec;
            fs::path saveDir(Mod::get()->getSaveDir().string());
            fs::create_directories(saveDir, ec);
            std::string finalPath = opt->string();

            auto bytesRes = file::readBinary(*opt);
            if (bytesRes.isOk()) {
                auto dest = saveDir / ("custom_bg" + fs::path(opt->string()).extension().string());
                if (file::writeBinary(asp::fs::Path(dest.string()), bytesRes.unwrap()).isOk()) {
                    finalPath = dest.string();
                }
            }

            Mod::get()->setSettingValue("media-file", finalPath);
            Mod::get()->setSettingValue("enabled", true);
            auto fname = fs::path(opt->string()).filename().string();
            if (m_statusLbl) m_statusLbl->setString(fmt::format("Active: {}", fname).c_str());
            applyCustomBGToPlayLayer(PlayLayer::get());
        });
    }

    void onClear(CCObject*) {
        Mod::get()->setSettingValue("media-file", std::string(""));
        if (m_statusLbl) m_statusLbl->setString("No background selected");
        applyCustomBGToPlayLayer(PlayLayer::get());
    }

public:
    static CustomBGPopup* create() {
        auto ret = new CustomBGPopup();
        if (ret && ret->init()) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }
};

class $modify(BGPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
        applyCustomBGToPlayLayer(this);
        return true;
    }
    void updateVisibility(float dt) {
        PlayLayer::updateVisibility(dt);
        if (!Mod::get()->getSettingValue<bool>("enabled")) return;
        if (m_background) m_background->setVisible(false);
        if (Mod::get()->getSettingValue<bool>("hide-ground")) {
            if (m_groundLayer) m_groundLayer->setVisible(false);
            if (m_groundLayer2) m_groundLayer2->setVisible(false);
            if (m_middleground) m_middleground->setVisible(false);
        }
    }
};

class $modify(BGPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto spr = CCSprite::createWithSpriteFrameName("GJ_plusBtn_001.png");
        spr->setScale(0.75f);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(BGPauseLayer::onOpenBG));
        auto menu = CCMenu::createWithItem(btn);
        menu->setPosition({45.f, 45.f});
        this->addChild(menu, 20);
    }
    void onOpenBG(CCObject*) {
        if (auto pop = CustomBGPopup::create()) pop->show();
    }
};
