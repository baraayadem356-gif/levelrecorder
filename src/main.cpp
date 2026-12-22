#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/UILayer.hpp>
#include <Geode/utils/file.hpp>
#include <fmod.hpp>
#include <filesystem>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <thread>
#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <cctype>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#endif

using namespace geode::prelude;

namespace {

std::string formatDuration(float seconds) {
    int total = std::max(0, static_cast<int>(seconds));
    return fmt::format("{:02}:{:02}", total / 60, total % 60);
}

bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

struct AudioChunk {
    std::vector<float> samples;
    int channels = 2;
};

#ifdef _WIN32
class MediaFoundationMp4Writer {
public:
    bool open(const std::filesystem::path& outPath, int width, int height, int fps, int sampleRate, int channels) {
        close();
        m_coInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        if (FAILED(MFStartup(MF_VERSION))) {
            return false;
        }
        m_mfStarted = true;

        IMFAttributes* attrs = nullptr;
        MFCreateAttributes(&attrs, 1);
        if (attrs) {
            attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        }

        HRESULT hr = MFCreateSinkWriterFromURL(outPath.wstring().c_str(), nullptr, attrs, &m_writer);
        if (attrs) attrs->Release();
        if (FAILED(hr) || !m_writer) return false;

        m_width = width;
        m_height = height;
        m_fps = fps;
        m_sampleRate = sampleRate;
        m_channels = channels;
        m_frameDuration = 10'000'000LL / std::max(1, fps);

        // Video output (H.264)
        IMFMediaType* videoOut = nullptr;
        MFCreateMediaType(&videoOut);
        videoOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        videoOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        uint64_t bitrate = static_cast<uint64_t>(width) * height * fps / 16;
        bitrate = std::clamp<uint64_t>(bitrate, 1'500'000ULL, 25'000'000ULL);
        videoOut->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate));
        MFSetAttributeSize(videoOut, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(videoOut, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(videoOut, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        videoOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        hr = m_writer->AddStream(videoOut, &m_videoStream);
        videoOut->Release();
        if (FAILED(hr)) return false;

        // Video input (RGB32 / BGRA)
        IMFMediaType* videoIn = nullptr;
        MFCreateMediaType(&videoIn);
        videoIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        videoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        MFSetAttributeSize(videoIn, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(videoIn, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(videoIn, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = m_writer->SetInputMediaType(m_videoStream, videoIn, nullptr);
        videoIn->Release();
        if (FAILED(hr)) return false;

        // Audio output (AAC)
        IMFMediaType* audioOut = nullptr;
        MFCreateMediaType(&audioOut);
        audioOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        audioOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        audioOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
        audioOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
        audioOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 128000 / 8);
        if (SUCCEEDED(m_writer->AddStream(audioOut, &m_audioStream))) {
            IMFMediaType* audioIn = nullptr;
            MFCreateMediaType(&audioIn);
            audioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            audioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
            audioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
            audioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
            audioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, channels * 4);
            audioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sampleRate * channels * 4);
            m_hasAudio = SUCCEEDED(m_writer->SetInputMediaType(m_audioStream, audioIn, nullptr));
            audioIn->Release();
        }
        audioOut->Release();

        if (FAILED(m_writer->BeginWriting())) return false;
        m_open = true;
        return true;
    }

    void writeRgbFrame(const uint8_t* rgb, bool flipVertical) {
        if (!m_open || !m_writer) return;

        const DWORD rowBytes = static_cast<DWORD>(m_width) * 4;
        const DWORD totalBytes = rowBytes * static_cast<DWORD>(m_height);

        IMFMediaBuffer* buffer = nullptr;
        if (FAILED(MFCreateMemoryBuffer(totalBytes, &buffer))) return;

        BYTE* dst = nullptr;
        if (SUCCEEDED(buffer->Lock(&dst, nullptr, nullptr))) {
            for (int y = 0; y < m_height; ++y) {
                const int srcY = flipVertical ? (m_height - 1 - y) : y;
                const uint8_t* srcRow = rgb + static_cast<size_t>(srcY) * m_width * 3;
                BYTE* dstRow = dst + static_cast<size_t>(y) * rowBytes;
                for (int x = 0; x < m_width; ++x) {
                    const size_t s = static_cast<size_t>(x) * 3;
                    const size_t d = static_cast<size_t>(x) * 4;
                    dstRow[d + 0] = srcRow[s + 2]; // B
                    dstRow[d + 1] = srcRow[s + 1]; // G
                    dstRow[d + 2] = srcRow[s + 0]; // R
                    dstRow[d + 3] = 255;           // A
                }
            }
            buffer->Unlock();
        }
        buffer->SetCurrentLength(totalBytes);

        IMFSample* sample = nullptr;
        if (SUCCEEDED(MFCreateSample(&sample))) {
            sample->AddBuffer(buffer);
            sample->SetSampleTime(m_videoPts);
            sample->SetSampleDuration(m_frameDuration);
            m_writer->WriteSample(m_videoStream, sample);
            sample->Release();
        }
        buffer->Release();
        m_videoPts += m_frameDuration;
    }

    void writeAudioFloat(const float* samples, size_t count, int channels) {
        if (!m_open || !m_hasAudio || !m_writer || count == 0) return;

        const DWORD bytes = static_cast<DWORD>(count * sizeof(float));
        IMFMediaBuffer* buffer = nullptr;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buffer))) return;

        BYTE* dst = nullptr;
        if (SUCCEEDED(buffer->Lock(&dst, nullptr, nullptr))) {
            std::memcpy(dst, samples, bytes);
            buffer->Unlock();
        }
        buffer->SetCurrentLength(bytes);

        LONGLONG frames = static_cast<LONGLONG>(count / std::max(1, channels));
        LONGLONG duration = (frames * 10'000'000LL) / std::max(1, m_sampleRate);

        IMFSample* sample = nullptr;
        if (SUCCEEDED(MFCreateSample(&sample))) {
            sample->AddBuffer(buffer);
            sample->SetSampleTime(m_audioPts);
            sample->SetSampleDuration(duration);
            m_writer->WriteSample(m_audioStream, sample);
            sample->Release();
        }
        buffer->Release();
        m_audioPts += duration;
    }

    bool close() {
        bool ok = m_open;
        if (m_writer) {
            if (m_open) {
                ok = SUCCEEDED(m_writer->Finalize());
            }
            m_writer->Release();
            m_writer = nullptr;
        }
        m_open = false;
        m_hasAudio = false;
        m_videoPts = 0;
        m_audioPts = 0;
        if (m_mfStarted) {
            MFShutdown();
            m_mfStarted = false;
        }
        if (m_coInit) {
            CoUninitialize();
            m_coInit = false;
        }
        return ok;
    }

    ~MediaFoundationMp4Writer() { close(); }

private:
    IMFSinkWriter* m_writer = nullptr;
    DWORD m_videoStream = 0;
    DWORD m_audioStream = 1;
    int m_width = 0, m_height = 0, m_fps = 60, m_sampleRate = 44100, m_channels = 2;
    LONGLONG m_frameDuration = 0, m_videoPts = 0, m_audioPts = 0;
    bool m_hasAudio = false, m_open = false, m_mfStarted = false, m_coInit = false;
};
#endif

struct CachedSettings {
    bool enabled = true;
    bool showRecordingBar = true;
    bool flipVertical = false;
    int fps = 30;
    std::string stopKeybind = "S";

    // Bar position offset (in Cocos2d units from top-center default)
    float barOffsetX = 0.0f;
    float barOffsetY = 0.0f;

    // Optional chunk/region capture (in OpenGL pixel coordinates)
    bool recordRegionEnabled = false;
    int regionX = 0;
    int regionY = 0;
    int regionWidth = 1280;
    int regionHeight = 720;

    std::chrono::steady_clock::time_point lastRefresh{};

    void refreshIfNeeded(bool force = false) {
        auto now = std::chrono::steady_clock::now();
        if (!force && (now - lastRefresh) < std::chrono::seconds(1)) {
            return;
        }
        lastRefresh = now;
        auto* mod = Mod::get();
        if (!mod) return;

        enabled = mod->getSettingValue<bool>("enabled");
        showRecordingBar = mod->getSettingValue<bool>("show-recording-bar");
        fps = std::clamp(static_cast<int>(mod->getSettingValue<int64_t>("record-fps")), 15, 60);
        if (mod->hasSetting("flip-vertical")) {
            flipVertical = mod->getSettingValue<bool>("flip-vertical");
        }
        if (mod->hasSetting("stop-keybind")) {
            auto val = mod->getSettingValue<std::string>("stop-keybind");
            if (!val.empty()) stopKeybind = std::move(val);
        }

        if (mod->hasSetting("bar-offset-x")) {
            barOffsetX = static_cast<float>(mod->getSettingValue<double>("bar-offset-x"));
        }
        if (mod->hasSetting("bar-offset-y")) {
            barOffsetY = static_cast<float>(mod->getSettingValue<double>("bar-offset-y"));
        }

        if (mod->hasSetting("record-region-enabled")) {
            recordRegionEnabled = mod->getSettingValue<bool>("record-region-enabled");
        }
        if (mod->hasSetting("record-region-x")) {
            regionX = std::max(0, static_cast<int>(mod->getSettingValue<int64_t>("record-region-x")));
        }
        if (mod->hasSetting("record-region-y")) {
            regionY = std::max(0, static_cast<int>(mod->getSettingValue<int64_t>("record-region-y")));
        }
        if (mod->hasSetting("record-region-width")) {
            regionWidth = std::max(2, static_cast<int>(mod->getSettingValue<int64_t>("record-region-width")));
        }
        if (mod->hasSetting("record-region-height")) {
            regionHeight = std::max(2, static_cast<int>(mod->getSettingValue<int64_t>("record-region-height")));
        }
    }
};

} // namespace

class LevelRecorderManager {
public:
    std::atomic<bool> m_isRecording{false};
    std::atomic<bool> m_isConverting{false};
    std::filesystem::path m_currentMp4File;

    float m_accumulator = 0.0f;
    float m_elapsedTime = 0.0f;
    int m_captureX = 0;
    int m_captureY = 0;
    int m_width = 0;
    int m_height = 0;
    int m_fps = 30;
    int m_sampleRate = 44100;
    int m_channels = 2;

    CachedSettings m_settings;

    // Reusable buffer pool to avoid per-frame allocations
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<std::vector<uint8_t>> m_videoQueue;
    std::deque<std::vector<uint8_t>> m_freeBuffers;
    std::deque<AudioChunk> m_audioQueue;
    std::deque<AudioChunk> m_freeAudioChunks;
    std::atomic<bool> m_writerStop{false};
    std::thread m_writerThread;

    // FMOD capture state
    FMOD::ChannelGroup* m_masterGroup = nullptr;
    FMOD::DSP* m_audioDsp = nullptr;
    std::mutex m_fmodMutex;
    std::mutex m_lifecycleMutex;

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
        FMOD_DSP_STATE*,
        float* inbuffer,
        float* outbuffer,
        unsigned int length,
        int inchannels,
        int* outchannels
    ) {
        if (!inbuffer || !outbuffer || length == 0 || inchannels <= 0) {
            return FMOD_OK;
        }

        int channelsToCopy = inchannels;
        if (outchannels && *outchannels > 0) {
            channelsToCopy = std::min(inchannels, *outchannels);
        }

        auto& self = LevelRecorderManager::get();
        if (self.m_isRecording.load(std::memory_order_acquire)) {
            const size_t sampleCount = static_cast<size_t>(length) * static_cast<size_t>(inchannels);
            std::unique_lock<std::mutex> lock(self.m_queueMutex, std::try_to_lock);
            if (lock.owns_lock() && self.m_audioQueue.size() < 128) {
                AudioChunk chunk;
                if (!self.m_freeAudioChunks.empty()) {
                    chunk = std::move(self.m_freeAudioChunks.front());
                    self.m_freeAudioChunks.pop_front();
                }
                chunk.channels = inchannels;
                chunk.samples.resize(sampleCount);
                std::memcpy(chunk.samples.data(), inbuffer, sampleCount * sizeof(float));
                self.m_audioQueue.push_back(std::move(chunk));
                self.m_queueCv.notify_one();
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

        m_settings.refreshIfNeeded(true);
        if (!m_settings.enabled) {
            return;
        }

        if (m_isRecording.load(std::memory_order_acquire)) {
            stopRecordingLocked(false);
        }

        auto saveDir = getRecordingsDir();
        std::error_code ec;
        std::filesystem::create_directories(saveDir, ec);

        int levelId = level ? level->m_levelID : 0;
        m_currentMp4File = saveDir / fmt::format("level_{}_{}.mp4", levelId, getTimestamp());

        auto* glView = CCEGLView::get();
        if (!glView) return;

        auto frameSize = glView->getFrameSize();
        int fullWidth = static_cast<int>(frameSize.width) & ~1;
        int fullHeight = static_cast<int>(frameSize.height) & ~1;
        if (fullWidth <= 0 || fullHeight <= 0) return;

        int capX = 0;
        int capY = 0;
        int width = fullWidth;
        int height = fullHeight;

        if (m_settings.recordRegionEnabled) {
            capX = std::clamp(m_settings.regionX, 0, std::max(0, fullWidth - 2));
            capY = std::clamp(m_settings.regionY, 0, std::max(0, fullHeight - 2));
            width = std::min(m_settings.regionWidth, fullWidth - capX) & ~1;
            height = std::min(m_settings.regionHeight, fullHeight - capY) & ~1;
            if (width <= 0 || height <= 0) {
                capX = 0;
                capY = 0;
                width = fullWidth;
                height = fullHeight;
            }
        }

        m_captureX = capX;
        m_captureY = capY;
        m_width = width;
        m_height = height;
        m_fps = m_settings.fps;

        const size_t frameBytes = static_cast<size_t>(width) * height * 3;
        {
            std::lock_guard<std::mutex> ql(m_queueMutex);
            m_videoQueue.clear();
            m_freeBuffers.clear();
            m_audioQueue.clear();
            m_freeAudioChunks.clear();
            for (int i = 0; i < 4; ++i) {
                m_freeBuffers.emplace_back(frameBytes);
            }
        }

        m_sampleRate = 44100;
        m_channels = 2;

        auto* audioEngine = FMODAudioEngine::sharedEngine();
        auto* fmodSystem = audioEngine ? audioEngine->m_system : nullptr;
        if (fmodSystem) {
            int speakerModeChannels = 2;
            fmodSystem->getSoftwareFormat(&m_sampleRate, nullptr, &speakerModeChannels);
            m_channels = std::clamp(speakerModeChannels, 1, 2);
        }

        m_writerStop.store(false, std::memory_order_release);
        m_isConverting.store(true, std::memory_order_release);

        auto outPath = m_currentMp4File;
        int w = m_width, h = m_height, fps = m_fps, sr = m_sampleRate, ch = m_channels;
        bool flipVertical = m_settings.flipVertical;
        m_writerThread = std::thread([this, outPath, w, h, fps, sr, ch, flipVertical]() {
            bool ok = false;
#ifdef _WIN32
            MediaFoundationMp4Writer writer;
            if (writer.open(outPath, w, h, fps, sr, ch)) {
                while (true) {
                    std::vector<uint8_t> frame;
                    std::vector<AudioChunk> audios;
                    {
                        std::unique_lock<std::mutex> lk(m_queueMutex);
                        m_queueCv.wait(lk, [this] {
                            return m_writerStop.load(std::memory_order_acquire)
                                || !m_videoQueue.empty()
                                || !m_audioQueue.empty();
                        });
                        if (!m_videoQueue.empty()) {
                            frame = std::move(m_videoQueue.front());
                            m_videoQueue.pop_front();
                        }
                        while (!m_audioQueue.empty()) {
                            audios.push_back(std::move(m_audioQueue.front()));
                            m_audioQueue.pop_front();
                        }
                        if (m_writerStop.load(std::memory_order_acquire)
                            && m_videoQueue.empty()
                            && m_audioQueue.empty()) {
                            break;
                        }
                    }
                    if (!frame.empty()) {
                        writer.writeRgbFrame(frame.data(), flipVertical);
                        std::lock_guard<std::mutex> lk(m_queueMutex);
                        if (m_freeBuffers.size() < 6) {
                            m_freeBuffers.push_back(std::move(frame));
                        }
                    }
                    for (auto& a : audios) {
                        writer.writeAudioFloat(a.samples.data(), a.samples.size(), a.channels);
                        std::lock_guard<std::mutex> lk(m_queueMutex);
                        if (m_freeAudioChunks.size() < 64) {
                            m_freeAudioChunks.push_back(std::move(a));
                        }
                    }
                }
                ok = writer.close();
            }
#else
            (void)outPath; (void)w; (void)h; (void)fps; (void)sr; (void)ch; (void)flipVertical;
#endif
            m_isConverting.store(false, std::memory_order_release);
            if (ok) {
                log::info("Saved MP4: {}", outPath.string());
            }
        });

        if (fmodSystem) {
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
                        std::lock_guard<std::mutex> fl(m_fmodMutex);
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
    }

    void captureFrame(float dt) {
        if (!m_isRecording.load(std::memory_order_acquire)) return;

        m_elapsedTime += dt;
        const float targetDt = 1.0f / static_cast<float>(std::max(1, m_fps));
        m_accumulator += dt;
        if (m_accumulator < targetDt) return;
        m_accumulator = std::min(m_accumulator - targetDt, targetDt);

        std::vector<uint8_t> buf;
        {
            std::lock_guard<std::mutex> lk(m_queueMutex);
            if (m_videoQueue.size() >= static_cast<size_t>(std::max(2, m_fps / 2))) {
                return;
            }
            if (!m_freeBuffers.empty()) {
                buf = std::move(m_freeBuffers.front());
                m_freeBuffers.pop_front();
            }
        }

        const size_t expectedBytes = static_cast<size_t>(m_width) * m_height * 3;
        if (buf.size() != expectedBytes) {
            buf.resize(expectedBytes);
        }

        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(m_captureX, m_captureY, m_width, m_height, GL_RGB, GL_UNSIGNED_BYTE, buf.data());

        {
            std::lock_guard<std::mutex> lk(m_queueMutex);
            m_videoQueue.push_back(std::move(buf));
        }
        m_queueCv.notify_one();
    }

    void stopRecording(bool showPopup = true) {
        std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
        stopRecordingLocked(showPopup);
    }

private:
    void stopRecordingLocked(bool showPopup) {
        if (!m_isRecording.exchange(false, std::memory_order_acq_rel)) return;

        FMOD::ChannelGroup* masterGroup = nullptr;
        FMOD::DSP* audioDsp = nullptr;
        {
            std::lock_guard<std::mutex> fl(m_fmodMutex);
            masterGroup = m_masterGroup;
            audioDsp = m_audioDsp;
            m_masterGroup = nullptr;
            m_audioDsp = nullptr;
        }

        auto* audioEngine = FMODAudioEngine::sharedEngine();
        auto* fmodSystem = audioEngine ? audioEngine->m_system : nullptr;
        if (fmodSystem && masterGroup && audioDsp) masterGroup->removeDSP(audioDsp);
        if (fmodSystem && audioDsp) audioDsp->release();

        m_writerStop.store(true, std::memory_order_release);
        m_queueCv.notify_all();
        if (m_writerThread.joinable()) {
            m_writerThread.join();
        }

        auto outPath = m_currentMp4File;
        auto saveDir = getRecordingsDir();
        if (showPopup) {
            bool exists = std::filesystem::exists(outPath);
            Loader::get()->queueInMainThread([exists, outPath, saveDir]() {
                geode::createQuickPopup(
                    exists ? "Recording Saved (MP4)" : "Recording Failed",
                    exists
                        ? fmt::format("Saved to:\n<cg>{}</c>", outPath.filename().string())
                        : "Could not finalize MP4 automatically.",
                    "Close",
                    "Open Save Folder",
                    [saveDir](auto*, bool btn2) {
                        if (btn2) geode::utils::file::openFolder(saveDir);
                    }
                );
            });
        }
    }
};

class $modify(RecorderPlayLayer, PlayLayer) {
    struct Fields {
        CCNode* m_recBar = nullptr;
        CCLabelBMFont* m_timeLabel = nullptr;
        int m_lastSecond = -1;
    };

    void setupRecordingBar() {
        auto& mgr = LevelRecorderManager::get();
        mgr.m_settings.refreshIfNeeded(true);
        if (!mgr.m_settings.showRecordingBar) return;
        if (!mgr.m_isRecording.load(std::memory_order_acquire)) return;

        auto winSize = CCDirector::sharedDirector()->getWinSize();

        auto* bar = CCNode::create();
        bar->setID("level-recorder-bar"_spr);
        bar->setContentSize({ 180.f, 28.f });
        // Brought slightly down from -20.f to -42.f, plus user-configurable offset
        bar->setPosition({
            winSize.width / 2.f + mgr.m_settings.barOffsetX,
            winSize.height - 42.f + mgr.m_settings.barOffsetY
        });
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
            stopSpr, this, menu_selector(RecorderPlayLayer::onStopRecordingBtn)
        );

        auto* menu = CCMenu::create();
        menu->setPosition({ 145.f, 14.f });
        menu->addChild(stopBtn);
        bar->addChild(menu);

        this->addChild(bar);
        m_fields->m_recBar = bar;
        m_fields->m_timeLabel = timeLabel;
        m_fields->m_lastSecond = 0;
    }

    void updateRecordingBar() {
        auto& mgr = LevelRecorderManager::get();
        mgr.m_settings.refreshIfNeeded(false);

        bool recording = mgr.m_isRecording.load(std::memory_order_acquire);
        bool shouldShow = mgr.m_settings.showRecordingBar && recording;

        if (m_fields->m_recBar) {
            if (m_fields->m_recBar->isVisible() != shouldShow) {
                m_fields->m_recBar->setVisible(shouldShow);
            }
            if (shouldShow) {
                auto winSize = CCDirector::sharedDirector()->getWinSize();
                m_fields->m_recBar->setPosition({
                    winSize.width / 2.f + mgr.m_settings.barOffsetX,
                    winSize.height - 42.f + mgr.m_settings.barOffsetY
                });
            }
        }
        if (shouldShow && m_fields->m_timeLabel) {
            int sec = static_cast<int>(mgr.m_elapsedTime);
            if (sec != m_fields->m_lastSecond) {
                m_fields->m_lastSecond = sec;
                auto text = fmt::format("REC {}", formatDuration(mgr.m_elapsedTime));
                m_fields->m_timeLabel->setString(text.c_str());
            }
        }
    }

    void onStopRecordingBtn(CCObject*) {
        LevelRecorderManager::get().stopRecording(true);
        if (m_fields->m_recBar) m_fields->m_recBar->setVisible(false);
    }

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
        LevelRecorderManager::get().startRecording(level);
        this->setupRecordingBar();
        return true;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        auto& mgr = LevelRecorderManager::get();
        if (!mgr.m_isRecording.load(std::memory_order_acquire)) return;
        mgr.captureFrame(dt);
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

        auto& mgr = LevelRecorderManager::get();
        if (!down || !mgr.m_isRecording.load(std::memory_order_acquire)) return;

        mgr.m_settings.refreshIfNeeded(false);

        auto* dispatcher = CCDirector::sharedDirector()->getKeyboardDispatcher();
        if (!dispatcher) return;
        const char* pressedName = dispatcher->keyToString(key);
        if (pressedName && equalsIgnoreCaseAscii(pressedName, mgr.m_settings.stopKeybind)) {
            mgr.stopRecording(true);
        }
    }
};
