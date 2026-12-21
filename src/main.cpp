#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/UILayer.hpp>
#include <Geode/utils/file.hpp>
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
#include <thread>
#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <cctype>

using namespace geode::prelude;

static std::string formatDuration(float seconds) {
    int total = std::max(0, static_cast<int>(seconds));
    int mins = total / 60;
    int secs = total % 60;
    return fmt::format("{:02}:{:02}", mins, secs);
}

static bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

class LevelRecorderManager {
public:
    std::atomic<bool> m_isRecording{false};
    std::atomic<bool> m_isConverting{false};
    std::filesystem::path m_currentVideoFile;
    std::filesystem::path m_currentAudioFile;
    std::filesystem::path m_currentMp4File;

    std::ofstream m_videoStream;
    std::ofstream m_audioStream;

    float m_accumulator = 0.0f;
    float m_elapsedTime = 0.0f;
    int m_width = 0;
    int m_height = 0;
    int m_fps = 60;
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

    std::filesystem::path getRecordingsDir() const {
        auto* mod = Mod::get();
        return mod ? (mod->getSaveDir() / "recordings") : std::filesystem::path("recordings");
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
            stopRecordingLocked(false);
        }

        auto saveDir = getRecordingsDir();
        std::error_code ec;
        std::filesystem::create_directories(saveDir, ec);

        std::string timestamp = getTimestamp();
        int levelId = level ? level->m_levelID : 0;

        m_currentVideoFile = saveDir / fmt::format("level_{}_{}_video.raw", levelId, timestamp);
        m_currentAudioFile = saveDir / fmt::format("level_{}_{}_audio.pcm", levelId, timestamp);
        m_currentMp4File = saveDir / fmt::format("level_{}_{}.mp4", levelId, timestamp);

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

        // Ensure even dimensions for libx264 yuv420p compatibility
        width &= ~1;
        height &= ~1;

        std::ofstream newVideo(m_currentVideoFile, std::ios::binary);
        std::ofstream newAudio(m_currentAudioFile, std::ios::binary);
        if (!newVideo.is_open() || !newAudio.is_open()) {
            log::error("Failed to open recording streams!");
            return;
        }

        int fps = static_cast<int>(mod->getSettingValue<int64_t>("record-fps"));
        fps = std::clamp(fps, 15, 120);
        m_fps = fps;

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
        m_elapsedTime = 0.0f;
        m_isRecording.store(true, std::memory_order_release);
        log::info("Started recording: {}", m_currentMp4File.string());
    }

    void captureFrame(float dt) {
        if (!m_isRecording.load(std::memory_order_acquire)) {
            return;
        }

        m_elapsedTime += dt;

        float targetDt = 1.0f / static_cast<float>(std::max(1, m_fps));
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

    void stopRecording(bool showPopup = true) {
        std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
        stopRecordingLocked(showPopup);
    }

private:
    void showSavedPopup(bool mp4Ok, std::filesystem::path outputPath, std::filesystem::path folderPath) {
        Loader::get()->queueInMainThread([mp4Ok, outputPath, folderPath]() {
            std::string title = mp4Ok ? "Recording Saved (MP4)" : "Recording Saved (Raw)";
            std::string body = mp4Ok
                ? fmt::format("Saved to:\n<cg>{}</c>", outputPath.filename().string())
                : "FFmpeg was not found in PATH or failed.\nRaw video/audio files were kept in the save folder.";

            geode::createQuickPopup(
                title.c_str(),
                body,
                "Close",
                "Open Save Folder",
                [folderPath](auto*, bool btn2) {
                    if (btn2) {
                        geode::utils::file::openFolder(folderPath);
                    }
                }
            );
        });
    }

    void stopRecordingLocked(bool showPopup) {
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

        int width = 0;
        int height = 0;
        int fps = m_fps;
        int sampleRate = m_sampleRate > 0 ? m_sampleRate : 44100;

        {
            std::lock_guard<std::mutex> audioLock(m_audioMutex);
            if (m_audioStream.is_open()) m_audioStream.close();
        }

        {
            std::lock_guard<std::mutex> videoLock(m_videoMutex);
            if (m_videoStream.is_open()) m_videoStream.close();
            width = m_width;
            height = m_height;
            m_frameBuffer.clear();
            m_width = 0;
            m_height = 0;
        }

        auto videoFile = m_currentVideoFile;
        auto audioFile = m_currentAudioFile;
        auto mp4File = m_currentMp4File;
        auto saveDir = getRecordingsDir();

        log::info("Finished capturing. Converting to MP4: {}", mp4File.string());

        if (!showPopup) return;

        m_isConverting.store(true, std::memory_order_release);
        std::thread([this, videoFile, audioFile, mp4File, saveDir, width, height, fps, sampleRate]() {
            bool mp4Ok = false;

            if (width > 0 && height > 0) {
                std::string cmd = fmt::format(
                    "ffmpeg -y -f rawvideo -pixel_format rgb24 -video_size {}x{} -framerate {} -i \"{}\" "
                    "-f f32le -ar {} -ac 2 -i \"{}\" "
                    "-vf \"vflip\" -c:v libx264 -preset ultrafast -pix_fmt yuv420p -c:a aac -shortest \"{}\"",
                    width, height, fps, videoFile.string(),
                    sampleRate, audioFile.string(),
                    mp4File.string()
                );

                int result = std::system(cmd.c_str());
                if (result == 0 && std::filesystem::exists(mp4File)) {
                    mp4Ok = true;
                    std::error_code ec;
                    std::filesystem::remove(videoFile, ec);
                    std::filesystem::remove(audioFile, ec);
                } else {
                    log::warn("FFmpeg failed (exit code {}). Keeping raw files.", result);
                }
            }

            m_isConverting.store(false, std::memory_order_release);
            showSavedPopup(mp4Ok, mp4File, saveDir);
        }).detach();
    }
};

class $modify(RecorderPlayLayer, PlayLayer) {
    struct Fields {
        CCNode* m_recBar = nullptr;
        CCLabelBMFont* m_timeLabel = nullptr;
    };

    void setupRecordingBar() {
        auto* mod = Mod::get();
        if (!mod || !mod->getSettingValue<bool>("show-recording-bar")) {
            return;
        }
        if (!LevelRecorderManager::get().m_isRecording.load(std::memory_order_acquire)) {
            return;
        }

        auto winSize = CCDirector::sharedDirector()->getWinSize();

        auto* bar = CCNode::create();
        bar->setID("level-recorder-bar"_spr);
        bar->setContentSize({ 180.f, 28.f });
        bar->setPosition({ winSize.width / 2.f, winSize.height - 20.f });
        bar->setZOrder(999);

        auto* bg = CCScale9Sprite::create("square02b_001.png");
        bg->setContentSize(bar->getContentSize());
        bg->setColor({ 0, 0, 0 });
        bg->setOpacity(170);
        bg->setPosition(bar->getContentSize() / 2.f);
        bar->addChild(bg);

        auto* timeLabel = CCLabelBMFont::create("REC 00:00", "bigFont.fnt");
        timeLabel->setScale(0.42f);
        timeLabel->setPosition({ 62.f, 14.f });
        timeLabel->setColor({ 255, 90, 90 });
        bar->addChild(timeLabel);

        auto* stopSpr = ButtonSprite::create("Stop", "bigFont.fnt", "GJ_button_06.png", 0.65f);
        stopSpr->setScale(0.55f);
        auto* stopBtn = CCMenuItemSpriteExtra::create(
            stopSpr,
            this,
            menu_selector(RecorderPlayLayer::onStopRecordingBtn)
        );

        auto* menu = CCMenu::create();
        menu->setPosition({ 145.f, 14.f });
        menu->addChild(stopBtn);
        bar->addChild(menu);

        this->addChild(bar);
        m_fields->m_recBar = bar;
        m_fields->m_timeLabel = timeLabel;
    }

    void updateRecordingBar() {
        auto* mod = Mod::get();
        bool shouldShow = mod && mod->getSettingValue<bool>("show-recording-bar")
            && LevelRecorderManager::get().m_isRecording.load(std::memory_order_acquire);

        if (m_fields->m_recBar) {
            m_fields->m_recBar->setVisible(shouldShow);
        }
        if (shouldShow && m_fields->m_timeLabel) {
            auto text = fmt::format("REC {}", formatDuration(LevelRecorderManager::get().m_elapsedTime));
            m_fields->m_timeLabel->setString(text.c_str());
        }
    }

    void onStopRecordingBtn(CCObject*) {
        LevelRecorderManager::get().stopRecording(true);
        if (m_fields->m_recBar) {
            m_fields->m_recBar->setVisible(false);
        }
    }

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) {
            return false;
        }
        LevelRecorderManager::get().startRecording(level);
        this->setupRecordingBar();
        return true;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        LevelRecorderManager::get().captureFrame(dt);
        this->updateRecordingBar();
    }

    void onQuit() {
        LevelRecorderManager::get().stopRecording(true);
        PlayLayer::onQuit();
    }
};

class $modify(RecorderUILayer, UILayer) {
    void handleKeypress(cocos2d::enumKeyCodes key, bool down, double timestamp) {
        UILayer::handleKeypress(key, down, timestamp);

        if (!down || !LevelRecorderManager::get().m_isRecording.load(std::memory_order_acquire)) {
            return;
        }

        auto* mod = Mod::get();
        if (!mod) return;

        auto keyStr = mod->getSettingValue<std::string>("stop-keybind");
        if (keyStr.empty()) keyStr = "S";

        auto* dispatcher = CCDirector::sharedDirector()->getKeyboardDispatcher();
        if (!dispatcher) return;
        const char* pressedName = dispatcher->keyToString(key);
        if (pressedName && equalsIgnoreCaseAscii(pressedName, keyStr)) {
            LevelRecorderManager::get().stopRecording(true);
        }
    }
};
```[cite: 17]

### `mod.json`
```json
{
	"geode": "5.11.2",
	"gd": {
		"win": "2.2081",
		"android": "2.2081",
		"mac": "2.2081",
		"ios": "2.2081"
	},
	"id": "xpro2027.level-recorder",
	"name": "Level Recorder",
	"version": "v1.0.0",
	"developer": "Xpro2027",
	"icon": "icon.png",
	"description": "Automatically records gameplay when you open a level and converts it to MP4 in the mod data folder when you exit.",
	"settings": {
		"enabled": {
			"type": "bool",
			"name": "Enable Level Recorder",
			"description": "Turn automatic level recording on or off.",
			"default": true
		},
		"record-fps": {
			"type": "int",
			"name": "Target FPS",
			"description": "Frame rate for saved recordings.",
			"default": 60,
			"min": 15,
			"max": 120
		},
		"show-recording-bar": {
			"type": "bool",
			"name": "Show Recording Bar",
			"description": "Display a recording bar at the top of the screen with timer and Stop button.",
			"default": true
		},
		"stop-keybind": {
			"type": "keybind",
			"name": "Stop Recording Keybind",
			"description": "Press this key during gameplay to stop recording immediately.",
			"default": "S"
		}
	}
}
```[cite: 14]

---

**Summary:** Provided the full `src/main.cpp` with the 3-argument `UILayer::handleKeypress` override and a self-contained ASCII case-insensitive helper, paired with the `mod.json` manifest[cite: 14, 17].

**Special Tips:**
* If Geode v5.11.2's manifest validator still flags `"type": "keybind"` in `mod.json`, switch `"stop-keybind"` to `"type": "string"` with `"default": "S"` so the C++ `getSettingValue<std::string>` call compiles and loads without schema changes[cite: 14, 17].
* Keep `ffmpeg.exe` in your Windows `PATH` before testing a stop/quit so the background thread can mux the `.raw` and `.pcm` streams into `.mp4`[cite: 17].
