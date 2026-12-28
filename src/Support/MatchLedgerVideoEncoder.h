#pragma once

#include <windows.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "Support/MatchLedgerVideoFile.h"

namespace MatchLedger::VideoFile {

    // A sample of the content, as long as the frame. Null when Windows has no memory for it.
    Microsoft::WRL::ComPtr<IMFSample> SampleOf(std::span<const std::byte> content, int frame, int framesPerSecond);

    // One session of an H.264 encoder: the graphics card's, which has room for several at once, or Windows' own.
    class Encoder {
    public:
        struct Picture {
            // As Writer::TakeBuffer describes it.
            std::vector<std::uint8_t> content;
            int frame = 0;
            bool key = false;
        };

        // Waits for the next picture and lends it until it is asked again. Null after the last.
        using NextPicture = std::function<const Picture*()>;
        // Takes the encoded pictures, as many as were given and for the same frames in turn.
        using Encoded = std::function<void(Microsoft::WRL::ComPtr<IMFSample> sample)>;

        // Null where there is no such encoder, or no session left on it.
        static std::unique_ptr<Encoder> Open(const Format& format, int framesPerKey, bool hardware);
        ~Encoder();

        Encoder(const Encoder&) = delete;
        Encoder& operator=(const Encoder&) = delete;

        // Encodes all of them on the calling thread. False when the encoder gave up.
        bool Run(const NextPicture& next, const Encoded& encoded);
        // What it encodes to, whole from the first encoded picture on.
        Microsoft::WRL::ComPtr<IMFMediaType> Type() const;

    private:
        Encoder() = default;
        HRESULT Start(const Format& format, int framesPerKey);
        HRESULT Give(const Picture& picture);
        HRESULT TakeOne(const Encoded& encoded);
        HRESULT RunInTurn(const NextPicture& next, const Encoded& encoded);
        HRESULT RunByEvents(const NextPicture& next, const Encoded& encoded);

        Microsoft::WRL::ComPtr<IMFActivate> source_;
        Microsoft::WRL::ComPtr<IMFTransform> transform_;
        Microsoft::WRL::ComPtr<ICodecAPI> settings_;
        // Only an encoder that works beside its caller has these.
        Microsoft::WRL::ComPtr<IMFMediaEventGenerator> events_;
        int framesPerSecond_ = 0;
    };

} // namespace MatchLedger::VideoFile
