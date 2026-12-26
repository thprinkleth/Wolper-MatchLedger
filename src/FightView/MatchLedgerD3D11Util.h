#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include "Support/MatchLedgerImage.h"
#include "ext/imgui/imgui.h"
#ifdef __EMSCRIPTEN__
#include "src/Web/D3D11/D3D11Web.h"
#endif

namespace MatchLedger::D3D11Util {

    using Microsoft::WRL::ComPtr;

    // What ImGui draws for a view: the view itself in game, its WebGPU view in the browser build.
    inline ImTextureID TextureIdOf(ID3D11ShaderResourceView* view) {
#ifdef __EMSCRIPTEN__
        return static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(D3D11Web::ImGuiTexture(view)));
#else
        return reinterpret_cast<ImTextureID>(view);
#endif
    }

    // For a target about to be drawn over whole, whose old contents the GPU would otherwise load first.
    inline void Discard(ID3D11DeviceContext* context, ID3D11View* view) {
        ComPtr<ID3D11DeviceContext1> discarding;
        if (SUCCEEDED(ComPtr<ID3D11DeviceContext>(context).As(&discarding))) discarding->DiscardView(view);
    }

    inline UINT AddressIndex(StoredImage::Address address) {
        return address == StoredImage::Address::Clamp ? 1u : address == StoredImage::Address::Mirror ? 2u : 0u;
    }

    // As the game's MaxAnisotropy: at 1 or less, filtered without anisotropy.
    inline bool CreateAnisoSamplerGrid(ID3D11Device* device, std::array<ComPtr<ID3D11SamplerState>, 9>& out, UINT maxAnisotropy) {
        constexpr D3D11_TEXTURE_ADDRESS_MODE Modes[3] = {D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_MIRROR};
        for (UINT u = 0; u < 3; ++u) {
            for (UINT v = 0; v < 3; ++v) {
                D3D11_SAMPLER_DESC desc{};
                desc.Filter = maxAnisotropy > 1 ? D3D11_FILTER_ANISOTROPIC : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                desc.MaxAnisotropy = (std::clamp)(maxAnisotropy, 1u, 16u);
                desc.AddressU = Modes[u];
                desc.AddressV = Modes[v];
                desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
                desc.MaxLOD = D3D11_FLOAT32_MAX;
                if (FAILED(device->CreateSamplerState(&desc, &out[u * 3 + v]))) return false;
            }
        }
        return true;
    }

    inline ID3D11SamplerState* SamplerFor(const std::array<ComPtr<ID3D11SamplerState>, 9>& samplers, StoredImage::Address addressU, StoredImage::Address addressV) {
        return samplers[AddressIndex(addressU) * 3 + AddressIndex(addressV)].Get();
    }

    inline ComPtr<ID3D11Buffer> CreateImmutableBuffer(ID3D11Device* device, const void* data, std::size_t bytes, UINT bindFlags) {
        if (!device || !data || !bytes) return {};
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(bytes);
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = bindFlags;
        const D3D11_SUBRESOURCE_DATA init{data};
        ComPtr<ID3D11Buffer> buffer;
        device->CreateBuffer(&desc, &init, &buffer);
        return buffer;
    }

    inline ComPtr<ID3D11Buffer> CreateConstantBuffer(ID3D11Device* device, UINT bytes, const void* contents = nullptr, bool mutableBuffer = true) {
        if (!device || !bytes) return {};
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = bytes;
        desc.Usage = contents && !mutableBuffer ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        const D3D11_SUBRESOURCE_DATA init{contents};
        ComPtr<ID3D11Buffer> buffer;
        device->CreateBuffer(&desc, contents ? &init : nullptr, &buffer);
        return buffer;
    }

    template<class SizeT>
    inline bool EnsureDynamicBuffer(ID3D11Device* device, ComPtr<ID3D11Buffer>& buffer, SizeT& capacity, std::size_t needed, UINT bindFlags, std::size_t minimumBytes = 256) {
        if (buffer && static_cast<std::size_t>(capacity) >= needed) return true;
        std::size_t next = (std::max)(needed, minimumBytes);
        if (capacity) next = (std::max)(next, static_cast<std::size_t>(capacity) * 2);

        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(next);
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = bindFlags;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        ComPtr<ID3D11Buffer> replacement;
        if (FAILED(device->CreateBuffer(&desc, nullptr, &replacement))) return false;
        buffer = std::move(replacement);
        capacity = static_cast<SizeT>(next);
        return true;
    }

    template<class SizeT>
    inline bool WriteDynamicBuffer(ID3D11Device* device, ID3D11DeviceContext* context, ComPtr<ID3D11Buffer>& buffer, SizeT& capacity, const void* data, std::size_t bytes, UINT bindFlags, std::size_t minimumBytes = 256) {
        if (!bytes) return true;
        if (!EnsureDynamicBuffer(device, buffer, capacity, bytes, bindFlags, minimumBytes)) return false;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        std::memcpy(mapped.pData, data, bytes);
        context->Unmap(buffer.Get(), 0);
        return true;
    }

    // Preserves destination alpha (ZERO/ONE/ADD) so render-target alpha remains what Clear made it.
    inline bool CreateColorBlendState(ID3D11Device* device, D3D11_BLEND srcColor, D3D11_BLEND dstColor, ComPtr<ID3D11BlendState>& out) {
        D3D11_BLEND_DESC desc{};
        auto& target = desc.RenderTarget[0];
        target.BlendEnable = TRUE;
        target.SrcBlend = srcColor;
        target.DestBlend = dstColor;
        target.BlendOp = D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D11_BLEND_ZERO;
        target.DestBlendAlpha = D3D11_BLEND_ONE;
        target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        return SUCCEEDED(device->CreateBlendState(&desc, &out));
    }

    inline ComPtr<ID3D11ShaderResourceView> CreateSolidTextureView(ID3D11Device* device, std::uint32_t rgba, bool cube = false) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = 1;
        desc.Height = 1;
        desc.MipLevels = 1;
        desc.ArraySize = cube ? 6u : 1u;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (cube) desc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

        const D3D11_SUBRESOURCE_DATA faces[6] = {{&rgba, 4, 4}, {&rgba, 4, 4}, {&rgba, 4, 4}, {&rgba, 4, 4}, {&rgba, 4, 4}, {&rgba, 4, 4}};
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        if (FAILED(device->CreateTexture2D(&desc, faces, &texture)) || FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view))) return {};
        return view;
    }

    // Uploads a 2D StoredImage into an immutable D3D11 texture and SRV.
    inline ComPtr<ID3D11ShaderResourceView> CreateStoredView(ID3D11Device* device, const StoredImage& image) {
        if (!device || !image.width || !image.height || image.levels.empty()) return {};

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = image.width;
        desc.Height = image.height;
        desc.MipLevels = static_cast<UINT>(image.levels.size());
        desc.ArraySize = 1;
        desc.Format = static_cast<DXGI_FORMAT>(image.format);
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        std::vector<D3D11_SUBRESOURCE_DATA> subresources;
        subresources.reserve(image.levels.size());
        for (const auto& level : image.levels) {
            subresources.push_back({level.bytes.data(), level.rowPitch, 0});
        }

        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        if (FAILED(device->CreateTexture2D(&desc, subresources.data(), &texture))) return {};
        if (FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view))) return {};
        return view;
    }

    // Uploads a 6-face cubemap of matching StoredImages into an immutable D3D11 cubemap texture and SRV.
    inline ComPtr<ID3D11ShaderResourceView> CreateCubeView(ID3D11Device* device, const std::array<StoredImage, 6>& faces) {
        const StoredImage& first = faces[0];
        if (!device || !first.width || !first.height || first.levels.empty()) return {};

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = first.width;
        desc.Height = first.height;
        desc.MipLevels = static_cast<UINT>(first.levels.size());
        desc.ArraySize = 6;
        desc.Format = static_cast<DXGI_FORMAT>(first.format);
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

        std::vector<D3D11_SUBRESOURCE_DATA> subresources;
        subresources.reserve(first.levels.size() * 6);
        for (const StoredImage& face : faces) {
            for (const auto& level : face.levels) {
                subresources.push_back({level.bytes.data(), level.rowPitch, 0});
            }
        }

        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        if (FAILED(device->CreateTexture2D(&desc, subresources.data(), &texture))) return {};
        if (FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view))) return {};
        return view;
    }

} // namespace MatchLedger::D3D11Util
