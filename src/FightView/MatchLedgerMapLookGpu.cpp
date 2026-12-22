#include "FightView/MatchLedgerMapLookGpu.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include "FightView/MatchLedgerD3D11Util.h"
#include "Support/MatchLedgerStageProbe.h"

namespace MatchLedger::MapLookGpu {
    namespace {
        using Microsoft::WRL::ComPtr;
        using Clock = std::chrono::steady_clock;

        // A piece small enough for one step to stay well inside a frame's budget.
        constexpr std::size_t ChunkBytes = 1u << 20;
        constexpr UINT LookupWidth = 256, LookupHeight = 16;

        struct FogConstants {
            float fogParameters[4];
            float oppositeColor[4];
            float lightColor[4];
            float lightDirection[4];
        };

        struct CameraConstants {
            float worldToClip[4][4];
            float eyeInGameUnits[4];
            FogConstants fog;
        };

        struct EffectConstants {
            float rayForward[4], rayRight[4], rayUp[4];
            float depthToView[4];
            FogConstants fog;
        };

        struct LookupConstants {
            float shadowsAndKeep[4];
            float inverseHighlights[4];
            float midtones[4];
            float greyWeights[4];
            float colorize[4];
            float tableShare[4];
        };

        bool IsBlockFormat(UINT format) {
            return (format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) || (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB);
        }

        constexpr std::array<float, 12> Unmoved{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    } // namespace

    bool FillBuffer(ID3D11Device* device, ID3D11DeviceContext* context, const void* data, std::size_t bytes, UINT bindFlags, ComPtr<ID3D11Buffer>& buffer, std::size_t& done) {
        if (!buffer) {
            D3D11_BUFFER_DESC description{};
            description.ByteWidth = static_cast<UINT>(bytes);
            description.Usage = D3D11_USAGE_DEFAULT;
            description.BindFlags = bindFlags;
            if (FAILED(device->CreateBuffer(&description, nullptr, &buffer))) return false;
        }

        const std::size_t piece = (std::min)(ChunkBytes, bytes - done);
        const D3D11_BOX box{static_cast<UINT>(done), 0, 0, static_cast<UINT>(done + piece), 1, 1};
        context->UpdateSubresource(buffer.Get(), 0, &box, static_cast<const std::uint8_t*>(data) + done, 0, 0);
        done += piece;
        return true;
    }

    Renderer::Renderer(ID3D11Device* device, ID3D11DeviceContext* context, unsigned maxAnisotropy) : device_(device), context_(context), maxAnisotropy_(maxAnisotropy) {}

    bool Renderer::CreateFixedObjects(const MapLook::Scene& scene) {
        const auto& effects = *scene.effects;
        if (FAILED(device_->CreateVertexShader(effects.screenVs.data(), effects.screenVs.size(), nullptr, &screenVs_)) || FAILED(device_->CreateVertexShader(effects.plainVs.data(), effects.plainVs.size(), nullptr, &plainVs_))) return false;
        if (FAILED(device_->CreatePixelShader(effects.fogPs.data(), effects.fogPs.size(), nullptr, &fogPs_)) || FAILED(device_->CreatePixelShader(effects.fogMsPs.data(), effects.fogMsPs.size(), nullptr, &fogMsPs_)) || FAILED(device_->CreatePixelShader(effects.depthPs.data(), effects.depthPs.size(), nullptr, &depthPs_)) ||
            FAILED(device_->CreatePixelShader(effects.depthMsPs.data(), effects.depthMsPs.size(), nullptr, &depthMsPs_)) || FAILED(device_->CreatePixelShader(effects.lookupPs.data(), effects.lookupPs.size(), nullptr, &lookupPs_)) || FAILED(device_->CreatePixelShader(effects.finishPs.data(), effects.finishPs.size(), nullptr, &finishPs_)) ||
            FAILED(device_->CreatePixelShader(effects.plainPs.data(), effects.plainPs.size(), nullptr, &plainPs_)))
            return false;
        const auto [plainElements, plainCount] = MapLook::InputElements(MapLook::Light::None);
        if (FAILED(device_->CreateInputLayout(plainElements, plainCount, effects.plainVs.data(), effects.plainVs.size(), &plainLayout_))) return false;

        // The swap of axes mirrors the world, so a front face comes out counter-clockwise; a
        // placement that mirrors its mesh mirrors it back.
        for (int flipped = 0; flipped < 2; ++flipped) {
            for (int twoSided = 0; twoSided < 2; ++twoSided) {
                D3D11_RASTERIZER_DESC raster{};
                raster.FillMode = D3D11_FILL_SOLID;
                raster.CullMode = twoSided ? D3D11_CULL_NONE : D3D11_CULL_BACK;
                raster.FrontCounterClockwise = flipped ? FALSE : TRUE;
                raster.DepthClipEnable = TRUE;
                raster.MultisampleEnable = TRUE;
                if (FAILED(device_->CreateRasterizerState(&raster, &rasterizers_[static_cast<std::size_t>(flipped * 2 + twoSided)]))) return false;
            }
        }

        D3D11_RASTERIZER_DESC screen{};
        screen.FillMode = D3D11_FILL_SOLID;
        screen.CullMode = D3D11_CULL_NONE;
        screen.MultisampleEnable = TRUE;
        if (FAILED(device_->CreateRasterizerState(&screen, &screenRaster_))) return false;

        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = TRUE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        if (FAILED(device_->CreateDepthStencilState(&depth, &depthWrite_))) return false;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        if (FAILED(device_->CreateDepthStencilState(&depth, &depthRead_))) return false;
        depth.DepthEnable = FALSE;
        if (FAILED(device_->CreateDepthStencilState(&depth, &depthOff_))) return false;

        if (!D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, blendTranslucent_) || !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_ONE, D3D11_BLEND_ONE, blendAdditive_) || !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO, blendModulate_) ||
            !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, blendFog_))
            return false;

        if (!D3D11Util::CreateAnisoSamplerGrid(device_.Get(), samplers_, maxAnisotropy_)) return false;
        D3D11_SAMPLER_DESC filter{};
        filter.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        filter.AddressU = filter.AddressV = filter.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        filter.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&filter, &lookupFilter_))) return false;
        filter.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        if (FAILED(device_->CreateSamplerState(&filter, &frameDepthFilter_))) return false;

        camera_ = D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(CameraConstants));
        effect_ = D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(EffectConstants));
        globals_ = D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(MapLook::GlobalConstants));
        still_ = D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(Unmoved), Unmoved.data(), false);
        if (!camera_ || !effect_ || !globals_ || !still_) return false;

        grey_ = D3D11Util::CreateSolidTextureView(device_.Get(), 0xff808080u);
        blackCube_ = D3D11Util::CreateSolidTextureView(device_.Get(), 0xff000000u, true);
        if (!grey_ || !blackCube_) return false;
        return true;
    }

    void Renderer::UploadTextureStep(const MapLook::Scene& scene) {
        const StoredImage& image = scene.textures[textureAt_];
        if (!textureBeingFilled_) {
            D3D11_TEXTURE2D_DESC description{};
            description.Width = image.width;
            description.Height = image.height;
            description.MipLevels = static_cast<UINT>(image.levels.size());
            description.ArraySize = 1;
            description.Format = static_cast<DXGI_FORMAT>(image.format);
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_DEFAULT;
            description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11ShaderResourceView> view;
            if (FAILED(device_->CreateTexture2D(&description, nullptr, &textureBeingFilled_)) || FAILED(device_->CreateShaderResourceView(textureBeingFilled_.Get(), nullptr, &view))) {
                // It shows as mid grey, and the rest of the map as it should.
                textureBeingFilled_.Reset();
                ++textureAt_;
                return;
            }
            textures_[textureAt_] = view;
            levelAt_ = rowAt_ = 0;
        }

        const auto& level = image.levels[levelAt_];
        const bool block = IsBlockFormat(image.format);
        const UINT levelWidth = (std::max)(image.width >> levelAt_, 1u), levelHeight = (std::max)(image.height >> levelAt_, 1u);
        const std::size_t rows = level.rowPitch ? level.bytes.size() / level.rowPitch : 0;
        const std::size_t perStep = level.rowPitch ? (std::max<std::size_t>)(ChunkBytes / level.rowPitch, 1) : 1;
        const std::size_t count = (std::min)(perStep, rows - rowAt_);
        const UINT rowHeight = block ? 4 : 1;
        const D3D11_BOX box{0, static_cast<UINT>(rowAt_) * rowHeight, 0, levelWidth, (std::min)(static_cast<UINT>(rowAt_ + count) * rowHeight, levelHeight), 1};
        context_->UpdateSubresource(textureBeingFilled_.Get(), static_cast<UINT>(levelAt_), &box, level.bytes.data() + rowAt_ * level.rowPitch, level.rowPitch, 0);
        rowAt_ += count;
        if (rowAt_ < rows) return;
        rowAt_ = 0;
        if (++levelAt_ < image.levels.size()) return;
        levelAt_ = 0;
        textureBeingFilled_.Reset();
        ++textureAt_;
    }

    void Renderer::CreateCube(const MapLook::Cube& cube) {
        cubes_.push_back(D3D11Util::CreateCubeView(device_.Get(), cube.faces));
    }

    bool Renderer::Upload(const MapLook::Scene& s, Clock::duration budget) {
        if (ready_) return true;
        const auto until = Clock::now() + budget;
        const auto timeLeft = [until] { return Clock::now() < until; };
        if (!fixedReady_) {
            if (!CreateFixedObjects(s)) {
                failed_ = true;
                return false;
            }
            TakeLiveBlocks(s);
            fixedReady_ = true;
            textures_.resize(s.textures.size());
            vertexShaders_.resize(s.vertexShaders.size());
            layouts_.resize(s.vertexShaders.size());
            pixelShaders_.reserve(s.pixelShaders.size());
            blocks_.reserve(s.constantBlocks.size());
            if (!timeLeft()) return false;
        }

        const std::size_t vertexBytes = s.vertices.size() * sizeof(MapLook::Vertex), indexBytes = s.indices.size() * sizeof(std::uint32_t);
        const auto fill = [this, &timeLeft](const void* data, std::size_t bytes, UINT bindFlags, ComPtr<ID3D11Buffer>& buffer, std::size_t& done) {
            while (done < bytes) {
                if (!FillBuffer(device_.Get(), context_, data, bytes, bindFlags, buffer, done)) failed_ = true;
                if (failed_ || !timeLeft()) return false;
            }
            return true;
        };

        StageProbe::Mark(context_, "look-upload-buffers");
        if (!fill(s.vertices.data(), vertexBytes, D3D11_BIND_VERTEX_BUFFER, vertices_, verticesDone_) || !fill(s.indices.data(), indexBytes, D3D11_BIND_INDEX_BUFFER, indices_, indicesDone_)) return false;
        StageProbe::Mark(context_, "look-upload-textures");
        while (textureAt_ < s.textures.size()) {
            UploadTextureStep(s);
            if (!timeLeft()) return false;
        }

        StageProbe::Mark(context_, "look-upload-cubes");
        while (cubes_.size() < s.cubes.size()) {
            CreateCube(s.cubes[cubes_.size()]);
            if (!timeLeft()) return false;
        }

        StageProbe::Mark(context_, "look-upload-shaders");
        for (std::size_t i = 0; i < s.vertexShaders.size(); ++i) {
            if (vertexShaders_[i]) continue;
            CreateVertexShader(s, i);
            if (!timeLeft()) return false;
        }
        while (pixelShaders_.size() < s.pixelShaders.size()) {
            CreateNextPixelShader(s);
            if (!timeLeft()) return false;
        }

        StageProbe::Mark(context_, "look-upload-blocks");
        while (blocks_.size() < s.constantBlocks.size()) {
            CreateNextBlock(s);
            if (!timeLeft()) return false;
        }

        StageProbe::Mark(context_, "look-upload-finish");
        if (!lookup_) {
            CreateLookup(s);
            return false;
        }

        Finish(s);
        return ready_;
    }

    bool Renderer::UploadWhole(const MapLook::Scene& s) {
        if (!CreateFixedObjects(s)) {
            failed_ = true;
            return false;
        }

        TakeLiveBlocks(s);
        fixedReady_ = true;
        verticesDone_ = s.vertices.size() * sizeof(MapLook::Vertex);
        indicesDone_ = s.indices.size() * sizeof(std::uint32_t);
        vertices_ = D3D11Util::CreateImmutableBuffer(device_.Get(), s.vertices.data(), verticesDone_, D3D11_BIND_VERTEX_BUFFER);
        indices_ = D3D11Util::CreateImmutableBuffer(device_.Get(), s.indices.data(), indicesDone_, D3D11_BIND_INDEX_BUFFER);
        if (!vertices_ || !indices_) {
            failed_ = true;
            return false;
        }

        textures_.resize(s.textures.size());
        for (; textureAt_ < s.textures.size(); ++textureAt_) {
            textures_[textureAt_] = D3D11Util::CreateStoredView(device_.Get(), s.textures[textureAt_]);
        }
        for (const MapLook::Cube& cube : s.cubes)
            CreateCube(cube);
        vertexShaders_.resize(s.vertexShaders.size());
        layouts_.resize(s.vertexShaders.size());
        for (std::size_t i = 0; i < s.vertexShaders.size(); ++i)
            CreateVertexShader(s, i);
        while (pixelShaders_.size() < s.pixelShaders.size())
            CreateNextPixelShader(s);
        while (blocks_.size() < s.constantBlocks.size())
            CreateNextBlock(s);
        CreateLookup(s);
        if (failed_) return false;
        Finish(s);
        return ready_;
    }

    void Renderer::CreateVertexShader(const MapLook::Scene& s, std::size_t index) {
        const auto& code = s.vertexShaders[index].code;
        device_->CreateVertexShader(code.data(), code.size(), nullptr, &vertexShaders_[index]);
        const auto [elements, count] = MapLook::InputElements(s.vertexShaders[index].light);
        device_->CreateInputLayout(elements, count, code.data(), code.size(), &layouts_[index]);
    }

    void Renderer::CreateNextPixelShader(const MapLook::Scene& s) {
        const auto& code = s.pixelShaders[pixelShaders_.size()];
        ComPtr<ID3D11PixelShader> shader;
        device_->CreatePixelShader(code.data(), code.size(), nullptr, &shader);
        pixelShaders_.push_back(shader);
    }

    void Renderer::TakeLiveBlocks(const MapLook::Scene& s) {
        liveBlocks_ = s.liveBlocks;
        captureWanted_.assign(liveBlocks_.size(), {0, 0.0f});
        liveWritten_.assign(liveBlocks_.size(), {});
        liveOfBlock_.assign(s.constantBlocks.size(), -1);
        for (std::size_t i = 0; i < liveBlocks_.size(); ++i)
            if (static_cast<std::size_t>(liveBlocks_[i].block) < liveOfBlock_.size()) liveOfBlock_[static_cast<std::size_t>(liveBlocks_[i].block)] = static_cast<int>(i);
    }

    void Renderer::CreateNextBlock(const MapLook::Scene& s) {
        const auto& block = s.constantBlocks[blocks_.size()];
        const std::array<float, 4> empty{};
        const void* contents = block.registers ? static_cast<const void*>(&s.constants[block.firstRegister]) : static_cast<const void*>(&empty);
        const bool live = liveOfBlock_[blocks_.size()] >= 0;
        blocks_.push_back(D3D11Util::CreateConstantBuffer(device_.Get(), (std::max)(block.registers, 1u) * 16, contents, live));
    }

    float Renderer::UploadShare(const MapLook::Scene& s) const {
        // Of the time it takes: textures, then the buffers, then shaders and constants.
        constexpr float BufferShare = 0.2f, TextureShare = 0.55f, ShaderShare = 0.25f;
        const auto done = [](std::size_t count, std::size_t of) { return of ? static_cast<float>(count) / static_cast<float>(of) : 1.0f; };
        const float buffers = done(verticesDone_ + indicesDone_, s.vertices.size() * sizeof(MapLook::Vertex) + s.indices.size() * sizeof(std::uint32_t));
        const float shaders = done(pixelShaders_.size() + blocks_.size(), s.pixelShaders.size() + s.constantBlocks.size());
        return BufferShare * buffers + TextureShare * done(textureAt_, s.textures.size()) + ShaderShare * shaders;
    }

    float Renderer::WarmShare() const {
        return toWarm_.empty() ? 1.0f : static_cast<float>(warmedItems_) / static_cast<float>(toWarm_.size());
    }

    ID3D11SamplerState* Renderer::SamplerFor(const MapLook::Scene& scene, int texture) const {
        if (texture < 0) return samplers_[0].Get();
        const StoredImage& image = scene.textures[static_cast<std::size_t>(texture)];
        return D3D11Util::SamplerFor(samplers_, image.addressU, image.addressV);
    }

    void Renderer::CreateLookup(const MapLook::Scene& scene) {
        D3D11_TEXTURE2D_DESC description{};
        description.Width = LookupWidth;
        description.Height = LookupHeight;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        if (SUCCEEDED(device_->CreateTexture2D(&description, nullptr, &texture))) {
            device_->CreateRenderTargetView(texture.Get(), nullptr, &lookupTarget_);
            device_->CreateShaderResourceView(texture.Get(), nullptr, &lookup_);
        }
        if (!lookup_ || !lookupTarget_) {
            failed_ = true;
            return;
        }

        tone_ = scene.tone;
        if (tone_.lookupTable >= 0) {
            const auto& table = scene.textures[static_cast<std::size_t>(tone_.lookupTable)];
            if (table.width != LookupWidth || table.height != LookupHeight || !textures_[static_cast<std::size_t>(tone_.lookupTable)]) tone_.lookupTable = -1;
        }

        const float keep = 1 - tone_.desaturation;
        constexpr float Grey[3] = {0.3f, 0.59f, 0.11f};
        LookupConstants constants{};
        for (std::size_t c = 0; c < 3; ++c) {
            constants.shadowsAndKeep[c] = tone_.shadows[c];
            constants.inverseHighlights[c] = tone_.highlights[c] != 0 ? 1 / tone_.highlights[c] : 1;
            constants.midtones[c] = tone_.midtones[c];
            constants.greyWeights[c] = Grey[c] * tone_.desaturation;
            constants.colorize[c] = tone_.colorize[c];
        }

        constants.shadowsAndKeep[3] = keep;
        constants.tableShare[0] = tone_.lookupTable >= 0 ? 0.0f : 1.0f;
        constants.tableShare[1] = tone_.lookupTable >= 0 ? 1.0f : 0.0f;
        lookupConstants_ = D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(constants), &constants, false);
        fog_ = scene.fog;
    }

    void Renderer::Finish(const MapLook::Scene& scene) {
        shadings_.resize(scene.materials.size());
        for (std::size_t m = 0; m < scene.materials.size(); ++m) {
            const MapLook::Material& material = scene.materials[m];
            Shading& shading = shadings_[m];
            switch (material.blend) {
                case MapLook::Blend::Translucent:
                    shading.blend = blendTranslucent_.Get();
                    break;
                case MapLook::Blend::Additive:
                    shading.blend = blendAdditive_.Get();
                    break;
                case MapLook::Blend::Modulate:
                    shading.blend = blendModulate_.Get();
                    break;
                default:
                    break;
            }
            const auto useView = [&shading](std::size_t slot, SrvPtr view) {
                if (slot < TextureSlots) {
                    shading.views[slot] = view;
                    shading.usedViews |= 1u << slot;
                }
            };

            const auto useSampler = [&shading](std::size_t slot, ID3D11SamplerState* sampler) {
                if (slot < SamplerSlots) {
                    shading.samplers[slot] = sampler;
                    shading.usedSamplers |= 1u << slot;
                }
            };

            const bool hasGameShaders = material.pixelShader >= 0 && pixelShaders_[static_cast<std::size_t>(material.pixelShader)] && material.vertexShader >= 0 && vertexShaders_[static_cast<std::size_t>(material.vertexShader)] && layouts_[static_cast<std::size_t>(material.vertexShader)];
            if (!hasGameShaders) {
                shading.pixel = plainPs_.Get();
                shading.vertex = plainVs_.Get();
                shading.layout = plainLayout_.Get();
                const int texture = material.fallbackTexture;
                useView(0, texture >= 0 && textures_[static_cast<std::size_t>(texture)] ? textures_[static_cast<std::size_t>(texture)].Get() : grey_.Get());
                useSampler(0, SamplerFor(scene, texture));
                continue;
            }
            shading.pixel = pixelShaders_[static_cast<std::size_t>(material.pixelShader)].Get();
            shading.vertex = vertexShaders_[static_cast<std::size_t>(material.vertexShader)].Get();
            shading.layout = layouts_[static_cast<std::size_t>(material.vertexShader)].Get();
            // The one declared sampler no texture claims is the frame depth's, when the shader reads it.
            for (std::size_t slot = 0; slot < SamplerSlots; ++slot)
                if ((material.samplerSlots >> slot) & 1) useSampler(slot, material.readsFrameDepth ? frameDepthFilter_.Get() : samplers_[0].Get());
            for (const MapLook::TextureSlot& slot : material.textures) {
                const bool whole = slot.texture >= 0 && textures_[static_cast<std::size_t>(slot.texture)];
                useView(slot.slot, whole ? textures_[static_cast<std::size_t>(slot.texture)].Get() : grey_.Get());
                useSampler(slot.sampler, SamplerFor(scene, whole ? slot.texture : -1));
            }
            for (const MapLook::TextureSlot& slot : material.cubes) {
                const bool whole = slot.texture >= 0 && cubes_[static_cast<std::size_t>(slot.texture)];
                useView(slot.slot, whole ? cubes_[static_cast<std::size_t>(slot.texture)].Get() : blackCube_.Get());
                useSampler(slot.sampler, samplers_[4].Get()); // Clamped both ways, which keeps a cube's edges from showing.
            }
            shading.lightMapSlot = material.lightMapSlot;
            shading.lightMapSampler = material.lightMapSampler;
            shading.readsFrameDepth = material.readsFrameDepth;
            usesFrameDepth_ = usesFrameDepth_ || material.readsFrameDepth;
        }

        movers_.clear();
        for (const MapLook::Mover& mover : scene.movers)
            movers_.push_back({mover, D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(Unmoved), Unmoved.data())});

        items_.reserve(scene.draws.size());
        firstBlended_ = 0;
        for (const MapLook::Draw& draw : scene.draws) {
            const MapLook::Material& material = scene.materials[static_cast<std::size_t>(draw.material)];
            Item item;
            item.firstIndex = draw.firstIndex;
            item.indexCount = draw.indexCount;
            item.baseVertex = draw.baseVertex;
            item.shading = draw.material;
            if (draw.constants >= 0) {
                item.constants = blocks_[static_cast<std::size_t>(draw.constants)].Get();
                item.live = liveOfBlock_[static_cast<std::size_t>(draw.constants)];
            }
            for (std::size_t page = 0; page < 2; ++page) {
                const int texture = draw.lightMap[page];
                if (texture < 0 || !textures_[static_cast<std::size_t>(texture)]) continue;
                item.lightMaps[page] = textures_[static_cast<std::size_t>(texture)].Get();
                item.lightSamplers[page] = SamplerFor(scene, texture);
            }
            item.rasterizer = (draw.flipped ? 2 : 0) + (material.twoSided ? 1 : 0);
            item.center = {draw.center[0] * 0.01f, draw.center[2] * 0.01f, draw.center[1] * 0.01f};
            item.radius = draw.radius * 0.01f;
            if (draw.mover >= 0 && static_cast<std::size_t>(draw.mover) < movers_.size() && movers_[static_cast<std::size_t>(draw.mover)].buffer) item.mover = draw.mover;
            items_.push_back(item);
            indexCount_ += draw.indexCount;
            if (material.blend <= MapLook::Blend::Masked) firstBlended_ = items_.size();
        }

        ready_ = true;
    }

    bool Renderer::WarmSomeShaders(Clock::duration budget) {
        constexpr std::size_t ShadersAtATime = 3;
        constexpr UINT Side = 4;
        if (!warmTarget_) {
            D3D11_TEXTURE2D_DESC description{};
            description.Width = description.Height = Side;
            description.MipLevels = 1;
            description.ArraySize = 1;
            description.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            description.SampleDesc.Count = 4;
            description.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> color, depth;
            if (FAILED(device_->CreateTexture2D(&description, nullptr, &color)) || FAILED(device_->CreateRenderTargetView(color.Get(), nullptr, &warmTarget_))) return true;
            description.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            description.BindFlags = D3D11_BIND_DEPTH_STENCIL;
            if (FAILED(device_->CreateTexture2D(&description, nullptr, &depth)) || FAILED(device_->CreateDepthStencilView(depth.Get(), nullptr, &warmDepth_))) return true;
            // One draw for each pair of shaders is what the driver finishes.
            std::vector<std::pair<ID3D11PixelShader*, ID3D11VertexShader*>> seen;
            for (const Item& item : items_) {
                const Shading& shading = shadings_[static_cast<std::size_t>(item.shading)];
                const std::pair pair(shading.pixel, shading.vertex);
                if (std::find(seen.begin(), seen.end(), pair) != seen.end()) continue;
                seen.push_back(pair);
                toWarm_.push_back(&item);
            }
        }

        const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(Side), static_cast<float>(Side), 0, 1};
        context_->RSSetViewports(1, &viewport);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const UINT stride = sizeof(MapLook::Vertex), offset = 0;
        context_->IASetVertexBuffers(0, 1, vertices_.GetAddressOf(), &stride, &offset);
        context_->IASetIndexBuffer(indices_.Get(), DXGI_FORMAT_R32_UINT, 0);
        context_->VSSetConstantBuffers(0, 1, camera_.GetAddressOf());
        context_->PSSetConstantBuffers(2, 1, globals_.GetAddressOf());
        context_->OMSetRenderTargets(1, warmTarget_.GetAddressOf(), warmDepth_.Get());
        context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
        Bound bound;
        const auto until = Clock::now() + budget;
        do {
            for (std::size_t i = 0; i < ShadersAtATime && warmedItems_ < toWarm_.size(); ++i) {
                const Item& item = *toWarm_[warmedItems_++];
                context_->OMSetBlendState(shadings_[static_cast<std::size_t>(item.shading)].blend, nullptr, 0xffffffff);
                DrawItem(item, bound);
            }
            // The driver does its work on a draw as the draw is sent, so the flush is what takes the time.
            context_->Flush();
        } while (warmedItems_ < toWarm_.size() && Clock::now() < until);

        context_->OMSetRenderTargets(0, nullptr, nullptr);
        if (warmedItems_ < toWarm_.size()) return false;
        warmTarget_.Reset();
        warmDepth_.Reset();
        toWarm_ = {};
        return true;
    }

    namespace {
        // The same point read from the map's actors in MapLook and in ObjectiveMap.
        bool SamePoint(const std::array<float, 3>& a, const std::array<float, 3>& b) {
            constexpr float Apart = 100;
            const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
            return dx * dx + dy * dy + dz * dz < Apart * Apart;
        }
    } // namespace

    void Renderer::ShowTo(int viewersTeam) {
        viewersTeam_ = viewersTeam;
    }

    void Renderer::ShowCaptures(std::span<const CaptureState> states) {
        for (std::size_t i = 0; i < liveBlocks_.size(); ++i) {
            const auto& point = liveBlocks_[i].point;
            if (!point) continue;
            const auto state = std::find_if(states.begin(), states.end(), [&point](const CaptureState& each) { return SamePoint(each.point, *point); });
            captureWanted_[i] = state != states.end() ? std::pair(state->status, state->status > 0 ? state->percent : 0.0f) : std::pair(0, 0.0f);
        }
    }

    void Renderer::ShowMovers(std::span<const MoverState> states) {
        for (Mover& mover : movers_) {
            const auto state = std::find_if(states.begin(), states.end(), [&mover](const MoverState& each) { return each.exportIndex == mover.which.exportIndex && each.level == mover.which.level; });
            mover.wanted = state != states.end() ? state->moved : Unmoved;
            mover.hidden = state != states.end() && state->hidden;
        }
    }

    void Renderer::WriteMovers() {
        for (Mover& mover : movers_) {
            if (mover.wanted == mover.written || !mover.buffer) continue;
            mover.written = mover.wanted;
            context_->UpdateSubresource(mover.buffer.Get(), 0, nullptr, mover.written.data(), 0, 0);
        }
    }

    std::array<float, 3> Renderer::CenterOf(const Item& item) const {
        if (item.mover < 0) return item.center;
        const auto& m = movers_[static_cast<std::size_t>(item.mover)].wanted;
        const float x = item.center[0] * 100, y = item.center[2] * 100, z = item.center[1] * 100;
        const auto row = [&](std::size_t at) { return (m[at] * x + m[at + 1] * y + m[at + 2] * z + m[at + 3]) * 0.01f; };
        return {row(0), row(8), row(4)};
    }

    // Only as a draw that is in view needs it, so that a busy map's moving materials out of sight cost nothing.
    void Renderer::WriteLive(const Item& item) {
        if (item.live < 0 || !item.constants) return;
        const auto at = static_cast<std::size_t>(item.live);
        const MapLook::LiveBlock& live = liveBlocks_[at];
        const MapLook::LiveState wanted{live.moves ? seconds_ : 0, captureWanted_[at].first, captureWanted_[at].second, live.team ? viewersTeam_ : 0};
        if (liveWritten_[at] == wanted) return;
        liveWritten_[at] = wanted;
        MapLook::LiveConstants(live, wanted, liveValues_, liveConstants_);
        context_->UpdateSubresource(item.constants, 0, nullptr, liveConstants_.data(), 0, 0);
    }

    void Renderer::HandOverObjects(std::vector<ComPtr<IUnknown>>& out) {
        const auto takeAll = [&out](auto& objects) {
            for (auto& object : objects)
                out.emplace_back(std::move(object));
            objects.clear();
        };

        takeAll(blocks_);
        takeAll(pixelShaders_);
        takeAll(vertexShaders_);
        takeAll(layouts_);
        takeAll(cubes_);
        takeAll(textures_);
        for (Mover& mover : movers_)
            out.emplace_back(std::move(mover.buffer));
        movers_.clear();
        out.emplace_back(std::move(vertices_));
        out.emplace_back(std::move(indices_));
    }

    void Renderer::BuildLookup() {
        lookupBuilt_ = true;
        const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(LookupWidth), static_cast<float>(LookupHeight), 0, 1};
        context_->RSSetViewports(1, &viewport);
        context_->RSSetState(screenRaster_.Get());
        context_->OMSetRenderTargets(1, lookupTarget_.GetAddressOf(), nullptr);
        context_->OMSetDepthStencilState(depthOff_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->PSSetConstantBuffers(0, 1, lookupConstants_.GetAddressOf());
        if (tone_.lookupTable >= 0) {
            SrvPtr table = textures_[static_cast<std::size_t>(tone_.lookupTable)].Get();
            context_->PSSetShaderResources(0, 1, &table);
        }

        DrawScreen(lookupPs_.Get());
        const SrvPtr none = nullptr;
        context_->PSSetShaderResources(0, 1, &none);
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }

    void Renderer::DrawScreen(ID3D11PixelShader* pixel) {
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->IASetInputLayout(nullptr);
        context_->VSSetShader(screenVs_.Get(), nullptr, 0);
        context_->PSSetShader(pixel, nullptr, 0);
        context_->Draw(3, 0);
    }

    void Renderer::DrawItem(const Item& item, Bound& bound) {
        const Shading& shading = shadings_[static_cast<std::size_t>(item.shading)];
        if (bound.shading != &shading) {
            bound.shading = &shading;
            if (bound.pixel != shading.pixel) {
                bound.pixel = shading.pixel;
                context_->PSSetShader(shading.pixel, nullptr, 0);
            }
            if (bound.vertex != shading.vertex) {
                bound.vertex = shading.vertex;
                context_->VSSetShader(shading.vertex, nullptr, 0);
                context_->IASetInputLayout(shading.layout);
            }
            for (std::uint32_t used = shading.usedViews; used;) {
                const unsigned long slot = static_cast<unsigned long>(std::countr_zero(used));
                used &= used - 1;
                if (bound.views[slot] == shading.views[slot]) continue;
                bound.views[slot] = shading.views[slot];
                context_->PSSetShaderResources(slot, 1, &shading.views[slot]);
            }
            if (shading.readsFrameDepth && bound.views[1] != frameDepth_.Get()) {
                bound.views[1] = frameDepth_.Get();
                context_->PSSetShaderResources(1, 1, frameDepth_.GetAddressOf());
            }
            for (std::uint32_t used = shading.usedSamplers; used;) {
                const unsigned long slot = static_cast<unsigned long>(std::countr_zero(used));
                used &= used - 1;
                if (bound.samplers[slot] == shading.samplers[slot]) continue;
                bound.samplers[slot] = shading.samplers[slot];
                context_->PSSetSamplers(slot, 1, &shading.samplers[slot]);
            }
        }
        if (shading.lightMapSlot >= 0) {
            for (std::size_t page = 0; page < 2; ++page) {
                const std::size_t slot = static_cast<std::size_t>(shading.lightMapSlot) + page;
                const SrvPtr view = item.lightMaps[page] ? item.lightMaps[page] : page == 0 ? grey_.Get() : nullptr;
                if (view && slot < TextureSlots && bound.views[slot] != view) {
                    bound.views[slot] = view;
                    context_->PSSetShaderResources(static_cast<UINT>(slot), 1, &view);
                }
                const std::size_t samplerSlot = static_cast<std::size_t>(shading.lightMapSampler) + page;
                if (item.lightSamplers[page] && shading.lightMapSampler >= 0 && samplerSlot < SamplerSlots && bound.samplers[samplerSlot] != item.lightSamplers[page]) {
                    bound.samplers[samplerSlot] = item.lightSamplers[page];
                    context_->PSSetSamplers(static_cast<UINT>(samplerSlot), 1, &item.lightSamplers[page]);
                }
            }
        }
        if (item.constants && bound.constants != item.constants) {
            bound.constants = item.constants;
            context_->PSSetConstantBuffers(0, 1, &item.constants);
        }
        ID3D11Buffer* moved = item.mover >= 0 ? movers_[static_cast<std::size_t>(item.mover)].buffer.Get() : still_.Get();
        if (bound.moved != moved) {
            bound.moved = moved;
            context_->VSSetConstantBuffers(1, 1, &moved);
        }
        if (bound.rasterizer != item.rasterizer) {
            bound.rasterizer = item.rasterizer;
            context_->RSSetState(rasterizers_[static_cast<std::size_t>(item.rasterizer)].Get());
        }

        context_->DrawIndexed(item.indexCount, item.firstIndex, item.baseVertex);
        ++drawn_;
    }

    bool Renderer::EnsureFrameDepth(UINT width, UINT height) {
        if (frameDepth_ && width == frameDepthWidth_ && height == frameDepthHeight_) return true;
        frameDepth_.Reset();
        frameDepthTarget_.Reset();
        D3D11_TEXTURE2D_DESC description{};
        description.Width = width;
        description.Height = height;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_R32_FLOAT;
        description.SampleDesc.Count = 1;
        description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(device_->CreateTexture2D(&description, nullptr, &texture)) || FAILED(device_->CreateRenderTargetView(texture.Get(), nullptr, &frameDepthTarget_)) || FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, &frameDepth_))) return false;
        frameDepthWidth_ = width;
        frameDepthHeight_ = height;
        return true;
    }

    void Renderer::Draw(const View& view, const Targets& targets, float seconds) {
        if (!lookupBuilt_) BuildLookup();
        seconds_ = seconds;

        CameraConstants camera{};
        std::memcpy(camera.worldToClip, view.worldToClip, sizeof(camera.worldToClip));
        camera.eyeInGameUnits[0] = view.eye[0] * 100;
        camera.eyeInGameUnits[1] = view.eye[2] * 100;
        camera.eyeInGameUnits[2] = view.eye[1] * 100;
        camera.eyeInGameUnits[3] = 1;
        // No fog: none at the eye, and a falloff that can't divide by zero.
        camera.fog.fogParameters[1] = camera.fog.fogParameters[2] = 1;
        if (fog_.present) {
            const float aboveFog = camera.eyeInGameUnits[2] - fog_.height;
            camera.fog.fogParameters[0] = fog_.density * std::pow(2.0f, std::clamp(-fog_.falloff * aboveFog, -125.0f, 126.0f));
            camera.fog.fogParameters[1] = fog_.falloff;
            camera.fog.fogParameters[2] = fog_.lightExponent;
            camera.fog.fogParameters[3] = fog_.startDistance;
            std::copy(fog_.oppositeColor.begin(), fog_.oppositeColor.end(), camera.fog.oppositeColor);
            camera.fog.oppositeColor[3] = fog_.leastScene;
            std::copy(fog_.lightColor.begin(), fog_.lightColor.end(), camera.fog.lightColor);
            std::copy(fog_.lightDirection.begin(), fog_.lightDirection.end(), camera.fog.lightDirection);
        }

        context_->UpdateSubresource(camera_.Get(), 0, nullptr, &camera, 0, 0);

        MapLook::GlobalConstants globals{};
        globals[0] = {0.5f, -0.5f, 0.5f, 0.5f};
        globals[1] = {0, 0, -(view.farPlane - view.nearPlane) / (100 * view.nearPlane * view.farPlane), -1 / (100 * view.nearPlane)};
        globals[3] = {0, 0, 0, 1};
        globals[4] = {0, 0, 0, 1};
        globals[9] = {seconds, seconds, seconds, seconds};
        context_->UpdateSubresource(globals_.Get(), 0, nullptr, globals.data(), 0, 0);

        struct Plane {
            float x, y, z, w;
        };

        Plane planes[6];
        const auto& m = view.worldToClip;
        const auto makePlane = [&m](int a, float sign, int b, Plane& plane) {
            plane = {m[a][0] + sign * m[b][0], m[a][1] + sign * m[b][1], m[a][2] + sign * m[b][2], m[a][3] + sign * m[b][3]};
            const float length = std::sqrt(plane.x * plane.x + plane.y * plane.y + plane.z * plane.z);
            if (length > 0) plane = {plane.x / length, plane.y / length, plane.z / length, plane.w / length};
        };

        makePlane(3, 1, 0, planes[0]);
        makePlane(3, -1, 0, planes[1]);
        makePlane(3, 1, 1, planes[2]);
        makePlane(3, -1, 1, planes[3]);
        makePlane(2, 0, 0, planes[4]);
        makePlane(3, -1, 2, planes[5]);
        WriteMovers();
        const auto inView = [this, &planes](const Item& item) {
            if (item.mover >= 0 && movers_[static_cast<std::size_t>(item.mover)].hidden) return false;
            const auto center = CenterOf(item);
            for (const Plane& plane : planes)
                if (plane.x * center[0] + plane.y * center[1] + plane.z * center[2] + plane.w < -item.radius) return false;
            return true;
        };

        const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(targets.width), static_cast<float>(targets.height), 0, 1};
        context_->RSSetViewports(1, &viewport);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const UINT stride = sizeof(MapLook::Vertex), offset = 0;
        context_->IASetVertexBuffers(0, 1, vertices_.GetAddressOf(), &stride, &offset);
        context_->IASetIndexBuffer(indices_.Get(), DXGI_FORMAT_R32_UINT, 0);
        context_->VSSetConstantBuffers(0, 1, camera_.GetAddressOf());
        context_->PSSetConstantBuffers(2, 1, globals_.GetAddressOf());
        context_->OMSetRenderTargets(1, &targets.linear, targets.depth);
        context_->OMSetDepthStencilState(depthWrite_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);

        drawn_ = 0;
        Bound bound;
        StageProbe::Mark(context_, "look-solid");
        for (std::size_t i = 0; i < firstBlended_; ++i) {
            if (!inView(items_[i])) continue;
            WriteLive(items_[i]);
            DrawItem(items_[i], bound);
        }

        StageProbe::Mark(context_, "look-fog");
        D3D11_SHADER_RESOURCE_VIEW_DESC depthDesc{};
        targets.depthView->GetDesc(&depthDesc);
        const bool multisampled = depthDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS;
        context_->RSSetState(screenRaster_.Get());
        context_->OMSetDepthStencilState(depthOff_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        const bool frameDepthWanted = usesFrameDepth_ && EnsureFrameDepth(targets.width, targets.height);
        if (frameDepthWanted) {
            context_->OMSetRenderTargets(1, frameDepthTarget_.GetAddressOf(), nullptr);
            context_->PSSetShaderResources(0, 1, &targets.depthView);
            DrawScreen(multisampled ? depthMsPs_.Get() : depthPs_.Get());
        }
        if (fog_.present) {
            // The game's own order: fog over what's solid, and then what's see-through over that.
            const auto toGame = [](const std::array<float, 3>& ray, float* out) {
                out[0] = ray[0] * 100;
                out[1] = ray[2] * 100;
                out[2] = ray[1] * 100;
            };

            EffectConstants effect{};
            toGame(view.rayForward, effect.rayForward);
            toGame(view.rayRight, effect.rayRight);
            toGame(view.rayUp, effect.rayUp);
            effect.depthToView[0] = view.nearPlane * view.farPlane;
            effect.depthToView[1] = view.farPlane;
            effect.depthToView[2] = view.farPlane - view.nearPlane;
            effect.fog = camera.fog;
            context_->UpdateSubresource(effect_.Get(), 0, nullptr, &effect, 0, 0);
            context_->OMSetRenderTargets(1, &targets.linear, nullptr);
            context_->OMSetBlendState(blendFog_.Get(), nullptr, 0xffffffff);
            context_->PSSetConstantBuffers(0, 1, effect_.GetAddressOf());
            context_->PSSetShaderResources(0, 1, &targets.depthView);
            DrawScreen(multisampled ? fogMsPs_.Get() : fogPs_.Get());
        }

        const SrvPtr noView = nullptr;
        context_->PSSetShaderResources(0, 1, &noView);
        bound = {};

        StageProbe::Mark(context_, "look-blended");
        // Back to front by each placement's middle, which is all the game sorts by as well.
        blendedOrder_.clear();
        for (std::size_t i = firstBlended_; i < items_.size(); ++i) {
            const Item& item = items_[i];
            if (!inView(item)) continue;
            const auto center = CenterOf(item);
            const float x = center[0] - view.eye[0], y = center[1] - view.eye[1], z = center[2] - view.eye[2];
            blendedOrder_.emplace_back(x * x + y * y + z * z, &item);
        }

        std::sort(blendedOrder_.begin(), blendedOrder_.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        if (!blendedOrder_.empty()) {
            context_->OMSetRenderTargets(1, &targets.linear, targets.depth);
            context_->OMSetDepthStencilState(depthRead_.Get(), 0);
            ID3D11BlendState* blend = nullptr;
            for (const auto& [distance, item] : blendedOrder_) {
                ID3D11BlendState* wanted = shadings_[static_cast<std::size_t>(item->shading)].blend;
                if (wanted != blend || blend == nullptr) {
                    blend = wanted;
                    context_->OMSetBlendState(blend, nullptr, 0xffffffff);
                }
                WriteLive(*item);
                DrawItem(*item, bound);
            }
        }

        StageProbe::Mark(context_, "look-finish");
        // Without the game's bloom, this is the rest of its main pass: gamma, then the table.
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        if (multisampled)
            context_->ResolveSubresource(targets.resolved, 0, targets.multisampled, 0, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        else
            context_->CopyResource(targets.resolved, targets.multisampled);
        context_->OMSetRenderTargets(1, &targets.encoded, nullptr);
        context_->OMSetDepthStencilState(depthOff_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->RSSetState(screenRaster_.Get());
        const SrvPtr inputs[2] = {targets.resolvedLinear, lookup_.Get()};
        context_->PSSetShaderResources(0, 2, inputs);
        context_->PSSetSamplers(0, 1, lookupFilter_.GetAddressOf());
        DrawScreen(finishPs_.Get());
        const SrvPtr none[2] = {nullptr, nullptr};
        context_->PSSetShaderResources(0, 2, none);
        context_->OMSetRenderTargets(1, &targets.encoded, targets.depth);
    }
} // namespace MatchLedger::MapLookGpu
