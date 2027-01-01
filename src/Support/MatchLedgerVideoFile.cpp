#include "Support/MatchLedgerVideoFile.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "src/Platform/VideoEncoder.h"

#include "Support/MatchLedgerFileUtil.h"
#include "Support/MatchLedgerWorker.h"

namespace MatchLedger::VideoFile {
    using Microsoft::WRL::ComPtr;

    // The video is encoded in sections that each start with a key frame, by several encoders in turn. So they work at the
    // same time, and what they make follows on in the file as if one had made it.
    struct Writer::Shared {
        struct Waiting {
            Picture picture;
            int frame = 0;
        };

        std::filesystem::path file;
        Format format;
        OpenSound openSound;
        // Also how many pictures may wait, which is what keeps three encoders busy.
        int framesPerSection = 0;
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<Waiting> waiting;
        // What each encoder has made that isn't in the file yet.
        std::vector<std::deque<ComPtr<IMFSample>>> encoded;
        // The adapter the pictures are drawn on, where they may be textures.
        ComPtr<IDXGIAdapter> adapter;
        std::optional<bool> takesTextures;
        int added = 0;
        bool finishing = false;
        bool cancelled = false;
        bool failed = false;
        std::atomic<State> state{State::Writing};
        std::atomic<int> written{0};
    };

    namespace {
        // As many as the fastest graphics cards have work for.
        constexpr int MostEncoders = 3;
        constexpr UINT32 SoundChannels = 2;

        std::size_t PictureBytes(const Format& format) {
            return static_cast<std::size_t>(format.width) * static_cast<std::size_t>(format.height) * 3 / 2;
        }

        // Two seconds, so a player can seek, or less where the memory has no room for so many pictures.
        int FramesPerSection(const Format& format, IDXGIAdapter* adapter) {
            constexpr std::uint64_t ShareOfFreeMemory = 8;
            constexpr std::uint64_t ShareOfFreeCardMemory = 4;
            MEMORYSTATUSEX memory{.dwLength = sizeof(memory)};
            GlobalMemoryStatusEx(&memory);
            std::uint64_t bytes = memory.ullAvailPhys / ShareOfFreeMemory;
            ComPtr<IDXGIAdapter3> card;
            DXGI_QUERY_VIDEO_MEMORY_INFO cards{};
            if (adapter && SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&card))) && SUCCEEDED(card->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &cards))) bytes = (std::min)(bytes, (cards.Budget - (std::min)(cards.Budget, cards.CurrentUsage)) / ShareOfFreeCardMemory);
            const auto room = static_cast<int>((std::min)(bytes / PictureBytes(format), 1000ull));
            return std::clamp(room, format.framesPerSecond / 2, format.framesPerSecond * 2);
        }

        LONGLONG TimeOfFrame(int frame, int framesPerSecond) {
            return frame * VideoEncoder::TicksPerSecond / framesPerSecond;
        }

        LONGLONG LengthOfFrame(int frame, int framesPerSecond) {
            return TimeOfFrame(frame + 1, framesPerSecond) - TimeOfFrame(frame, framesPerSecond);
        }

        // Rows of bytes one after the other in memory, or further apart.
        struct Rows {
            const BYTE* first = nullptr;
            std::size_t pitch = 0;
            DWORD bytes = 0;
            DWORD count = 1;
        };

        // A sample of their content, as long as the frame. Null when Windows has no memory for it.
        ComPtr<IMFSample> SampleOf(const Rows& rows, int frame, int framesPerSecond) {
            const DWORD bytes = rows.bytes * rows.count;
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* data = nullptr;
            if (FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || FAILED(buffer->Lock(&data, nullptr, nullptr))) return nullptr;
            for (DWORD row = 0; row < rows.count; ++row)
                std::memcpy(data + static_cast<std::size_t>(row) * rows.bytes, rows.first + row * rows.pitch, rows.bytes);
            buffer->Unlock();
            buffer->SetCurrentLength(bytes);

            ComPtr<IMFSample> sample;
            if (FAILED(MFCreateSample(&sample)) || FAILED(sample->AddBuffer(buffer.Get()))) return nullptr;
            sample->SetSampleTime(TimeOfFrame(frame, framesPerSecond));
            sample->SetSampleDuration(LengthOfFrame(frame, framesPerSecond));
            return sample;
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

        // Media Foundation's writer for one file, its pictures encoded already and its sound not.
        HRESULT OpenSink(const std::filesystem::path& path, const Format& format, IMFMediaType* pictures, bool withSound, Sink& opened) {
            auto& [sink, stream, sound] = opened;
            ComPtr<IMFAttributes> attributes;
            HRESULT result = MFCreateAttributes(&attributes, 2);
            if (FAILED(result)) return result;
            // Pictures arrive as fast as they are drawn, not as a camera's do.
            attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
            // The file is written under a name that doesn't end in .mp4.
            attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
            result = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attributes.Get(), &sink);
            if (SUCCEEDED(result)) result = sink->AddStream(pictures, &stream);
            if (SUCCEEDED(result)) result = sink->SetInputMediaType(stream, pictures, nullptr);
            if (SUCCEEDED(result) && withSound) result = AddSound(sink.Get(), format.soundBitsPerSecond, sound);
            if (FAILED(result)) return result;
            return sink->BeginWriting();
        }

        // All of the first kind there is. With an adapter those that take its textures come first.
        std::vector<std::unique_ptr<VideoEncoder::Session>> OpenEncoders(const Format& format, int framesPerSection, IDXGIAdapter* adapter) {
            const VideoEncoder::Format pictures{format.width, format.height, format.framesPerSecond, format.bitsPerSecond, true};
            std::vector<std::unique_ptr<VideoEncoder::Session>> encoders;
            while (encoders.size() < MostEncoders) {
                auto encoder = VideoEncoder::Session::Open(pictures, framesPerSection, adapter);
                if (!encoder) break;
                encoders.push_back(std::move(encoder));
            }

            if (encoders.empty() && adapter) return OpenEncoders(format, framesPerSection, nullptr);

            // Windows' own takes the whole processor by itself.
            if (encoders.empty())
                if (auto encoder = VideoEncoder::Session::Open(pictures, framesPerSection, nullptr, false)) encoders.push_back(std::move(encoder));
            return encoders;
        }

        template<class SharedState>
        void Tell(SharedState& shared, bool SharedState::* what) {
            {
                std::lock_guard lock(shared.mutex);
                shared.*what = true;
            }

            shared.wake.notify_all();
        }

        // One encoder's sections, on a thread of its own.
        template<class SharedState>
        void EncodeSections(SharedState& shared, VideoEncoder::Session& encoder, std::size_t which) {
            using Waiting = typename SharedState::Waiting;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const Format& format = shared.format;
            int owed = 0;
            // The textures it was given, as opened on the encoder's device.
            std::unordered_map<void*, ComPtr<ID3D11Texture2D>> opened;
            const auto next = [&]() -> ComPtr<IMFSample> {
                Waiting taken;
                {
                    std::unique_lock lock(shared.mutex);
                    const auto mine = [&](const Waiting& each) { return static_cast<std::size_t>(each.frame / shared.framesPerSection) % shared.encoded.size() == which; };
                    auto found = shared.waiting.end();
                    shared.wake.wait(lock, [&] {
                        found = std::find_if(shared.waiting.begin(), shared.waiting.end(), mine);
                        return shared.cancelled || shared.failed || shared.finishing || found != shared.waiting.end();
                    });
                    if (shared.cancelled || shared.failed || found == shared.waiting.end()) return nullptr;
                    taken = std::move(*found);
                    shared.waiting.erase(found);
                }

                // One that no sample can be made of ends the encoding and stays owed, which fails the file.
                ++owed;
                const auto& [picture, frame] = taken;
                if (frame % shared.framesPerSection == 0) encoder.MakeNextKey();
                if (!picture.texture) return SampleOf(Rows{picture.rows, picture.rowPitch, static_cast<DWORD>(format.width), static_cast<DWORD>(format.height) * 3 / 2}, frame, format.framesPerSecond);
                auto& texture = opened[picture.texture];
                if (!texture && FAILED(encoder.Device()->OpenSharedResource(picture.texture, IID_PPV_ARGS(&texture)))) return nullptr;
                return VideoEncoder::SampleOf(texture.Get(), TimeOfFrame(frame, format.framesPerSecond), LengthOfFrame(frame, format.framesPerSecond), picture.owner);
            };
            const auto encoded = [&](ComPtr<IMFSample> sample) {
                --owed;
                {
                    std::lock_guard lock(shared.mutex);
                    shared.encoded[which].push_back(std::move(sample));
                }

                shared.wake.notify_all();
            };
            // The file would wait forever for a picture the encoder left out.
            if (!encoder.Run(next, encoded) || owed) Tell(shared, &SharedState::failed);
        }

        // Puts what the encoders make into the file in the pictures' order, each with its sound. True for a whole file.
        template<class SharedState>
        bool WriteFile(SharedState& shared, const VideoEncoder::Session& encoder, const std::filesystem::path& path) {
            const int rate = shared.format.framesPerSecond;
            const NextSamples nextSamples = shared.openSound ? shared.openSound() : NextSamples{};
            std::vector<std::int16_t> samples;
            Sink sink;
            for (int frame = 0;; ++frame) {
                ComPtr<IMFSample> picture;
                {
                    std::unique_lock lock(shared.mutex);
                    auto& encoded = shared.encoded[static_cast<std::size_t>(frame / shared.framesPerSection) % shared.encoded.size()];
                    shared.wake.wait(lock, [&] { return shared.cancelled || shared.failed || !encoded.empty() || (shared.finishing && frame == shared.added); });
                    if (shared.cancelled || shared.failed) return false;
                    if (encoded.empty()) break;
                    picture = std::move(encoded.front());
                    encoded.pop_front();
                }

                if (!sink.writer && FAILED(OpenSink(path, shared.format, encoder.Type().Get(), nextSamples != nullptr, sink))) return false;
                if (FAILED(sink.writer->WriteSample(sink.pictures, picture.Get()))) return false;
                if (nextSamples) {
                    const auto samplesBefore = [rate](int picture) { return static_cast<std::size_t>(picture) * SoundRate / rate; };
                    samples.resize((samplesBefore(frame + 1) - samplesBefore(frame)) * SoundChannels);
                    nextSamples(samples);
                    const Rows heard{.first = reinterpret_cast<const BYTE*>(samples.data()), .bytes = static_cast<DWORD>(samples.size() * sizeof(samples[0]))};
                    const auto sound = SampleOf(heard, frame, rate);
                    if (!sound || FAILED(sink.writer->WriteSample(sink.sound, sound.Get()))) return false;
                }
                shared.written.store(frame + 1, std::memory_order_relaxed);
            }
            return sink.writer && SUCCEEDED(sink.writer->Finalize());
        }

        template<class SharedState>
        bool WriteAll(SharedState& shared, const std::filesystem::path& path) {
            const auto encoders = OpenEncoders(shared.format, shared.framesPerSection, shared.adapter.Get());
            if (encoders.empty()) return false;
            {
                std::lock_guard lock(shared.mutex);
                shared.takesTextures = encoders.front()->Device() != nullptr;
                shared.encoded.resize(encoders.size());
            }

            std::vector<std::jthread> threads;
            for (std::size_t i = 0; i < encoders.size(); ++i)
                threads.emplace_back([&shared, &encoder = *encoders[i], i] { EncodeSections(shared, encoder, i); });
            const bool whole = WriteFile(shared, *encoders.front(), path);
            if (!whole) Tell(shared, &SharedState::failed);
            return whole;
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
                shared.encoded.clear();
            }

            if (whole && !cancelled && FileUtil::ReplaceFile(unfinished, shared.file)) {
                shared.state.store(State::Done, std::memory_order_release);
                return;
            }

            DeleteFileW(unfinished.c_str());
            shared.state.store(cancelled ? State::Cancelled : State::Failed, std::memory_order_release);
        }

    } // namespace

    std::unique_ptr<Writer> Writer::Start(const std::filesystem::path& file, const Format& format, OpenSound openSound, IDXGIAdapter* adapter) {
        if (format.width <= 0 || format.height <= 0 || format.width % 2 || format.height % 2 || format.framesPerSecond <= 0) return nullptr;
        auto shared = std::make_shared<Shared>();
        shared->file = file;
        shared->format = format;
        shared->openSound = std::move(openSound);
        shared->adapter = adapter;
        shared->framesPerSection = FramesPerSection(format, adapter);
        bool running = false;
        if (!LaunchPinnedWorker(running, [shared] { Run(*shared); }, THREAD_PRIORITY_BELOW_NORMAL)) return nullptr;
        return std::unique_ptr<Writer>(new Writer(std::move(shared)));
    }

    Writer::Writer(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

    Writer::~Writer() {
        if (CurrentState() == State::Writing) Cancel();
    }

    std::optional<bool> Writer::TakesTextures() const {
        std::lock_guard lock(shared_->mutex);
        return shared_->takesTextures;
    }

    bool Writer::HasRoom() const {
        // An encoder may keep the last pictures of a section to itself until its next one starts.
        const int mostUnwritten = shared_->framesPerSection * MostEncoders * 2;
        std::lock_guard lock(shared_->mutex);
        return static_cast<int>(shared_->waiting.size()) < shared_->framesPerSection && shared_->added - FramesWritten() < mostUnwritten;
    }

    void Writer::Add(Picture picture) {
        {
            std::lock_guard lock(shared_->mutex);
            shared_->waiting.push_back({std::move(picture), shared_->added++});
        }

        shared_->wake.notify_all();
    }

    void Writer::Finish() {
        Tell(*shared_, &Shared::finishing);
    }

    void Writer::Cancel() {
        Tell(*shared_, &Shared::cancelled);
    }

    State Writer::CurrentState() const {
        return shared_->state.load(std::memory_order_acquire);
    }

    int Writer::FramesWritten() const {
        return shared_->written.load(std::memory_order_relaxed);
    }

} // namespace MatchLedger::VideoFile
