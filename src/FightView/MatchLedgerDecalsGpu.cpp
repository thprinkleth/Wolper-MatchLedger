#include "FightView/MatchLedgerEffectsGpu.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include "FightView/MatchLedgerD3D11Util.h"
#include "FightView/MatchLedgerDecals.h"
#include "FightView/MatchLedgerFrustum.h"

namespace MatchLedger::EffectsGpu {
    void Renderer::DrawDecals(const Decals::Picture& picture, const View& view, const Targets& targets, float seconds) {
        const Frustum frustum(view.worldToClip);
        decalsSeen_.clear();
        for (const Decals::Mark& mark : picture.marks) {
            const auto low = Math::ToMap({mark.low.x, mark.low.y, mark.low.z}), high = Math::ToMap({mark.high.x, mark.high.y, mark.high.z});
            if (frustum.Sees((low + high) * 0.5f, Math::Length(high - low) * 0.5f)) decalsSeen_.push_back(&mark);
        }
        if (decalsSeen_.empty()) return;
        if (!Ready()) {
            drawOwed_ = true;
            return;
        }
        if (decalsUploaded_ != picture.version) {
            if (!D3D11Util::WriteDynamicBuffer(device_.Get(), context_.Get(), decalVertices_, decalCapacity_, picture.vertices.data(), picture.vertices.size() * sizeof(picture.vertices[0]), D3D11_BIND_VERTEX_BUFFER)) return;
            decalsUploaded_ = picture.version;
        }

        // The engine's bias of a decal toward the eye, for its own near plane.
        constexpr float DepthBias = 6e-5f, EngineNearPlane = 10;
        SetCamera(view, DepthBias * view.nearPlane * Math::MapToEngineScale / EngineNearPlane);
        const bool inCopy = targets.picture && targets.floatCopy && targets.floatCopyView;
        if (inCopy) CopyUnderDecals(targets.picture, targets.floatCopy, targets.depth);
        context_->OMSetRenderTargets(1, inCopy ? &targets.floatCopy : &targets.linear, targets.depth);
        context_->OMSetDepthStencilState(testOnly_.Get(), 0);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // Marks that follow each other and look the same are one draw, as the bullet holes of a burst do.
        const Decals::Mark* first = nullptr;
        std::uint32_t vertices = 0;
        const auto drawLast = [&] {
            if (!first) return;
            const EffectLook::Material& material = first->system->look->materials[static_cast<std::size_t>(first->material)];
            if (!BindShading(*first->system, material, material.shadings[static_cast<std::size_t>(EffectLook::Factory::Decal)], seconds) || !BindConstants(decalConstants_)) return;
            const UINT stride = sizeof(EffectLook::ParticleVertex), offset = 0;
            context_->IASetVertexBuffers(0, 1, decalVertices_.GetAddressOf(), &stride, &offset);
            context_->RSSetState(material.twoSided ? bothSides_.Get() : frontOnly_.Get());
            context_->Draw(vertices, first->firstVertex);
        };

        // The last picture's material may be gone by now.
        decalParameters_.under = nullptr;
        for (const Decals::Mark* mark : decalsSeen_) {
            if (!Made(mark->system)) continue;
            const EffectLook::Material& material = mark->system->look->materials[static_cast<std::size_t>(mark->material)];
            const EffectLook::Shading& shading = mark->system->look->shadings[static_cast<std::size_t>(material.shadings[static_cast<std::size_t>(EffectLook::Factory::Decal)])];
            EffectLook::DecalConstants(material, shading, seconds, mark->age, mark->opacity ? &*mark->opacity : nullptr, decalParameters_, constantScratch_);
            if (first && first->system == mark->system && first->material == mark->material && first->firstVertex + vertices == mark->firstVertex && constantScratch_ == decalConstants_) {
                vertices += mark->vertexCount;
                continue;
            }
            drawLast();
            first = mark;
            vertices = mark->vertexCount;
            std::swap(constantScratch_, decalConstants_);
        }
        drawLast();
        if (inCopy) CopyUnderDecals(targets.floatCopyView, targets.linear, targets.depth);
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
            const std::uint32_t first = decalsSeen_[i]->firstVertex;
            std::uint32_t end = first;
            for (; i < decalsSeen_.size() && decalsSeen_[i]->firstVertex == end; ++i)
                end += decalsSeen_[i]->vertexCount;
            context_->Draw(end - first, first);
        }
        ID3D11ShaderResourceView* none = nullptr;
        context_->PSSetShaderResources(0, 1, &none);
    }
} // namespace MatchLedger::EffectsGpu
