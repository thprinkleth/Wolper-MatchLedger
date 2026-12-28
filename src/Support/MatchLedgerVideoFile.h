#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <vector>

// An .mp4 made of finished pictures and their sound: H.264 and AAC through Windows' Media Foundation, the pictures on
// the graphics card's encoders where it has them. Both are encoded on threads of the writer's own. Windows only.
namespace MatchLedger::VideoFile {

    constexpr int SoundRate = 48000;

    struct Format {
        // Both even.
        int width = 0;
        int height = 0;
        int framesPerSecond = 0;
        std::uint32_t bitsPerSecond = 0;
        // 96,000, 128,000, 160,000 or 192,000, the rates of Windows' AAC encoder.
        std::uint32_t soundBitsPerSecond = 0;
    };

    // Asked for the samples of each picture in turn, left and right in turn, once the picture is there to be written.
    using NextSamples = std::function<void(std::span<std::int16_t> samples)>;
    // Makes what gives them, at the start and on the writer's thread, where it is asked and destroyed too.
    using OpenSound = std::function<NextSamples()>;

    enum class State : std::uint8_t {
        Writing,
        Done,
        Failed,
        Cancelled
    };

    // The file appears under its name only once it is whole: until then it is written beside it under another name,
    // which is deleted when the writing fails or is cancelled. Every call is the owner's, from one thread.
    class Writer {
    public:
        // Without openSound the file has no sound.
        static std::unique_ptr<Writer> Start(const std::filesystem::path& file, const Format& format, OpenSound openSound);
        // Cancels a file still being written.
        ~Writer();

        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;

        // Whether another picture can wait for the encoder. Without room, the owner holds its next picture back.
        bool HasRoom() const;
        // Room for one picture of the format's size as NV12: a byte of luma a pixel, then a pair of chroma for each two by
        // two of them, in BT.709 at studio range, the top row first.
        std::vector<std::uint8_t> TakeBuffer();
        void Add(std::vector<std::uint8_t> picture);
        // No more pictures: the file is finished and takes its name.
        void Finish();
        void Cancel();
        State CurrentState() const;
        int FramesWritten() const;

    private:
        struct Shared;
        explicit Writer(std::shared_ptr<Shared> shared);
        std::shared_ptr<Shared> shared_;
    };

} // namespace MatchLedger::VideoFile
