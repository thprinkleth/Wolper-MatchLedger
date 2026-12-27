#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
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

    // Binds what a pass's draws need and skips what is bound already, as most of the calls would be. A new one knows of
    // nothing bound, so a pass starts over with one after anything else has used the context.
    class DrawBinder {
    public:
        static constexpr std::size_t ViewSlots = 32, SamplerSlots = 16;

        explicit DrawBinder(ID3D11DeviceContext* context = nullptr) : context_(context) {}

        void Shaders(ID3D11VertexShader* vertex, ID3D11InputLayout* layout, ID3D11PixelShader* pixel) {
            if (Changes(vertex_, vertex)) context_->VSSetShader(vertex, nullptr, 0);
            if (Changes(layout_, layout)) context_->IASetInputLayout(layout);
            if (Changes(pixel_, pixel)) context_->PSSetShader(pixel, nullptr, 0);
        }

        void VertexConstants(UINT slot, ID3D11Buffer* buffer) {
            if (Changes(vertexConstants_[slot], buffer)) context_->VSSetConstantBuffers(slot, 1, &buffer);
        }

        void PixelConstants(UINT slot, ID3D11Buffer* buffer) {
            if (Changes(pixelConstants_[slot], buffer)) context_->PSSetConstantBuffers(slot, 1, &buffer);
        }

#ifdef _WIN32
        // A part of a buffer, in registers.
        void PixelConstants(UINT slot, ID3D11DeviceContext1* context, ID3D11Buffer* buffer, UINT first, UINT count) {
            pixelConstants_[slot].reset();
            context->PSSetConstantBuffers1(slot, 1, &buffer, &first, &count);
        }
#endif

        // A second buffer holds the instances.
        void Vertices(ID3D11Buffer* vertices, UINT stride, ID3D11Buffer* instances = nullptr, UINT instanceStride = 0) {
            const bool changed = Changes(vertices_, vertices), instancesChanged = instances && Changes(instances_, instances);
            if (!changed && !instancesChanged) return;
            ID3D11Buffer* const buffers[2] = {vertices, instances};
            const UINT strides[2] = {stride, instanceStride}, offsets[2] = {0, 0};
            context_->IASetVertexBuffers(0, instances ? 2 : 1, buffers, strides, offsets);
        }

        void Indices(ID3D11Buffer* indices) {
            if (Changes(indices_, indices)) context_->IASetIndexBuffer(indices, DXGI_FORMAT_R32_UINT, 0);
        }

        void Rasterizer(ID3D11RasterizerState* state) {
            if (Changes(rasterizer_, state)) context_->RSSetState(state);
        }

        void Depth(ID3D11DepthStencilState* state) {
            if (Changes(depth_, state)) context_->OMSetDepthStencilState(state, 0);
        }

        void Blend(ID3D11BlendState* state) {
            if (Changes(blend_, state)) context_->OMSetBlendState(state, nullptr, 0xffffffff);
        }

        // Pixel shader views and samplers, bound together by Textures.
        void View(std::size_t slot, ID3D11ShaderResourceView* view) {
            views_.Want(slot, view);
        }

        void Sampler(std::size_t slot, ID3D11SamplerState* sampler) {
            samplers_.Want(slot, sampler);
        }

        void Textures() {
            views_.Bind([this](UINT first, UINT count, ID3D11ShaderResourceView* const* views) { context_->PSSetShaderResources(first, count, views); });
            samplers_.Bind([this](UINT first, UINT count, ID3D11SamplerState* const* samplers) { context_->PSSetSamplers(first, count, samplers); });
        }

    private:
        // Empty until something is bound through this.
        template<class Object>
        using Known = std::optional<Object*>;

        template<class Object>
        static bool Changes(Known<Object>& known, Object* wanted) {
            if (known == wanted) return false;
            known = wanted;
            return true;
        }

        template<class Object, std::size_t Count>
        class Slots {
        public:
            void Want(std::size_t slot, Object* object) {
                if (objects_[slot] == object) return;
                objects_[slot] = object;
                changed_ |= 1u << slot;
            }

            // Neighbours in one call.
            template<class Set>
            void Bind(Set&& set) {
                while (changed_) {
                    const auto first = static_cast<UINT>(std::countr_zero(changed_));
                    set(first, static_cast<UINT>(std::countr_one(changed_ >> first)), objects_.data() + first);
                    changed_ &= changed_ + (1u << first);
                }
            }

        private:
            static_assert(Count <= 32);
            std::array<Object*, Count> objects_{};
            std::uint32_t changed_ = 0;
        };

        ID3D11DeviceContext* context_;
        Known<ID3D11VertexShader> vertex_;
        Known<ID3D11InputLayout> layout_;
        Known<ID3D11PixelShader> pixel_;
        std::array<Known<ID3D11Buffer>, 3> vertexConstants_, pixelConstants_;
        Known<ID3D11Buffer> vertices_, instances_, indices_;
        Known<ID3D11RasterizerState> rasterizer_;
        Known<ID3D11DepthStencilState> depth_;
        Known<ID3D11BlendState> blend_;
        Slots<ID3D11ShaderResourceView, ViewSlots> views_;
        Slots<ID3D11SamplerState, SamplerSlots> samplers_;
    };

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
