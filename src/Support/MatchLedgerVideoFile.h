#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

// An .mp4 made of finished pictures: H.264 through Windows' Media Foundation, on the graphics card's encoder where it
// has one. The pictures are encoded on a thread of the writer's own. Windows only.
namespace MatchLedger::VideoFile {

    struct Format {
        // Both even.
        int width = 0;
        int height = 0;
        int framesPerSecond = 0;
        std::uint32_t bitsPerSecond = 0;
    };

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
        static std::unique_ptr<Writer> Start(const std::filesystem::path& file, const Format& format);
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
