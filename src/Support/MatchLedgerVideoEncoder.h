#pragma once

#include <windows.h>
#include <d3d11.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wrl/client.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>

#include "Support/MatchLedgerVideoFile.h"

namespace MatchLedger::VideoFile {

    // Rows of bytes one after the other in memory, or further apart.
    struct Rows {
        const BYTE* first = nullptr;
        std::size_t pitch = 0;
        DWORD bytes = 0;
        DWORD count = 1;
    };

    // A sample of their content, as long as the frame. Null when Windows has no memory for it.
    Microsoft::WRL::ComPtr<IMFSample> SampleOf(const Rows& rows, int frame, int framesPerSecond);

    // One session of an H.264 encoder: the graphics card's, which has room for several at once, or Windows' own.
    class Encoder {
    public:
        struct Input {
            Picture picture;
            int frame = 0;
            bool key = false;
        };

        // Waits for the next picture. Empty after the last.
        using NextPicture = std::function<std::optional<Input>()>;
        // Takes the encoded pictures, as many as were given and for the same frames in turn.
        using Encoded = std::function<void(Microsoft::WRL::ComPtr<IMFSample> sample)>;

        // Null where there is no such encoder, or no session left on it. With an adapter, only one of its own that takes the
        // textures it shares.
        static std::unique_ptr<Encoder> Open(const Format& format, int framesPerKey, bool hardware, IDXGIAdapter* adapter = nullptr);
        ~Encoder();

        Encoder(const Encoder&) = delete;
        Encoder& operator=(const Encoder&) = delete;

        // Encodes all of them on the calling thread. False when the encoder gave up.
        bool Run(const NextPicture& next, const Encoded& encoded);
        bool TakesTextures() const;
        // What it encodes to, whole from the first encoded picture on.
        Microsoft::WRL::ComPtr<IMFMediaType> Type() const;

    private:
        Encoder() = default;
        HRESULT UseDevice(IDXGIAdapter* adapter, IMFAttributes* attributes);
        HRESULT Start(const Format& format, int framesPerKey, IDXGIAdapter* adapter);
        Microsoft::WRL::ComPtr<IMFSample> SampleOfTexture(const Input& input);
        HRESULT Give(const Input& input);
        HRESULT TakeOne(const Encoded& encoded);
        HRESULT RunInTurn(const NextPicture& next, const Encoded& encoded);
        HRESULT RunByEvents(const NextPicture& next, const Encoded& encoded);

        Microsoft::WRL::ComPtr<IMFActivate> source_;
        Microsoft::WRL::ComPtr<IMFTransform> transform_;
        Microsoft::WRL::ComPtr<ICodecAPI> settings_;
        // Only an encoder that works beside its caller has these.
        Microsoft::WRL::ComPtr<IMFMediaEventGenerator> events_;
        // For textures: a device of the encoder's own, and the ones it has opened there.
        Microsoft::WRL::ComPtr<ID3D11Device> device_;
        Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> manager_;
        std::unordered_map<void*, Microsoft::WRL::ComPtr<ID3D11Texture2D>> opened_;
        Format format_;
    };

} // namespace MatchLedger::VideoFile
