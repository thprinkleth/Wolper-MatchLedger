#include "FightView/MatchLedgerFightViewInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Support/MatchLedgerStageProbe.h"

namespace MatchLedger::FightView::Detail {
    namespace {
        // Diffuse and specular images hold colours; normals and masks hold numbers.
        bool HoldsColors(const ChampionModel::Body& body, std::size_t image) {
            return std::any_of(body.sections.begin(), body.sections.end(), [image](const ChampionModel::Section& section) { return static_cast<std::size_t>(section.image) == image || static_cast<std::size_t>(section.specular) == image; });
        }

    } // namespace

    ComPtr<ID3D11ShaderResourceView> CreateImageView(ID3D11Device* device, const Image& image, bool colors) {
        D3D11_TEXTURE2D_DESC description{};
        description.Width = image.mips[0].width;
        description.Height = image.mips[0].height;
        description.MipLevels = static_cast<UINT>(image.mips.size());
        description.ArraySize = 1;
        // Colours are stored encoded and read in linear light.
        description.Format = colors ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_IMMUTABLE;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<D3D11_SUBRESOURCE_DATA> levels;
        for (const auto& mip : image.mips)
            levels.push_back({mip.rgba.data(), mip.width * 4, 0});
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        if (SUCCEEDED(device->CreateTexture2D(&description, levels.data(), &texture))) device->CreateShaderResourceView(texture.Get(), nullptr, &view);
        return view;
    }

    void MakeBody(ID3D11Device* device, const ChampionModel::Body& body, bool gameShading, MadeBody& made) {
        for (std::size_t image = 0; image < body.images.size(); ++image)
            made.views.push_back(CreateImageView(device, body.images[image], HoldsColors(body, image)));
        made.vertices = D3D11Util::CreateImmutableBuffer(device, body.vertices.data(), body.vertices.size() * sizeof(ChampionModel::Vertex), D3D11_BIND_VERTEX_BUFFER);
        made.indices = D3D11Util::CreateImmutableBuffer(device, body.indices.data(), body.indices.size() * sizeof(std::uint32_t), D3D11_BIND_INDEX_BUFFER);
        for (const auto& section : body.sections) {
            const MaterialConstants material = MaterialOf(section.shading);
            made.materials.push_back(D3D11Util::CreateImmutableBuffer(device, &material, sizeof(material), D3D11_BIND_CONSTANT_BUFFER));
        }
        if (const ChampionLook::Look* look = body.look.get(); look && gameShading) {
            for (const StoredImage& texture : look->textures)
                made.gameTextures.push_back(D3D11Util::CreateStoredView(device, texture));
            for (const auto& cube : look->cubes)
                made.gameCubes.push_back(D3D11Util::CreateCubeView(device, *cube));
            for (const auto& code : look->pixelShaders)
                device->CreatePixelShader(code.data(), code.size(), nullptr, &made.gamePixel.emplace_back());
            for (const auto& code : look->vertexShaders) {
                device->CreateVertexShader(code.data(), code.size(), nullptr, &made.gameVertex.emplace_back());
                device->CreateInputLayout(SkinElements, static_cast<UINT>(std::size(SkinElements)), code.data(), code.size(), &made.gameLayouts.emplace_back());
            }
        }

        made.radius = RestRadius(body);
    }

    void Renderer::UploadModels(std::span<const Actor> actors, const Hands* hands) {
        modelsPending_ = false;
        const auto started = std::chrono::steady_clock::now();
        const auto upload = [&](const std::shared_ptr<const ChampionModel::Body>& body) { modelsPending_ = (body && !UploadBody(body, started)) || modelsPending_; };
        for (const auto& actor : actors) {
            if (!actor.pose.count) continue;
            const auto model = ChampionAssets::Read(actor.look).model;
            if (!model) continue;
            upload(actor.body ? actor.body : model->body);
            if (!actor.body) upload(model->weapon);
            if (actor.mount) upload(actor.mount->body);
        }
        if (const auto seen = hands ? ChampionAssets::ReadHands(hands->look).hands : nullptr) {
            upload(seen->arms);
            upload(seen->weapon);
        }
    }

    void Renderer::UploadAhead(std::span<const std::shared_ptr<const ChampionModel::Body>> bodies) {
        if (!ready_) return;
        const auto started = std::chrono::steady_clock::now();
        for (const auto& body : bodies)
            UploadBody(body, started);
    }

    bool Renderer::UploadBody(const std::shared_ptr<const ChampionModel::Body>& mesh, std::chrono::steady_clock::time_point started) {
        const auto budget = UploadBudget(ModelUploadBudget);
        const auto spent = [&started, budget] { return std::chrono::steady_clock::now() - started >= budget; };
        GpuBody& gpu = bodies_[mesh.get()];
        if (gpu.ready || gpu.failed) return true;
        FightProbe::Timed fightProbeUpload(FightProbe::Current().modelUpload);
        if (makeAside_ && !gpu.body) {
            gpu.body = mesh;
            gpu.made = std::make_shared<MadeBody>();
            GameFiles::RunAside([made = gpu.made, device = device_, mesh, gameShading = GameShading()] {
                MakeBody(device.Get(), *mesh, gameShading, *made);
                made->done.store(true, std::memory_order_release);
            });
            return false;
        }
        if (gpu.made && !gpu.made->done.load(std::memory_order_acquire)) return false;
        gpu.body = mesh;
        if (gpu.made) AdoptMadeBody(gpu);
        StageProbe::Mark(context_.Get(), "model-images");
        while (gpu.views.size() < mesh->images.size() && !spent())
            gpu.views.push_back(CreateImageView(device_.Get(), mesh->images[gpu.views.size()], HoldsColors(*mesh, gpu.views.size())));
        StageProbe::Mark(context_.Get(), "model-buffers");
        if (gpu.views.size() == mesh->images.size() && !gpu.vertices && !spent()) gpu.vertices = D3D11Util::CreateImmutableBuffer(device_.Get(), mesh->vertices.data(), mesh->vertices.size() * sizeof(ChampionModel::Vertex), D3D11_BIND_VERTEX_BUFFER);
        if (gpu.vertices && !gpu.indices && !spent()) gpu.indices = D3D11Util::CreateImmutableBuffer(device_.Get(), mesh->indices.data(), mesh->indices.size() * sizeof(std::uint32_t), D3D11_BIND_INDEX_BUFFER);
        if (!gpu.indices && spent()) return false;
        StageProbe::Mark(context_.Get(), "model-game-look");
        if (gpu.indices && !UploadGameLook(gpu, spent)) return false;
        if (gpu.materials.empty()) {
            for (const auto& section : mesh->sections) {
                const MaterialConstants material = MaterialOf(section.shading);
                gpu.materials.push_back(D3D11Util::CreateImmutableBuffer(device_.Get(), &material, sizeof(material), D3D11_BIND_CONSTANT_BUFFER));
            }
            gpu.radius = RestRadius(*mesh);
        }

        gpu.ready = gpu.indices != nullptr && std::all_of(gpu.materials.begin(), gpu.materials.end(), [](const auto& material) { return material != nullptr; });
        gpu.failed = !gpu.ready;
        dirty_ = true;
        return true;
    }

    void Renderer::AdoptMadeBody(GpuBody& gpu) {
        MadeBody& made = *gpu.made;
        gpu.views = std::move(made.views);
        gpu.vertices = std::move(made.vertices);
        gpu.indices = std::move(made.indices);
        gpu.materials = std::move(made.materials);
        gpu.gameTextures = std::move(made.gameTextures);
        gpu.gamePixel = std::move(made.gamePixel);
        gpu.gameVertex = std::move(made.gameVertex);
        gpu.gameLayouts = std::move(made.gameLayouts);
        gpu.radius = made.radius;
        const ChampionLook::Look* look = gpu.body->look.get();
        for (std::size_t cube = 0; look && cube < made.gameCubes.size(); ++cube) {
            auto& shared = sharedCubes_[look->cubes[cube].get()];
            if (!shared) shared = std::move(made.gameCubes[cube]);
            gpu.gameCubes.push_back(shared);
        }

        gpu.made.reset();
    }

    ID3D11SamplerState* Renderer::GameSamplerFor(const StoredImage& image) const {
        return D3D11Util::SamplerFor(gameSamplers_, image.addressU, image.addressV);
    }

    bool Renderer::UploadGameLook(GpuBody& gpu, const std::function<bool()>& spent) {
        return UploadGameLook(gpu, gpu.body->look.get(), gpu.body->sections.size(), spent);
    }

    bool Renderer::UploadGameLook(GpuBody& gpu, const ChampionLook::Look* look, std::size_t sections, const std::function<bool()>& spent) {
        if (!look || !GameShading() || !gpu.game.empty()) return true;
        while (gpu.gameTextures.size() < look->textures.size()) {
            if (spent()) return false;
            gpu.gameTextures.push_back(D3D11Util::CreateStoredView(device_.Get(), look->textures[gpu.gameTextures.size()]));
        }
        while (gpu.gameCubes.size() < look->cubes.size()) {
            if (spent()) return false;
            // Bodies share a cube where their looks do, and it lives as long as the bodies hold it.
            auto& view = sharedCubes_[look->cubes[gpu.gameCubes.size()].get()];
            if (!view) view = D3D11Util::CreateCubeView(device_.Get(), *look->cubes[gpu.gameCubes.size()]);
            gpu.gameCubes.push_back(view);
        }

        StageProbe::Mark(context_.Get(), "model-game-shaders");
        while (gpu.gamePixel.size() < look->pixelShaders.size()) {
            if (spent()) return false;
            const auto& code = look->pixelShaders[gpu.gamePixel.size()];
            device_->CreatePixelShader(code.data(), code.size(), nullptr, &gpu.gamePixel.emplace_back());
        }
        while (gpu.gameVertex.size() < look->vertexShaders.size()) {
            if (spent()) return false;
            const auto& code = look->vertexShaders[gpu.gameVertex.size()];
            device_->CreateVertexShader(code.data(), code.size(), nullptr, &gpu.gameVertex.emplace_back());
            device_->CreateInputLayout(SkinElements, static_cast<UINT>(std::size(SkinElements)), code.data(), code.size(), &gpu.gameLayouts.emplace_back());
        }

        gpu.game.resize(sections);
        gpu.gameConstants.resize(sections);
        for (std::size_t at = 0; at < gpu.game.size() && at < look->materials.size(); ++at) {
            const ChampionLook::Material& material = look->materials[at];
            if (material.pixelShader < 0 || !gpu.gamePixel[static_cast<std::size_t>(material.pixelShader)] || !gpu.gameVertex[static_cast<std::size_t>(material.vertexShader)] || !gpu.gameLayouts[static_cast<std::size_t>(material.vertexShader)]) continue;
            GameSection section;
            section.material = &material;
            section.pixel = gpu.gamePixel[static_cast<std::size_t>(material.pixelShader)].Get();
            section.vertex = gpu.gameVertex[static_cast<std::size_t>(material.vertexShader)].Get();
            section.layout = gpu.gameLayouts[static_cast<std::size_t>(material.vertexShader)].Get();
            D3D11_BUFFER_DESC constants{};
            constants.ByteWidth = static_cast<UINT>((std::max<std::size_t>)(material.constants.size(), 1) * sizeof(material.constants[0]));
            constants.Usage = D3D11_USAGE_DEFAULT;
            constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            if (FAILED(device_->CreateBuffer(&constants, nullptr, &gpu.gameConstants[at]))) continue;
            section.constants = gpu.gameConstants[at].Get();
            bool whole = true;
            // Declared samplers no image claims keep a plain one.
            for (std::size_t slot = 0; slot < GameSlots; ++slot)
                if ((material.samplers >> slot) & 1) section.samplers[slot] = gameSamplers_[0].Get();
            for (const auto& slot : material.textures) {
                const auto& view = gpu.gameTextures[static_cast<std::size_t>(slot.texture)];
                whole = whole && view && slot.slot < GameSlots && slot.sampler < GameSlots;
                if (!whole) break;
                section.views[slot.slot] = view.Get();
                section.samplers[slot.sampler] = GameSamplerFor(look->textures[static_cast<std::size_t>(slot.texture)]);
            }
            for (const auto& slot : material.cubes) {
                const auto& view = gpu.gameCubes[static_cast<std::size_t>(slot.texture)];
                whole = whole && view && slot.slot < GameSlots && slot.sampler < GameSlots;
                if (!whole) break;
                section.views[slot.slot] = view.Get();
                // Clamped both ways, which keeps a cube's edges from showing.
                section.samplers[slot.sampler] = gameSamplers_[4].Get();
            }
            if (whole) gpu.game[at] = section;
        }
        return true;
    }

    bool Renderer::EnsureDynamicBuffer(ComPtr<ID3D11Buffer>& buffer, UINT& capacity, UINT bytes, UINT bindFlags) {
        return D3D11Util::EnsureDynamicBuffer(device_.Get(), buffer, capacity, bytes, bindFlags, bytes);
    }

    bool Renderer::WriteActorVertices() {
        const UINT bytes = static_cast<UINT>(actorScratch_.size() * sizeof(ActorVertex));
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!EnsureDynamicBuffer(actorVertices_, actorCapacity_, bytes, D3D11_BIND_VERTEX_BUFFER) || FAILED(context_->Map(actorVertices_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        std::memcpy(mapped.pData, actorScratch_.data(), bytes);
        context_->Unmap(actorVertices_.Get(), 0);
        return true;
    }

    bool Renderer::EnsureRowsBuffer(ComPtr<ID3D11Buffer>& buffer, ComPtr<ID3D11ShaderResourceView>& view, UINT& capacity, std::uint32_t rows) {
        constexpr UINT BytesPerRow = sizeof(float) * 4;
        const UINT capacityBefore = capacity;
        if (!EnsureDynamicBuffer(buffer, capacity, rows * BytesPerRow, D3D11_BIND_SHADER_RESOURCE)) return false;
        if (capacity == capacityBefore) return true;
        D3D11_SHADER_RESOURCE_VIEW_DESC description{};
        description.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        description.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        description.Buffer.NumElements = capacity / BytesPerRow;
        view.Reset();
        return SUCCEEDED(device_->CreateShaderResourceView(buffer.Get(), &description, &view));
    }

    bool Renderer::WritePalettes() {
        constexpr UINT BytesPerRow = sizeof(float) * 4;
        if (!EnsureRowsBuffer(palettes_, paletteView_, paletteCapacity_, paletteRows_)) return false;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(palettes_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        for (const auto& posed : posed_)
            if (posed.gpu) std::memcpy(static_cast<std::uint8_t*>(mapped.pData) + posed.firstRow * BytesPerRow, posed.palette.data(), posed.palette.size() * sizeof(ChampionModel::JointRows));
        context_->Unmap(palettes_.Get(), 0);
        return true;
    }

    void Renderer::PlaceActors(std::span<const Actor> actors) {
        posed_.resize(actors.size());
        modelInstances_.clear();
        weaponInstances_.clear();
        std::uint32_t rows = 0;
        palettesChanged_ = false;
        for (std::size_t i = 0; i < actors.size(); ++i) {
            PosedActor& posed = posed_[i];
            const Actor& actor = actors[i];
            const auto model = actor.pose.count ? ChampionAssets::Read(actor.look).model : nullptr;
            const auto& body = actor.body ? actor.body : model ? model->body : nullptr;
            const auto gpu = body ? bodies_.find(body.get()) : bodies_.end();
            const auto weapon = model && !actor.body && model->weapon ? bodies_.find(model->weapon.get()) : bodies_.end();
            const auto mount = model && actor.mount ? bodies_.find(actor.mount->body.get()) : bodies_.end();
            const auto settled = [this](const auto& found) { return found != bodies_.end() && (found->second.ready || found->second.failed); };
            const bool weaponSettled = !model || actor.body || !model->weapon || settled(weapon);
            const bool mountSettled = !actor.mount || settled(mount);
            if (gpu == bodies_.end() || !gpu->second.ready || !weaponSettled || !mountSettled) {
                posed.gpu = nullptr;
                continue;
            }
            const bool mounted = actor.mount && mount->second.ready;
            const auto ridden = mounted ? actor.mount : nullptr;
            if (posed.gpu != &gpu->second || posed.model != model || posed.clips != actor.clips || !(posed.pose == actor.pose) || posed.mount != ridden || (ridden && !(posed.mountPose == actor.mountPose))) {
                posed.gpu = &gpu->second;
                posed.model = model;
                posed.clips = actor.clips;
                posed.pose = actor.pose;
                posed.mount = ridden;
                posed.mountPose = actor.mountPose;
                const auto& clips = actor.clips ? *actor.clips : *model->clips;
                posed.riderEntries = clips.palette.size();
                posed.palette.resize(posed.riderEntries + (ridden ? ridden->clips->palette.size() : 0));
                if (ridden && ridden->seat >= 0) posed.seat = ChampionModel::JointPosition(*ridden->clips, actor.mountPose, ridden->seat);
                posed.stale = palettesChanged_ = true;
            }
            if (posed.firstRow != rows) {
                posed.firstRow = rows;
                palettesChanged_ = true;
            }
            posed.outline = actor.outline;
            posed.ring = actor.ring;
            posed.riderHidden = actor.riderHidden;
            posed.stealth = actor.stealth;
            posed.overlay = actor.overlay;
            const auto whole = [&](bool (*such)(const GameSection&)) {
                const std::uint32_t put = SectionsPutIn(such, actor.settings.body);
                std::uint32_t solid = 0;
                for (std::size_t at = 0; put && at < (std::min)(body->sections.size(), std::size_t{32}); ++at)
                    if (!body->sections[at].onDemand && !body->sections[at].seeThrough) solid |= 1u << at;
                return put && !(solid & ~put);
            };
            posed.faded = whole(SeeThrough);
            posed.unlined = whole(Unlined);
            rows += static_cast<std::uint32_t>(posed.palette.size()) * 3;
            modelInstances_.push_back(InstanceOf(actor, *model, posed.firstRow, ridden ? ridden->riderScale : 0));
            posed.mountGpu = ridden ? &mount->second : nullptr;
            if (ridden) {
                posed.mountInstance = static_cast<UINT>(weaponInstances_.size());
                weaponInstances_.push_back(InstanceOf(actor, *model, posed.firstRow + static_cast<std::uint32_t>(posed.riderEntries) * 3, ridden->scale));
                if (ridden->seat >= 0) SitOn(modelInstances_.back(), weaponInstances_.back(), posed.seat);
            }
            posed.weaponGpu = !posed.riderHidden && weapon != bodies_.end() && weapon->second.ready ? &weapon->second : nullptr;
            if (posed.weaponGpu) {
                posed.weaponInstance = static_cast<UINT>(weaponInstances_.size());
                weaponInstances_.push_back(modelInstances_.back());
                weaponInstances_.back().firstRow = posed.firstRow + static_cast<std::uint32_t>(model->clips->bodyEntries) * 3;
            }
        }
        paletteRows_ = rows;
    }

    void Renderer::PoseActor(PosedActor& posed) {
        if (!posed.gpu || !posed.stale) return;
        posed.stale = false;
        ChampionModel::PosePalette(posed.clips ? *posed.clips : *posed.model->clips, posed.pose, posed.palette.data());
        if (posed.mount) ChampionModel::PosePalette(*posed.mount->clips, posed.mountPose, posed.palette.data() + posed.riderEntries);
    }

    void Renderer::UploadActors(std::span<const Actor> actors) {
        if (modelInstances_.empty()) return;
        const UINT bodyBytes = static_cast<UINT>(modelInstances_.size() * sizeof(ModelInstance)), weaponBytes = static_cast<UINT>(weaponInstances_.size() * sizeof(ModelInstance));
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if ((palettesChanged_ && !WritePalettes()) || !EnsureDynamicBuffer(instances_, instanceCapacity_, bodyBytes + weaponBytes, D3D11_BIND_VERTEX_BUFFER) || FAILED(context_->Map(instances_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            // Everyone falls back to a capsule, and a later redraw starts afresh.
            posed_.clear();
            posed_.resize(actors.size());
            modelInstances_.clear();
            weaponInstances_.clear();
            return;
        }

        // Bodies first, since the rings are drawn once for each instance up to the first weapon.
        std::memcpy(mapped.pData, modelInstances_.data(), bodyBytes);
        if (weaponBytes) std::memcpy(static_cast<std::uint8_t*>(mapped.pData) + bodyBytes, weaponInstances_.data(), weaponBytes);
        context_->Unmap(instances_.Get(), 0);
    }

    void Renderer::BindModel(const GpuBody& gpu, ID3D11Buffer* instances) {
        const UINT strides[2] = {sizeof(ChampionModel::Vertex), sizeof(ModelInstance)}, offsets[2] = {0, 0};
        ID3D11Buffer* const buffers[2] = {gpu.vertices.Get(), instances};
        context_->IASetVertexBuffers(0, 2, buffers, strides, offsets);
        context_->IASetIndexBuffer(gpu.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
    }

    void Renderer::DrawCapsules() {
        if (actorScratch_.empty()) return;
        const UINT stride = sizeof(ActorVertex), offset = 0;
        context_->IASetInputLayout(actorLayout_.Get());
        context_->IASetVertexBuffers(0, 1, actorVertices_.GetAddressOf(), &stride, &offset);
        context_->VSSetShader(actorVs_.Get(), nullptr, 0);
        context_->PSSetShader(actorPs_.Get(), nullptr, 0);
        context_->Draw(static_cast<UINT>(actorScratch_.size()), 0);
    }

    void Renderer::DrawRings() {
        if (modelInstances_.empty()) return;
        const UINT strides[2] = {sizeof(RingVertex), sizeof(ModelInstance)}, offsets[2] = {0, 0};
        ID3D11Buffer* const buffers[2] = {ringVertices_.Get(), instances_.Get()};
        context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
        context_->PSSetShader(actorPs_.Get(), nullptr, 0);
        context_->IASetInputLayout(ringLayout_.Get());
        context_->IASetVertexBuffers(0, 2, buffers, strides, offsets);
        context_->VSSetShader(ringVs_.Get(), nullptr, 0);
        // Each run of models with a ring in one go.
        UINT instance = 0, first = 0, count = 0;
        const auto drawRun = [&] {
            if (!count) return;
            context_->DrawInstanced(ringVertexCount_, count, 0, first);
            modelDraws_ += 1;
            modelTriangles_ += ringVertexCount_ / 3 * count;
            count = 0;
        };

        for (const auto& posed : posed_) {
            if (!posed.gpu) continue;
            const UINT own = instance++;
            if (!posed.ring) {
                drawRun();
                continue;
            }
            if (!count) first = own;
            ++count;
        }

        drawRun();
    }

    void Renderer::DrawWhole(const GpuBody& gpu, ID3D11Buffer* instances, UINT instance, bool solidOnly) {
        BindModel(gpu, instances);
        const auto indexCount = static_cast<UINT>(solidOnly ? gpu.body->solidIndices : gpu.body->steadyIndices);
        context_->DrawIndexedInstanced(indexCount, 1, 0, 0, instance);
        modelDraws_ += 1;
        modelTriangles_ += indexCount / 3;
    }

    void Renderer::DrawWholeActor(const PosedActor& posed, UINT own, bool solidOnly) {
        const auto firstWeapon = static_cast<UINT>(modelInstances_.size());
        if (!posed.riderHidden) DrawWhole(*posed.gpu, instances_.Get(), own, solidOnly);
        if (posed.weaponGpu) DrawWhole(*posed.weaponGpu, instances_.Get(), firstWeapon + posed.weaponInstance, solidOnly);
        if (posed.mountGpu) DrawWhole(*posed.mountGpu, instances_.Get(), firstWeapon + posed.mountInstance, solidOnly);
    }

    void Renderer::GatherOutlined() {
        outlined_.clear();
        glowRects_.clear();
        const auto around = [this](const float root[3][4], float radius) { AddGlowRect(GlowRect(root, radius)); };

        // The game's outline pass takes only what is in an opaque or masked material (FSilhouetteDrawingPolicyFactory).
        const auto unlined = [this](const PosedActor& posed) {
            if (!posed.Overlaid()) return posed.unlined;
            const GameSection* game = posed.overlay.look ? OverlaySection(posed.overlay.look) : nullptr;
            return !game || Unlined(*game);
        };
        UINT instance = 0;
        for (const PosedActor& posed : posed_) {
            if (!posed.gpu) continue;
            const UINT own = instance++;
            if (!posed.outline || unlined(posed)) continue;
            outlined_.push_back({*posed.outline, own, &posed, nullptr});
            if (*posed.outline == Outline{}) continue;
            around(modelInstances_[own].root, ReachOf(posed));
            if (posed.mountGpu) around(weaponInstances_[posed.mountInstance].root, 2 * posed.mountGpu->radius);
        }
        for (const PlacedPiece& piece : solidPieces_) {
            if (!piece.outline) continue;
            outlined_.push_back({*piece.outline, piece.instance, nullptr, piece.gpu});
            around(pieceScratch_[piece.instance].root, piece.gpu->reach);
        }
        for (std::size_t i = 0; i < propScratch_.size(); ++i) {
            const PlacedProp& placed = propScratch_[i];
            if (!placed.outline) continue;
            outlined_.push_back({*placed.outline, static_cast<UINT>(i), nullptr, nullptr, placed.prop});
            around(placed.instance.root, placed.prop->mesh->radius);
        }

        // Where the shapes of two cover each other, the brighter one's light counts.
        std::sort(outlined_.begin(), outlined_.end(), [](const OutlinedThing& a, const OutlinedThing& b) {
            const auto brightness = [](const Outline& light) { return light[0] + light[1] + light[2]; };
            return brightness(a.light) < brightness(b.light);
        });
        if (outlined_.size() > MostOutlined) outlined_.erase(outlined_.begin(), outlined_.end() - MostOutlined);
    }

    bool Renderer::EnsureOutlineGlow() {
        // The game's is half as wide and high as the screen. On a smaller picture its glow is as much smaller.
        constexpr float GameTexel = 2;
        const float wanted = screenHeight_ > 0 ? GameTexel * static_cast<float>(height_) / screenHeight_ : GameTexel;
        const float texel = (std::max)(wanted, 1.0f);
        if (outlineGlow_.texture && texel == glowTexel_) return true;
        retiring_.emplace_back(std::move(outlineGlow_.texture));
        retiring_.emplace_back(std::move(outlineGlow_.view));
        retiring_.emplace_back(std::move(outlineGlow_.target));
        glowTexel_ = texel;
        const auto texels = [texel](int pixels) { return static_cast<int>(std::ceil(static_cast<float>(pixels) / texel)); };
        return MakeSurface(outlineGlow_, texels(width_), texels(height_), DXGI_FORMAT_R16G16B16A16_FLOAT);
    }

    void Renderer::MarkOutlined() {
        context_->OMSetRenderTargets(0, nullptr, depthView_.Get());
        context_->VSSetConstantBuffers(0, 1, constants_.GetAddressOf());
        context_->VSSetShaderResources(1, 1, paletteView_.GetAddressOf());
        context_->PSSetShader(nullptr, nullptr, 0);
        UINT mark = StencilFirstOutline;
        for (const OutlinedThing& thing : outlined_) {
            context_->OMSetDepthStencilState(markOutlined_.Get(), mark++);
            context_->IASetInputLayout(thing.actor ? skinLayout_.Get() : propLayout_.Get());
            context_->VSSetShader(thing.actor ? skinMarkVs_.Get() : propVs_.Get(), nullptr, 0);
            if (thing.actor) {
                DrawWholeActor(*thing.actor, thing.instance, true);
            } else if (thing.piece) {
                DrawPieceSections(*thing.piece, thing.instance, false);
            } else {
                DrawPropMesh(*thing.prop, propScratch_[thing.instance].indexCount, thing.instance, 1);
            }
        }
    }

    void Renderer::DrawOutlines() {
        ID3D11PixelShader* const glowShader = samples_ > 1 ? outlineGlowMsPs_.Get() : outlineGlowPs_.Get();
        if (!outlines_ || !stencilReadView_ || !glowShader || !EnsureOutlineGlow()) return;
        GatherOutlined();
        if (glowRects_.empty()) return;
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        MarkOutlined();

        D3D11_TEXTURE2D_DESC glow{};
        outlineGlow_.texture->GetDesc(&glow);
        const float acrossGlow = static_cast<float>(glow.Width), downGlow = static_cast<float>(glow.Height);
        OutlineConstants constants;
        for (std::size_t at = 0; at < outlined_.size(); ++at)
            std::copy(outlined_[at].light.begin(), outlined_[at].light.end(), constants.light[at].begin());
        constants.pixelsPerTexel = glowTexel_;
        constants.acrossGlow = 1 / (acrossGlow * glowTexel_);
        constants.downGlow = 1 / (downGlow * glowTexel_);
        context_->UpdateSubresource(outlineConstants_.Get(), 0, nullptr, &constants, 0, 0);
        context_->PSSetConstantBuffers(4, 1, outlineConstants_.GetAddressOf());
        context_->IASetInputLayout(nullptr);
        context_->VSSetShader(screenVs_.Get(), nullptr, 0);
        context_->RSSetState(scissorRaster_.Get());

        constexpr float Dark[4] = {};
        context_->ClearRenderTargetView(outlineGlow_.target.Get(), Dark);
        context_->OMSetRenderTargets(1, outlineGlow_.target.GetAddressOf(), nullptr);
        const D3D11_VIEWPORT glowViewport{0, 0, acrossGlow, downGlow, 0, 1};
        context_->RSSetViewports(1, &glowViewport);
        context_->PSSetShader(glowShader, nullptr, 0);
        context_->PSSetShaderResources(8, 1, stencilReadView_.GetAddressOf());
        for (const D3D11_RECT& rect : glowRects_) {
            const auto texel = [this](LONG pixel) { return static_cast<LONG>(static_cast<float>(pixel) / glowTexel_); };
            const D3D11_RECT texels{texel(rect.left), texel(rect.top), texel(rect.right) + 1, texel(rect.bottom) + 1};
            context_->RSSetScissorRects(1, &texels);
            context_->Draw(3, 0);
        }

        ID3D11ShaderResourceView* const none = nullptr;
        context_->PSSetShaderResources(8, 1, &none);
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), depthView_.Get());
        context_->OMSetDepthStencilState(besideOutlined_.Get(), StencilFirstOutline);
        context_->OMSetBlendState(addBlend_.Get(), nullptr, 0xffffffff);
        context_->RSSetViewports(1, &viewport_);
        context_->PSSetShader(outlinePs_.Get(), nullptr, 0);
        context_->PSSetShaderResources(0, 1, outlineGlow_.view.GetAddressOf());
        context_->PSSetSamplers(3, 1, clampSampler_.GetAddressOf());
        for (const D3D11_RECT& rect : glowRects_) {
            context_->RSSetScissorRects(1, &rect);
            context_->Draw(3, 0);
        }

        modelDraws_ += 2 * glowRects_.size();
        context_->PSSetShaderResources(0, 1, &none);
        ID3D11SamplerState* const noSampler = nullptr;
        context_->PSSetSamplers(3, 1, &noSampler);
        ID3D11Buffer* const noBlock = nullptr;
        context_->PSSetConstantBuffers(4, 1, &noBlock);
        context_->RSSetState(raster_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
    }

    float Renderer::ReachOf(const PosedActor& posed) {
        // Bodies stand on their origin, so twice their radius at rest from it covers them, posed or not.
        return 2 * (std::max)(posed.gpu->radius, posed.weaponGpu ? posed.weaponGpu->radius : 0);
    }

    D3D11_RECT Renderer::GlowRect(const float root[3][4], float radius) const {
        const Float3 center{root[0][3], root[1][3], root[2][3]};
        radius *= std::sqrt(root[0][0] * root[0][0] + root[1][0] * root[1][0] + root[2][0] * root[2][0]);
        // OutlineSpread reaches two texels past a shape and the filter as it is laid over the picture one more.
        const auto pixels = static_cast<LONG>(std::ceil(3 * glowTexel_));
        float low[2] = {1, 1}, high[2] = {-1, -1};
        for (int corner = 0; corner < 8; ++corner) {
            const float at[4] = {center.x + (corner & 1 ? radius : -radius), center.y + (corner & 2 ? radius : -radius), center.z + (corner & 4 ? radius : -radius), 1};
            float clip[4]{};
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column)
                    clip[row] += worldToClip_.m[row][column] * at[column];
            if (clip[3] <= 0.001f) return {0, 0, width_, height_};
            for (int axis = 0; axis < 2; ++axis) {
                const float onView = std::clamp(clip[axis] / clip[3], -2.0f, 2.0f);
                low[axis] = (std::min)(low[axis], onView);
                high[axis] = (std::max)(high[axis], onView);
            }
        }

        const auto across = [this](float x) { return std::clamp(static_cast<LONG>(std::floor((x * 0.5f + 0.5f) * static_cast<float>(width_))), LONG{0}, static_cast<LONG>(width_)); };
        const auto down = [this](float y) { return std::clamp(static_cast<LONG>(std::floor((0.5f - y * 0.5f) * static_cast<float>(height_))), LONG{0}, static_cast<LONG>(height_)); };
        return {(std::max)(across(low[0]) - pixels, LONG{0}), (std::max)(down(high[1]) - pixels, LONG{0}), (std::min)(across(high[0]) + pixels, static_cast<LONG>(width_)), (std::min)(down(low[1]) + pixels, static_cast<LONG>(height_))};
    }

    void Renderer::AddGlowRect(D3D11_RECT rect) {
        if (rect.left >= rect.right || rect.top >= rect.bottom) return;
        for (std::size_t i = 0; i < glowRects_.size();) {
            const D3D11_RECT& other = glowRects_[i];
            if (rect.left < other.right && other.left < rect.right && rect.top < other.bottom && other.top < rect.bottom) {
                rect = {(std::min)(rect.left, other.left), (std::min)(rect.top, other.top), (std::max)(rect.right, other.right), (std::max)(rect.bottom, other.bottom)};
                glowRects_.erase(glowRects_.begin() + static_cast<std::ptrdiff_t>(i));
                i = 0;
            } else {
                ++i;
            }
        }

        glowRects_.push_back(rect);
    }

    void Renderer::DrawSections(const GpuBody& gpu, ID3D11Buffer* instances, UINT instance, const MapLight::Light* gameLight, std::span<const ChampionLook::Setting> settings, ID3D11RasterizerState* solidRaster) {
        BindModel(gpu, instances);
        const auto& mesh = *gpu.body;
        bool gameBound = false;
        for (std::size_t at = 0; at < mesh.sections.size(); ++at) {
            const auto& section = mesh.sections[at];
            const GameSection* const worn = WornSection(gpu, at, settings);
            // Without the game's shading, a see-through section shows as a solid one if it has an image.
            if (section.onDemand || (worn ? SeeThrough(*worn) : section.seeThrough && section.image < 0)) continue;
            const GameSection* const game = gameLight ? worn : nullptr;
            const bool cutout = section.image >= 0 && mesh.images[section.image].cutout;
            if (solidRaster) context_->RSSetState(cutout ? raster_.Get() : solidRaster);
            if (game) {
                BindGameSection(*game, at, *gameLight, settings);
                gameBound = true;
            } else {
                if (gameBound) RestoreLitInputs();
                gameBound = false;
                const auto viewOr = [&gpu](int image, const ComPtr<ID3D11ShaderResourceView>& otherwise) { return image >= 0 ? gpu.views[image].Get() : otherwise.Get(); };
                ID3D11ShaderResourceView* const diffuse = viewOr(section.image, greyView_);
                ID3D11ShaderResourceView* const others[3] = {viewOr(section.normal, flatView_), viewOr(section.specular, nothingView_), viewOr(section.masks, nothingView_)};
                context_->PSSetShader(cutout ? litCutoutPs_.Get() : litPs_.Get(), nullptr, 0);
                context_->PSSetShaderResources(0, 1, &diffuse);
                context_->PSSetShaderResources(2, 3, others);
                context_->PSSetConstantBuffers(2, 1, gpu.materials[at].GetAddressOf());
            }
            context_->DrawIndexedInstanced(section.indexCount, 1, section.firstIndex, 0, instance);
            modelDraws_ += 1;
            modelTriangles_ += section.indexCount / 3;
        }
        if (gameBound) RestoreLitInputs();
    }

    const Renderer::GameSection* Renderer::WornSection(const GpuBody& gpu, std::size_t at, std::span<const ChampionLook::Setting> settings) {
        const GameSection* const own = at < gpu.game.size() && gpu.game[at] ? &*gpu.game[at] : nullptr;
        const auto put = std::ranges::find_if(settings, [at](const ChampionLook::Setting& setting) { return setting.instead && at < 32 && (setting.sections >> at & 1); });
        const GameSection* const instead = put != settings.end() ? OverlaySection(put->instead->look) : nullptr;
        if (!instead) return own;
        wornScratch_ = *instead;
        if (own) TakeOverImages(wornScratch_, *own, put->instead->takesOver);
        return &wornScratch_;
    }

    void Renderer::TakeOverImages(GameSection& laid, const GameSection& own, std::span<const std::string> parameters) {
        for (const auto& from : own.material->textures) {
            if (std::ranges::find(parameters, from.parameter) == parameters.end()) continue;
            for (const auto& to : laid.material->textures) {
                if (to.parameter != from.parameter) continue;
                laid.views[to.slot] = own.views[from.slot];
                laid.samplers[to.sampler] = own.samplers[from.sampler];
            }
        }
    }

    std::uint32_t Renderer::SectionsPutIn(bool (*such)(const GameSection&), std::span<const ChampionLook::Setting> settings) {
        std::uint32_t sections = 0;
        for (const ChampionLook::Setting& setting : settings) {
            const GameSection* const instead = setting.instead ? OverlaySection(setting.instead->look) : nullptr;
            if (instead && such(*instead)) sections |= setting.sections;
        }
        return sections;
    }

    void Renderer::BindGameSection(const GameSection& game, std::size_t section, const MapLight::Light& light, std::span<const ChampionLook::Setting> settings) {
        const auto& constants = game.material->constants;
        gameScratch_.assign(constants.begin(), constants.end());
        ChampionLook::Apply(*game.material, section, settings, static_cast<float>(clock_), gameScratch_);
        if (game.material->lit) gameScratch_[game.material->lightColorRegister] = {light.color[0], light.color[1], light.color[2], 0};
        if (game.material->skyLight) {
            const auto sky = MapLight::SkyLightOf(light);
            gameScratch_[game.material->upperSkyRegister] = {sky.upper[0], sky.upper[1], sky.upper[2], 0};
            gameScratch_[game.material->lowerSkyRegister] = {sky.lower[0], sky.lower[1], sky.lower[2], 0};
        } else if (game.material->lit) {
            std::copy(light.harmonics.begin(), light.harmonics.end(), gameScratch_.begin() + game.material->harmonicsRegister);
        }

        context_->UpdateSubresource(game.constants, 0, nullptr, gameScratch_.data(), 0, 0);
        context_->IASetInputLayout(game.layout);
        context_->VSSetShader(game.vertex, nullptr, 0);
        context_->PSSetShader(game.pixel, nullptr, 0);
        ID3D11Buffer* const blocks[3] = {game.constants, nullptr, gameGlobals_.Get()};
        context_->PSSetConstantBuffers(0, 3, blocks);
        context_->PSSetShaderResources(0, GameSlots, game.views.data());
        if (game.material->readsFrameDepth) context_->PSSetShaderResources(1, 1, farDepthView_.GetAddressOf());
        if (game.material->readsSceneColor) context_->PSSetShaderResources(1, 1, behindLinearView_.GetAddressOf());
        context_->PSSetSamplers(0, GameSlots, game.samplers.data());
    }

    void Renderer::RestoreLitInputs() {
        ID3D11ShaderResourceView* const none[GameSlots] = {};
        context_->PSSetShaderResources(0, GameSlots, none);
        ID3D11SamplerState* const noSamplers[GameSlots] = {};
        context_->PSSetSamplers(0, GameSlots, noSamplers);
        BindLitInputs();
        context_->IASetInputLayout(skinLayout_.Get());
        context_->VSSetShader(skinVs_.Get(), nullptr, 0);
    }

    UINT Renderer::StencilOf(UINT instance) {
        return StencilFirstModel + instance % (StencilPastModels - StencilFirstModel);
    }

    UINT Renderer::PieceStencilOf(UINT instance) {
        return StencilFirstPiece + instance % (StencilFirstOutline - StencilFirstPiece);
    }

    void Renderer::DrawModels(std::span<const Actor> actors, std::span<const PointLight> lights) {
        if (modelInstances_.empty()) return;
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), depthView_.Get());
        context_->IASetInputLayout(skinLayout_.Get());
        context_->VSSetShader(skinVs_.Get(), nullptr, 0);
        const auto firstWeapon = static_cast<UINT>(modelInstances_.size());
        const auto stealthed = [](const PosedActor& posed) { return posed.stealth.look != StealthLook::None; };
        UINT instance = 0;
        for (std::size_t i = 0; i < posed_.size(); ++i) {
            const PosedActor& posed = posed_[i];
            if (!posed.gpu) continue;
            const UINT own = instance++;
            if (stealthed(posed)) continue;
            context_->OMSetDepthStencilState(depthWriteMarked_.Get(), StencilOf(own));
            const Float3 at = ToMap(actors[i].where);
            WriteModelLight(actorLights_[i], actors[i].glow, at, lights);
            // An ability's glow is the view's own, which the game's shaders can't show.
            const MapLight::Light gameLight = WithPointLights(actorLights_[i], at, lights);
            const MapLight::Light* const game = GameShading() && actors[i].glow == Glow{} ? &gameLight : nullptr;
            if (!posed.Overlaid() && !posed.riderHidden) {
                DrawSections(*posed.gpu, instances_.Get(), own, game, actors[i].settings.body);
                if (posed.weaponGpu) DrawSections(*posed.weaponGpu, instances_.Get(), firstWeapon + posed.weaponInstance, game, actors[i].settings.weapon);
            }
            if (posed.mountGpu) DrawSections(*posed.mountGpu, instances_.Get(), firstWeapon + posed.mountInstance, game);
        }

        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        DrawSeeThroughActors(actors, lights);
        DrawOverlays(actors, lights, true);
        if (std::none_of(posed_.begin(), posed_.end(), [&](const PosedActor& posed) { return posed.gpu && stealthed(posed); })) return;
        BeginStealth();
        instance = 0;
        for (const PosedActor& posed : posed_) {
            if (!posed.gpu) continue;
            const UINT own = instance++;
            if (!stealthed(posed)) continue;
            context_->OMSetDepthStencilState(depthWriteMarked_.Get(), StencilOf(own));
            WriteStealth(posed.stealth);
            DrawWholeActor(posed, own);
        }

        EndStealth();
    }

    void Renderer::DrawOverlays(std::span<const Actor> actors, std::span<const PointLight> lights, bool writingDepth) {
        const auto writesDepth = [this](const Overlay& overlay) {
            const GameSection* game = overlay.look ? OverlaySection(overlay.look) : nullptr;
            return !game || game->material->blend < ChampionLook::Blend::Translucent || game->material->depthFirst;
        };
        const auto firstWeapon = static_cast<UINT>(modelInstances_.size());
        UINT instance = 0;
        for (std::size_t i = 0; i < posed_.size(); ++i) {
            const PosedActor& posed = posed_[i];
            if (!posed.gpu) continue;
            const UINT own = instance++;
            if (!posed.Overlaid() || posed.riderHidden || writesDepth(posed.overlay) != writingDepth) continue;
            context_->OMSetDepthStencilState(depthWriteMarked_.Get(), StencilOf(own));
            const Float3 at = ToMap(actors[i].where);
            WriteModelLight(actorLights_[i], Glow{}, at, lights);
            const std::pair<const GpuBody*, UINT> parts[] = {{posed.gpu, own}, {posed.weaponGpu, firstWeapon + posed.weaponInstance}};
            DrawOverlaid(posed.overlay, WithPointLights(actorLights_[i], at, lights), instances_.Get(), parts);
        }
    }

    void Renderer::DrawOverlaid(const Overlay& overlay, const MapLight::Light& light, ID3D11Buffer* instances, std::span<const std::pair<const GpuBody*, UINT>> parts) {
        const GameSection* game = overlay.look ? OverlaySection(overlay.look) : nullptr;
        if (game && game->material->readsSceneColor) CopyPicture();
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), depthView_.Get());
        RestoreLitInputs();
        context_->OMSetBlendState(GameBlend(game ? game->material->blend : ChampionLook::Blend::Additive), nullptr, 0xffffffff);
        if (game) {
            context_->RSSetState(game->material->twoSided ? raster_.Get() : handsRaster_.Get());
            agingScratch_.clear();
            for (const auto& parameter : game->material->aging)
                agingScratch_.push_back({parameter.name, MaterialCurves::ValueAt(parameter, overlay.age)});
            agingScratch_.insert(agingScratch_.end(), overlay.settings.begin(), overlay.settings.end());
            BindGameSection(*game, 0, light, agingScratch_);
        } else {
            context_->PSSetShader(overlayPs_.Get(), nullptr, 0);
            const StealthConstants constants{overlay.glow, overlay.clock, 1};
            context_->UpdateSubresource(stealthConstants_.Get(), 0, nullptr, &constants, 0, 0);
            context_->PSSetConstantBuffers(5, 1, stealthConstants_.GetAddressOf());
        }
        const auto draw = [&] {
            for (const auto& [gpu, at] : parts) {
                if (!gpu) continue;
                BindModel(*gpu, instances);
                const auto indexCount = static_cast<UINT>(gpu->body->steadyIndices);
                context_->DrawIndexedInstanced(indexCount, 1, 0, 0, at);
                modelDraws_ += 1;
                modelTriangles_ += indexCount / 3;
            }
        };
        if (game && game->material->depthFirst) {
            context_->PSSetShader(nullptr, nullptr, 0);
            draw();
            context_->PSSetShader(game->pixel, nullptr, 0);
        }
        // Without its depth first, every layer of a see-through one shows through those before it.
        if (game && game->material->blend >= ChampionLook::Blend::Translucent) context_->OMSetDepthStencilState(depthInFront_.Get(), 0);
        draw();

        RestoreLitInputs();
        context_->RSSetState(raster_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        ID3D11Buffer* const noBlock = nullptr;
        context_->PSSetConstantBuffers(5, 1, &noBlock);
    }

    void Renderer::DrawSheens(std::span<const Actor> actors) {
        const auto firstWeapon = static_cast<UINT>(modelInstances_.size());
        UINT instance = 0;
        for (std::size_t i = 0; i < posed_.size(); ++i) {
            const PosedActor& posed = posed_[i];
            if (!posed.gpu) continue;
            const UINT own = instance++;
            const Sheen& sheen = actors[i].sheen;
            if ((!sheen.body && !sheen.weapon) || posed.riderHidden || posed.stealth.look != StealthLook::None) continue;
            const D3D11_RECT within = GlowRect(modelInstances_[own].root, ReachOf(posed));
            if (within.left >= within.right || within.top >= within.bottom) continue;
            const EffectsGpu::Targets targets = EffectsTargets(width_, height_);
            const bool pastWhite = EffectsRenderer().CopyIntoFloat(targets, within);
            context_->OMSetRenderTargets(1, pastWhite ? &targets.floatCopy : &targets.linear, targets.depth);
            context_->OMSetDepthStencilState(depthInFront_.Get(), 0);
            const ChampionLook::Setting share{sheen.share, {sheen.strength, sheen.strength, sheen.strength, sheen.strength}};
            DrawSheen(sheen.body, share, posed.gpu, own);
            DrawSheen(sheen.weapon, share, posed.weaponGpu, firstWeapon + posed.weaponInstance);
            if (pastWhite) EffectsRenderer().CopyBack(targets, within);
            RestoreLitInputs();
            context_->RSSetState(raster_.Get());
            context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        }
    }

    void Renderer::DrawSheen(const std::shared_ptr<const ChampionLook::Look>& look, const ChampionLook::Setting& share, const GpuBody* gpu, UINT instance) {
        const GameSection* laid = look && gpu ? OverlaySection(look) : nullptr;
        if (!laid) return;
        context_->OMSetBlendState(GameBlend(laid->material->blend), nullptr, 0xffffffff);
        context_->RSSetState(laid->material->twoSided ? raster_.Get() : handsRaster_.Get());
        // It takes the relief and the holes of what it lies on.
        const std::string reliefAndHoles[] = {"normal", "opacitymsk"};
        BindModel(*gpu, instances_.Get());
        for (std::size_t at = 0; at < gpu->body->sections.size(); ++at) {
            const auto& section = gpu->body->sections[at];
            if (section.onDemand) continue;
            GameSection worn = *laid;
            if (at < gpu->game.size() && gpu->game[at]) TakeOverImages(worn, *gpu->game[at], reliefAndHoles);
            BindGameSection(worn, 0, {}, {&share, 1});
            context_->DrawIndexedInstanced(section.indexCount, 1, section.firstIndex, 0, instance);
            modelDraws_ += 1;
            modelTriangles_ += section.indexCount / 3;
        }
    }

    ID3D11BlendState* Renderer::GameBlend(ChampionLook::Blend blend) const {
        using ChampionLook::Blend;
        return blend == Blend::Translucent ? blend_.Get() : blend == Blend::Modulate ? modulateBlend_.Get() : blend <= Blend::Masked ? nullptr : addBlend_.Get();
    }

    void Renderer::DrawSeeThroughActors(std::span<const Actor> actors, std::span<const PointLight> lights) {
        const auto shows = [this](const GpuBody* gpu, std::span<const ChampionLook::Setting> settings) { return gpu && (gpu->body->solidIndices < gpu->body->steadyIndices || SectionsPutIn(SeeThrough, settings)); };
        const auto firstWeapon = static_cast<UINT>(modelInstances_.size());
        UINT instance = 0;
        for (std::size_t i = 0; i < posed_.size(); ++i) {
            const PosedActor& posed = posed_[i];
            if (!posed.gpu) continue;
            const UINT own = instance++;
            if (posed.stealth.look != StealthLook::None) continue;
            const bool ownShow = !posed.Overlaid() && !posed.riderHidden && (shows(posed.gpu, actors[i].settings.body) || shows(posed.weaponGpu, actors[i].settings.weapon));
            if (!ownShow && !shows(posed.mountGpu, {})) continue;
            const Float3 at = ToMap(actors[i].where);
            WriteModelLight(actorLights_[i], Glow{}, at, lights);
            const MapLight::Light light = WithPointLights(actorLights_[i], at, lights);
            if (ownShow) {
                DrawSeeThrough(*posed.gpu, instances_.Get(), own, light, actors[i].settings.body);
                if (posed.weaponGpu) DrawSeeThrough(*posed.weaponGpu, instances_.Get(), firstWeapon + posed.weaponInstance, light, actors[i].settings.weapon);
            }
            if (posed.mountGpu) DrawSeeThrough(*posed.mountGpu, instances_.Get(), firstWeapon + posed.mountInstance, light, {});
        }
    }

    bool Renderer::DrawSeeThrough(const GpuBody& gpu, ID3D11Buffer* instances, UINT instance, const MapLight::Light& light, std::span<const ChampionLook::Setting> settings, bool onDemand, Mixers mixers) {
        const auto& mesh = *gpu.body;
        if (mesh.solidIndices == (onDemand ? mesh.indices.size() : mesh.steadyIndices) && !SectionsPutIn(SeeThrough, settings)) return false;
        const auto shownOf = [&](std::size_t at) {
            const bool demanded = mesh.sections[at].onDemand;
            const GameSection* const worn = demanded && !onDemand ? nullptr : WornSection(gpu, at, settings);
            return worn && (demanded || SeeThrough(*worn)) ? worn : nullptr;
        };
        bool readsPicture = false, mixes = false;
        for (std::size_t at = 0; at < mesh.sections.size(); ++at) {
            const GameSection* const shown = shownOf(at);
            readsPicture = readsPicture || (shown && shown->material->readsSceneColor);
            mixes = mixes || (shown && shown->material->mixesItself);
        }
        // Drawn alone, they take the picture that was copied when they were left out.
        if (readsPicture && mixers != Mixers::Alone) CopyPicture();
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), depthView_.Get());
        BindModel(gpu, instances);
        for (std::size_t at = 0; at < mesh.sections.size(); ++at) {
            const auto& section = mesh.sections[at];
            const GameSection* const shown = shownOf(at);
            if (!shown || mixers == (shown->material->mixesItself ? Mixers::LeftOut : Mixers::Alone)) continue;
            const GameSection& game = *shown;
            const auto draw = [&] {
                context_->DrawIndexedInstanced(section.indexCount, 1, section.firstIndex, 0, instance);
                modelDraws_ += 1;
                modelTriangles_ += section.indexCount / 3;
            };
            context_->RSSetState(game.material->twoSided ? raster_.Get() : handsRaster_.Get());
            context_->OMSetBlendState(game.material->mixesItself ? nullptr : GameBlend(game.material->blend), nullptr, 0xffffffff);
            BindGameSection(game, at, light, settings);
            if (game.material->depthFirst) {
                context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
                context_->PSSetShader(nullptr, nullptr, 0);
                draw();
                context_->PSSetShader(game.pixel, nullptr, 0);
            }
            context_->OMSetDepthStencilState(depthInFront_.Get(), 0);
            draw();
        }
        RestoreLitInputs();
        context_->RSSetState(raster_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        return mixes;
    }

    const Renderer::GameSection* Renderer::OverlaySection(const std::shared_ptr<const ChampionLook::Look>& look) {
        auto& [kept, gpu] = overlays_[look.get()];
        if (!kept) {
            kept = look;
            UploadGameLook(gpu, look.get(), 1, [] { return false; });
        }
        return !gpu.game.empty() && gpu.game[0] ? &*gpu.game[0] : nullptr;
    }

    void Renderer::CopyPicture() {
        // Averaged as light, as the game averages its picture before finishing it.
        if (samples_ > 1)
            context_->ResolveSubresource(behind_.Get(), 0, multisampled_.Get(), 0, LightFormat(pastWhite_));
        else
            context_->CopyResource(behind_.Get(), multisampled_.Get());
    }

    void Renderer::BeginStealth() {
        CopyPicture();
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), depthView_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->IASetInputLayout(skinLayout_.Get());
        context_->VSSetShader(skinVs_.Get(), nullptr, 0);
        context_->PSSetShader(stealthPs_.Get(), nullptr, 0);
        context_->PSSetConstantBuffers(5, 1, stealthConstants_.GetAddressOf());
        context_->PSSetShaderResources(9, 1, behindLinearView_.GetAddressOf());
        context_->PSSetSamplers(3, 1, clampSampler_.GetAddressOf());
    }

    void Renderer::WriteStealth(const Stealth& stealth) {
        const StealthConstants constants{stealth.look == StealthLook::Enemy ? EnemyStealthOutline : FriendStealthOutline, stealth.clock, stealth.visible};
        context_->UpdateSubresource(stealthConstants_.Get(), 0, nullptr, &constants, 0, 0);
    }

    void Renderer::EndStealth() {
        ID3D11Buffer* const noBlock = nullptr;
        context_->PSSetConstantBuffers(5, 1, &noBlock);
        ID3D11ShaderResourceView* const noView = nullptr;
        context_->PSSetShaderResources(9, 1, &noView);
        ID3D11SamplerState* const noSampler = nullptr;
        context_->PSSetSamplers(3, 1, &noSampler);
        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
    }

    void Renderer::DrawShadowTiles(std::span<const Actor> actors) {
        casters_.clear();
        ID3D11PixelShader* const shadowShader = samples_ > 1 ? shadowMsPs_.Get() : shadowPs_.Get();
        if (!shadowTarget_ || shadowAtlasSize_ == 0 || !shadowShader || !depthReadOnlyView_ || !light_ || modelInstances_.empty()) return;
        constexpr float TileShare = 1.0f / ShadowTilesAcross;
        const float TileSize = static_cast<float>(shadowAtlasSize_ / ShadowTilesAcross);
        const float Texel = 1.0f / static_cast<float>(shadowAtlasSize_);
        // The light environment's light and shadow distances, in the model's bounding radii past its middle.
        constexpr float WholeFor = 1, GoneAt = 7, TileReach = 1.5f, MountReach = 1.3f;
        UINT instance = 0;
        for (std::size_t i = 0; i < posed_.size(); ++i) {
            const PosedActor& posed = posed_[i];
            if (!posed.gpu) continue;
            const UINT own = instance++;
            // The stealth material and the effect materials laid over a model are see-through and cast nothing.
            if (posed.stealth.look != StealthLook::None || posed.Overlaid() || posed.faded) continue;
            const MapLight::Light& light = actorLights_[i];
            if (casters_.size() >= ShadowTilesAcross * ShadowTilesAcross || (std::min)({light.shadow[0], light.shadow[1], light.shadow[2]}) >= 1) continue;
            const ModelInstance& placed = modelInstances_[own];
            const float scale = std::sqrt(placed.root[0][0] * placed.root[0][0] + placed.root[1][0] * placed.root[1][0] + placed.root[2][0] * placed.root[2][0]);
            // The engine measures by the pawn's bounds, which aren't read: the mesh at rest stands in for them.
            const float radius = posed.gpu->radius * scale;
            float reach = radius * TileReach;
            if (posed.mountGpu) {
                const ModelInstance& mount = weaponInstances_[posed.mountInstance];
                reach = (std::max)(reach, posed.mountGpu->radius * MountReach * std::sqrt(mount.root[0][0] * mount.root[0][0] + mount.root[1][0] * mount.root[1][0] + mount.root[2][0] * mount.root[2][0]));
            }
            Caster caster;
            PlaceShadow(caster.constants, ToMap(actors[i].where), {-light.toShadowLight[0], -light.toShadowLight[2], -light.toShadowLight[1]}, reach);
            const auto tile = static_cast<UINT>(casters_.size());
            const float column = static_cast<float>(tile % ShadowTilesAcross), line = static_cast<float>(tile / ShadowTilesAcross);
            const float inAtlas[4] = {TileShare, TileShare, column * TileShare, line * TileShare};
            std::copy(inAtlas, inAtlas + 4, caster.constants.tile);
            std::copy(light.shadow.begin(), light.shadow.end(), caster.constants.leftInShadow);
            const auto depthAt = [reach](float past) { return (past + reach) * 0.5f / reach; };
            caster.constants.wholeUntil = depthAt(radius * WholeFor);
            caster.constants.end = depthAt(radius * GoneAt);
            caster.constants.perFade = 1 / (caster.constants.end - caster.constants.wholeUntil);
            caster.constants.texel = Texel;
            caster.tile = {column * TileSize, line * TileSize, TileSize, TileSize, 0, 1};
            caster.stencil = StencilOf(own);
            if (casters_.empty()) {
                ID3D11ShaderResourceView* const none = nullptr;
                context_->PSSetShaderResources(7, 1, &none);
                context_->OMSetRenderTargets(0, nullptr, shadowTarget_.Get());
                context_->ClearDepthStencilView(shadowTarget_.Get(), D3D11_CLEAR_DEPTH, 1, 0);
                context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
                context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
                context_->IASetInputLayout(skinLayout_.Get());
                context_->VSSetShader(shadowCastVs_.Get(), nullptr, 0);
                context_->PSSetShader(nullptr, nullptr, 0);
            }
            context_->RSSetViewports(1, &caster.tile);
            context_->UpdateSubresource(casterConstants_.Get(), 0, nullptr, &caster.constants, 0, 0);
            DrawWholeActor(posed, own, true);
            casters_.push_back(caster);
        }
    }

    void Renderer::DrawShadows() {
        if (casters_.empty()) return;
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), depthReadOnlyView_.Get());
        ID3D11ShaderResourceView* const inputs[2] = {depthReadView_.Get(), shadowView_.Get()};
        context_->PSSetShaderResources(6, 2, inputs);
        context_->OMSetBlendState(shadowBlend_.Get(), nullptr, 0xffffffff);
        context_->RSSetState(shadowRaster_.Get());
        context_->IASetInputLayout(nullptr);
        context_->VSSetShader(shadowBoxVs_.Get(), nullptr, 0);
        context_->PSSetShader(samples_ > 1 ? shadowMsPs_.Get() : shadowPs_.Get(), nullptr, 0);
        for (const Caster& caster : casters_) {
            context_->OMSetDepthStencilState(shadowOnOthers_.Get(), caster.stencil);
            context_->UpdateSubresource(casterConstants_.Get(), 0, nullptr, &caster.constants, 0, 0);
            context_->Draw(36, 0);
        }

        modelDraws_ += casters_.size();
        ID3D11ShaderResourceView* const none[2] = {nullptr, nullptr};
        context_->PSSetShaderResources(6, 2, none);
        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->RSSetState(raster_.Get());
    }

    void Renderer::DrawDarkness(const Darkness& darkness) {
        ID3D11PixelShader* const shader = samples_ > 1 ? darknessMsPs_.Get() : darknessPs_.Get();
        if (!shader || !depthReadView_) return;
        const float constants[4] = {darkness.from * MetresPerUnit, darkness.density / MetresPerUnit};
        context_->UpdateSubresource(darknessConstants_.Get(), 0, nullptr, constants, 0, 0);
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), nullptr);
        context_->PSSetShaderResources(6, 1, depthReadView_.GetAddressOf());
        context_->PSSetConstantBuffers(9, 1, darknessConstants_.GetAddressOf());
        context_->OMSetBlendState(shadowBlend_.Get(), nullptr, 0xffffffff);
        context_->OMSetDepthStencilState(nullptr, 0);
        context_->IASetInputLayout(nullptr);
        context_->VSSetShader(screenVs_.Get(), nullptr, 0);
        context_->PSSetShader(shader, nullptr, 0);
        context_->Draw(3, 0);
        ID3D11ShaderResourceView* const none = nullptr;
        context_->PSSetShaderResources(6, 1, &none);
        ID3D11Buffer* const noBlock = nullptr;
        context_->PSSetConstantBuffers(9, 1, &noBlock);
        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    }

    // Lights everyone and draws the shadow tiles, all before the picture is begun: a tile-based GPU writes the whole picture
    // out and reads it back whenever another target is drawn into in the middle of it. The crew's job poses them first.
    void Renderer::PrepareActors(std::span<const Actor> actors, Crew::Job& posing) {
        modelDraws_ = modelTriangles_ = 0;
        StageProbe::Mark(context_.Get(), "actor-light");
        actorLights_.resize(actors.size());
        for (std::size_t i = 0; i < actors.size(); ++i) {
            if (!posed_[i].gpu) continue;
            actorLights_[i] = actors[i].thrown ? ThrownLight() : PawnLight(actors[i].lit, actors[i].where);
            if (actors[i].skyLight) KeepSkyLight(actorLights_[i]);
        }

        StageProbe::Mark(context_.Get(), "pose");
        {
            FightProbe::Timed fightProbePose(FightProbe::Current().pose);
            posing.FinishFirst();
        }
        UploadActors(actors);
        StageProbe::Mark(context_.Get(), "capsules");
        actorScratch_.clear();
        for (std::size_t i = 0; i < actors.size(); ++i)
            if (!posed_[i].gpu) AddCapsule(actorScratch_, actors[i]);
        if (!actorScratch_.empty() && !WriteActorVertices()) actorScratch_.clear();
        StageProbe::Mark(context_.Get(), "shadow-tiles");
        context_->RSSetState(raster_.Get());
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        BindLitInputs();
        if (!modelInstances_.empty()) context_->VSSetShaderResources(1, 1, paletteView_.GetAddressOf());
        DrawShadowTiles(actors);
    }

    void Renderer::DrawActors(std::span<const Actor> actors, std::span<const PointLight> lights) {
        StageProbe::Mark(context_.Get(), "models");
        if (!modelInstances_.empty()) context_->VSSetShaderResources(1, 1, paletteView_.GetAddressOf());
        context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        DrawCapsules();
        DrawModels(actors, lights);
    }

    bool Renderer::WriteHandPalette(const ChampionAssets::Hands& seen, const Hands& hands) {
        const auto& clips = *seen.clips;
        handPalette_.resize(clips.palette.size());
        ChampionModel::PosePalette(clips, hands.pose, handPalette_.data());
        constexpr std::uint32_t RowsPerJoint = 3;
        if (!EnsureRowsBuffer(handRows_, handRowsView_, handRowsCapacity_, static_cast<std::uint32_t>(handPalette_.size()) * RowsPerJoint)) return false;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(handRows_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        std::memcpy(mapped.pData, handPalette_.data(), handPalette_.size() * sizeof(ChampionModel::JointRows));
        context_->Unmap(handRows_.Get(), 0);
        return true;
    }

    bool Renderer::WriteHandInstances(const EyeFrame& eye, std::size_t armsEntries, float lowered) {
        constexpr float MostTip = 40 * RadiansPerDegree, MostSink = 0.2f;
        const float tip = lowered * MostTip, sink = lowered * MostSink, c = std::cos(tip), s = std::sin(tip);
        const Float3 ahead{-eye.back.x, -eye.back.y, -eye.back.z};
        const Float3 forward{ahead.x * c - eye.up.x * s, ahead.y * c - eye.up.y * s, ahead.z * c - eye.up.z * s};
        const Float3 up{eye.up.x * c + ahead.x * s, eye.up.y * c + ahead.y * s, eye.up.z * c + ahead.z * s};
        ModelInstance arms{{{forward.x, up.x, eye.right.x, -eye.up.x * sink}, {forward.y, up.y, eye.right.y, -eye.up.y * sink}, {forward.z, up.z, eye.right.z, -eye.up.z * sink}}, 0, 0};
        ModelInstance weapon = arms;
        weapon.firstRow = static_cast<std::uint32_t>(armsEntries) * 3;
        const ModelInstance both[2] = {arms, weapon};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!EnsureDynamicBuffer(handInstances_, handInstanceCapacity_, sizeof(both), D3D11_BIND_VERTEX_BUFFER) || FAILED(context_->Map(handInstances_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        std::memcpy(mapped.pData, both, sizeof(both));
        context_->Unmap(handInstances_.Get(), 0);
        return true;
    }

    const Renderer::GpuBody* Renderer::DrawHands(const Camera& camera, const Hands& hands, float aspect, std::span<const PointLight> lights) {
        const auto seen = ChampionAssets::ReadHands(hands.look).hands;
        if (!seen || !hands.pose.count || hands.lowered >= 1) return nullptr;
        const GpuBody* const arms = WholeOnGpu(seen->arms);
        const GpuBody* const weapon = seen->weapon ? WholeOnGpu(seen->weapon) : nullptr;
        if (!arms || (seen->weapon && !weapon)) return nullptr;
        EyeFrame lens = FrameOf(camera);
        if (!WriteHandPalette(*seen, hands) || !WriteHandInstances(lens, seen->clips->bodyEntries, hands.lowered)) return nullptr;
        // Lit as their owner's body is. Their places count from the eye.
        const Float3 eye = lens.eye;
        lens.eye = {};
        lens.nearPlane = HandsNearPlane;
        lens.farPlane = HandsFarPlane;
        lens.scale = AcrossScale(hands.fieldOfView > 0 ? hands.fieldOfView : seen->fieldOfView);
        WriteScene(lens, aspect);
        BindLitInputs();
        const MapLight::Light light = PawnLight(hands.lit, camera.target);
        WriteModelLight(light, hands.glow, eye, lights, eye);
        const MapLight::Light gameLight = WithPointLights(light, eye, lights);
        const MapLight::Light* const game = GameShading() && hands.glow == Glow{} ? &gameLight : nullptr;
        context_->OMSetRenderTargets(1, linearTarget_.GetAddressOf(), depthView_.Get());
        context_->OMSetDepthStencilState(depthWriteMarked_.Get(), StencilFirstModel);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->IASetInputLayout(skinLayout_.Get());
        context_->VSSetShader(skinVs_.Get(), nullptr, 0);
        context_->VSSetShaderResources(1, 1, handRowsView_.GetAddressOf());
        const bool armsStealthed = hands.stealth.look != StealthLook::None;
        const bool weaponStealthed = weapon && armsStealthed && !hands.stealth.keepsWeapon;
        const bool overlaid = !armsStealthed && hands.overlay.Any();
        if (!armsStealthed && !overlaid) DrawSections(*arms, handInstances_.Get(), 0, game, hands.settings.body, handsRaster_.Get());
        if (weapon && !weaponStealthed && !overlaid) DrawSections(*weapon, handInstances_.Get(), 1, game, hands.settings.weapon, handsRaster_.Get());
        context_->OMSetRenderTargets(1, drawTarget_.GetAddressOf(), depthView_.Get());
        bool mixersLeft = false;
        if (!armsStealthed && !overlaid) {
            DrawSeeThrough(*arms, handInstances_.Get(), 0, gameLight, hands.settings.body, hands.showOnDemand);
            mixersLeft = weapon && DrawSeeThrough(*weapon, handInstances_.Get(), 1, gameLight, hands.settings.weapon, hands.showOnDemand, Mixers::LeftOut);
            context_->VSSetShaderResources(1, 1, handRowsView_.GetAddressOf());
        }
        if (overlaid) {
            context_->RSSetState(handsRaster_.Get());
            context_->OMSetDepthStencilState(depthWriteMarked_.Get(), StencilFirstModel);
            const std::pair<const GpuBody*, UINT> parts[] = {{arms, 0}, {weapon, 1}};
            DrawOverlaid(hands.overlay, gameLight, handInstances_.Get(), parts);
            context_->VSSetShaderResources(1, 1, handRowsView_.GetAddressOf());
        }
        if (!armsStealthed) return mixersLeft ? weapon : nullptr;
        BeginStealth();
        context_->RSSetState(handsRaster_.Get());
        context_->OMSetDepthStencilState(depthWriteMarked_.Get(), StencilFirstModel);
        WriteStealth(hands.stealth);
        DrawWhole(*arms, handInstances_.Get(), 0);
        if (weaponStealthed) DrawWhole(*weapon, handInstances_.Get(), 1);
        EndStealth();
        return nullptr;
    }

    void Renderer::DrawHandMixers(const GpuBody& weapon, const Hands& hands) {
        BindLitInputs();
        context_->VSSetShaderResources(1, 1, handRowsView_.GetAddressOf());
        DrawSeeThrough(weapon, handInstances_.Get(), 1, MapLight::Plain(), hands.settings.weapon, hands.showOnDemand, Mixers::Alone);
        UnbindLitInputs();
    }

    void Renderer::ReleaseModels() {
        struct RetiredCpu {
            std::vector<std::shared_ptr<const void>> objects;
            decltype(posed_) posed;
            decltype(effectSystems_) effectSystems;
        };

        auto cpu = std::make_shared<RetiredCpu>();
        cpu->objects.reserve(bodies_.size() + overlays_.size() + props_.size() + pieceMeshes_.size());
        const auto retire = [&](GpuBody& body) {
            if (body.body) cpu->objects.push_back(std::move(body.body));
            for (auto& v : body.views)
                retiring_.emplace_back(std::move(v));
            retiring_.emplace_back(std::move(body.vertices));
            retiring_.emplace_back(std::move(body.indices));
            for (auto& m : body.materials)
                retiring_.emplace_back(std::move(m));
            for (auto& t : body.gameTextures)
                retiring_.emplace_back(std::move(t));
            for (auto& c : body.gameCubes)
                retiring_.emplace_back(std::move(c));
            for (auto& p : body.gamePixel)
                retiring_.emplace_back(std::move(p));
            for (auto& v : body.gameVertex)
                retiring_.emplace_back(std::move(v));
            for (auto& l : body.gameLayouts)
                retiring_.emplace_back(std::move(l));
            for (auto& c : body.gameConstants)
                retiring_.emplace_back(std::move(c));
        };

        for (auto& [key, body] : bodies_)
            retire(body);
        bodies_.clear();
        for (auto& [key, overlay] : overlays_) {
            cpu->objects.push_back(std::move(overlay.first));
            retire(overlay.second);
        }

        overlays_.clear();
        for (auto& [key, cube] : sharedCubes_)
            retiring_.emplace_back(std::move(cube));
        sharedCubes_.clear();
        cpu->posed.swap(posed_);
        modelInstances_.clear();
        weaponInstances_.clear();
        retiring_.emplace_back(std::move(palettes_));
        retiring_.emplace_back(std::move(paletteView_));
        retiring_.emplace_back(std::move(instances_));
        retiring_.emplace_back(std::move(propInstances_));
        for (auto& [key, prop] : props_) {
            if (prop.mesh) cpu->objects.push_back(std::move(prop.mesh));
            retiring_.emplace_back(std::move(prop.vertices));
            retiring_.emplace_back(std::move(prop.indices));
            retiring_.emplace_back(std::move(prop.view));
        }

        props_.clear();
        propCapacity_ = 0;
        if (effects_) effects_->Forget();
        cpu->effectSystems.swap(effectSystems_);
        for (auto& [key, piece] : pieceMeshes_) {
            if (piece.mesh) cpu->objects.push_back(std::move(piece.mesh));
            retiring_.emplace_back(std::move(piece.vertices));
            retiring_.emplace_back(std::move(piece.indices));
            for (auto& v : piece.views)
                retiring_.emplace_back(std::move(v));
        }

        pieceMeshes_.clear();
        retiring_.emplace_back(std::move(pieceInstances_));
        pieceCapacity_ = 0;
        solidPieces_.clear();
        seeThrough_.clear();
        projectilesPending_ = false;
        retiring_.emplace_back(std::move(handRows_));
        retiring_.emplace_back(std::move(handRowsView_));
        retiring_.emplace_back(std::move(handInstances_));
        handPalette_ = {};
        paletteCapacity_ = instanceCapacity_ = handRowsCapacity_ = handInstanceCapacity_ = 0;
        modelsPending_ = readiedAsked_ = false;
        dirty_ = true;
        GameFiles::FreeInBackground(std::move(cpu));
    }

} // namespace MatchLedger::FightView::Detail
