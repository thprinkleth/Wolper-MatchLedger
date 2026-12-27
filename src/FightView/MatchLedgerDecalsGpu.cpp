#include "FightView/MatchLedgerEffectsGpu.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include "FightView/MatchLedgerDecals.h"
#include "FightView/MatchLedgerFrustum.h"

namespace MatchLedger::EffectsGpu {
    void Renderer::DrawDecals(std::span<const Decals::Mark> marks, const View& view, const Targets& targets) {
        const Frustum frustum(view.worldToClip);
        decalsSeen_.clear();
        for (const Decals::Mark& mark : marks) {
            const auto low = Math::ToMap({mark.low.x, mark.low.y, mark.low.z}), high = Math::ToMap({mark.high.x, mark.high.y, mark.high.z});
            if (frustum.Sees((low + high) * 0.5f, Math::Length(high - low) * 0.5f)) decalsSeen_.push_back({&mark, 0});
        }
        if (decalsSeen_.empty()) return;
        if (!Ready()) {
            drawOwed_ = true;
            return;
        }
        if (!UploadDecals()) return;

        // The engine's bias of a decal toward the eye, for its own near plane.
        constexpr float DepthBias = 6e-5f, EngineNearPlane = 10;
        SetCamera(view, DepthBias * view.nearPlane * Math::MapToEngineScale / EngineNearPlane);
        const bool inCopy = targets.picture && targets.floatCopy && targets.floatCopyView;
        if (inCopy) CopyUnderDecals(targets.picture, targets.floatCopy, targets.depth);
        context_->OMSetRenderTargets(1, inCopy ? &targets.floatCopy : &targets.linear, targets.depth);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        binder_ = D3D11Util::DrawBinder(context_.Get());
        binder_.Depth(testOnly_.Get());
        binder_.Vertices(decalVertices_.Get(), sizeof(EffectLook::ParticleVertex));

        // Marks that follow each other and look the same are one draw, as the bullet holes of a burst do.
        const Decals::Mark* first = nullptr;
        const MadeSystem* made = nullptr; // Of the first.
        std::uint32_t start = 0, vertices = 0;
        const auto drawLast = [&] {
            if (!first) return;
            const EffectLook::Material& material = first->system->look->materials[static_cast<std::size_t>(first->material)];
            if (!BindShading(*made, material, material.shadings[static_cast<std::size_t>(EffectLook::Factory::Decal)]) || !BindConstants(decalConstants_)) return;
            binder_.Rasterizer(material.twoSided ? bothSides_.Get() : frontOnly_.Get());
            context_->Draw(vertices, start);
        };

        // The last picture's material may be gone by now.
        decalParameters_.under = nullptr;
        for (const SeenDecal& seen : decalsSeen_) {
            const Decals::Mark& mark = *seen.mark;
            const MadeSystem* own = Made(mark.system);
            if (!own) continue;
            const auto count = static_cast<std::uint32_t>(mark.vertices.size());
            const EffectLook::Material& material = mark.system->look->materials[static_cast<std::size_t>(mark.material)];
            const EffectLook::Shading& shading = mark.system->look->shadings[static_cast<std::size_t>(material.shadings[static_cast<std::size_t>(EffectLook::Factory::Decal)])];
            EffectLook::DecalConstants(material, shading, view.seconds, mark.age, mark.opacity ? &*mark.opacity : nullptr, decalParameters_, constantScratch_);
            if (first && first->system == mark.system && first->material == mark.material && start + vertices == seen.firstVertex && constantScratch_ == decalConstants_) {
                vertices += count;
                continue;
            }
            drawLast();
            first = &mark;
            made = own;
            start = seen.firstVertex;
            vertices = count;
            std::swap(constantScratch_, decalConstants_);
        }
        drawLast();
        if (inCopy) CopyUnderDecals(targets.floatCopyView, targets.linear, targets.depth);
    }

    bool Renderer::UploadDecals() {
        constexpr UINT Stride = sizeof(EffectLook::ParticleVertex);
        constexpr std::uint32_t LeastCapacity = 1 << 14, TimesNeeded = 4;
        std::uint32_t needed = 0, missing = 0;
        for (const SeenDecal& seen : decalsSeen_) {
            const auto count = static_cast<std::uint32_t>(seen.mark->vertices.size());
            needed += count;
            if (!decalStarts_.contains(seen.mark->cut)) missing += count;
        }

        // Full, it starts over with those of this picture.
        if (decalsHeld_ + missing > decalCapacity_) {
            decalStarts_.clear();
            decalsHeld_ = 0;
            if (needed * 2 > decalCapacity_) {
                decalCapacity_ = (std::max)(LeastCapacity, needed * TimesNeeded);
                D3D11_BUFFER_DESC description{};
                description.ByteWidth = decalCapacity_ * Stride;
                description.Usage = D3D11_USAGE_DEFAULT;
                description.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                decalVertices_.Reset();
                if (FAILED(device_->CreateBuffer(&description, nullptr, &decalVertices_))) decalCapacity_ = 0;
            }
        }
        if (!decalVertices_) return false;

        newDecalVertices_.clear();
        for (SeenDecal& seen : decalsSeen_) {
            const auto [start, added] = decalStarts_.try_emplace(seen.mark->cut, decalsHeld_ + static_cast<std::uint32_t>(newDecalVertices_.size()));
            seen.firstVertex = start->second;
            if (added) newDecalVertices_.insert(newDecalVertices_.end(), seen.mark->vertices.begin(), seen.mark->vertices.end());
        }
        if (newDecalVertices_.empty()) return true;

        const std::uint32_t held = decalsHeld_ + static_cast<std::uint32_t>(newDecalVertices_.size());
        const D3D11_BOX box{decalsHeld_ * Stride, 0, 0, held * Stride, 1, 1};
        context_->UpdateSubresource(decalVertices_.Get(), 0, &box, newDecalVertices_.data(), 0, 0);
        decalsHeld_ = held;
        return true;
    }

    void Renderer::CopyUnderDecals(ID3D11ShaderResourceView* from, ID3D11RenderTargetView* to, ID3D11DepthStencilView* depth) {
        D3D11_SHADER_RESOURCE_VIEW_DESC source{};
        from->GetDesc(&source);
        context_->OMSetRenderTargets(1, &to, depth);
        context_->OMSetDepthStencilState(testOnly_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->RSSetState(bothSides_.Get());
        const UINT stride = sizeof(EffectLook::ParticleVertex), offset = 0;
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->IASetInputLayout(decalLayout_.Get());
        context_->IASetVertexBuffers(0, 1, decalVertices_.GetAddressOf(), &stride, &offset);
        context_->VSSetShader(decalVs_.Get(), nullptr, 0);
        context_->VSSetConstantBuffers(0, 1, camera_.GetAddressOf());
        context_->PSSetShader(source.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ? copyMsPs_.Get() : copyPs_.Get(), nullptr, 0);
        context_->PSSetShaderResources(0, 1, &from);
        for (std::size_t i = 0; i < decalsSeen_.size();) {
            const std::uint32_t first = decalsSeen_[i].firstVertex;
            std::uint32_t end = first;
            for (; i < decalsSeen_.size() && decalsSeen_[i].firstVertex == end; ++i)
                end += static_cast<std::uint32_t>(decalsSeen_[i].mark->vertices.size());
            context_->Draw(end - first, first);
        }
        ID3D11ShaderResourceView* none = nullptr;
        context_->PSSetShaderResources(0, 1, &none);
    }
} // namespace MatchLedger::EffectsGpu
