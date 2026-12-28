#include "Support/MatchLedgerVideoFrames.h"

#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstdint>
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
float2 ChromaOf(int2 corner) {
    const float3 mean = 0.25 * (picture.Load(int3(corner, 0)).rgb + picture.Load(int3(corner + int2(1, 0), 0)).rgb + picture.Load(int3(corner + int2(0, 1), 0)).rgb + picture.Load(int3(corner + int2(1, 1), 0)).rgb);
    const float luma = dot(mean, Luma);
    return (128 + 224 * float2((mean.b - luma) / 1.8556, (mean.r - luma) / 1.5748)) / 255;
}
float2 Chroma(float4 position : SV_Position) : SV_Target {
    return ChromaOf(int2(position.xy) * 2);
}
// The luma, and below it the chroma if the target goes on there.
float4 Planes(float4 position : SV_Position) : SV_Target {
    uint width, height;
    picture.GetDimensions(width, height);
    const uint2 at = uint2(position.xy);
    if (at.y < height) return (16 + 219 * dot(picture.Load(int3(at, 0)).rgb, Luma)) / 255;
    return ChromaOf(int2(at.x & ~1u, (at.y - height) * 2))[at.x & 1];
}
)";

        ComPtr<ID3DBlob> Compiled(const char* entry, const char* target) {
            ComPtr<ID3DBlob> code;
            return SUCCEEDED(D3DCompile(Shaders, sizeof(Shaders) - 1, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr)) ? code : nullptr;
        }

        D3D11_TEXTURE2D_DESC Described(int width, int height, DXGI_FORMAT format) {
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
        constexpr int AtOnce = 24;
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
        const auto target = Described(width_, height_, DXGI_FORMAT_R8G8B8A8_UNORM);
        if (FAILED(device->CreateTexture2D(&target, nullptr, &target_)) || FAILED(device->CreateRenderTargetView(target_.Get(), nullptr, &targetOut_)) || FAILED(device->CreateShaderResourceView(target_.Get(), nullptr, &targetView_))) return false;
        const auto planes = Described(width_, height_ * 3 / 2, DXGI_FORMAT_R8_UNORM);
        if (FAILED(device->CreateTexture2D(&planes, nullptr, &planes_)) || FAILED(device->CreateRenderTargetView(planes_.Get(), nullptr, &planesOut_))) return false;

        const auto cover = Compiled("Cover", "vs_4_0");
        const auto inPlanes = Compiled("Planes", "ps_4_0");
        const auto chroma = Compiled("Chroma", "ps_4_0");
        if (!cover || !inPlanes || !chroma || FAILED(device->CreateVertexShader(cover->GetBufferPointer(), cover->GetBufferSize(), nullptr, &cover_)) || FAILED(device->CreatePixelShader(inPlanes->GetBufferPointer(), inPlanes->GetBufferSize(), nullptr, &planesShader_)) || FAILED(device->CreatePixelShader(chroma->GetBufferPointer(), chroma->GetBufferSize(), nullptr, &chromaShader_))) return false;
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        return SUCCEEDED(device->CreateRasterizerState(&raster, &raster_));
    }

    int Frames::MostAtOnce() const {
        return mostAtOnce_;
    }

    std::shared_ptr<Frames::Place> Frames::MakePlace() const {
        auto planes = Described(width_, height_ * 3 / 2, DXGI_FORMAT_R8_UNORM);
        planes.Usage = D3D11_USAGE_STAGING;
        planes.BindFlags = 0;
        planes.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        auto place = std::make_shared<Place>();
        return SUCCEEDED(device_->CreateTexture2D(&planes, nullptr, &place->texture)) ? place : nullptr;
    }

    std::shared_ptr<Frames::Place> Frames::MakeSharedPlace() const {
        auto picture = Described(width_, height_, DXGI_FORMAT_NV12);
        picture.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        auto place = std::make_shared<Place>();
        ComPtr<IDXGIResource> shared;
        if (FAILED(device_->CreateTexture2D(&picture, nullptr, &place->texture)) || FAILED(place->texture.As(&shared)) || FAILED(shared->GetSharedHandle(&place->shared))) return nullptr;
        // A view's format picks the plane.
        const CD3D11_RENDER_TARGET_VIEW_DESC luma(D3D11_RTV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8_UNORM);
        const CD3D11_RENDER_TARGET_VIEW_DESC chroma(D3D11_RTV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8_UNORM);
        const CD3D11_QUERY_DESC drawn(D3D11_QUERY_EVENT);
        if (FAILED(device_->CreateRenderTargetView(place->texture.Get(), &luma, &place->luma)) || FAILED(device_->CreateRenderTargetView(place->texture.Get(), &chroma, &place->chroma)) || FAILED(device_->CreateQuery(&drawn, &place->drawn))) return nullptr;
        return place;
    }

    int Frames::Reserve(bool onCard) {
        auto place = std::find_if(places_.begin(), places_.end(), [](const auto& each) { return each->number == Free; });
        if (place == places_.end()) {
            auto made = onCard ? MakeSharedPlace() : nullptr;
            if (!made) made = MakePlace();
            if (!made) return -1;
            place = places_.insert(places_.end(), std::move(made));
        }

        (*place)->number = Reserved;
        return static_cast<int>(place - places_.begin());
    }

    void Frames::StartOver() {
        for (const auto& place : places_) {
            if (place->number == Reserved) place->number = Free;
            if (place->number != Taken || !place->read.exchange(false, std::memory_order_acquire)) continue;
            if (!place->shared) context_->Unmap(place->texture.Get(), 0);
            place->number = Free;
        }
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

    void Frames::Convert(ID3D11RenderTargetView* into, ID3D11PixelShader* shader, int width, int height) {
        const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
        context_->OMSetRenderTargets(1, &into, nullptr);
        context_->RSSetViewports(1, &viewport);
        context_->PSSetShader(shader, nullptr, 0);
        context_->Draw(3, 0);
    }

    void Frames::Keep(int place, int number) {
        if (!std::exchange(bound_, false)) return;
        Place& kept = *places_[static_cast<std::size_t>(place)];
        // Before the picture is read from: until then it is the target.
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->OMSetDepthStencilState(nullptr, 0);
        context_->RSSetState(raster_.Get());
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(cover_.Get(), nullptr, 0);
        context_->PSSetShaderResources(0, 1, targetView_.GetAddressOf());
        if (kept.shared) {
            Convert(kept.luma.Get(), planesShader_.Get(), width_, height_);
            Convert(kept.chroma.Get(), chromaShader_.Get(), width_ / 2, height_ / 2);
            context_->End(kept.drawn.Get());
        } else {
            Convert(planesOut_.Get(), planesShader_.Get(), width_, height_ * 3 / 2);
            context_->CopyResource(kept.texture.Get(), planes_.Get());
        }

        kept.number = number;
        ID3D11ShaderResourceView* const nothing = nullptr;
        context_->PSSetShaderResources(0, 1, &nothing);
        context_->OMSetRenderTargets(1, savedTarget_.GetAddressOf(), savedDepth_.Get());
        savedTarget_.Reset();
        savedDepth_.Reset();
    }

    ID3D11ShaderResourceView* Frames::Newest() const {
        return targetView_.Get();
    }

    Frames::Answer Frames::Take(Place& place, Picture& picture) {
        if (place.shared) {
            const HRESULT result = context_->GetData(place.drawn.Get(), nullptr, 0, 0);
            picture = {.texture = place.shared};
            return result == S_OK ? Answer::Taken : result == S_FALSE ? Answer::Waiting : Answer::Lost;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT result = context_->Map(place.texture.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        picture = {.rows = static_cast<const std::uint8_t*>(mapped.pData), .rowPitch = mapped.RowPitch};
        return SUCCEEDED(result) ? Answer::Taken : result == DXGI_ERROR_WAS_STILL_DRAWING ? Answer::Waiting : Answer::Lost;
    }

    Frames::Answer Frames::TakeNext(Picture& picture) {
        std::shared_ptr<Place> place;
        for (const auto& each : places_)
            if (each->number >= 0 && (!place || each->number < place->number)) place = each;
        if (!place) return Answer::None;
        const Answer answer = Take(*place, picture);
        if (answer != Answer::Taken) return answer;

        place->number = Taken;
        picture.owner = {place.get(), [place](const Place*) { place->read.store(true, std::memory_order_release); }};
        return Answer::Taken;
    }

    bool Frames::Empty() const {
        return std::none_of(places_.begin(), places_.end(), [](const auto& place) { return place->number >= 0; });
    }

    bool Frames::Full() const {
        // One frame's pictures are taken while the next frame's are drawn.
        const int most = mostAtOnce_ * 2 + 2;
        const auto untaken = std::count_if(places_.begin(), places_.end(), [](const auto& place) { return place->number >= 0 || place->number == Reserved; });
        return untaken >= most;
    }

} // namespace MatchLedger::VideoFile
