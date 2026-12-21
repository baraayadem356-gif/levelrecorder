#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <fmod.hpp>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <vector>
#include <mutex>
#include <atomic>
#include <cstring>
#include <algorithm>

using namespace geode::prelude;

class LevelRecorderManager {
public:
    std::atomic<bool> m_isRecording{false};
    std::filesystem::path m_currentVideoFile;
    std::filesystem::path m_currentAudioFile;

    std::ofstream m_videoStream;
    std::ofstream m_audioStream;

    float m_accumulator = 0.0f;
    int m_width = 0;
    int m_height = 0;
    std::vector<uint8_t> m_frameBuffer;

    // Audio & video capture state
    FMOD::ChannelGroup* m_masterGroup = nullptr;
    FMOD::DSP* m_audioDsp = nullptr;
    std::mutex m_audioMutex;
    std::mutex m_videoMutex;
    std::mutex m_lifecycleMutex;
    int m_sampleRate = 44100;

    static LevelRecorderManager& get() {
        static LevelRecorderManager instance;
        return instance;
    }

    std::string getTimestamp() {
        auto now = std::chrono::system_clock::now();
        auto t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        std::ostringstream oss;
        oss << std::put_time(&tm, "%Y%m%d_%H%M%S");
        return oss.str();
    }

    static FMOD_RESULT F_CALLBACK audioCaptureCallback(
        FMOD_DSP_STATE* dsp_state,
        float* inbuffer,
        float* outbuffer,
        unsigned int length,
        int inchannels,
        int* outchannels
    ) {
        (void)dsp_state;
        if (!inbuffer || !outbuffer || length == 0 || inchannels <= 0) {
            return FMOD_OK;
        }

        int channelsToCopy = inchannels;
        if (outchannels && *outchannels > 0) {
            channelsToCopy = std::min(inchannels, *outchannels);
        }

        auto& self = LevelRecorderManager::get();
        if (self.m_isRecording.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(self.m_audioMutex);
            if (self.m_isRecording.load(std::memory_order_relaxed) && self.m_audioStream.is_open()) {
                self.m_audioStream.write(
                    reinterpret_cast<const char*>(inbuffer),
                    static_cast<std::streamsize>(length) * inchannels * static_cast<std::streamsize>(sizeof(float))
                );
            }
        }

        std::memcpy(
            outbuffer,
            inbuffer,
            static_cast<size_t>(length) * static_cast<size_t>(channelsToCopy) * sizeof(float)
        );
        return FMOD_OK;
    }

    void startRecording(GJGameLevel* level) {
        std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);

        auto* mod = Mod::get();
        if (!mod || !mod->getSettingValue<bool>("enabled")) {
            return;
        }

        if (m_isRecording.load(std::memory_order_acquire)) {
            stopRecordingLocked();
        }

        auto saveDir = mod->getSaveDir() / "recordings";
        std::error_code ec;
        std::filesystem::create_directories(saveDir, ec);

        std::string timestamp = getTimestamp();
        int levelId = level ? level->m_levelID : 0;

        m_currentVideoFile = saveDir / fmt::format("level_{}_{}_video.raw", levelId, timestamp);
        m_currentAudioFile = saveDir / fmt::format("level_{}_{}_audio.pcm", levelId, timestamp);

        auto* glView = CCEGLView::get();
        if (!glView) {
            log::warn("CCEGLView unavailable; skipping recording.");
            return;
        }

        auto frameSize = glView->getFrameSize();
        int width = static_cast<int>(frameSize.width);
        int height = static_cast<int>(frameSize.height);
        if (width <= 0 || height <= 0) {
            log::warn("Invalid frame size ({}x{}); skipping recording.", width, height);
            return;
        }

        std::ofstream newVideo(m_currentVideoFile, std::ios::binary);
        std::ofstream newAudio(m_currentAudioFile, std::ios::binary);
        if (!newVideo.is_open() || !newAudio.is_open()) {
            log::error("Failed to open recording streams!");
            return;
        }

        int fps = static_cast<int>(mod->getSettingValue<int64_t>("record-fps"));
        fps = std::clamp(fps, 15, 120);
        newVideo.write(reinterpret_cast<const char*>(&width), sizeof(width));
        newVideo.write(reinterpret_cast<const char*>(&height), sizeof(height));
        newVideo.write(reinterpret_cast<const char*>(&fps), sizeof(fps));

        {
            std::lock_guard<std::mutex> videoLock(m_videoMutex);
            m_width = width;
            m_height = height;
            m_frameBuffer.resize(static_cast<size_t>(m_width) * static_cast<size_t>(m_height) * 3);
            m_videoStream = std::move(newVideo);
        }

        {
            std::lock_guard<std::mutex> audioLock(m_audioMutex);
            m_audioStream = std::move(newAudio);
        }

        auto* audioEngine = FMODAudioEngine::sharedEngine();
        auto* fmodSystem = audioEngine ? audioEngine->m_system : nullptr;
        if (fmodSystem) {
            fmodSystem->getSoftwareFormat(&m_sampleRate, nullptr, nullptr);

            FMOD_DSP_DESCRIPTION dspDesc{};
            std::strncpy(dspDesc.name, "LevelRecorderAudioCapture", sizeof(dspDesc.name) - 1);
            dspDesc.version = 0x00010000;
            dspDesc.numinputbuffers = 1;
            dspDesc.numoutputbuffers = 1;
            dspDesc.read = audioCaptureCallback;

            FMOD::DSP* createdDsp = nullptr;
            FMOD::ChannelGroup* masterGroup = nullptr;
            if (fmodSystem->createDSP(&dspDesc, &createdDsp) == FMOD_OK && createdDsp) {
                if (fmodSystem->getMasterChannelGroup(&masterGroup) == FMOD_OK && masterGroup) {
                    if (masterGroup->addDSP(FMOD_CHANNELCONTROL_DSP_TAIL, createdDsp) == FMOD_OK) {
                        std::lock_guard<std::mutex> audioLock(m_audioMutex);
                        m_masterGroup = masterGroup;
                        m_audioDsp = createdDsp;
                    } else {
                        createdDsp->release();
                    }
                } else {
                    createdDsp->release();
                }
            }
        }

        m_accumulator = 0.0f;
        m_isRecording.store(true, std::memory_order_release);
        log::info("Started recording: {}", m_currentVideoFile.string());
    }

    void captureFrame(float dt) {
        if (!m_isRecording.load(std::memory_order_acquire)) {
            return;
        }

        auto* mod = Mod::get();
        int fps = mod ? static_cast<int>(mod->getSettingValue<int64_t>("record-fps")) : 60;
        fps = std::clamp(fps, 15, 120);

        float targetDt = 1.0f / static_cast<float>(fps);
        m_accumulator += dt;
        if (m_accumulator < targetDt) {
            return;
        }
        m_accumulator -= targetDt;

        std::lock_guard<std::mutex> videoLock(m_videoMutex);
        if (!m_isRecording.load(std::memory_order_acquire) || !m_videoStream.is_open()) {
            return;
        }
        if (m_width <= 0 || m_height <= 0 || m_frameBuffer.empty()) {
            return;
        }

        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, m_width, m_height, GL_RGB, GL_UNSIGNED_BYTE, m_frameBuffer.data());

        m_videoStream.write(
            reinterpret_cast<const char*>(m_frameBuffer.data()),
            static_cast<std::streamsize>(m_frameBuffer.size())
        );
    }

    void stopRecording() {
        std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
        stopRecordingLocked();
    }

private:
    void stopRecordingLocked() {
        if (!m_isRecording.exchange(false, std::memory_order_acq_rel)) {
            return;
        }

        FMOD::ChannelGroup* masterGroup = nullptr;
        FMOD::DSP* audioDsp = nullptr;
        {
            std::lock_guard<std::mutex> audioLock(m_audioMutex);
            masterGroup = m_masterGroup;
            audioDsp = m_audioDsp;
            m_masterGroup = nullptr;
            m_audioDsp = nullptr;
        }

        auto* audioEngine = FMODAudioEngine::sharedEngine();
        auto* fmodSystem = audioEngine ? audioEngine->m_system : nullptr;
        if (fmodSystem && masterGroup && audioDsp) {
            masterGroup->removeDSP(audioDsp);
        }
        if (fmodSystem && audioDsp) {
            audioDsp->release();
        }

        {
            std::lock_guard<std::mutex> audioLock(m_audioMutex);
            if (m_audioStream.is_open()) m_audioStream.close();
        }

        {
            std::lock_guard<std::mutex> videoLock(m_videoMutex);
            if (m_videoStream.is_open()) m_videoStream.close();
            m_frameBuffer.clear();
            m_width = 0;
            m_height = 0;
        }

        log::info("Finished recording. Video: {} | Audio: {}", m_currentVideoFile.string(), m_currentAudioFile.string());
    }
};

class $modify(RecorderPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) {
            return false;
        }
        LevelRecorderManager::get().startRecording(level);
        return true;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        LevelRecorderManager::get().captureFrame(dt);
    }

    void onQuit() {
        LevelRecorderManager::get().stopRecording();
        PlayLayer::onQuit();
    }
};
