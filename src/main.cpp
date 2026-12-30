#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/PauseLayer.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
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
#include <cmath>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

using namespace geode::prelude;
namespace fs = std::filesystem;

class CustomBGNode : public CCNode {
protected:
    CCSprite* m_sprite = nullptr;
    CCTexture2D* m_liveTex = nullptr;
    std::vector<CCTexture2D*> m_textures;
    float m_timer = 0.f;
    size_t m_idx = 0;

    bool m_isVideoStream = false;
    int m_fd = -1;
    AMediaExtractor* m_ex = nullptr;
    AMediaCodec* m_codec = nullptr;
    AMediaFormat* m_fmt = nullptr;
    int m_vidW = 0, m_vidH = 0, m_stride = 0, m_sliceH = 0, m_colorFmt = 0, m_rotDeg = 0;
    int64_t m_lastPtsUs = -1;
    std::vector<uint8_t> m_rgbaBuf;

    FMOD::Sound* m_sound = nullptr;
    FMOD::Channel* m_channel = nullptr;

public:
    ~CustomBGNode() override {
        stopAudio();
        for (auto* t : m_textures) if (t) t->release();
        if (m_liveTex) m_liveTex->release();
        if (m_codec) { AMediaCodec_stop(m_codec); AMediaCodec_delete(m_codec); }
        if (m_fmt) AMediaFormat_delete(m_fmt);
        if (m_ex) AMediaExtractor_delete(m_ex);
        if (m_fd >= 0) close(m_fd);
    }

    void setAudioPaused(bool paused) {
        if (m_channel) {
            m_channel->setPaused(paused);
        }
    }

    void stopAudio() {
        if (m_channel) { m_channel->stop(); m_channel = nullptr; }
        if (m_sound) { m_sound->release(); m_sound = nullptr; }
    }

    void startOrRestartAudio(const std::string& pathStr) {
        if (m_channel) { m_channel->stop(); m_channel = nullptr; }
        auto* engine = FMODAudioEngine::sharedEngine();
        if (!engine || !engine->m_system || pathStr.empty()) return;

        if (!m_sound) {
            if (engine->m_system->createStream(pathStr.c_str(), FMOD_LOOP_NORMAL | FMOD_2D, nullptr, &m_sound) != FMOD_OK) {
                m_sound = nullptr;
                return;
            }
        }
        if (m_sound) {
            engine->m_system->playSound(m_sound, nullptr, false, &m_channel);
            if (m_channel) {
                m_channel->setPosition(0, FMOD_TIMEUNIT_MS);
                m_channel->setVolume(1.0f);
                if (auto* pl = PlayLayer::get(); pl && pl->m_isPaused) {
                    m_channel->setPaused(true);
                }
            }
        }
    }

    void restartMedia() {
        m_timer = 0.f;
        m_idx = 0;
        m_lastPtsUs = -1;
        if (m_isVideoStream && m_ex && m_codec) {
            AMediaExtractor_seekTo(m_ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
            AMediaCodec_flush(m_codec);
            stepNextVideoFrame(-1);
        } else if (!m_textures.empty() && m_sprite) {
            auto* tex = m_textures[0];
            m_sprite->setTexture(tex);
            m_sprite->setTextureRect({0.f, 0.f, tex->getContentSize().width, tex->getContentSize().height});
        }
        if (m_sound) {
            if (m_channel) { m_channel->stop(); m_channel = nullptr; }
            if (auto* engine = FMODAudioEngine::sharedEngine(); engine && engine->m_system) {
                engine->m_system->playSound(m_sound, nullptr, false, &m_channel);
                if (m_channel) {
                    m_channel->setPosition(0, FMOD_TIMEUNIT_MS);
                    if (auto* pl = PlayLayer::get(); pl && pl->m_isPaused) m_channel->setPaused(true);
                }
            }
        }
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
    bool openVideoStream(const fs::path& vidPath) {
        m_fd = open(vidPath.string().c_str(), O_RDONLY);
        if (m_fd < 0) return false;
        auto size = lseek(m_fd, 0, SEEK_END);
        lseek(m_fd, 0, SEEK_SET);

        m_ex = AMediaExtractor_new();
        if (AMediaExtractor_setDataSourceFd(m_ex, m_fd, 0, size) != AMEDIA_OK) return false;

        int numTracks = AMediaExtractor_getTrackCount(m_ex);
        const char* mime = nullptr;
        int trackIdx = -1;
        for (int i = 0; i < numTracks; ++i) {
            AMediaFormat* f = AMediaExtractor_getTrackFormat(m_ex, i);
            const char* m = nullptr;
            if (AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &m) && strncmp(m, "video/", 6) == 0) {
                m_fmt = f; mime = m; trackIdx = i; break;
            }
            AMediaFormat_delete(f);
        }
        if (trackIdx < 0 || !m_fmt) return false;

        int32_t rotDeg = 0;
        AMediaFormat_getInt32(m_fmt, "rotation-degrees", &rotDeg);
        m_rotDeg = rotDeg;

        AMediaExtractor_selectTrack(m_ex, trackIdx);
        m_codec = AMediaCodec_createDecoderByType(mime);
        AMediaFormat_setInt32(m_fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
        AMediaCodec_configure(m_codec, m_fmt, nullptr, nullptr, 0);
        AMediaCodec_start(m_codec);
        m_isVideoStream = true;
        return stepNextVideoFrame(-1);
    }

    bool stepNextVideoFrame(int64_t targetPtsUs = -1) {
        if (!m_codec || !m_ex) return false;
        const int targetW = 320;

        for (int attempt = 0; attempt < 60; ++attempt) {
            ssize_t inIdx = AMediaCodec_dequeueInputBuffer(m_codec, 1000);
            if (inIdx >= 0) {
                size_t bSize = 0;
                uint8_t* buf = AMediaCodec_getInputBuffer(m_codec, inIdx, &bSize);
                ssize_t sSize = AMediaExtractor_readSampleData(m_ex, buf, bSize);
                if (sSize < 0) {
                    AMediaExtractor_seekTo(m_ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
                    AMediaCodec_flush(m_codec);
                    AMediaCodec_queueInputBuffer(m_codec, inIdx, 0, 0, 0, 0);
                } else {
                    AMediaCodec_queueInputBuffer(m_codec, inIdx, 0, sSize, AMediaExtractor_getSampleTime(m_ex), 0);
                    AMediaExtractor_advance(m_ex);
                }
            }

            AMediaCodecBufferInfo info;
            ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(m_codec, &info, 2000);
            if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                auto* ofmt = AMediaCodec_getOutputFormat(m_codec);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_WIDTH, &m_vidW);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_HEIGHT, &m_vidH);
                int32_t cLeft = 0, cTop = 0, cRight = 0, cBottom = 0;
                if (AMediaFormat_getInt32(ofmt, "crop-left", &cLeft) && AMediaFormat_getInt32(ofmt, "crop-right", &cRight)) m_vidW = cRight - cLeft + 1;
                if (AMediaFormat_getInt32(ofmt, "crop-top", &cTop) && AMediaFormat_getInt32(ofmt, "crop-bottom", &cBottom)) m_vidH = cBottom - cTop + 1;
                if (!AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_STRIDE, &m_stride) || m_stride < m_vidW) m_stride = m_vidW;
                if (!AMediaFormat_getInt32(ofmt, "slice-height", &m_sliceH) || m_sliceH < m_vidH) m_sliceH = m_vidH;
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &m_colorFmt);
                AMediaFormat_delete(ofmt);
            } else if (outIdx >= 0) {
                bool gotFrame = false;
                bool behindAudio = (targetPtsUs >= 0 && info.presentationTimeUs + 35000 < targetPtsUs);
                if (info.size > 0 && m_vidW > 0 && m_vidH > 0 && !behindAudio) {
                    m_lastPtsUs = info.presentationTimeUs;
                    size_t outSize = 0;
                    uint8_t* data = AMediaCodec_getOutputBuffer(m_codec, outIdx, &outSize);
                    if (data) {
                        bool swapWH = (m_rotDeg == 90 || m_rotDeg == 270);
                        int dispW = swapWH ? m_vidH : m_vidW;
                        int dispH = swapWH ? m_vidW : m_vidH;
                        int targetH = std::max(1, (dispH * targetW) / std::max(1, dispW));
                        m_rgbaBuf.resize(targetW * targetH * 4);

                        const uint8_t* yPlane = data + info.offset;
                        const uint8_t* uvPlane = yPlane + (m_stride * m_sliceH);
                        bool isPlanar = (m_colorFmt == 19 || m_colorFmt == 2135033992);
                        const uint8_t* uPlane = uvPlane;
                        const uint8_t* vPlane = uvPlane + ((m_stride / 2) * (m_sliceH / 2));

                        for (int gy = 0; gy < targetH; ++gy) {
                            for (int gx = 0; gx < targetW; ++gx) {
                                int dx = (gx * dispW) / targetW;
                                int dy = (gy * dispH) / targetH;
                                int sx = dx, sy = dy;
                                if (m_rotDeg == 90)       { sx = dy; sy = m_vidH - 1 - dx; }
                                else if (m_rotDeg == 270) { sx = m_vidW - 1 - dy; sy = dx; }
                                else if (m_rotDeg == 180) { sx = m_vidW - 1 - dx; sy = m_vidH - 1 - dy; }
                                sx = std::clamp(sx, 0, m_vidW - 1);
                                sy = std::clamp(sy, 0, m_vidH - 1);

                                int Y = yPlane[sy * m_stride + sx];
                                int U = 128, V = 128;
                                if (isPlanar) {
                                    U = uPlane[(sy / 2) * (m_stride / 2) + (sx / 2)];
                                    V = vPlane[(sy / 2) * (m_stride / 2) + (sx / 2)];
                                } else {
                                    size_t uvIdx = (sy / 2) * m_stride + (sx & ~1);
                                    U = uvPlane[uvIdx];
                                    V = uvPlane[uvIdx + 1];
                                }
                                int c = Y - 16, d = U - 128, e = V - 128;
                                size_t di = (gy * targetW + gx) * 4;
                                m_rgbaBuf[di]     = std::clamp((298 * c + 409 * e + 128) >> 8, 0, 255);
                                m_rgbaBuf[di + 1] = std::clamp((298 * c - 100 * d - 208 * e + 128) >> 8, 0, 255);
                                m_rgbaBuf[di + 2] = std::clamp((298 * c + 516 * d + 128) >> 8, 0, 255);
                                m_rgbaBuf[di + 3] = 255;
                            }
                        }

                        if (m_liveTex) m_liveTex->release();
                        m_liveTex = new CCTexture2D();
                        m_liveTex->initWithData(m_rgbaBuf.data(), kCCTexture2DPixelFormat_RGBA8888, targetW, targetH, CCSize(targetW, targetH));
                        if (m_sprite) {
                            m_sprite->setTexture(m_liveTex);
                            m_sprite->setTextureRect({0.f, 0.f, float(targetW), float(targetH)});
                        }
                        gotFrame = true;
                    }
                }
                AMediaCodec_releaseOutputBuffer(m_codec, outIdx, false);
                if (gotFrame) return true;
            }
        }
        return false;
    }

    bool initWithFile(const fs::path& filePath) {
        if (!CCNode::init() || filePath.empty() || !fs::exists(filePath)) return false;
        auto ext = filePath.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

        if (ext == ".mp4" || ext == ".mov" || ext == ".mkv" || ext == ".webm") {
            if (!openVideoStream(filePath) || !m_liveTex) return false;
            m_sprite = CCSprite::createWithTexture(m_liveTex);
            startOrRestartAudio(filePath.string());
        } else if (ext == ".gif") {
            auto bytesRes = file::readBinary(asp::fs::Path(filePath.string()));
            if (bytesRes.isOk()) {
                auto buf = bytesRes.unwrap();
                int* delays = nullptr;
                int w = 0, h = 0, frames = 0, comp = 0;
                uint8_t* data = stbi_load_gif_from_memory(buf.data(), static_cast<int>(buf.size()), &delays, &w, &h, &frames, &comp, 4);
                if (data && frames > 0) {
                    size_t fBytes = static_cast<size_t>(w) * h * 4;
                    for (int i = 0; i < frames; ++i) {
                        auto* tex = new CCTexture2D();
                        if (tex->initWithData(data + i * fBytes, kCCTexture2DPixelFormat_RGBA8888, w, h, CCSize(w, h))) m_textures.push_back(tex);
                        else tex->release();
                    }
                }
                if (data) stbi_image_free(data);
                if (delays) free(delays);
            }
            if (m_textures.empty()) return false;
            m_sprite = CCSprite::createWithTexture(m_textures[0]);
        } else {
            int w = 0, h = 0, comp = 0;
            if (uint8_t* px = stbi_load(filePath.string().c_str(), &w, &h, &comp, 4)) {
                auto* tex = new CCTexture2D();
                if (tex->initWithData(px, kCCTexture2DPixelFormat_RGBA8888, w, h, CCSize(w, h))) m_textures.push_back(tex);
                else tex->release();
                stbi_image_free(px);
            }
            if (m_textures.empty()) return false;
            m_sprite = CCSprite::createWithTexture(m_textures[0]);
        }

        if (!m_sprite) return false;
        auto win = CCDirector::sharedDirector()->getWinSize();
        float sx = win.width / std::max(1.f, m_sprite->getContentWidth());
        float sy = win.height / std::max(1.f, m_sprite->getContentHeight());
rm -f "$HOME/CustomLevelBG/src/main.cpp"
cat << 'EOF' > "$HOME/CustomLevelBG/src/main.cpp"
#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/PauseLayer.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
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
#include <cmath>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

using namespace geode::prelude;
namespace fs = std::filesystem;

class CustomBGNode : public CCNode {
protected:
    CCSprite* m_sprite = nullptr;
    CCTexture2D* m_liveTex = nullptr;
    std::vector<CCTexture2D*> m_textures;
    float m_timer = 0.f;
    size_t m_idx = 0;

    bool m_isVideoStream = false;
    int m_fd = -1;
    AMediaExtractor* m_ex = nullptr;
    AMediaCodec* m_codec = nullptr;
    AMediaFormat* m_fmt = nullptr;
    int m_vidW = 0, m_vidH = 0, m_stride = 0, m_sliceH = 0, m_colorFmt = 0, m_rotDeg = 0;
    int64_t m_lastPtsUs = -1;
    std::vector<uint8_t> m_rgbaBuf;

    FMOD::Sound* m_sound = nullptr;
    FMOD::Channel* m_channel = nullptr;

public:
    ~CustomBGNode() override {
        stopAudio();
        for (auto* t : m_textures) if (t) t->release();
        if (m_liveTex) m_liveTex->release();
        if (m_codec) { AMediaCodec_stop(m_codec); AMediaCodec_delete(m_codec); }
        if (m_fmt) AMediaFormat_delete(m_fmt);
        if (m_ex) AMediaExtractor_delete(m_ex);
        if (m_fd >= 0) close(m_fd);
    }

    void setAudioPaused(bool paused) {
        if (m_channel) m_channel->setPaused(paused);
    }

    void stopAudio() {
        if (m_channel) { m_channel->stop(); m_channel = nullptr; }
        if (m_sound) { m_sound->release(); m_sound = nullptr; }
    }

    void startOrRestartAudio(const std::string& pathStr) {
        if (m_channel) { m_channel->stop(); m_channel = nullptr; }
        auto* engine = FMODAudioEngine::sharedEngine();
        if (!engine || !engine->m_system || pathStr.empty()) return;

        if (!m_sound) {
            if (engine->m_system->createStream(pathStr.c_str(), FMOD_LOOP_NORMAL | FMOD_2D, nullptr, &m_sound) != FMOD_OK) {
                m_sound = nullptr;
                return;
            }
        }
        if (m_sound) {
            engine->m_system->playSound(m_sound, nullptr, false, &m_channel);
            if (m_channel) {
                m_channel->setPosition(0, FMOD_TIMEUNIT_MS);
                m_channel->setVolume(1.0f);
                if (auto* pl = PlayLayer::get(); pl && pl->m_isPaused) m_channel->setPaused(true);
            }
        }
    }

    void restartMedia() {
        m_timer = 0.f;
        m_idx = 0;
        m_lastPtsUs = -1;
        if (m_isVideoStream && m_ex && m_codec) {
            AMediaExtractor_seekTo(m_ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
            AMediaCodec_flush(m_codec);
            stepNextVideoFrame(-1);
        } else if (!m_textures.empty() && m_sprite) {
            auto* tex = m_textures[0];
            m_sprite->setTexture(tex);
            m_sprite->setTextureRect({0.f, 0.f, tex->getContentSize().width, tex->getContentSize().height});
        }
        if (m_sound) {
            if (m_channel) { m_channel->stop(); m_channel = nullptr; }
            if (auto* engine = FMODAudioEngine::sharedEngine(); engine && engine->m_system) {
                engine->m_system->playSound(m_sound, nullptr, false, &m_channel);
                if (m_channel) {
                    m_channel->setPosition(0, FMOD_TIMEUNIT_MS);
                    if (auto* pl = PlayLayer::get(); pl && pl->m_isPaused) m_channel->setPaused(true);
                }
            }
        }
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
    bool openVideoStream(const fs::path& vidPath) {
        m_fd = open(vidPath.string().c_str(), O_RDONLY);
        if (m_fd < 0) return false;
        auto size = lseek(m_fd, 0, SEEK_END);
        lseek(m_fd, 0, SEEK_SET);

        m_ex = AMediaExtractor_new();
        if (AMediaExtractor_setDataSourceFd(m_ex, m_fd, 0, size) != AMEDIA_OK) return false;

        int numTracks = AMediaExtractor_getTrackCount(m_ex);
        const char* mime = nullptr;
        int trackIdx = -1;
        for (int i = 0; i < numTracks; ++i) {
            AMediaFormat* f = AMediaExtractor_getTrackFormat(m_ex, i);
            const char* m = nullptr;
            if (AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &m) && strncmp(m, "video/", 6) == 0) {
                m_fmt = f; mime = m; trackIdx = i; break;
            }
            AMediaFormat_delete(f);
        }
        if (trackIdx < 0 || !m_fmt) return false;

        int32_t rotDeg = 0;
        AMediaFormat_getInt32(m_fmt, "rotation-degrees", &rotDeg);
        m_rotDeg = rotDeg;

        AMediaExtractor_selectTrack(m_ex, trackIdx);
        m_codec = AMediaCodec_createDecoderByType(mime);
        AMediaFormat_setInt32(m_fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
        AMediaCodec_configure(m_codec, m_fmt, nullptr, nullptr, 0);
        AMediaCodec_start(m_codec);
        m_isVideoStream = true;
        return stepNextVideoFrame(-1);
    }

    bool stepNextVideoFrame(int64_t targetPtsUs = -1) {
        if (!m_codec || !m_ex) return false;
        const int targetW = 320;

        for (int attempt = 0; attempt < 60; ++attempt) {
            ssize_t inIdx = AMediaCodec_dequeueInputBuffer(m_codec, 1000);
            if (inIdx >= 0) {
                size_t bSize = 0;
                uint8_t* buf = AMediaCodec_getInputBuffer(m_codec, inIdx, &bSize);
                ssize_t sSize = AMediaExtractor_readSampleData(m_ex, buf, bSize);
                if (sSize < 0) {
                    AMediaExtractor_seekTo(m_ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
                    AMediaCodec_flush(m_codec);
                    AMediaCodec_queueInputBuffer(m_codec, inIdx, 0, 0, 0, 0);
                } else {
                    AMediaCodec_queueInputBuffer(m_codec, inIdx, 0, sSize, AMediaExtractor_getSampleTime(m_ex), 0);
                    AMediaExtractor_advance(m_ex);
                }
            }

            AMediaCodecBufferInfo info;
            ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(m_codec, &info, 2000);
            if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                auto* ofmt = AMediaCodec_getOutputFormat(m_codec);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_WIDTH, &m_vidW);
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_HEIGHT, &m_vidH);
                int32_t cLeft = 0, cTop = 0, cRight = 0, cBottom = 0;
                if (AMediaFormat_getInt32(ofmt, "crop-left", &cLeft) && AMediaFormat_getInt32(ofmt, "crop-right", &cRight)) m_vidW = cRight - cLeft + 1;
                if (AMediaFormat_getInt32(ofmt, "crop-top", &cTop) && AMediaFormat_getInt32(ofmt, "crop-bottom", &cBottom)) m_vidH = cBottom - cTop + 1;
                if (!AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_STRIDE, &m_stride) || m_stride < m_vidW) m_stride = m_vidW;
                if (!AMediaFormat_getInt32(ofmt, "slice-height", &m_sliceH) || m_sliceH < m_vidH) m_sliceH = m_vidH;
                AMediaFormat_getInt32(ofmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &m_colorFmt);
                AMediaFormat_delete(ofmt);
            } else if (outIdx >= 0) {
                bool gotFrame = false;
                bool behindAudio = (targetPtsUs >= 0 && info.presentationTimeUs + 35000 < targetPtsUs);
                if (info.size > 0 && m_vidW > 0 && m_vidH > 0 && !behindAudio) {
                    m_lastPtsUs = info.presentationTimeUs;
                    size_t outSize = 0;
                    uint8_t* data = AMediaCodec_getOutputBuffer(m_codec, outIdx, &outSize);
                    if (data) {
                        bool swapWH = (m_rotDeg == 90 || m_rotDeg == 270);
                        int dispW = swapWH ? m_vidH : m_vidW;
                        int dispH = swapWH ? m_vidW : m_vidH;
                        int targetH = std::max(1, (dispH * targetW) / std::max(1, dispW));
                        m_rgbaBuf.resize(targetW * targetH * 4);

                        const uint8_t* yPlane = data + info.offset;
                        const uint8_t* uvPlane = yPlane + (m_stride * m_sliceH);
                        bool isPlanar = (m_colorFmt == 19 || m_colorFmt == 2135033992);
                        const uint8_t* uPlane = uvPlane;
                        const uint8_t* vPlane = uvPlane + ((m_stride / 2) * (m_sliceH / 2));

                        for (int gy = 0; gy < targetH; ++gy) {
                            for (int gx = 0; gx < targetW; ++gx) {
                                int dx = (gx * dispW) / targetW;
                                int dy = (gy * dispH) / targetH;
                                int sx = dx, sy = dy;
                                if (m_rotDeg == 90)       { sx = dy; sy = m_vidH - 1 - dx; }
                                else if (m_rotDeg == 270) { sx = m_vidW - 1 - dy; sy = dx; }
                                else if (m_rotDeg == 180) { sx = m_vidW - 1 - dx; sy = m_vidH - 1 - dy; }
                                sx = std::clamp(sx, 0, m_vidW - 1);
                                sy = std::clamp(sy, 0, m_vidH - 1);

                                int Y = yPlane[sy * m_stride + sx];
                                int U = 128, V = 128;
                                if (isPlanar) {
                                    U = uPlane[(sy / 2) * (m_stride / 2) + (sx / 2)];
                                    V = vPlane[(sy / 2) * (m_stride / 2) + (sx / 2)];
                                } else {
                                    size_t uvIdx = (sy / 2) * m_stride + (sx & ~1);
                                    U = uvPlane[uvIdx];
                                    V = uvPlane[uvIdx + 1];
                                }
                                int c = Y - 16, d = U - 128, e = V - 128;
                                size_t di = (gy * targetW + gx) * 4;
                                m_rgbaBuf[di]     = std::clamp((298 * c + 409 * e + 128) >> 8, 0, 255);
                                m_rgbaBuf[di + 1] = std::clamp((298 * c - 100 * d - 208 * e + 128) >> 8, 0, 255);
                                m_rgbaBuf[di + 2] = std::clamp((298 * c + 516 * d + 128) >> 8, 0, 255);
                                m_rgbaBuf[di + 3] = 255;
                            }
                        }

                        if (m_liveTex) m_liveTex->release();
                        m_liveTex = new CCTexture2D();
                        m_liveTex->initWithData(m_rgbaBuf.data(), kCCTexture2DPixelFormat_RGBA8888, targetW, targetH, CCSize(targetW, targetH));
                        if (m_sprite) {
                            m_sprite->setTexture(m_liveTex);
                            m_sprite->setTextureRect({0.f, 0.f, float(targetW), float(targetH)});
                        }
                        gotFrame = true;
                    }
                }
                AMediaCodec_releaseOutputBuffer(m_codec, outIdx, false);
                if (gotFrame) return true;
            }
        }
        return false;
    }
    bool initWithFile(const fs::path& filePath) {
        if (!CCNode::init() || filePath.empty() || !fs::exists(filePath)) return false;
        auto ext = filePath.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

        if (ext == ".mp4" || ext == ".mov" || ext == ".mkv" || ext == ".webm") {
            if (!openVideoStream(filePath) || !m_liveTex) return false;
            m_sprite = CCSprite::createWithTexture(m_liveTex);
            startOrRestartAudio(filePath.string());
        } else if (ext == ".gif") {
            auto bytesRes = file::readBinary(asp::fs::Path(filePath.string()));
            if (bytesRes.isOk()) {
                auto buf = bytesRes.unwrap();
                int* delays = nullptr;
                int w = 0, h = 0, frames = 0, comp = 0;
                uint8_t* data = stbi_load_gif_from_memory(buf.data(), static_cast<int>(buf.size()), &delays, &w, &h, &frames, &comp, 4);
                if (data && frames > 0) {
                    size_t fBytes = static_cast<size_t>(w) * h * 4;
                    for (int i = 0; i < frames; ++i) {
                        auto* tex = new CCTexture2D();
                        if (tex->initWithData(data + i * fBytes, kCCTexture2DPixelFormat_RGBA8888, w, h, CCSize(w, h))) m_textures.push_back(tex);
                        else tex->release();
                    }
                }
                if (data) stbi_image_free(data);
                if (delays) free(delays);
            }
            if (m_textures.empty()) return false;
            m_sprite = CCSprite::createWithTexture(m_textures[0]);
        } else {
            int w = 0, h = 0, comp = 0;
            if (uint8_t* px = stbi_load(filePath.string().c_str(), &w, &h, &comp, 4)) {
                auto* tex = new CCTexture2D();
                if (tex->initWithData(px, kCCTexture2DPixelFormat_RGBA8888, w, h, CCSize(w, h))) m_textures.push_back(tex);
                else tex->release();
                stbi_image_free(px);
            }
            if (m_textures.empty()) return false;
            m_sprite = CCSprite::createWithTexture(m_textures[0]);
        }

        if (!m_sprite) return false;
        auto win = CCDirector::sharedDirector()->getWinSize();
        float sx = win.width / std::max(1.f, m_sprite->getContentWidth());
        float sy = win.height / std::max(1.f, m_sprite->getContentHeight());
        m_sprite->setAnchorPoint({0.5f, 0.5f});
        m_sprite->setScale(std::min(sx, sy));
        m_sprite->setPosition(win / 2.f);
        m_sprite->setOpacity(std::clamp<int>(Mod::get()->getSettingValue<int64_t>("opacity"), 20, 255));
        this->addChild(m_sprite);
        this->scheduleUpdate();
        return true;
    }

    void update(float dt) override {
        if (!m_sprite) return;
        auto* pl = PlayLayer::get();
        bool paused = (pl && pl->m_isPaused);
        setAudioPaused(paused);
        if (paused) return;

        auto win = CCDirector::sharedDirector()->getWinSize();
        float sx = win.width / std::max(1.f, m_sprite->getContentWidth());
        float sy = win.height / std::max(1.f, m_sprite->getContentHeight());
        m_sprite->setAnchorPoint({0.5f, 0.5f});
        m_sprite->setScale(std::min(sx, sy));
        m_sprite->setPosition(win / 2.f);
        m_sprite->setOpacity(std::clamp<int>(Mod::get()->getSettingValue<int64_t>("opacity"), 20, 255));

        float frameDur = 1.f / std::max(1.f, static_cast<float>(Mod::get()->getSettingValue<double>("fps")));
        m_timer += dt;

        if (m_isVideoStream) {
            unsigned int posMs = 0;
            if (m_channel && m_channel->getPosition(&posMs, FMOD_TIMEUNIT_MS) == FMOD_OK) {
                int64_t audioUs = static_cast<int64_t>(posMs) * 1000;
                if (audioUs < m_lastPtsUs - 200000) {
                    AMediaExtractor_seekTo(m_ex, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC);
                    AMediaCodec_flush(m_codec);
                    m_lastPtsUs = -1;
                }
                if (audioUs >= m_lastPtsUs) stepNextVideoFrame(audioUs);
            } else if (m_timer >= frameDur) {
                m_timer = std::fmod(m_timer, frameDur);
                stepNextVideoFrame(-1);
            }
            return;
        }

        if (m_textures.size() <= 1) return;
        while (m_timer >= frameDur) {
            m_timer -= frameDur;
            m_idx = (m_idx + 1) % m_textures.size();
            auto* tex = m_textures[m_idx];
            m_sprite->setTexture(tex);
            m_sprite->setTextureRect({0.f, 0.f, tex->getContentSize().width, tex->getContentSize().height});
        }
    }
};
static void hideBackgroundDecorObjects(PlayLayer* pl, bool hide) {
    if (!pl || !pl->m_objects) return;
    for (auto* obj : CCArrayExt<GameObject*>(pl->m_objects)) {
        if (!obj) continue;
        if (static_cast<int>(obj->m_zLayer) < 5) {
            obj->setVisible(!hide);
        }
    }
}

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
    hideBackgroundDecorObjects(pl, en && hideGround);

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
        addTog("HIDE BG ART & FX", "hide-ground", 205.f, menu_selector(CustomBGPopup::onTogGround));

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
    bool init(GJGameLevel* level, bool useReplay) {
        if (!PlayLayer::init(level, useReplay)) return false;
        applyCustomBGToPlayLayer(this);
        return true;
    }
    void pauseGame(bool p0) {
        PlayLayer::pauseGame(p0);
        if (auto* bgNode = typeinfo_cast<CustomBGNode*>(this->getChildByID("custom-level-bg-node"))) {
            bgNode->setAudioPaused(true);
        }
    }
    void resetLevel() {
        PlayLayer::resetLevel();
        if (auto* bgNode = typeinfo_cast<CustomBGNode*>(this->getChildByID("custom-level-bg-node"))) {
            bgNode->restartMedia();
        }
    }
    void updateVisibility(float dt) {
        PlayLayer::updateVisibility(dt);
        if (!Mod::get()->getSettingValue<bool>("enabled")) return;
        if (m_background) m_background->setVisible(false);
        if (Mod::get()->getSettingValue<bool>("hide-ground")) {
            if (m_groundLayer) m_groundLayer->setVisible(false);
            if (m_groundLayer2) m_groundLayer2->setVisible(false);
            if (m_middleground) m_middleground->setVisible(false);
            hideBackgroundDecorObjects(this, true);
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
    void onResume(CCObject* sender) {
        if (auto* pl = PlayLayer::get()) {
            if (auto* bgNode = typeinfo_cast<CustomBGNode*>(pl->getChildByID("custom-level-bg-node"))) {
                bgNode->setAudioPaused(false);
            }
        }
        PauseLayer::onResume(sender);
    }
    void onOpenBG(CCObject*) {
        if (auto pop = CustomBGPopup::create()) pop->show();
    }
};
