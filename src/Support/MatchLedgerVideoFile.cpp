#include "Support/MatchLedgerVideoFile.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>

#include "Support/MatchLedgerFileUtil.h"
#include "Support/MatchLedgerWorker.h"

namespace MatchLedger::VideoFile {
    using Microsoft::WRL::ComPtr;

    struct Writer::Shared {
        std::filesystem::path file;
        Format format;
        OpenSound openSound;
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<std::vector<std::uint8_t>> waiting;
        std::vector<std::vector<std::uint8_t>> spare;
        bool finishing = false;
        bool cancelled = false;
        std::atomic<State> state{State::Writing};
        std::atomic<int> written{0};
    };

    namespace {
        // Megabytes of pictures waiting for the encoder, or two pictures where one is larger.
        constexpr std::size_t MostWaitingBytes = 48 * 1024 * 1024;
        constexpr LONGLONG TicksPerSecond = 10'000'000;
        constexpr UINT32 SoundChannels = 2;

        std::size_t PictureBytes(const Format& format) {
            return static_cast<std::size_t>(format.width) * static_cast<std::size_t>(format.height) * 3 / 2;
        }

        LONGLONG TimeOfFrame(int frame, int framesPerSecond) {
            return static_cast<LONGLONG>(frame) * TicksPerSecond / framesPerSecond;
        }

        HRESULT SetVideoBasics(IMFMediaType* type, const GUID& subtype, const Format& format) {
            HRESULT result = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            if (SUCCEEDED(result)) result = type->SetGUID(MF_MT_SUBTYPE, subtype);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (SUCCEEDED(result)) result = MFSetAttributeSize(type, MF_MT_FRAME_SIZE, static_cast<UINT32>(format.width), static_cast<UINT32>(format.height));
            if (SUCCEEDED(result)) result = MFSetAttributeRatio(type, MF_MT_FRAME_RATE, static_cast<UINT32>(format.framesPerSecond), 1);
            if (SUCCEEDED(result)) result = MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            return result;
        }

        HRESULT SetSoundBasics(IMFMediaType* type, const GUID& subtype) {
            HRESULT result = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            if (SUCCEEDED(result)) result = type->SetGUID(MF_MT_SUBTYPE, subtype);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, SoundRate);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, SoundChannels);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            return result;
        }

        HRESULT AddSound(IMFSinkWriter* sink, std::uint32_t bitsPerSecond, DWORD& stream) {
            ComPtr<IMFMediaType> encoded;
            HRESULT result = MFCreateMediaType(&encoded);
            if (SUCCEEDED(result)) result = SetSoundBasics(encoded.Get(), MFAudioFormat_AAC);
            if (SUCCEEDED(result)) result = encoded->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bitsPerSecond / 8);
            if (SUCCEEDED(result)) result = sink->AddStream(encoded.Get(), &stream);
            if (FAILED(result)) return result;

            constexpr UINT32 FrameBytes = SoundChannels * sizeof(std::int16_t);
            ComPtr<IMFMediaType> samples;
            result = MFCreateMediaType(&samples);
            if (SUCCEEDED(result)) result = SetSoundBasics(samples.Get(), MFAudioFormat_PCM);
            if (SUCCEEDED(result)) result = samples->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, FrameBytes);
            if (SUCCEEDED(result)) result = samples->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, SoundRate * FrameBytes);
            if (SUCCEEDED(result)) result = sink->SetInputMediaType(stream, samples.Get(), nullptr);
            return result;
        }

        struct Sink {
            ComPtr<IMFSinkWriter> writer;
            DWORD pictures = 0;
            DWORD sound = 0;
        };

        // Media Foundation's writer for one file, with the graphics card's encoder when `hardware`.
        HRESULT OpenSink(const std::filesystem::path& path, const Format& format, bool withSound, bool hardware, Sink& opened) {
            auto& [sink, stream, sound] = opened;
            ComPtr<IMFAttributes> attributes;
            HRESULT result = MFCreateAttributes(&attributes, 3);
            if (FAILED(result)) return result;
            attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware ? TRUE : FALSE);
            // Pictures arrive as fast as they are drawn, not as a camera's do.
            attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
            // The file is written under a name that doesn't end in .mp4.
            attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
            result = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attributes.Get(), &sink);
            if (FAILED(result)) return result;

            ComPtr<IMFMediaType> encoded;
            result = MFCreateMediaType(&encoded);
            if (SUCCEEDED(result)) result = SetVideoBasics(encoded.Get(), MFVideoFormat_H264, format);
            if (SUCCEEDED(result)) result = encoded->SetUINT32(MF_MT_AVG_BITRATE, format.bitsPerSecond);
            if (SUCCEEDED(result)) result = encoded->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
            if (SUCCEEDED(result)) result = sink->AddStream(encoded.Get(), &stream);
            if (FAILED(result)) return result;

            ComPtr<IMFMediaType> pictures;
            result = MFCreateMediaType(&pictures);
            if (SUCCEEDED(result)) result = SetVideoBasics(pictures.Get(), MFVideoFormat_NV12, format);
            if (SUCCEEDED(result)) result = pictures->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(format.width));
            if (FAILED(result)) return result;

            // A key frame every two seconds, so a player can seek, and a steady rate, so the file's size can be told ahead.
            ComPtr<IMFAttributes> encoding;
            if (SUCCEEDED(MFCreateAttributes(&encoding, 3))) {
                encoding->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
                encoding->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, format.bitsPerSecond);
                encoding->SetUINT32(CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(format.framesPerSecond * 2));
            }

            result = sink->SetInputMediaType(stream, pictures.Get(), encoding.Get());
            // An encoder that takes none of these settings still encodes.
            if (FAILED(result)) result = sink->SetInputMediaType(stream, pictures.Get(), nullptr);
            if (SUCCEEDED(result) && withSound) result = AddSound(sink.Get(), format.soundBitsPerSecond, sound);
            if (FAILED(result)) return result;
            return sink->BeginWriting();
        }

        // A picture, or the sound that goes with it.
        HRESULT Write(IMFSinkWriter* sink, DWORD stream, std::span<const std::byte> content, int frame, int framesPerSecond) {
            const auto bytes = static_cast<DWORD>(content.size());
            ComPtr<IMFMediaBuffer> buffer;
            HRESULT result = MFCreateMemoryBuffer(bytes, &buffer);
            if (FAILED(result)) return result;
            BYTE* data = nullptr;
            result = buffer->Lock(&data, nullptr, nullptr);
            if (FAILED(result)) return result;
            std::memcpy(data, content.data(), bytes);
            buffer->Unlock();
            buffer->SetCurrentLength(bytes);

            ComPtr<IMFSample> sample;
            result = MFCreateSample(&sample);
            if (SUCCEEDED(result)) result = sample->AddBuffer(buffer.Get());
            const LONGLONG at = TimeOfFrame(frame, framesPerSecond);
            if (SUCCEEDED(result)) result = sample->SetSampleTime(at);
            if (SUCCEEDED(result)) result = sample->SetSampleDuration(TimeOfFrame(frame + 1, framesPerSecond) - at);
            if (SUCCEEDED(result)) result = sink->WriteSample(stream, sample.Get());
            return result;
        }

        // The pictures as they come, until the last or a cancel. True for a whole file.
        template<class SharedState>
        bool WriteAll(SharedState& shared, const std::filesystem::path& path) {
            const int rate = shared.format.framesPerSecond;
            const bool withSound = shared.openSound != nullptr;
            Sink sink;
            if (FAILED(OpenSink(path, shared.format, withSound, true, sink))) {
                sink = {};
                DeleteFileW(path.c_str());
                if (FAILED(OpenSink(path, shared.format, withSound, false, sink))) return false;
            }

            const NextSamples nextSamples = withSound ? shared.openSound() : NextSamples{};
            std::vector<std::int16_t> samples;
            for (int frame = 0;; ++frame) {
                std::vector<std::uint8_t> picture;
                {
                    std::unique_lock lock(shared.mutex);
                    shared.wake.wait(lock, [&shared] { return shared.cancelled || shared.finishing || !shared.waiting.empty(); });
                    if (shared.cancelled) return false;
                    if (shared.waiting.empty()) break;
                    picture = std::move(shared.waiting.front());
                    shared.waiting.pop_front();
                }

                if (FAILED(Write(sink.writer.Get(), sink.pictures, std::as_bytes(std::span(picture)), frame, rate))) return false;
                if (withSound) {
                    const auto samplesBefore = [rate](int picture) { return static_cast<std::size_t>(picture) * SoundRate / rate; };
                    samples.resize((samplesBefore(frame + 1) - samplesBefore(frame)) * SoundChannels);
                    nextSamples(samples);
                    if (FAILED(Write(sink.writer.Get(), sink.sound, std::as_bytes(std::span(samples)), frame, rate))) return false;
                }
                shared.written.store(frame + 1, std::memory_order_relaxed);
                std::lock_guard lock(shared.mutex);
                shared.spare.push_back(std::move(picture));
            }
            return SUCCEEDED(sink.writer->Finalize());
        }

        template<class SharedState>
        void Run(SharedState& shared) {
            const std::filesystem::path unfinished = FileUtil::TemporaryPath(shared.file);
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bool whole = false;
            if (SUCCEEDED(MFStartup(MF_VERSION))) {
                whole = WriteAll(shared, unfinished);
                MFShutdown();
            }
            if (SUCCEEDED(com)) CoUninitialize();

            bool cancelled = false;
            {
                std::lock_guard lock(shared.mutex);
                cancelled = shared.cancelled;
                shared.waiting.clear();
                shared.spare.clear();
            }

            if (whole && !cancelled && FileUtil::ReplaceFile(unfinished, shared.file)) {
                shared.state.store(State::Done, std::memory_order_release);
                return;
            }

            DeleteFileW(unfinished.c_str());
            shared.state.store(cancelled ? State::Cancelled : State::Failed, std::memory_order_release);
        }

    } // namespace

    std::unique_ptr<Writer> Writer::Start(const std::filesystem::path& file, const Format& format, OpenSound openSound) {
        if (format.width <= 0 || format.height <= 0 || format.width % 2 || format.height % 2 || format.framesPerSecond <= 0) return nullptr;
        auto shared = std::make_shared<Shared>();
        shared->file = file;
        shared->format = format;
        shared->openSound = std::move(openSound);
        bool running = false;
        if (!LaunchPinnedWorker(running, [shared] { Run(*shared); }, THREAD_PRIORITY_BELOW_NORMAL)) return nullptr;
        return std::unique_ptr<Writer>(new Writer(std::move(shared)));
    }

    Writer::Writer(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

    Writer::~Writer() {
        if (CurrentState() == State::Writing) Cancel();
    }

    bool Writer::HasRoom() const {
        const std::size_t most = (std::max)(std::size_t{2}, MostWaitingBytes / PictureBytes(shared_->format));
        std::lock_guard lock(shared_->mutex);
        return shared_->waiting.size() < most;
    }

    std::vector<std::uint8_t> Writer::TakeBuffer() {
        std::vector<std::uint8_t> buffer;
        {
            std::lock_guard lock(shared_->mutex);
            if (!shared_->spare.empty()) {
                buffer = std::move(shared_->spare.back());
                shared_->spare.pop_back();
            }
        }

        buffer.resize(PictureBytes(shared_->format));
        return buffer;
    }

    void Writer::Add(std::vector<std::uint8_t> picture) {
        {
            std::lock_guard lock(shared_->mutex);
            shared_->waiting.push_back(std::move(picture));
        }

        shared_->wake.notify_one();
    }

    void Writer::Finish() {
        {
            std::lock_guard lock(shared_->mutex);
            shared_->finishing = true;
        }

        shared_->wake.notify_one();
    }

    void Writer::Cancel() {
        {
            std::lock_guard lock(shared_->mutex);
            shared_->cancelled = true;
        }

        shared_->wake.notify_one();
    }

    State Writer::CurrentState() const {
        return shared_->state.load(std::memory_order_acquire);
    }

    int Writer::FramesWritten() const {
        return shared_->written.load(std::memory_order_relaxed);
    }

} // namespace MatchLedger::VideoFile
