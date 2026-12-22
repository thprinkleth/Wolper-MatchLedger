#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <vector>

// Pictures on their way from the graphics card to a VideoFile::Writer: drawn into one target, turned into NV12 there, and
// read back a frame or two later without waiting for them. Several can be drawn in one of the game's frames. Windows only.
namespace MatchLedger::VideoFile {

    class Frames {
    public:
        // Null where the graphics card has no room for them.
        static std::unique_ptr<Frames> Make(ID3D11Device* device, int width, int height);

        // As many as one of the game's frames may draw.
        int MostAtOnce() const;
        // A place for a picture that is still to be drawn, or -1. Kept for it until it is or StartOver.
        int Reserve();
        // Gives back the places of pictures that were never drawn, as when a frame the interface built was left out.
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
            None,    // No picture has been drawn that is not read yet.
            Waiting, // The graphics card is still at it.
            Read,
            Lost
        };

        // The picture with the lowest number, into a buffer of its size, and its place is free again.
        Answer TakeNext(bool wait, std::vector<std::uint8_t>& picture);
        bool Empty() const;
        bool Full() const;

    private:
        struct Place {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            // The picture it holds, or one of the two below.
            int number = Free;
        };

        struct Held {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
        };

        static constexpr int Free = -1;
        static constexpr int Reserved = -2;

        Frames() = default;
        bool MakeObjects(ID3D11Device* device);
        Place* Oldest();

        Microsoft::WRL::ComPtr<ID3D11Device> device_;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> target_;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> targetOut_;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> targetView_;
        // The luma with the chroma under it, as they lie in memory.
        Microsoft::WRL::ComPtr<ID3D11Texture2D> planes_;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> planesOut_;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> cover_;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> convert_;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster_;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> savedTarget_;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> savedDepth_;
        std::vector<Place> places_;
        std::vector<Held> held_;
        int width_ = 0;
        int height_ = 0;
        int mostAtOnce_ = 1;
        bool bound_ = false;
    };

} // namespace MatchLedger::VideoFile
