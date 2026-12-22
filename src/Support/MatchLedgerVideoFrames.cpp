#include "Support/MatchLedgerVideoFrames.h"

#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace MatchLedger::VideoFile {
    using Microsoft::WRL::ComPtr;

    namespace {
        constexpr char Shaders[] = R"(
Texture2D<float4> picture : register(t0);
float4 Cover(uint vertex : SV_VertexID) : SV_Position {
    const float2 at = float2((vertex << 1) & 2, vertex & 2);
    return float4(at.x * 2 - 1, 1 - at.y * 2, 0, 1);
}
// BT.709 at studio range, which players take a picture of this size to be in.
static const float3 Luma = float3(0.2126, 0.7152, 0.0722);
float4 Convert(float4 position : SV_Position) : SV_Target {
    uint width, height;
    picture.GetDimensions(width, height);
    const uint2 at = uint2(position.xy);
    if (at.y < height) return (16 + 219 * dot(picture.Load(int3(at, 0)).rgb, Luma)) / 255;
    const int2 corner = int2(at.x & ~1u, (at.y - height) * 2);
    const float3 mean = 0.25 * (picture.Load(int3(corner, 0)).rgb + picture.Load(int3(corner + int2(1, 0), 0)).rgb + picture.Load(int3(corner + int2(0, 1), 0)).rgb + picture.Load(int3(corner + int2(1, 1), 0)).rgb);
    const float luma = dot(mean, Luma);
    return (128 + 224 * ((at.x & 1) ? (mean.r - luma) / 1.5748 : (mean.b - luma) / 1.8556)) / 255;
}
)";

        ComPtr<ID3DBlob> Compiled(const char* entry, const char* target) {
            ComPtr<ID3DBlob> code;
            return SUCCEEDED(D3DCompile(Shaders, sizeof(Shaders) - 1, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr)) ? code : nullptr;
        }

        D3D11_TEXTURE2D_DESC Picture(int width, int height, DXGI_FORMAT format) {
            D3D11_TEXTURE2D_DESC description{};
            description.Width = static_cast<UINT>(width);
            description.Height = static_cast<UINT>(height);
            description.MipLevels = 1;
            description.ArraySize = 1;
            description.Format = format;
            description.SampleDesc.Count = 1;
            description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            return description;
        }

    } // namespace

    std::unique_ptr<Frames> Frames::Make(ID3D11Device* device, int width, int height) {
        // At 1080p, and fewer the larger they are: each takes its share of the graphics card's memory.
        constexpr int AtOnce = 12;
        constexpr int FewestAtOnce = 2;
        constexpr int UsualPixels = 1920 * 1080;
        std::unique_ptr<Frames> frames(new Frames());
        frames->width_ = width;
        frames->height_ = height;
        frames->mostAtOnce_ = std::clamp(static_cast<int>(static_cast<long long>(AtOnce) * UsualPixels / (static_cast<long long>(width) * height)), FewestAtOnce, AtOnce);
        if (!frames->MakeObjects(device)) return nullptr;
        return frames;
    }

    bool Frames::MakeObjects(ID3D11Device* device) {
        device_ = device;
        device->GetImmediateContext(&context_);
        const auto target = Picture(width_, height_, DXGI_FORMAT_R8G8B8A8_UNORM);
        if (FAILED(device->CreateTexture2D(&target, nullptr, &target_)) || FAILED(device->CreateRenderTargetView(target_.Get(), nullptr, &targetOut_)) || FAILED(device->CreateShaderResourceView(target_.Get(), nullptr, &targetView_))) return false;
        auto planes = Picture(width_, height_ * 3 / 2, DXGI_FORMAT_R8_UNORM);
        if (FAILED(device->CreateTexture2D(&planes, nullptr, &planes_)) || FAILED(device->CreateRenderTargetView(planes_.Get(), nullptr, &planesOut_))) return false;

        planes.Usage = D3D11_USAGE_STAGING;
        planes.BindFlags = 0;
        planes.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        // One frame's pictures are read back while the next frame's are drawn.
        places_.resize(static_cast<std::size_t>(mostAtOnce_) * 2 + 2);
        for (Place& place : places_)
            if (FAILED(device->CreateTexture2D(&planes, nullptr, &place.texture))) return false;

        const auto cover = Compiled("Cover", "vs_4_0");
        const auto convert = Compiled("Convert", "ps_4_0");
        if (!cover || !convert || FAILED(device->CreateVertexShader(cover->GetBufferPointer(), cover->GetBufferSize(), nullptr, &cover_)) || FAILED(device->CreatePixelShader(convert->GetBufferPointer(), convert->GetBufferSize(), nullptr, &convert_))) return false;
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        return SUCCEEDED(device->CreateRasterizerState(&raster, &raster_));
    }

    int Frames::MostAtOnce() const {
        return mostAtOnce_;
    }

    int Frames::Reserve() {
        const auto place = std::find_if(places_.begin(), places_.end(), [](const Place& each) { return each.number == Free; });
        if (place == places_.end()) return -1;
        place->number = Reserved;
        return static_cast<int>(place - places_.begin());
    }

    void Frames::StartOver() {
        for (Place& place : places_)
            if (place.number == Reserved) place.number = Free;
    }

    ID3D11ShaderResourceView* Frames::Hold(int which, ID3D11ShaderResourceView* picture) {
        ComPtr<ID3D11Resource> resource;
        ComPtr<ID3D11Texture2D> texture;
        picture->GetResource(&resource);
        if (which < 0 || FAILED(resource.As(&texture))) return nullptr;
        if (held_.size() <= static_cast<std::size_t>(which)) held_.resize(static_cast<std::size_t>(which) + 1);

        D3D11_TEXTURE2D_DESC wanted{};
        D3D11_TEXTURE2D_DESC made{};
        texture->GetDesc(&wanted);
        Held& held = held_[static_cast<std::size_t>(which)];
        if (held.texture) held.texture->GetDesc(&made);
        if (made.Width != wanted.Width || made.Height != wanted.Height || made.Format != wanted.Format) {
            held = {};
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            picture->GetDesc(&view);
            wanted.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            wanted.MiscFlags = 0;
            if (FAILED(device_->CreateTexture2D(&wanted, nullptr, &held.texture)) || FAILED(device_->CreateShaderResourceView(held.texture.Get(), &view, &held.view))) {
                held = {};
                return nullptr;
            }
        }

        context_->CopyResource(held.texture.Get(), texture.Get());
        return held.view.Get();
    }

    void Frames::Bind() {
        context_->OMGetRenderTargets(1, savedTarget_.ReleaseAndGetAddressOf(), savedDepth_.ReleaseAndGetAddressOf());
        context_->OMSetRenderTargets(1, targetOut_.GetAddressOf(), nullptr);
        bound_ = true;
    }

    void Frames::Keep(int place, int number) {
        if (!std::exchange(bound_, false)) return;
        const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width_), static_cast<float>(height_ * 3 / 2), 0, 1};
        context_->OMSetRenderTargets(1, planesOut_.GetAddressOf(), nullptr);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->OMSetDepthStencilState(nullptr, 0);
        context_->RSSetViewports(1, &viewport);
        context_->RSSetState(raster_.Get());
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(cover_.Get(), nullptr, 0);
        context_->PSSetShader(convert_.Get(), nullptr, 0);
        context_->PSSetShaderResources(0, 1, targetView_.GetAddressOf());
        context_->Draw(3, 0);
        ID3D11ShaderResourceView* const nothing = nullptr;
        context_->PSSetShaderResources(0, 1, &nothing);
        context_->OMSetRenderTargets(1, savedTarget_.GetAddressOf(), savedDepth_.Get());
        savedTarget_.Reset();
        savedDepth_.Reset();

        Place& kept = places_[static_cast<std::size_t>(place)];
        context_->CopyResource(kept.texture.Get(), planes_.Get());
        kept.number = number;
    }

    ID3D11ShaderResourceView* Frames::Newest() const {
        return targetView_.Get();
    }

    Frames::Place* Frames::Oldest() {
        Place* oldest = nullptr;
        for (Place& place : places_)
            if (place.number >= 0 && (!oldest || place.number < oldest->number)) oldest = &place;
        return oldest;
    }

    Frames::Answer Frames::TakeNext(bool wait, std::vector<std::uint8_t>& picture) {
        Place* const place = Oldest();
        if (!place) return Answer::None;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT result = context_->Map(place->texture.Get(), 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (result == DXGI_ERROR_WAS_STILL_DRAWING) return Answer::Waiting;
        if (FAILED(result)) return Answer::Lost;

        const auto width = static_cast<std::size_t>(width_), rows = static_cast<std::size_t>(height_) * 3 / 2;
        const auto* from = static_cast<const std::uint8_t*>(mapped.pData);
        for (std::size_t row = 0; row < rows; ++row)
            std::memcpy(picture.data() + row * width, from + row * mapped.RowPitch, width);
        context_->Unmap(place->texture.Get(), 0);
        place->number = Free;
        return Answer::Read;
    }

    bool Frames::Empty() const {
        return std::none_of(places_.begin(), places_.end(), [](const Place& place) { return place.number >= 0; });
    }

    bool Frames::Full() const {
        return std::none_of(places_.begin(), places_.end(), [](const Place& place) { return place.number == Free; });
    }

} // namespace MatchLedger::VideoFile
