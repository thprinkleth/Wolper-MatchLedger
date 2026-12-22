#include "Support/MatchLedgerVideoFile.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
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
        // Pictures waiting for the encoder, each a few megabytes.
        constexpr std::size_t MostWaiting = 4;
        constexpr LONGLONG TicksPerSecond = 10'000'000;

        LONGLONG TimeOfFrame(int frame, int framesPerSecond) {
            return static_cast<LONGLONG>(frame) * TicksPerSecond / framesPerSecond;
        }

        // BT.709 at studio range, which players take a picture of this size to be in.
        void ToNv12(const std::uint8_t* bgra, int width, int height, std::uint8_t* out) {
            std::uint8_t* luma = out;
            std::uint8_t* chroma = out + static_cast<std::size_t>(width) * height;
            for (int y = 0; y < height; y += 2) {
                const std::uint8_t* rows[2] = {bgra + static_cast<std::size_t>(y) * width * 4, bgra + static_cast<std::size_t>(y + 1) * width * 4};
                std::uint8_t* lumaRows[2] = {luma + static_cast<std::size_t>(y) * width, luma + static_cast<std::size_t>(y + 1) * width};
                std::uint8_t* chromaRow = chroma + static_cast<std::size_t>(y / 2) * width;
                for (int x = 0; x < width; x += 2) {
                    int blue = 0;
                    int green = 0;
                    int red = 0;
                    for (int row = 0; row < 2; ++row) {
                        for (int column = 0; column < 2; ++column) {
                            const std::uint8_t* pixel = rows[row] + static_cast<std::size_t>(x + column) * 4;
                            lumaRows[row][x + column] = static_cast<std::uint8_t>(((47 * pixel[2] + 157 * pixel[1] + 16 * pixel[0] + 128) >> 8) + 16);
                            blue += pixel[0];
                            green += pixel[1];
                            red += pixel[2];
                        }
                    }

                    chromaRow[x] = static_cast<std::uint8_t>(((-26 * red - 86 * green + 112 * blue + 512) >> 10) + 128);
                    chromaRow[x + 1] = static_cast<std::uint8_t>(((112 * red - 102 * green - 10 * blue + 512) >> 10) + 128);
                }
            }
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

        // Media Foundation's writer for one file, with the graphics card's encoder when `hardware`.
        HRESULT OpenSink(const std::filesystem::path& path, const Format& format, bool hardware, ComPtr<IMFSinkWriter>& sink, DWORD& stream) {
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
            if (FAILED(result)) return result;
            return sink->BeginWriting();
        }

        HRESULT WritePicture(IMFSinkWriter* sink, DWORD stream, const Format& format, const std::vector<std::uint8_t>& picture, int frame) {
            const DWORD bytes = static_cast<DWORD>(format.width) * static_cast<DWORD>(format.height) * 3 / 2;
            ComPtr<IMFMediaBuffer> buffer;
            HRESULT result = MFCreateMemoryBuffer(bytes, &buffer);
            if (FAILED(result)) return result;
            BYTE* data = nullptr;
            result = buffer->Lock(&data, nullptr, nullptr);
            if (FAILED(result)) return result;
            ToNv12(picture.data(), format.width, format.height, data);
            buffer->Unlock();
            buffer->SetCurrentLength(bytes);

            ComPtr<IMFSample> sample;
            result = MFCreateSample(&sample);
            if (SUCCEEDED(result)) result = sample->AddBuffer(buffer.Get());
            const LONGLONG at = TimeOfFrame(frame, format.framesPerSecond);
            if (SUCCEEDED(result)) result = sample->SetSampleTime(at);
            if (SUCCEEDED(result)) result = sample->SetSampleDuration(TimeOfFrame(frame + 1, format.framesPerSecond) - at);
            if (SUCCEEDED(result)) result = sink->WriteSample(stream, sample.Get());
            return result;
        }

        // The pictures as they come, until the last or a cancel. True for a whole file.
        template<class SharedState>
        bool WriteAll(SharedState& shared, const std::filesystem::path& path) {
            ComPtr<IMFSinkWriter> sink;
            DWORD stream = 0;
            if (FAILED(OpenSink(path, shared.format, true, sink, stream))) {
                sink.Reset();
                DeleteFileW(path.c_str());
                if (FAILED(OpenSink(path, shared.format, false, sink, stream))) return false;
            }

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

                if (FAILED(WritePicture(sink.Get(), stream, shared.format, picture, frame))) return false;
                shared.written.store(frame + 1, std::memory_order_relaxed);
                std::lock_guard lock(shared.mutex);
                shared.spare.push_back(std::move(picture));
            }
            return SUCCEEDED(sink->Finalize());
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

    std::unique_ptr<Writer> Writer::Start(const std::filesystem::path& file, const Format& format) {
        if (format.width <= 0 || format.height <= 0 || format.width % 2 || format.height % 2 || format.framesPerSecond <= 0) return nullptr;
        auto shared = std::make_shared<Shared>();
        shared->file = file;
        shared->format = format;
        bool running = false;
        if (!LaunchPinnedWorker(running, [shared] { Run(*shared); }, THREAD_PRIORITY_BELOW_NORMAL)) return nullptr;
        return std::unique_ptr<Writer>(new Writer(std::move(shared)));
    }

    Writer::Writer(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

    Writer::~Writer() {
        if (CurrentState() == State::Writing) Cancel();
    }

    bool Writer::HasRoom() const {
        std::lock_guard lock(shared_->mutex);
        return shared_->waiting.size() < MostWaiting;
    }

    std::vector<std::uint8_t> Writer::TakeBuffer() {
        const std::size_t bytes = static_cast<std::size_t>(shared_->format.width) * static_cast<std::size_t>(shared_->format.height) * 4;
        std::vector<std::uint8_t> buffer;
        {
            std::lock_guard lock(shared_->mutex);
            if (!shared_->spare.empty()) {
                buffer = std::move(shared_->spare.back());
                shared_->spare.pop_back();
            }
        }

        buffer.resize(bytes);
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
