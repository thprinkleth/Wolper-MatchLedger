#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

#include "Support/MatchLedgerVideoFile.h"

// Pictures on their way from the graphics card to a VideoFile::Writer: drawn into one target, turned into NV12 there, and
// handed over a frame or two later without waiting for them. Several can be drawn in one of the game's frames. Windows only.
namespace MatchLedger::VideoFile {

    class Frames {
    public:
        // Null where the graphics card has no room for them.
        static std::unique_ptr<Frames> Make(ID3D11Device* device, int width, int height);

        // As many as one of the game's frames may draw.
        int MostAtOnce() const;
        // A place for a picture that is still to be drawn, or -1. Kept for it until it is or StartOver. With `onCard`, the
        // same each time, the picture stays on the graphics card where that can share it.
        int Reserve(bool onCard);
        // Gives back the places of pictures that were never drawn, as when a frame the interface built was left out, and of
        // those whose reader let go of them.
        void StartOver();
        // A copy of a picture that its owner is about to draw over, for the interface to draw from later in this frame:
        // `which` counts up from 0 in each of the game's frames. Null when it can't be made.
        ID3D11ShaderResourceView* Hold(int which, ID3D11ShaderResourceView* picture);

        // The target takes the place of the one bound, until Keep turns what was drawn into it into this picture and puts
        // the other back. The renderer's other state is the caller's to set again.
        void Bind();
        void Keep(int place, int number);
        ID3D11ShaderResourceView* Newest() const;

        enum class Answer {
            None,    // No picture has been drawn that is not taken yet.
            Waiting, // The graphics card is still at it.
            Taken,
            Lost
        };

        // The picture with the lowest number, which may be read on any thread, and later than this object is there.
        Answer TakeNext(Picture& picture);
        // No picture is left to take.
        bool Empty() const;
        // As many wait to be drawn or taken as may.
        bool Full() const;

    private:
        struct Place {
            // One to be read from memory, or one that is shared: then the rest of these is there too.
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            void* shared = nullptr;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> luma;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> chroma;
            Microsoft::WRL::ComPtr<ID3D11Query> drawn;
            // The picture it holds, or one of the three below.
            int number = Free;
            // Set by the reader's thread as it lets go of the picture.
            std::atomic<bool> read{false};
        };

        struct Held {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
        };

        static constexpr int Free = -1;
        static constexpr int Reserved = -2;
        static constexpr int Taken = -3;

        Frames() = default;
        bool MakeObjects(ID3D11Device* device);
        std::shared_ptr<Place> MakePlace() const;
        std::shared_ptr<Place> MakeSharedPlace() const;
        void Convert(ID3D11RenderTargetView* into, ID3D11PixelShader* shader, int width, int height);
        Answer Take(Place& place, Picture& picture);

        Microsoft::WRL::ComPtr<ID3D11Device> device_;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> target_;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> targetOut_;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> targetView_;
        // For a picture read from memory: the luma with the chroma under it, as they lie there.
        Microsoft::WRL::ComPtr<ID3D11Texture2D> planes_;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> planesOut_;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> cover_;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> planesShader_;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> chromaShader_;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster_;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> savedTarget_;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> savedDepth_;
        // As many more as the readers hold on to.
        std::vector<std::shared_ptr<Place>> places_;
        std::vector<Held> held_;
        int width_ = 0;
        int height_ = 0;
        int mostAtOnce_ = 1;
        bool bound_ = false;
    };

} // namespace MatchLedger::VideoFile
