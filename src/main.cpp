#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/utils/cocos.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <cocos2d.h>
#include <Geode/modify/Modify.hpp> // ✅ 올바른 방식
#include <Geode/binding/LoadingCircle.hpp>
#include <Geode/cocos/base_nodes/CCNode.h>

extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavformat/avformat.h>
    #include <libswscale/swscale.h>
    #include <libswresample/swresample.h>
    #include <libavutil/imgutils.h>
    #include <libavutil/channel_layout.h>
    #include <libavutil/avutil.h>
}

#include <Windows.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>

using namespace geode::prelude;
using namespace cocos2d;

CCMenuItemSpriteExtra* g_playBtn = nullptr;
CCMenuItemSpriteExtra* g_editorBtn = nullptr;

// Mouse 정의

class CCMouseDelegate {
public:
    virtual void mouseMove(cocos2d::CCPoint const& pos) {}
    virtual void mouseDown(cocos2d::CCPoint const& pos, int btn) {}
    virtual void mouseUp(cocos2d::CCPoint const& pos, int btn) {}
    virtual void mouseScroll(float y, float x) {}
    virtual void mouseLeave() {}
    virtual ~CCMouseDelegate() = default;
};

inline CCAffineTransform CCAffineTransformMakeScale(float sx, float sy) {
    return CCAffineTransformMake(sx, 0, 0, sy, 0, 0);
}

// -------------------- 글로벌 변수 --------------------
AVFormatContext* g_fmtCtx = nullptr;
AVCodecContext* g_videoCodecCtx = nullptr;
AVCodecContext* g_audioCodecCtx = nullptr;
SwsContext* g_swsCtx = nullptr;
SwrContext* g_swrCtx = nullptr;

int g_videoStreamIndex = -1;
int g_audioStreamIndex = -1;

int g_videoWidth = 0;
int g_videoHeight = 0;
AVRational g_videoTimeBase;

cocos2d::CCSprite* g_sprite = nullptr;

WAVEHDR g_waveHdr = {};
HWAVEOUT g_waveOut = nullptr;

double g_audioClock = 0.0;

// -------------------- 쓰레드 및 큐 --------------------
struct PacketQueue {
    std::queue<AVPacket*> queue;
    std::mutex mtx;
    std::condition_variable cond;

    void push(AVPacket* pkt) {
        {
            std::lock_guard lock(mtx);
            queue.push(pkt);
        }
        cond.notify_one();
    }

    AVPacket* pop() {
        std::unique_lock lock(mtx);
        cond.wait(lock, [&]{ return !queue.empty(); });
        AVPacket* pkt = queue.front();
        queue.pop();
        return pkt;
    }

    bool empty() {
        std::lock_guard lock(mtx);
        return queue.empty();
    }

    void clear() {
        std::lock_guard lock(mtx);
        while (!queue.empty()) {
            av_packet_free(&queue.front());
            queue.pop();
        }
    }
};

struct VideoFrame {
    AVFrame* frame;
    int64_t pts;
};

std::queue<VideoFrame> g_frameBuffer;
std::mutex g_frameBufferMutex;
std::condition_variable g_frameBufferCond;
const size_t g_maxBufferSize = 90;

PacketQueue g_videoPacketQueue;
PacketQueue g_audioPacketQueue;

bool g_decoding = true;

std::thread g_demuxerThread;
std::thread g_videoDecoderThread;
std::thread g_audioDecoderThread;

// -------------------- 유틸 함수 --------------------

static cocos2d::CCTexture2D* reusableTexture = nullptr;

cocos2d::CCTexture2D* createTextureFromFrame(AVFrame* frame, int width, int height) {
    if (!frame || !frame->data[0]) return nullptr;

    if (!reusableTexture) {
        reusableTexture = new cocos2d::CCTexture2D();
        reusableTexture->initWithData(
            frame->data[0], kCCTexture2DPixelFormat_RGB888,
            width, height, cocos2d::CCSize(width, height));
    } else {
        reusableTexture->initWithData(
            frame->data[0], kCCTexture2DPixelFormat_RGB888,
            width, height, cocos2d::CCSize(width, height));

            if (reusableTexture && !reusableTexture->getName()) {
    log::warn("Reusable texture appears invalid. Reinitializing.");
    delete reusableTexture;
    reusableTexture = nullptr;
}
            
    }

    return reusableTexture;
}

// -------------------- CCNode 확장 -------------------- //

class VideoSprite : public cocos2d::CCSprite {
public:
    static VideoSprite* createWithTexture(cocos2d::CCTexture2D* texture) {
        auto sprite = new VideoSprite();
        if (sprite && sprite->initWithTexture(texture)) {
            sprite->autorelease();
            return sprite;
        }
        CC_SAFE_DELETE(sprite);
        return nullptr;
    }

    void onExit() override {
        cocos2d::CCSprite::onExit();
        log::info("VideoSprite onExit called. Scene changed or sprite removed.");
        g_sprite = nullptr;  // ⚠️ 전역 포인터 무효화
    }
};

// -------------------- Demuxer Thread --------------------

void demuxerThreadFunc() {
    while (g_decoding) {
        AVPacket* packet = av_packet_alloc();
        int ret = av_read_frame(g_fmtCtx, packet);
        if (ret < 0) {
            // EOF or error
            av_packet_free(&packet);
            break;
        }

        if (packet->stream_index == g_videoStreamIndex) {
            g_videoPacketQueue.push(packet);
        }
        else if (packet->stream_index == g_audioStreamIndex) {
            g_audioPacketQueue.push(packet);
        }
        else {
            av_packet_free(&packet); // 다른 스트림은 버림
        }
    }

    // EOF 처리용: 빈 패킷을 던져 디코더 플러시
    g_videoPacketQueue.push(nullptr);
    g_audioPacketQueue.push(nullptr);
}

// -------------------- Video Decoder Thread --------------------

void videoDecoderThreadFunc() {
    AVFrame* rawFrame = av_frame_alloc();
    AVFrame* rgbFrame = av_frame_alloc();

    rgbFrame->format = AV_PIX_FMT_RGB24;
    rgbFrame->width = g_videoWidth;
    rgbFrame->height = g_videoHeight;

    int numBytes = av_image_get_buffer_size((AVPixelFormat)rgbFrame->format, rgbFrame->width, rgbFrame->height, 1);
    uint8_t* buffer = (uint8_t*)av_malloc(numBytes);
    av_image_fill_arrays(rgbFrame->data, rgbFrame->linesize, buffer, (AVPixelFormat)rgbFrame->format, rgbFrame->width, rgbFrame->height, 1);

    while (g_decoding) {
        AVPacket* pkt = g_videoPacketQueue.pop();
        if (!pkt) break; // EOF 신호

        int ret = avcodec_send_packet(g_videoCodecCtx, pkt);
        av_packet_free(&pkt);

        if (ret < 0) {
            log::error("Failed to send video packet");
            continue;
        }

        while (true) {
            ret = avcodec_receive_frame(g_videoCodecCtx, rawFrame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            else if (ret < 0) {
                log::error("Error decoding video frame");
                break;
            }

            sws_scale(g_swsCtx,
                      rawFrame->data, rawFrame->linesize,
                      0, g_videoHeight,
                      rgbFrame->data, rgbFrame->linesize);

            AVFrame* cloned = av_frame_alloc();
            cloned->format = rgbFrame->format;
            cloned->width = rgbFrame->width;
            cloned->height = rgbFrame->height;

            if (av_frame_get_buffer(cloned, 32) < 0) {
                log::error("Failed to allocate buffer for cloned video frame");
                av_frame_free(&cloned);
                continue;
            }

            if (av_frame_make_writable(cloned) < 0) {
                log::error("Cloned video frame not writable");
                av_frame_free(&cloned);
                continue;
            }

            av_image_copy(cloned->data, cloned->linesize,
                          (const uint8_t**)rgbFrame->data, rgbFrame->linesize,
                          (AVPixelFormat)rgbFrame->format,
                          rgbFrame->width, rgbFrame->height);

            if (!cloned->data[0]) {
                log::warn("Cloned video frame has null data");
                av_frame_free(&cloned);
                continue;
            }

            // 프레임 버퍼에 넣기 (버퍼 크기 제한 고려)
            {
                std::unique_lock lock(g_frameBufferMutex);
                g_frameBufferCond.wait(lock, []{ return g_frameBuffer.size() < g_maxBufferSize; });
                g_frameBuffer.push({ cloned, rawFrame->pts });
                g_frameBufferCond.notify_all();
            }
        }
    }

    av_free(buffer);
    av_frame_free(&rawFrame);
    av_frame_free(&rgbFrame);
}

// -------------------- Audio Decoder Thread --------------------

void audioDecoderThreadFunc() {
    AVFrame* audioFrame = av_frame_alloc();

    while (g_decoding) {
        AVPacket* pkt = g_audioPacketQueue.pop();
        if (!pkt) break; // EOF 신호

        int ret = avcodec_send_packet(g_audioCodecCtx, pkt);
        av_packet_free(&pkt);

        if (ret < 0) {
            log::error("Failed to send audio packet");
            continue;
        }

        while (ret >= 0) {
    ret = avcodec_receive_frame(g_audioCodecCtx, audioFrame);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
    else if (ret < 0) {
        log::error("Error decoding audio frame");
        break;
    }

    int out_nb_samples = av_rescale_rnd(
        swr_get_delay(g_swrCtx, g_audioCodecCtx->sample_rate) + audioFrame->nb_samples,
        g_audioCodecCtx->sample_rate,
        g_audioCodecCtx->sample_rate,
        AV_ROUND_UP);

    uint8_t* output = nullptr;
    int out_linesize = 0;
    av_samples_alloc(&output, &out_linesize, 2, out_nb_samples, AV_SAMPLE_FMT_S16, 0);

    uint8_t* out_planes[1] = { output };

    int converted_samples = swr_convert(g_swrCtx, out_planes, out_nb_samples,
                                        (const uint8_t**)audioFrame->extended_data, audioFrame->nb_samples);
    if (converted_samples < 0) {
        log::error("Error during swr_convert");
        av_freep(&output);
        continue;
    }

    if (audioFrame->pts != AV_NOPTS_VALUE) {
        g_audioClock = av_q2d(g_fmtCtx->streams[g_audioStreamIndex]->time_base) * audioFrame->pts;
    }

    WAVEFORMATEX wfx = {};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = g_audioCodecCtx->sample_rate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = wfx.nChannels * wfx.wBitsPerSample / 8;
    wfx.nAvgBytesPerSec = wfx.nBlockAlign * wfx.nSamplesPerSec;

    if (!g_waveOut) {
        waveOutOpen(&g_waveOut, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
    }

    memset(&g_waveHdr, 0, sizeof(WAVEHDR));
    g_waveHdr.lpData = (LPSTR)output;
    g_waveHdr.dwBufferLength = converted_samples * wfx.nBlockAlign;

    // 새 헤더 복사 (동시성 문제 방지)
WAVEHDR* headerCopy = new WAVEHDR{};
memcpy(headerCopy, &g_waveHdr, sizeof(WAVEHDR));
headerCopy->lpData = (LPSTR)output; // PCM 데이터 복사

waveOutPrepareHeader(g_waveOut, headerCopy, sizeof(WAVEHDR));
waveOutWrite(g_waveOut, headerCopy, sizeof(WAVEHDR));

// 비동기 해제 (오디오 쓰레드 대기 차단 안 함)
std::thread([](HWAVEOUT hOut, WAVEHDR* hdr) {
    while (!(hdr->dwFlags & WHDR_DONE)) {
        Sleep(1);
    }
    waveOutUnprepareHeader(hOut, hdr, sizeof(WAVEHDR));
    av_freep((void**)&hdr->lpData); // 안전하게 해제
    delete hdr;
}, g_waveOut, headerCopy).detach();

}
    }

    av_frame_free(&audioFrame);
}

bool isValidNode(CCNode* node) {
    return node && node->getParent();
}

// -------------------- Video Renderer --------------------

void renderNextVideoFrame() {
    std::unique_lock lock(g_frameBufferMutex);

    if (g_sprite && !g_sprite->getParent()) {
        log::info("Sprite is invalid or has no parent. Scene likely changed.");
        g_sprite = nullptr;
    }

    if (!g_frameBuffer.empty()) {
        auto& vf = g_frameBuffer.front();
        int64_t frameTime = av_rescale_q(vf.pts, g_videoTimeBase, {1, 1000});
        int64_t currentTime = (int64_t)(g_audioClock * 1000);

        const int videoFrameDelay = 7000;
        if (frameTime <= currentTime + videoFrameDelay) {
            auto texture = createTextureFromFrame(vf.frame, g_videoWidth, g_videoHeight);
            if (!texture) {
                log::warn("Skipped rendering due to invalid texture.");
                av_frame_free(&vf.frame);
                g_frameBuffer.pop();
                g_frameBufferCond.notify_all();
                return;
            }

            if (!g_sprite) {
                g_sprite = VideoSprite::createWithTexture(texture);
                if (!g_sprite) {
                    log::error("Failed to create sprite with texture.");
                    return;
                }
                g_sprite->setPosition({ 284.5f, 160.1f });
                g_sprite->setScale(1.185f);

                auto menuLayer = CCDirector::sharedDirector()->getRunningScene()->getChildByID("MenuLayer");
                if (menuLayer) {
                    g_sprite->retain();
                    g_sprite->removeFromParentAndCleanup(false);
                    menuLayer->addChild(g_sprite, 50);
                    g_sprite->release();
                }
            } else {
                g_sprite->setTexture(texture);
            }

            av_frame_free(&vf.frame);
            g_frameBuffer.pop();
            g_frameBufferCond.notify_all();
        }
    }
}

// -------------------- 초기화 --------------------

bool initFFmpegStream(const std::string& path, bool startAudioThread = true) {
    avformat_network_init();

    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        log::error("Video file does not exist: {}", path);
        return false;
    }
    fclose(f);

    if (avformat_open_input(&g_fmtCtx, path.c_str(), nullptr, nullptr) != 0) return false;
    if (avformat_find_stream_info(g_fmtCtx, nullptr) < 0) return false;

    for (unsigned i = 0; i < g_fmtCtx->nb_streams; ++i) {
        if (g_fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && g_videoStreamIndex == -1)
            g_videoStreamIndex = i;
        else if (g_fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && g_audioStreamIndex == -1)
            g_audioStreamIndex = i;
    }

    if (g_videoStreamIndex == -1 || g_audioStreamIndex == -1) {
        log::error("Failed to find audio or video stream");
        return false;
    }

    // 비디오 디코더 준비
    auto* vpar = g_fmtCtx->streams[g_videoStreamIndex]->codecpar;
    const AVCodec* vcodec = avcodec_find_decoder(vpar->codec_id);
    g_videoCodecCtx = avcodec_alloc_context3(vcodec);
    avcodec_parameters_to_context(g_videoCodecCtx, vpar);
    avcodec_open2(g_videoCodecCtx, vcodec, nullptr);

    g_videoWidth = g_videoCodecCtx->width;
    g_videoHeight = g_videoCodecCtx->height;
    g_videoTimeBase = g_fmtCtx->streams[g_videoStreamIndex]->time_base;

    g_swsCtx = sws_getContext(
        g_videoWidth, g_videoHeight, g_videoCodecCtx->pix_fmt,
        g_videoWidth, g_videoHeight, AV_PIX_FMT_RGB24,
        SWS_BILINEAR, nullptr, nullptr, nullptr);

    // 오디오 디코더 준비
    auto* apar = g_fmtCtx->streams[g_audioStreamIndex]->codecpar;
    const AVCodec* acodec = avcodec_find_decoder(apar->codec_id);
    g_audioCodecCtx = avcodec_alloc_context3(acodec);
    avcodec_parameters_to_context(g_audioCodecCtx, apar);
    avcodec_open2(g_audioCodecCtx, acodec, nullptr);

    AVChannelLayout out_layout;
    av_channel_layout_default(&out_layout, 2);
    g_swrCtx = swr_alloc();
    swr_alloc_set_opts2(
        &g_swrCtx,
        &out_layout, AV_SAMPLE_FMT_S16, g_audioCodecCtx->sample_rate,
        &g_audioCodecCtx->ch_layout, g_audioCodecCtx->sample_fmt, g_audioCodecCtx->sample_rate,
        0, nullptr);
    swr_init(g_swrCtx);
    av_channel_layout_uninit(&out_layout);

    // 쓰레드 시작
    g_decoding = true;
    g_demuxerThread = std::thread(demuxerThreadFunc);
    g_videoDecoderThread = std::thread(videoDecoderThreadFunc);
    if (startAudioThread)
        g_audioDecoderThread = std::thread(audioDecoderThreadFunc);

    return true;
}

void cleanupFFmpeg() {
    g_decoding = false;

    // 패킷 큐 깨우기 위해 빈 패킷 푸시
    g_videoPacketQueue.push(nullptr);
    g_audioPacketQueue.push(nullptr);

    if (g_demuxerThread.joinable()) g_demuxerThread.join();
    if (g_videoDecoderThread.joinable()) g_videoDecoderThread.join();
    if (g_audioDecoderThread.joinable()) g_audioDecoderThread.join();

    // 남은 비디오 프레임 정리
    {
        std::lock_guard lock(g_frameBufferMutex);
        while (!g_frameBuffer.empty()) {
            av_frame_free(&g_frameBuffer.front().frame);
            g_frameBuffer.pop();
        }
    }

    g_videoPacketQueue.clear();
    g_audioPacketQueue.clear(); 

    avcodec_free_context(&g_videoCodecCtx);
    avcodec_free_context(&g_audioCodecCtx);
    avformat_close_input(&g_fmtCtx);
    sws_freeContext(g_swsCtx);
    swr_free(&g_swrCtx);

    if (g_waveOut) {
        waveOutReset(g_waveOut);
        waveOutClose(g_waveOut);
        g_waveOut = nullptr;
    }

    // 🌟 추가: 텍스처 및 스프라이트 정리
    if (reusableTexture) {
        delete reusableTexture;
        reusableTexture = nullptr;
    }
    g_sprite = nullptr;
}

// -------------------- preloadFFmpeg (사전 디코딩) --------------------
// preloadFFmpeg에서는 오디오 디코더 쓰레드 시작하지 않음
bool preloadFFmpeg(const std::string& path) {
    log::info("Preloading FFmpeg stream...");
    if (!initFFmpegStream(path, /* startAudioThread = */ false)) {
        log::error("FFmpeg preload failed.");
        return false;
    }

    const double prebufferDuration = 80.0;  // 기존: 10.0
    const double waitTimeout = 1.0;        // 기존: 15.0
    size_t minVideoBuffer = 10;
    double waited = 0.0;

    while ((g_audioClock < prebufferDuration || g_frameBuffer.size() < minVideoBuffer) && waited < waitTimeout) {
        Sleep(100);
        waited += 0.1;
    }

    log::info("Preload done: {:.2f} seconds buffered, {} frames", g_audioClock, g_frameBuffer.size());
    return true;
}

// -------------------- on_mod(Loaded): FFmpeg 초기화 시점 조정 --------------------
$on_mod(Loaded) {
    // FFmpeg 경로 우선순위 등록
    auto search_paths = {
        getMod()->getConfigDir().string(),
        getMod()->getSaveDir().string(),
        getMod()->getTempDir().string()
    };
    for (auto entry : search_paths)
        CCFileUtils::get()->addPriorityPath(entry.c_str());

    std::string videoPath = "C:/example.mp4"; // 혹은 config 파일에서 불러오기
    preloadFFmpeg(videoPath);
}

constexpr size_t MIN_VIDEO_BUFFER_BEFORE_START = 30; // 30프레임 이상 대기 (약 0.5초)

// 이 함수는 오디오 재생이나 비디오 렌더 시작 전에 호출됩니다
void waitForVideoPreload() {
    log::info("Waiting for video frames to preload...");

    std::unique_lock<std::mutex> lock(g_frameBufferMutex);
    auto startTime = std::chrono::steady_clock::now();

    while (g_frameBuffer.size() < MIN_VIDEO_BUFFER_BEFORE_START) {
        // 최대 5초까지만 대기 (디코딩 실패 방지용)
        auto elapsed = std::chrono::steady_clock::now() - startTime;
        if (elapsed > std::chrono::seconds(5)) {
            log::warn("Timeout while waiting for video frames. Only {} frame(s) available.", g_frameBuffer.size());
            break;
        }

        // 조건변수를 사용해 더 효율적으로 대기
        g_frameBufferCond.wait_for(lock, std::chrono::milliseconds(100));
    }

    log::info("Video preload complete. {} frame(s) buffered.", g_frameBuffer.size());
}

// -------------------- MenuLayer 수정 --------------------

CCRect getFixedHitboxRect(CCNode* image) {
    if (!image || !image->getParent()) return CCRectZero;

    auto size = image->getContentSize();
    auto scale = image->getScale(); // scaleX, scaleY 둘 다 고려해도 좋음
    auto anchor = image->getAnchorPoint();
    auto worldPos = image->getParent()->convertToWorldSpaceAR(image->getPosition());

    float width = size.width * scale;
    float height = size.height * scale;

    float x = worldPos.x - width * anchor.x;
    float y = worldPos.y - height * anchor.y;

    return CCRect(x, y, width, height);
}

class $modify(MyMenuLayerMod, MenuLayer) {
public:
    bool init() {
        if (!MenuLayer::init()) return false;

        // 기존 스프라이트 제거
        if (g_sprite) {
            if (g_sprite->getParent()) g_sprite->removeFromParent();
            g_sprite = nullptr;
        }

        if (!g_audioDecoderThread.joinable()) {
            g_audioDecoderThread = std::thread(audioDecoderThreadFunc);
        }

        this->schedule(schedule_selector(MyMenuLayerMod::updateAV), 1.0f / 60.0f);

        if (g_sprite) {
            if (g_sprite->getParent()) {
                g_sprite->removeFromParent();
            }
            this->addChild(g_sprite, -1000);
        }

        // 버튼 조작
        if (auto robtroll = this->getChildByIDRecursive("social-media-menu")) {

        robtroll->setPosition({ 937, 13 });
    }
    
        if (auto menu = this->getChildByIDRecursive("main-menu")) {
            
        menu->setZOrder(60);

        auto playnewNormal = CCSprite::create("C:/Play.png");
        auto playnewSelected = CCSprite::create("C:/Played.png");

        if (auto playBtn = typeinfo_cast<CCMenuItemSpriteExtra*>(menu->getChildByID("play-button"))) {
            playBtn->setPosition({ 595, 120 });
            playBtn->setNormalImage(playnewNormal);
            playBtn->setSelectedImage(playnewSelected);
            setupHoverEffect(playBtn);
            m_fields->playButton = playBtn; // ✅ 저장
        }

        auto editorNewNormal = CCSprite::create("C:/Editor.png");
        auto editorNewSelected = CCSprite::create("C:/Editored.png");

        if (auto editorBtn = typeinfo_cast<CCMenuItemSpriteExtra*>(menu->getChildByID("editor-button"))) {
            editorBtn->setPosition({ 435.7, 148 });
            editorBtn->setNormalImage(editorNewNormal);
            editorBtn->setSelectedImage(editorNewSelected);
            setupHoverEffect(editorBtn);
            m_fields->editorButton = editorBtn; // ✅ 저장
        }

        auto iconNewNormal = CCSprite::create("C:/icon.png");
        auto iconNewSelected = CCSprite::create("C:/iconed.png");

        if (auto iconBtn = typeinfo_cast<CCMenuItemSpriteExtra*>(menu->getChildByID("icon-kit-button"))) {
            iconBtn->setPosition({ 444, 78 });
            iconBtn->setNormalImage(iconNewNormal);
            iconBtn->setSelectedImage(iconNewSelected);
            setupHoverEffect(iconBtn);
            m_fields->iconButton = iconBtn; // ✅ 저장
        }

        if (auto title = typeinfo_cast<CCSprite*>(this->getChildByID("main-title"))) {
            title->setZOrder(60);
            title->setPosition({ 142.5f, 257.0f });
        }
    }

        if (auto bottom = this->getChildByIDRecursive("bottom-menu")) {
        bottom->setZOrder(60);

        auto settingnewNormal = CCSprite::create("C:/Setting.png");
        auto settingnewSelected = CCSprite::create("C:/Settinged.png");

        if (auto settingBtn = typeinfo_cast<CCMenuItemSpriteExtra*>(bottom->getChildByID("settings-button"))) {
            settingBtn->setPosition({ -117.5f, 13.5f });
            settingBtn->setNormalImage(settingnewNormal);
            settingBtn->setSelectedImage(settingnewSelected);
        }

        auto geodenewNormal = CCSprite::create("C:/Geode.png");
        auto geodenewSelected = CCSprite::create("C:/Geoded.png");

        if (auto geodeBtn = typeinfo_cast<CCMenuItemSpriteExtra*>(bottom->getChildByID("geode.loader/geode-button"))) {
            geodeBtn->setPosition({ 372, 110 });
            geodeBtn->setNormalImage(geodenewNormal);
            geodeBtn->setSelectedImage(geodenewSelected);
            setupHoverEffect(geodeBtn);
            m_fields->geodeButton = geodeBtn; // ✅ 저장
        }

    }

            this->schedule(schedule_selector(MyMenuLayerMod::updateHoverEffect), 1.0f / 60.0f);
        return true;
    }

    void onExit() {
        // updateAV 중단
        this->unschedule(schedule_selector(MyMenuLayerMod::updateAV));
        MenuLayer::onExit();
    }

    void setupHoverEffect(CCMenuItemSpriteExtra* btn) {
        // 콜백 저장
        auto originalTarget = btn->m_pListener;
        auto originalSelector = btn->m_pfnSelector;
        m_fields->originalCallbacks[btn] = [originalTarget, originalSelector](CCObject* sender) {
            if (originalTarget && originalSelector) {
                (originalTarget->*originalSelector)(sender);
            }
        };
        m_fields->hoverStates[btn] = {
            false,
            getFixedHitboxRect(btn->getNormalImage()), // 👈 초기 기준 고정 hitbox 계산
            btn->getPosition() // ✅ 위치 저장
        };

        btn->setTarget(this, menu_selector(MyMenuLayerMod::onButtonClicked));
    }


    void onButtonClicked(CCObject* sender) {
        if (auto btn = typeinfo_cast<CCMenuItemSpriteExtra*>(sender)) {
            if (auto sprite = typeinfo_cast<CCSprite*>(btn->getNormalImage())) {
                sprite->setColor(ccc3(0, 0, 0));
            }

            auto it = m_fields->originalCallbacks.find(btn);
            if (it != m_fields->originalCallbacks.end()) {
                it->second(sender);
            }
        }
    }

    void updateHoverEffect(float) {
        auto glMouse = getMousePositionInGL();

        for (auto& [btn, state] : m_fields->hoverStates) {
            auto image = btn->getNormalImage();
            if (!image || !image->getParent()) continue;

            // 마우스 좌표를 이미지의 부모 노드 기준으로 변환
            auto localMouse = image->getParent()->convertToNodeSpace(glMouse);
            auto size = image->getContentSize();
            auto anchor = image->getAnchorPoint();
            auto scale = image->getScale();

            CCRect rect(
                image->getPositionX() - size.width * anchor.x,
                image->getPositionY() - size.height * anchor.y,
                size.width,
                size.height
            );

            rect = CCRectApplyAffineTransform(rect, CCAffineTransformMakeScale(scale, scale));

        bool inside = rect.containsPoint(localMouse);

        // ✅ Play 버튼은 무시 (Hover 애니메이션 X)
            if (btn == m_fields->playButton) {
                continue;
            }

        if (inside && !state.hovering) {
        btn->stopAllActions(); // 기존 애니메이션 정지

    auto scaleUp = CCEaseBackOut::create(CCScaleTo::create(0.2f, 1.05f));
    auto moveLeft = CCEaseBackOut::create(CCMoveTo::create(0.2f, {
        state.originalPosition.x - 9.0f,
        state.originalPosition.y
    }));

    auto spawn = CCSpawn::create(scaleUp, moveLeft, nullptr);
    btn->runAction(spawn);

    state.hovering = true;

} else if (!inside && state.hovering) {
    btn->stopAllActions();

    auto scaleDown = CCEaseBackOut::create(CCScaleTo::create(0.2f, 1.0f));
    auto moveBack = CCEaseBackOut::create(CCMoveTo::create(0.2f, state.originalPosition));
    auto spawn = CCSpawn::create(scaleDown, moveBack, nullptr);
    btn->runAction(spawn);

    state.hovering = false;
}
}

bool playHovering = false;
bool globedHovering = false;

if (m_fields->editorButton) {
    auto editorImg = m_fields->editorButton->getNormalImage();
    if (editorImg && editorImg->getParent()) {
        auto localMouse = editorImg->getParent()->convertToNodeSpace(glMouse);
        auto size = editorImg->getContentSize();
        auto anchor = editorImg->getAnchorPoint();
        auto scale = editorImg->getScale();

        CCRect rect(
            editorImg->getPositionX() - size.width * anchor.x,
            editorImg->getPositionY() - size.height * anchor.y,
            size.width, size.height
        );
        rect = CCRectApplyAffineTransform(rect, CCAffineTransformMakeScale(scale, scale));

        if (rect.containsPoint(localMouse)) {
            playHovering = true;
        }
    }
}

if (m_fields->playButton) {
    auto playImg = m_fields->playButton->getNormalImage();
    if (playImg && playImg->getParent()) {
        auto localMouse = playImg->getParent()->convertToNodeSpace(glMouse);
        auto size = playImg->getContentSize();
        auto anchor = playImg->getAnchorPoint();
        auto scale = playImg->getScale();

        CCRect rect(
            playImg->getPositionX() - size.width * anchor.x,
            playImg->getPositionY() - size.height * anchor.y,
            size.width, size.height
        );
        rect = CCRectApplyAffineTransform(rect, CCAffineTransformMakeScale(scale, scale));

        if (rect.containsPoint(localMouse)) {
            playHovering = true;
        }
    }
}

    if (m_fields->iconButton) {
    auto iconImg = m_fields->iconButton->getNormalImage();
    if (iconImg && iconImg->getParent()) {
        auto localMouse = iconImg->getParent()->convertToNodeSpace(glMouse);
        auto size = iconImg->getContentSize();
        auto anchor = iconImg->getAnchorPoint();
        auto scale = iconImg->getScale();

        CCRect rect(
            iconImg->getPositionX() - size.width * anchor.x,
            iconImg->getPositionY() - size.height * anchor.y,
            size.width, size.height
        );
        rect = CCRectApplyAffineTransform(rect, CCAffineTransformMakeScale(scale, scale));
    }
}

    if (m_fields->geodeButton) {
    auto geodeImg = m_fields->geodeButton->getNormalImage();
    if (geodeImg && geodeImg->getParent()) {
        auto localMouse = geodeImg->getParent()->convertToNodeSpace(glMouse);
        auto size = geodeImg->getContentSize();
        auto anchor = geodeImg->getAnchorPoint();
        auto scale = geodeImg->getScale();

        CCRect rect(
            geodeImg->getPositionX() - size.width * anchor.x,
            geodeImg->getPositionY() - size.height * anchor.y,
            size.width, size.height
        );
        rect = CCRectApplyAffineTransform(rect, CCAffineTransformMakeScale(scale, scale));

        if (rect.containsPoint(localMouse)) {
            globedHovering = true;
        }
    }

    auto& playBtn = m_fields->playButton;
    auto& playState = m_fields->hoverStates[playBtn];
    auto& playHoverState = m_fields->playHoverState;

    CCPoint shiftedPos = { playState.originalPosition.x - 115.f, playState.originalPosition.y };

    if (playHovering && !playHoverState) {
        playBtn->stopAllActions();
        auto moveToLeft = CCEaseSineOut::create(CCMoveTo::create(0.2f, shiftedPos));
        playBtn->runAction(moveToLeft);
        playHoverState = true;

    } else if (!playHovering && playHoverState) {
        playBtn->stopAllActions();
        auto moveToOriginal = CCEaseSineOut::create(CCMoveTo::create(0.2f, playState.originalPosition));
        playBtn->runAction(moveToOriginal);
        playHoverState = false;
    }

}

    }

    CCPoint getMousePositionInGL() {
    POINT point;
    if (GetCursorPos(&point)) {
        HWND hwnd = GetActiveWindow();
        ScreenToClient(hwnd, &point);

        // get scale factor from viewport
        auto glView = CCEGLView::sharedOpenGLView();
        auto frameSize = glView->getFrameSize();
        auto winSize = CCDirector::sharedDirector()->getWinSize();

        float scaleX = winSize.width / frameSize.width;
        float scaleY = winSize.height / frameSize.height;

        return CCPoint(point.x * scaleX, winSize.height - point.y * scaleY);
    }
    return CCPointZero;
}



    void updateAV(float dt) {
        renderNextVideoFrame();
    }

    ~MyMenuLayerMod() override {
        if (g_sprite) {
            if (g_sprite->getParent()) g_sprite->removeFromParent();
            g_sprite = nullptr;
        }

        if (g_audioDecoderThread.joinable()) {
            g_audioDecoderThread.join();
        }

        cleanupFFmpeg();
    }

    struct HoverState {
        bool hovering = false;
        CCRect fixedHitbox;
        CCPoint originalPosition; // ✅ 위치 저장용
    };

    struct Fields {
        std::unordered_map<CCMenuItemSpriteExtra*, std::function<void(CCObject*)>> originalCallbacks;
        std::unordered_map<CCMenuItemSpriteExtra*, HoverState> hoverStates; // ✅ HoverState로 수정

        // ✅ 버튼 포인터 저장용
        CCMenuItemSpriteExtra* playButton = nullptr;
        CCMenuItemSpriteExtra* editorButton = nullptr;
        CCMenuItemSpriteExtra* iconButton = nullptr;
        CCMenuItemSpriteExtra* geodeButton = nullptr;

        bool playHoverState = false;
        bool playShiftedByEditorHover = false;
    };

}