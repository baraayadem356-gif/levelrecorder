#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <fmod.hpp>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <vector>
#include <mutex>

using namespace geode::prelude;

class LevelRecorderManager {
public:
    bool m_isRecording = false;
    std::filesystem::path m_currentVideoFile;
    std::filesystem::path m_currentAudioFile;
    
    std::ofstream m_videoStream;
    std::ofstream m_audioStream;
    
    float m_accumulator = 0.0f;
    int m_width = 0;
    int m_height = 0;
    std::vector<uint8_t> m_frameBuffer;

    // Audio capture state
    FMOD::DSP* m_audioDsp = nullptr;
    std::mutex m_audioMutex;
    std::vector<float> m_audioBuffer;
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

    // FMOD DSP callback to intercept game audio
    static FMOD_RESULT F_CALLBACK audioCaptureCallback(
        FMOD_DSP_STATE* dsp_state, 
        float* inbuffer, 
        float* outbuffer, 
        unsigned int length, 
        int inchannels, 
        int* outchannels
    ) {
        // Copy audio directly to our capture stream
        auto& self = LevelRecorderManager::get();
        if (self.m_isRecording) {
            std::lock_guard<std::mutex> lock(self.m_audioMutex);
            if (self.m_audioStream.is_open()) {
                // Write raw PCM float data (stereo)
                self.m_audioStream.write(reinterpret_cast<const char*>(inbuffer), length * inchannels * sizeof(float));
            }
        }

        // Pass audio through so the player can still hear the game
        for (unsigned int i = 0; i < length * inchannels; ++i) {
            outbuffer[i] = inbuffer[i];
        }
        return FMOD_OK;
    }

    void startRecording(GJGameLevel* level) {
        if (!Mod::get()->getSettingValue<bool>("enabled")) return;
        if (m_isRecording) stopRecording();

        auto saveDir = Mod::get()->getSaveDir() / "recordings";
        std::error_code ec;
        std::filesystem::create_directories(saveDir, ec);

        std::string timestamp = getTimestamp();
        int levelId = level ? level->m_levelID : 0;

        m_currentVideoFile = saveDir / fmt::format("level_{}_{}_video.raw", levelId, timestamp);
        m_currentAudioFile = saveDir / fmt::format("level_{}_{}_audio.pcm", levelId, timestamp);

        // Setup video output
        auto glView = CCEGLView::get();
        auto frameSize = glView->getFrameSize();
        m_width = static_cast<int>(frameSize.width);
        m_height = static_cast<int>(frameSize.height);
        m_frameBuffer.resize(m_width * m_height * 3);

        m_videoStream.open(m_currentVideoFile, std::ios::binary);
        m_audioStream.open(m_currentAudioFile, std::ios::binary);

        if (!m_videoStream.is_open() || !m_audioStream.is_open()) {
            log::error("Failed to open recording streams!");
            return;
        }

        // Write video header
        int fps = static_cast<int>(Mod::get()->getSettingValue<int64_t>("record-fps"));
        m_videoStream.write(reinterpret_cast<const char*>(&m_width), sizeof(m_width));
        m_videoStream.write(reinterpret_cast<const char*>(&m_height), sizeof(m_height));
        m_videoStream.write(reinterpret_cast<const char*>(&fps), sizeof(fps));

        // Hook FMOD Audio Engine
        auto fmodSystem = FMODAudioEngine::sharedEngine()->m_system;
        if (fmodSystem) {
            fmodSystem->getSoftwareFormat(&m_sampleRate, nullptr, nullptr);
            
            FMOD_DSP_DESCRIPTION dspDesc = {};
            strcpy(dspDesc.name, "LevelRecorderAudioCapture");
            dspDesc.version = 0x00010000;
            dspDesc.numinputbuffers = 1;
            dspDesc.numoutputbuffers = 1;
            dspDesc.read = audioCaptureCallback;

            if (fmodSystem->createDSP(&dspDesc, &m_audioDsp) == FMOD_OK) {
                FMOD::ChannelGroup* masterGroup = nullptr;
                fmodSystem->getMasterChannelGroup(&masterGroup);
                if (masterGroup) {
                    masterGroup->addDSP(FMOD_CHANNELCONTROL_DSP_TAIL, m_audioDsp);
                }
            }
        }

        m_accumulator = 0.0f;
        m_isRecording = true;
        log::info("Started video & audio recording: {}", m_currentVideoFile.string());
    }

    void captureFrame(float dt) {
        if (!m_isRecording || !m_videoStream.is_open()) return;

        int fps = static_cast<int>(Mod::get()->getSettingValue<int64_t>("record-fps"));
        float targetDt = 1.0f / static_cast<float>(std::max(1, fps));
        m_accumulator += dt;

        if (m_accumulator < targetDt) return;
        m_accumulator -= targetDt;

        // Read RGB pixels from OpenGL
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, m_width, m_height, GL_RGB, GL_UNSIGNED_BYTE, m_frameBuffer.data());

        m_videoStream.write(reinterpret_cast<const char*>(m_frameBuffer.data()), m_frameBuffer.size());
    }

    void stopRecording() {
        if (!m_isRecording) return;

        m_isRecording = false;

        // Unhook FMOD DSP
        if (m_audioDsp) {
            m_audioDsp->release();
            m_audioDsp = nullptr;
        }

        std::lock_guard<std::mutex> lock(m_audioMutex);
        if (m_videoStream.is_open()) m_videoStream.close();
        if (m_audioStream.is_open()) m_audioStream.close();

        m_frameBuffer.clear();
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
