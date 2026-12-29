#include "FightView/MatchLedgerEffectsGpu.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <future>
#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerD3D11Util.h"
#include "Support/MatchLedgerMath.h"
#include "Support/MatchLedgerStageProbe.h"

namespace MatchLedger::EffectsGpu {
    namespace {
        using Microsoft::WRL::ComPtr;

        constexpr float MetresPerUnit = 0.01f;
        constexpr std::uint32_t Procedural = 0xffff, AdditiveBit = 1u << 16, StripBit = 1u << 17, SolidBit = 1u << 18, MirrorBit = 1u << 19;
        constexpr UINT MipLevels = 9; // 256 down to 1.
        constexpr UINT MostQuads = 1 << 16, FirstSlices = 32, MostSlices = 1024;
        constexpr UINT TextureSlots = 16, SamplerSlots = 16;
        static_assert(Effects::ImageSize == 1u << (MipLevels - 1));

        // A part of a buffer that is bound as constants starts and ends on a multiple of 16 registers.
        constexpr std::size_t Padded(std::size_t registers) {
            return (registers + 15) & ~std::size_t{15};
        }

        const char ShaderSource[] = R"(
// The fight view's own, of which this is the start.
cbuffer Scene : register(b0) {
    row_major float4x4 worldToClip;
};
cbuffer Look : register(b1) {
    uint meshLook;
};
Texture2DArray images : register(t0);
SamplerState wrap : register(s0);
static const uint Procedural = 0xffff, AdditiveBit = 1u << 16, StripBit = 1u << 17, SolidBit = 1u << 18, MirrorBit = 1u << 19;
static const float3 sun = normalize(float3(0.4, 0.8, 0.3));
// The shape the loader left in the image's alpha, or a soft round shape where a material has no image.
// A mirrored image holds the quarter of its shape whose middle is the image's far corner.
float Mask(float2 uv, uint look) {
    const uint slice = look & 0xffff;
    if (slice == Procedural) return (look & StripBit) ? saturate(1 - abs(uv.y * 2 - 1)) : saturate(1 - length(uv * 2 - 1));
    if (!(look & MirrorBit)) return images.Sample(wrap, float3(uv, slice)).a;
    // The softest discs don't quite reach zero at the image's edge, which would show the square around them.
    const float2 across = uv * 2 - 1;
    return images.Sample(wrap, float3(1 - abs(across), slice)).a * saturate((1 - length(across)) * 4);
}
// Premultiplied: additive adds its light and leaves what is behind, translucent covers it by its opacity. Colours brighter
// than white, which the game's effects mostly are, ease toward it instead of clipping, so their hue stays. The game blends
// in a range that goes past white, where a faint sprite of a bright colour still adds its light (the glow round a champion
// in their ultimate is 10 times white at a twentieth of full opacity): that brightness is spent on the faintness first.
float4 Blended(float mask, float4 color, uint look) {
    color = max(color, 0);
    const bool additive = look & AdditiveBit;
    const float amount = additive ? mask * color.a : saturate(mask * color.a);
    const float spent = max(saturate(amount), 1 / max(1, max(color.r, max(color.g, color.b))));
    const float3 light = (1 - exp(-1.5 * color.rgb * spent)) * (amount / spent);
    return float4(light, additive ? 0 : amount);
}
// Into the float copy the game's effects blend in, which holds linear light: the plain colours are meant as they show.
float4 Shown(float4 color) {
#if LINEAR
    const float cover = color.a > 0 ? color.a : 1;
    color.rgb = pow(max(color.rgb / cover, 0), 2.2) * cover;
#endif
    return color;
}
struct QuadInput { float3 position : POSITION; float2 uv : TEXCOORD0; float4 color : COLOR; uint look : LOOK; float2 corner : TEXCOORD1; };
struct QuadOutput { float4 position : SV_Position; float2 uv : TEXCOORD0; float4 color : COLOR; nointerpolation uint look : LOOK; float2 corner : TEXCOORD1; };
QuadOutput QuadVS(QuadInput input) {
    QuadOutput output;
    output.position = mul(worldToClip, float4(input.position, 1));
    output.uv = input.uv;
    output.color = input.color;
    output.look = input.look;
    output.corner = input.corner;
    return output;
}
// A sprite fades out toward its square's edge, where the game's own masks have faded, so that a mask read from the
// wrong channel doesn't show the square.
float4 QuadPS(QuadOutput input) : SV_Target {
    const float edge = saturate((1 - length(input.corner)) * 6);
    return Shown(Blended(Mask(input.uv, input.look) * edge, input.color, input.look));
}
struct MeshInput { float3 position : POSITION; float4 normal : NORMAL; float2 uv : TEXCOORD0; float4 row0 : ROW0; float4 row1 : ROW1; float4 row2 : ROW2; float4 color : COLOR; };
struct MeshOutput { float4 position : SV_Position; float3 normal : NORMAL; float2 uv : TEXCOORD0; float4 color : COLOR; };
// Rows place it in engine units; the map's axes swap y and z and count in metres.
MeshOutput MeshVS(MeshInput input) {
    const float4 local = float4(input.position, 1);
    const float3 engine = float3(dot(input.row0, local), dot(input.row1, local), dot(input.row2, local));
    const float3 turned = float3(dot(input.row0.xyz, input.normal.xyz), dot(input.row1.xyz, input.normal.xyz), dot(input.row2.xyz, input.normal.xyz));
    MeshOutput output;
    output.position = mul(worldToClip, float4(float3(engine.x, engine.z, engine.y) * 0.01, 1));
    output.normal = float3(turned.x, turned.z, turned.y);
    output.uv = input.uv;
    output.color = input.color;
    return output;
}
float4 MeshPS(MeshOutput input) : SV_Target {
    const uint slice = meshLook & 0xffff;
    if (meshLook & SolidBit) {
        const float3 color = slice == Procedural ? float3(0.6, 0.6, 0.6) : images.Sample(wrap, float3(input.uv, slice)).rgb;
        const float3 normal = dot(input.normal, input.normal) > 0 ? normalize(input.normal) : float3(0, 1, 0);
        return Shown(float4(color * (0.62 + 0.55 * abs(dot(normal, sun))), 1));
    }
    return Shown(Blended(Mask(input.uv, meshLook), input.color, meshLook));
}
void ScreenVS(uint vertex : SV_VertexID, out float4 position : SV_Position) {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    position = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
}
// A decal's own triangles, placed by the same sums as its material's vertex shader places them, so that both cover the
// same samples.
float4 DecalVS(float3 position : POSITION) : SV_Position {
    return mul(worldToClip, float4(float3(position.x, position.z, position.y) * 0.01, 1));
}
// The scene's depth as the game's soft particles read it, one sample of each pixel.
Texture2D<float> sceneDepth : register(t0);
float DepthPS(float4 position : SV_Position) : SV_Target {
    return sceneDepth.Load(int3(position.xy, 0));
}
Texture2DMS<float> sceneDepthSamples : register(t0);
float DepthMsPS(float4 position : SV_Position) : SV_Target {
    return sceneDepthSamples.Load(int2(position.xy), 0);
}
// The picture into the float copy and back, each sample as it is: the views either side decode and encode.
Texture2D<float4> picture : register(t0);
float4 CopyPS(float4 position : SV_Position) : SV_Target {
    return picture.Load(int3(position.xy, 0));
}
Texture2DMS<float4> pictureSamples : register(t0);
float4 CopyMsPS(float4 position : SV_Position, uint sample : SV_SampleIndex) : SV_Target {
    return pictureSamples.Load(int2(position.xy), sample);
}
)";
        enum Shader {
            QuadVs,
            MeshVs,
            ScreenVs,
            DecalVs,
            QuadPs,
            MeshPs,
            DepthPs,
            DepthMsPs,
            CopyPs,
            CopyMsPs,
            QuadLinearPs,
            MeshLinearPs,
            ShaderCount
        };

        struct Compiled {
            std::array<ComPtr<ID3DBlob>, ShaderCount> code;
            HRESULT result = S_OK;
        };

        // Compiled once and away from the presentation thread, as the fight view's own are.
        const std::shared_future<Compiled>& CompiledAway() {
            static const auto* compiled = new std::shared_future<Compiled>(std::async(std::launch::async, [] {
                                                                               static constexpr const char* Entries[ShaderCount] = {"QuadVS", "MeshVS", "ScreenVS", "DecalVS", "QuadPS", "MeshPS", "DepthPS", "DepthMsPS", "CopyPS", "CopyMsPS", "QuadPS", "MeshPS"};
                                                                               static const D3D_SHADER_MACRO Plain[] = {{"LINEAR", "0"}, {nullptr, nullptr}}, Linear[] = {{"LINEAR", "1"}, {nullptr, nullptr}};
                                                                               Compiled result;
                                                                               for (int id = 0; id < ShaderCount && SUCCEEDED(result.result); ++id)
                                                                                   result.result = D3DCompile(ShaderSource, sizeof(ShaderSource) - 1, nullptr, id >= QuadLinearPs ? Linear : Plain, nullptr, Entries[id], id < QuadPs ? "vs_5_0" : "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &result.code[id], nullptr);
                                                                               return result;
                                                                           }).share());
            return *compiled;
        }

        using Point = Math::Vec3;

        std::uint16_t Half(float value) {
            return Math::FloatToHalf(std::clamp(value, -65504.0f, 65504.0f));
        }

        Point Normal(Point a, Point otherwise) {
            return Math::Normalized(a, otherwise);
        }

        Point ToMap(const Effects::Vec3& v) {
            return Math::ToMap({v.x, v.y, v.z});
        }

        Point Direction(const Effects::Vec3& v) {
            return Math::DirectionToMap({v.x, v.y, v.z});
        }

        void ToEngine(Point p, float* out) {
            const Math::Vec3 e = Math::ToEngine(p);
            out[0] = e.x;
            out[1] = e.y;
            out[2] = e.z;
        }

        void AxisToEngine(Point p, float* out) {
            const Math::Vec3 e = Math::DirectionToEngine(p);
            out[0] = e.x;
            out[1] = e.y;
            out[2] = e.z;
        }

        bool IsSolid(EffectLook::Blend blend) {
            return blend == EffectLook::Blend::Opaque || blend == EffectLook::Blend::Masked;
        }

        struct CameraConstants {
            float worldToClip[4][4];
            float eye[4]; // Engine units.
        };

        struct Macro {
            std::array<float, 4> place{}, scales{};
        };

        // What a material that lays a picture over the whole effect reads of its middle and radius on the screen
        // (FParticleSystemSceneProxy::GetObjectPositionAndScale).
        Macro MacroOf(const Effects::Batch& batch, const View& view) {
            const auto onScreen = [&view](Point at) {
                float clip[4];
                for (int row = 0; row < 4; ++row)
                    clip[row] = view.worldToClip[row][0] * at.x + view.worldToClip[row][1] * at.y + view.worldToClip[row][2] * at.z + view.worldToClip[row][3];
                const float deep = (std::max)(clip[3], 1e-4f);
                return std::array{clip[0] / deep, clip[1] / deep};
            };

            const Point middle = ToMap(batch.macroAt);
            const float radius = batch.macroRadius * MetresPerUnit;
            const auto [x, y] = onScreen(middle);
            const float across = onScreen(middle + Point{view.right[0], view.right[1], view.right[2]} * radius)[0] - x;
            const float up = onScreen(middle + Point{view.up[0], view.up[1], view.up[2]} * radius)[1] - y;
            return {{x, y}, {0, 0, across != 0 ? 1 / across : 0, up != 0 ? -1 / up : 0}};
        }

        int ShadingOf(const Effects::System& system, int material, EffectLook::Factory factory) {
            if (!system.look || material < 0 || static_cast<std::size_t>(material) >= system.materials.size()) return -1;
            const int look = system.materials[static_cast<std::size_t>(material)].look;
            if (look < 0 || static_cast<std::size_t>(look) >= system.look->materials.size()) return -1;
            return system.look->materials[static_cast<std::size_t>(look)].shadings[static_cast<std::size_t>(factory)];
        }

        // The images the plain drawing takes slices of: those of the emitters the game's shaders don't draw, as Draw chooses.
        std::vector<bool> PlainImages(const Effects::System& system) {
            std::vector<bool> plain(system.images.size());
            const auto mark = [&plain](int image) {
                if (image >= 0 && static_cast<std::size_t>(image) < plain.size()) plain[static_cast<std::size_t>(image)] = true;
            };

            for (const auto& emitter : system.emitters) {
                const bool hasMaterial = emitter.material >= 0 && static_cast<std::size_t>(emitter.material) < system.materials.size();
                const Effects::Material* material = hasMaterial ? &system.materials[static_cast<std::size_t>(emitter.material)] : nullptr;
                const bool described = material && material->described;
                if (emitter.kind != Effects::Kind::Mesh) {
                    if (described && ShadingOf(system, emitter.material, emitter.factory) < 0) mark(material->image);
                    continue;
                }
                const bool game = std::any_of(emitter.sectionMaterials.begin(), emitter.sectionMaterials.end(), [&system](int each) { return ShadingOf(system, each, EffectLook::Factory::Mesh) >= 0; });
                if (game || emitter.mesh < 0 || static_cast<std::size_t>(emitter.mesh) >= system.meshes.size()) continue;
                const int meshImage = system.meshes[static_cast<std::size_t>(emitter.mesh)].image;
                mark(described && material->image >= 0 ? material->image : meshImage);
            }
            return plain;
        }
    } // namespace

    Renderer::Renderer(ID3D11Device* device, ID3D11DeviceContext* context, bool aside, unsigned maxAnisotropy) : device_(device), context_(context), aside_(aside), maxAnisotropy_(maxAnisotropy) {}

    void Renderer::FilterAs(unsigned maxAnisotropy) {
        maxAnisotropy_ = maxAnisotropy;
        // Looked up for each draw, so remade at once; made with the rest when they aren't yet.
        if (samplers_[0]) D3D11Util::CreateAnisoSamplerGrid(device_.Get(), samplers_, maxAnisotropy_);
    }

    Renderer::MadeSystem::MadeSystem(std::shared_ptr<const Effects::System> made) : system(std::move(made)), plainImages(PlainImages(*system)) {
        images.resize(system->images.size());
        meshes.resize(system->meshes.size());
        if (const EffectLook::Look* look = system->look.get()) {
            pixel.resize(look->pixelShaders.size());
            vertex.resize(look->vertexShaders.size());
            layouts.resize(look->vertexShaders.size());
            textures.resize(look->textures.size());
            constants.resize(look->shadings.size());
        }
    }

    bool Renderer::MadeSystem::MakeNext(ID3D11Device* device) {
        const Effects::System& made = *system;
        std::size_t at = next++;
        if (at < images.size()) {
            const Image& source = made.images[at];
            if (!plainImages[at] || source.mips.size() != MipLevels) return false;
            D3D11_TEXTURE2D_DESC description{};
            description.Width = description.Height = Effects::ImageSize;
            description.MipLevels = MipLevels;
            description.ArraySize = 1;
            description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_IMMUTABLE;
            description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            std::array<D3D11_SUBRESOURCE_DATA, MipLevels> levels{};
            for (UINT mip = 0; mip < MipLevels; ++mip)
                levels[mip] = {source.mips[mip].rgba.data(), source.mips[mip].width * 4, 0};
            device->CreateTexture2D(&description, levels.data(), &images[at]);
            return false;
        }

        at -= images.size();
        if (at < meshes.size()) {
            const Effects::Mesh& source = made.meshes[at];
            GpuMesh& gpu = meshes[at];
            gpu.vertices = D3D11Util::CreateImmutableBuffer(device, source.vertices.data(), source.vertices.size() * sizeof(MapScene::Vertex), D3D11_BIND_VERTEX_BUFFER);
            gpu.indices = D3D11Util::CreateImmutableBuffer(device, source.indices.data(), source.indices.size() * sizeof(std::uint32_t), D3D11_BIND_INDEX_BUFFER);
            if (!gpu.vertices || !gpu.indices) {
                gpu = {};
                return false;
            }
            gpu.indexCount = static_cast<UINT>(source.indices.size());
            return false;
        }

        at -= meshes.size();
        const EffectLook::Look* look = made.look.get();
        if (!look) return true;
        if (at < pixel.size()) {
            device->CreatePixelShader(look->pixelShaders[at].data(), look->pixelShaders[at].size(), nullptr, &pixel[at]);
            return false;
        }

        at -= pixel.size();
        if (at < vertex.size()) {
            const auto& code = look->vertexShaders[at];
            const auto [elements, count] = EffectLook::InputElements(look->meshVertexShader[at]);
            if (SUCCEEDED(device->CreateVertexShader(code.data(), code.size(), nullptr, &vertex[at]))) device->CreateInputLayout(elements, count, code.data(), code.size(), &layouts[at]);
            return false;
        }

        at -= vertex.size();
        if (at < textures.size()) {
            textures[at] = D3D11Util::CreateStoredView(device, look->textures[at]);
            return false;
        }

        at -= textures.size();
        if (at < constants.size()) {
            const EffectLook::Shading& own = look->shadings[at];
            if (own.Constant() && !own.constants.empty()) {
                constants[at] = D3D11Util::CreateConstantBuffer(device, static_cast<UINT>(own.constants.size() * sizeof(own.constants[0])), own.constants.data(), false);
            }
            return at + 1 == constants.size();
        }
        return true;
    }

    Renderer::MadeSystem* Renderer::Made(const std::shared_ptr<const Effects::System>& system) {
        auto& made = made_[system.get()];
        if (!made) {
            made = std::make_shared<MadeSystem>(system);
            waiting_.push_back(made);
            if (aside_) {
                GameFiles::RunAsideFirst([made, device = device_] {
                    while (!made->MakeNext(device.Get())) {
                    }
                    made->done.store(true, std::memory_order_release);
                });
            }
        }
        return made->done.load(std::memory_order_acquire) ? made.get() : nullptr;
    }

    Renderer::MadeSystem* Renderer::MadeOf(const Effects::System& system) const {
        const auto found = made_.find(&system);
        return found != made_.end() && found->second->done.load(std::memory_order_acquire) ? found->second.get() : nullptr;
    }

    bool Renderer::MakeWaiting(std::chrono::steady_clock::duration budget) {
        // A still picture isn't drawn again by itself: the draw skipped while the shaders compiled is owed.
        if (drawOwed_ && Ready()) {
            drawOwed_ = false;
            return true;
        }
        if (waiting_.empty()) return false;
        const auto until = std::chrono::steady_clock::now() + budget;
        // At least one object a frame, so that a small budget still gets there.
        bool first = true;
        for (const auto& made : waiting_) {
            if (aside_ || made->done.load(std::memory_order_relaxed)) continue;
            bool whole = false;
            while (!whole && (first || std::chrono::steady_clock::now() < until)) {
                whole = made->MakeNext(device_.Get());
                first = false;
            }
            if (whole) made->done.store(true, std::memory_order_release);
        }

        const auto before = waiting_.size();
        std::erase_if(waiting_, [](const std::shared_ptr<MadeSystem>& made) { return made->done.load(std::memory_order_acquire); });
        return waiting_.size() != before;
    }

    bool Renderer::Ready() {
        if (tried_) return ready_;
        const auto& compiled = CompiledAway();
        if (compiled.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        tried_ = true;
        const Compiled& code = compiled.get();
        if (FAILED(code.result)) return false;
        const auto blob = [&code](Shader id) { return code.code[id].Get(); };
        const auto vertexShader = [&](Shader id, ComPtr<ID3D11VertexShader>& out) { return SUCCEEDED(device_->CreateVertexShader(blob(id)->GetBufferPointer(), blob(id)->GetBufferSize(), nullptr, &out)); };
        const auto pixelShader = [&](Shader id, ComPtr<ID3D11PixelShader>& out) { return SUCCEEDED(device_->CreatePixelShader(blob(id)->GetBufferPointer(), blob(id)->GetBufferSize(), nullptr, &out)); };
        if (!vertexShader(QuadVs, quadVs_) || !vertexShader(MeshVs, meshVs_) || !vertexShader(ScreenVs, screenVs_) || !vertexShader(DecalVs, decalVs_) || !pixelShader(QuadPs, quadPs_) || !pixelShader(MeshPs, meshPs_) || !pixelShader(DepthPs, depthPs_) || !pixelShader(DepthMsPs, depthMsPs_) || !pixelShader(CopyPs, copyPs_) || !pixelShader(CopyMsPs, copyMsPs_) ||
            !pixelShader(QuadLinearPs, quadLinearPs_) || !pixelShader(MeshLinearPs, meshLinearPs_))
            return false;
        static_assert(sizeof(Share::PlainVertex) == 40 && sizeof(MeshInstance) == 64 && sizeof(MapScene::Vertex) == 24 && sizeof(EffectLook::MeshInstance) == 48);
        const D3D11_INPUT_ELEMENT_DESC quad[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                 {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                 {"COLOR", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                 {"LOOK", 0, DXGI_FORMAT_R32_UINT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                 {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0}};
        if (FAILED(device_->CreateInputLayout(quad, 5, blob(QuadVs)->GetBufferPointer(), blob(QuadVs)->GetBufferSize(), &quadLayout_))) return false;
        const D3D11_INPUT_ELEMENT_DESC mesh[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},  {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},     {"ROW", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                                                 {"ROW", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1}, {"ROW", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1}, {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 48, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
        if (FAILED(device_->CreateInputLayout(mesh, 7, blob(MeshVs)->GetBufferPointer(), blob(MeshVs)->GetBufferSize(), &meshLayout_))) return false;
        // Only the start of an EffectLook::ParticleVertex.
        if (FAILED(device_->CreateInputLayout(quad, 1, blob(DecalVs)->GetBufferPointer(), blob(DecalVs)->GetBufferSize(), &decalLayout_))) return false;

        look_ = D3D11Util::CreateConstantBuffer(device_.Get(), 16);
        camera_ = D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(CameraConstants));
        globals_ = D3D11Util::CreateConstantBuffer(device_.Get(), sizeof(GlobalConstants));
        if (!look_ || !camera_ || !globals_) return false;
        if (!D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, premultiplied_) || !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, translucent_) || !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_ONE, D3D11_BLEND_ONE, additive_) ||
            !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO, modulate_) || !D3D11Util::CreateColorBlendState(device_.Get(), D3D11_BLEND_ONE, D3D11_BLEND_ZERO, solid_))
            return false;
        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = TRUE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        if (FAILED(device_->CreateDepthStencilState(&depth, &testOnly_))) return false;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        if (FAILED(device_->CreateDepthStencilState(&depth, &testAndWrite_))) return false;
        depth.DepthEnable = FALSE;
        if (FAILED(device_->CreateDepthStencilState(&depth, &depthOff_))) return false;
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        raster.MultisampleEnable = TRUE;
        if (FAILED(device_->CreateRasterizerState(&raster, &bothSides_))) return false;
        raster.ScissorEnable = TRUE;
        if (FAILED(device_->CreateRasterizerState(&raster, &scissored_))) return false;
        raster.ScissorEnable = FALSE;
        raster.CullMode = D3D11_CULL_BACK;
        raster.FrontCounterClockwise = FALSE;
        if (FAILED(device_->CreateRasterizerState(&raster, &frontOnly_))) return false;
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&sampler, &sampler_))) return false;
        if (!D3D11Util::CreateAnisoSamplerGrid(device_.Get(), samplers_, maxAnisotropy_)) return false;
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        if (FAILED(device_->CreateSamplerState(&sampler, &pointClamp_))) return false;
        grey_ = D3D11Util::CreateSolidTextureView(device_.Get(), 0xff808080u);
        if (!grey_) return false;
        D3D11_TEXTURE2D_DESC stand{};
        stand.Width = 1;
        stand.Height = 1;
        stand.MipLevels = 1;
        stand.ArraySize = 1;
        stand.Format = DXGI_FORMAT_R32_FLOAT;
        stand.SampleDesc.Count = 1;
        stand.Usage = D3D11_USAGE_IMMUTABLE;
        stand.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const float farthest = 1.0f;
        const D3D11_SUBRESOURCE_DATA farData{&farthest, 4, 4};
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(device_->CreateTexture2D(&stand, &farData, &texture)) || FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, &farDepth_))) return false;
#ifdef _WIN32
        D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
        if (SUCCEEDED(device_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options))) && options.ConstantBufferOffsetting) context_.As(&offsetting_);
#endif
        ready_ = true;
        return true;
    }

    void Renderer::Forget() {
        sliceOf_.clear();
        // Hundreds of objects, let go of on a worker where the device allows it.
        if (aside_) GameFiles::FreeInBackground(std::make_shared<decltype(made_)>(std::move(made_)));
        made_.clear();
        waiting_.clear();
        whole_.clear();
        array_.Reset();
        arrayView_.Reset();
        slices_ = sliceCapacity_ = 0;
        // Grown to the busiest moment seen, and made again on the next draw.
        quadVertices_.Reset();
        gameVertices_.Reset();
        quadIndices_.Reset();
        meshInstances_.Reset();
        gameInstances_.Reset();
        decalVertices_.Reset();
        constants_.Reset();
        shareConstants_.Reset();
        quadCapacity_ = gameCapacity_ = indexCapacity_ = instanceCapacity_ = gameInstanceCapacity_ = constantsCapacity_ = shareConstantsCapacity_ = 0;
        decalCapacity_ = decalsHeld_ = 0;
        decalStarts_.clear();
    }

    int Renderer::SliceOf(MadeSystem& made, int image) {
        if (image < 0 || static_cast<std::size_t>(image) >= made.system->images.size()) return -1;
        const auto key = std::pair(made.system.get(), image);
        if (const auto known = sliceOf_.find(key); known != sliceOf_.end()) return known->second;
        const Image& source = made.system->images[image];
        int slice = -1;
        if (source.mips.size() == MipLevels && slices_ < MostSlices) {
            if (slices_ == sliceCapacity_) {
                // Grows by doubling, carrying over what is there.
                D3D11_TEXTURE2D_DESC description{};
                description.Width = description.Height = Effects::ImageSize;
                description.MipLevels = MipLevels;
                description.ArraySize = (std::max)(FirstSlices, sliceCapacity_ * 2);
                description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                description.SampleDesc.Count = 1;
                description.Usage = D3D11_USAGE_DEFAULT;
                description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                ComPtr<ID3D11Texture2D> grown;
                ComPtr<ID3D11ShaderResourceView> view;
                if (FAILED(device_->CreateTexture2D(&description, nullptr, &grown)) || FAILED(device_->CreateShaderResourceView(grown.Get(), nullptr, &view))) {
                    sliceOf_.emplace(key, -1);
                    return -1;
                }
                for (UINT each = 0; each < slices_; ++each)
                    for (UINT mip = 0; mip < MipLevels; ++mip)
                        context_->CopySubresourceRegion(grown.Get(), D3D11CalcSubresource(mip, each, MipLevels), 0, 0, 0, array_.Get(), D3D11CalcSubresource(mip, each, MipLevels), nullptr);
                array_ = std::move(grown);
                arrayView_ = std::move(view);
                sliceCapacity_ = description.ArraySize;
            }
            slice = static_cast<int>(slices_++);
            // A copy the GPU makes from the image made with the system's objects; the bytes themselves only without one.
            const ComPtr<ID3D11Texture2D> copied = std::move(made.images[static_cast<std::size_t>(image)]);
            for (UINT mip = 0; mip < MipLevels; ++mip) {
                const UINT into = D3D11CalcSubresource(mip, static_cast<UINT>(slice), MipLevels);
                if (copied) {
                    context_->CopySubresourceRegion(array_.Get(), into, 0, 0, 0, copied.Get(), mip, nullptr);
                } else {
                    context_->UpdateSubresource(array_.Get(), into, nullptr, source.mips[mip].rgba.data(), source.mips[mip].width * 4, 0);
                }
            }
        }

        sliceOf_.emplace(key, slice);
        return slice;
    }

    const Renderer::GpuMesh* Renderer::MeshOf(const MadeSystem& made, int mesh) const {
        const GpuMesh* gpu = mesh >= 0 && static_cast<std::size_t>(mesh) < made.meshes.size() ? &made.meshes[static_cast<std::size_t>(mesh)] : nullptr;
        return gpu && gpu->indices ? gpu : nullptr;
    }

    void Share::Clear() {
        frame.Clear();
        drawn.clear();
        game.clear();
        plain.clear();
        constants.clear();
    }

    namespace {
        const EffectLook::Material& LookMaterialOf(const Effects::System& system, int material) {
            return system.look->materials[static_cast<std::size_t>(system.materials[static_cast<std::size_t>(material)].look)];
        }

        void AddSprite(Share& share, const Effects::Sprite& sprite, const Effects::System& system, const Effects::Emitter& emitter, std::uint32_t look, const View& view, bool game) {
            const Point eye{view.eye[0], view.eye[1], view.eye[2]}, cameraRight{view.right[0], view.right[1], view.right[2]}, cameraUp{view.up[0], view.up[1], view.up[2]};
            const Point center = ToMap(sprite.at);
            const float halfWidth = sprite.width * MetresPerUnit * 0.5f, halfHeight = sprite.height * MetresPerUnit * 0.5f;
            if (halfWidth == 0 || halfHeight == 0) return;

            // As the game's vertex shader stands one. It makes no length under a tenth a whole one: what has hardly moved since the
            // last frame is that much shorter, and what is seen nearly end on narrower.
            const auto normalized = [](Point v) { return v * (1 / (std::max)(std::sqrt(Dot(v, v)), 0.1f)); };
            const float c = std::cos(sprite.rotation), s = std::sin(sprite.rotation);
            Point right, up;
            switch (sprite.facing) {
                case Effects::Facing::Velocity:
                case Effects::Facing::LockedRoll: {
                    const Point toEye = Normal(eye - center, cameraRight);
                    if (sprite.facing == Effects::Facing::LockedRoll && sprite.lockUp != Effects::Vec3{}) {
                        right = Direction(sprite.lockUp);
                        up = normalized(Cross(toEye, right));
                        break;
                    }
                    up = sprite.facing == Effects::Facing::Velocity ? normalized(Direction(sprite.step)) : Direction(sprite.lockRight) * -1.0f;
                    right = normalized(Cross(up, toEye));
                    break;
                }
                case Effects::Facing::LockedFacing: {
                    const Point lockUp = Direction(sprite.lockUp), lockRight = Direction(sprite.lockRight);
                    right = lockRight * s - lockUp * c;
                    up = (lockRight * c + lockUp * s) * -1.0f;
                    break;
                }
                default:
                    right = cameraRight * c - cameraUp * s;
                    up = cameraUp * c + cameraRight * s;
                    break;
            }

            const int framesX = emitter.framesX, framesY = emitter.framesY;
            const float du = 1.0f / framesX, dv = 1.0f / framesY;
            const float u0 = static_cast<float>(sprite.frame % framesX) * du, v0 = static_cast<float>(sprite.frame / framesX % framesY) * dv;
            const float across = emitter.onlyFramesCorner ? 0.0f : 1.0f;
            if (game) {
                const float u1 = static_cast<float>(sprite.nextFrame % framesX) * du, v1 = static_cast<float>(sprite.nextFrame / framesX % framesY) * dv;
                EffectLook::ParticleVertex out{};
                std::copy(sprite.color.begin(), sprite.color.end(), out.color);
                std::copy(sprite.dynamic.begin(), sprite.dynamic.end(), out.dynamic);
                AxisToEngine(right, out.right);
                AxisToEngine(up, out.up);
                out.frameBlend = sprite.frameBlend;
                static constexpr std::array<float, 2> Whole[] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
                std::span<const std::array<float, 2>> corners = Whole;
                if (const auto& trimmed = LookMaterialOf(system, emitter.material).trimmed; emitter.trimmed && !trimmed.empty()) corners = trimmed;
                // Quads fanned out from the first corner, the last of them flat to a triangle where the corners are odd.
                for (std::size_t k = 1; k + 1 < corners.size(); k += 2) {
                    for (const std::size_t corner : {std::size_t{0}, k, (std::min)(k + 2, corners.size() - 1), k + 1}) {
                        const auto [x, y] = corners[corner];
                        ToEngine(center + right * (halfWidth * (x * 2 - 1)) + up * (halfHeight * (1 - y * 2)), out.position);
                        out.uv[0] = u0 + x * across * du;
                        out.uv[1] = v0 + y * across * dv;
                        out.uv[2] = u1 + x * across * du;
                        out.uv[3] = v1 + y * across * dv;
                        share.game.push_back(out);
                    }
                }
                return;
            }

            const Point corners[4] = {center - right * halfWidth + up * halfHeight, center + right * halfWidth + up * halfHeight, center - right * halfWidth - up * halfHeight, center + right * halfWidth - up * halfHeight};
            const float cornerU[4] = {0, across, 0, across}, cornerV[4] = {0, 0, across, across};
            const auto color = Effects::FallbackColor(system, emitter, sprite.color);
            if (color[3] <= 0.002f) return;
            const std::uint16_t halves[4] = {Half(color[0]), Half(color[1]), Half(color[2]), Half(color[3])};
            for (int k = 0; k < 4; ++k)
                share.plain.push_back({{corners[k].x, corners[k].y, corners[k].z}, {u0 + cornerU[k] * du, v0 + cornerV[k] * dv}, {halves[0], halves[1], halves[2], halves[3]}, look, {cornerU[k] * 2 - 1, 1 - cornerV[k] * 2}});
        }

        // One strip turned about its length by `turn` radians from facing the eye.
        void AddSheet(Share& share, std::span<const Effects::StripPoint> points, const Effects::System& system, const Effects::Emitter& emitter, std::uint32_t look, const View& view, float turn, bool game) {
            const Point eye{view.eye[0], view.eye[1], view.eye[2]};
            const float turnCos = std::cos(turn), turnSin = std::sin(turn);
            const bool beam = emitter.kind == Effects::Kind::Beam;
            // A beam in one piece faces the eye as its source does, as the engine's does: a flat strip, not one twisting
            // between its ends, which close to the eye fanned out into a curve.
            const bool onePiece = beam && points.size() == 2;
            const auto sideAt = [&](std::size_t i) {
                if (points[i].up != Effects::Vec3{}) return Direction(points[i].up) * (points[i].halfWidth * MetresPerUnit);
                const Point at = ToMap(points[onePiece ? 0 : i].at);
                const Point before = ToMap(points[i == 0 ? 0 : i - 1].at), after = ToMap(points[(std::min)(i + 1, points.size() - 1)].at);
                const Point along = Normal(after - before, {1, 0, 0});
                // The top of a beam's image is on the other side of its way than that of a trail's, and only a trail gets narrower
                // as it runs toward the eye.
                const Point facing = beam ? Normal(Cross(along, at - eye), {0, 1, 0}) : Cross(along, Normal(eye - at, {0, 1, 0}));
                const Point turned = facing * turnCos + Cross(along, facing) * turnSin;
                return turned * (points[i].halfWidth * MetresPerUnit);
            };

            Point side = sideAt(0);
            for (std::size_t i = 0; i + 1 < points.size(); ++i) {
                const Point nextSide = sideAt(i + 1);
                const Point a = ToMap(points[i].at), b = ToMap(points[i + 1].at);
                const Point along = Normal(b - a, {1, 0, 0});
                if (game) {
                    const auto vertex = [&](Point at, const Effects::StripPoint& point, Point across, float v) {
                        EffectLook::ParticleVertex out{};
                        ToEngine(at, out.position);
                        out.uv[0] = out.uv[2] = point.u;
                        out.uv[1] = out.uv[3] = v;
                        std::copy(point.color.begin(), point.color.end(), out.color);
                        std::copy(point.dynamic.begin(), point.dynamic.end(), out.dynamic);
                        AxisToEngine(along, out.right);
                        AxisToEngine(Normal(across, {0, 1, 0}), out.up);
                        share.game.push_back(out);
                    };
                    vertex(a + side, points[i], side, 0);
                    vertex(b + nextSide, points[i + 1], nextSide, 0);
                    vertex(a - side, points[i], side, 1);
                    vertex(b - nextSide, points[i + 1], nextSide, 1);
                } else {
                    const auto vertex = [&](Point at, const Effects::StripPoint& point, float v) {
                        const auto color = Effects::FallbackColor(system, emitter, point.color);
                        share.plain.push_back({{at.x, at.y, at.z}, {point.u, v}, {Half(color[0]), Half(color[1]), Half(color[2]), Half(color[3])}, look, {0, 0}});
                    };
                    vertex(a + side, points[i], 0);
                    vertex(b + nextSide, points[i + 1], 0);
                    vertex(a - side, points[i], 1);
                    vertex(b - nextSide, points[i + 1], 1);
                }
                side = nextSide;
            }
        }

        // Widens what a batch can cover of the view by a point.
        void Cover(Share::Drawn& drawn, const View& view, Point at) {
            const auto clip = [&view, at](int row) { return view.worldToClip[row][0] * at.x + view.worldToClip[row][1] * at.y + view.worldToClip[row][2] * at.z + view.worldToClip[row][3]; };
            const float deep = clip(3);
            // Behind the eye, where the edges through it wrap round the screen.
            if (deep <= 0.001f) {
                drawn.wraps = true;
                return;
            }
            for (int axis = 0; axis < 2; ++axis) {
                const float onView = std::clamp(clip(axis) / deep, -2.0f, 2.0f);
                drawn.low[axis] = (std::min)(drawn.low[axis], onView);
                drawn.high[axis] = (std::max)(drawn.high[axis], onView);
            }
        }

        void AddConstants(Share& share, const Effects::System& system, int material, const EffectLook::Shading& shading, const Effects::Batch& batch, const View& view, const std::array<float, 4>* meshColor, const std::array<float, 4>* meshDynamic) {
            auto& block = share.block;
            EffectLook::Constants(LookMaterialOf(system, material), shading, view.seconds, meshColor, meshDynamic, share.parameters, block);
            if (shading.ambientRegister >= 0 && static_cast<std::size_t>(shading.ambientRegister) < block.size()) block[static_cast<std::size_t>(shading.ambientRegister)] = {batch.ambient[0], batch.ambient[1], batch.ambient[2], 0};
            if (shading.macroScalesRegister >= 0) {
                const auto [place, scales] = MacroOf(batch, view);
                block[static_cast<std::size_t>(shading.screenPlaceRegister)] = place;
                block[static_cast<std::size_t>(shading.macroScalesRegister)] = scales;
            }
            share.constants.insert(share.constants.end(), block.begin(), block.end());
            share.constants.resize(Padded(share.constants.size()));
        }

        void PrepareMeshes(Share& share, const Effects::System& system, const Effects::Batch& batch, const View& view, bool game, Share::Drawn& drawn) {
            const Effects::Emitter& emitter = system.emitters[static_cast<std::size_t>(batch.emitter)];
            if (emitter.mesh < 0 || static_cast<std::size_t>(emitter.mesh) >= system.meshes.size()) return;
            const Effects::Mesh& mesh = system.meshes[static_cast<std::size_t>(emitter.mesh)];
            const auto particles = std::span(share.frame.meshes).subspan(batch.first, batch.count);
            for (const Effects::MeshParticle& particle : particles) {
                const auto& rows = particle.transform;
                float stretch = 0;
                for (int row = 0; row < 3; ++row)
                    for (int column = 0; column < 3; ++column)
                        stretch += rows[row][column] * rows[row][column];
                const float reach = mesh.radius * std::sqrt(stretch) * MetresPerUnit;
                const Point center = Math::ToMap({rows[0][3], rows[1][3], rows[2][3]});
                for (int corner = 0; corner < 8; ++corner)
                    Cover(drawn, view, center + Point{corner & 1 ? reach : -reach, corner & 2 ? reach : -reach, corner & 4 ? reach : -reach});
            }

            // The game's when any of its sections is.
            for (std::size_t s = 0; game && s < mesh.sections.size(); ++s) {
                const int material = emitter.sectionMaterials[s];
                const int shading = ShadingOf(system, material, EffectLook::Factory::Mesh);
                if (shading < 0) continue;
                const EffectLook::Shading& own = system.look->shadings[static_cast<std::size_t>(shading)];
                drawn.game = true;
                (IsSolid(LookMaterialOf(system, material).blend) ? drawn.solid : drawn.blended) = true;
                drawn.readsDepth = drawn.readsDepth || own.readsFrameDepth;
                if (own.Constant()) continue;
                if (own.moving.empty()) {
                    AddConstants(share, system, material, own, batch, view, nullptr, nullptr);
                    continue;
                }
                // Without dynamic parameters of its own, a mesh particle leaves the material's default.
                for (const Effects::MeshParticle& particle : particles)
                    AddConstants(share, system, material, own, batch, view, &particle.color, emitter.dynamic ? &particle.dynamic : nullptr);
            }
            if (drawn.game) return;

            const Effects::Material* material = emitter.material < 0 ? nullptr : &system.materials[static_cast<std::size_t>(emitter.material)];
            const bool blends = material && material->described && material->blend != Effects::Blend::Opaque && material->blend != Effects::Blend::Masked;
            (blends ? drawn.blended : drawn.solid) = true;
        }

        void PrepareQuads(Share& share, const Effects::System& system, const Effects::Batch& batch, const View& view, bool game, Share::Drawn& drawn) {
            const Effects::Emitter& emitter = system.emitters[static_cast<std::size_t>(batch.emitter)];
            drawn.shading = game ? ShadingOf(system, emitter.material, emitter.factory) : -1;
            drawn.game = drawn.shading >= 0;
            if (!drawn.game && (emitter.material < 0 || !system.materials[static_cast<std::size_t>(emitter.material)].described)) return;

            const bool strip = emitter.kind == Effects::Kind::Ribbon || emitter.kind == Effects::Kind::Beam;
            std::uint32_t look = 0;
            if (!drawn.game) {
                const Effects::Material& material = system.materials[static_cast<std::size_t>(emitter.material)];
                look = (material.blend == Effects::Blend::Additive ? AdditiveBit : 0) | (strip ? StripBit : 0) | (material.mirrored ? MirrorBit : 0);
            }

            const auto vertices = [&share, &drawn] { return static_cast<std::uint32_t>(drawn.game ? share.game.size() : share.plain.size()); };
            drawn.firstVertex = vertices();
            if (strip) {
                // A beam's further sheets turn about its length from the one facing the eye, evenly through half a turn.
                const int sheets = emitter.kind == Effects::Kind::Beam ? emitter.sheets : 1;
                for (int sheet = 0; sheet < sheets; ++sheet)
                    AddSheet(share, std::span(share.frame.points).subspan(batch.first, batch.count), system, emitter, look, view, 3.14159265f * static_cast<float>(sheet) / static_cast<float>(sheets), drawn.game);
            } else {
                for (const auto& sprite : std::span(share.frame.sprites).subspan(batch.first, batch.count))
                    AddSprite(share, sprite, system, emitter, look, view, drawn.game);
            }
            drawn.vertices = vertices() - drawn.firstVertex;
            if (!drawn.vertices) return;

            if (!drawn.game) {
                for (const Share::PlainVertex& vertex : std::span(share.plain).subspan(drawn.firstVertex))
                    Cover(drawn, view, {vertex.position[0], vertex.position[1], vertex.position[2]});
                return;
            }
            for (const EffectLook::ParticleVertex& vertex : std::span(share.game).subspan(drawn.firstVertex))
                Cover(drawn, view, Math::ToMap({vertex.position[0], vertex.position[1], vertex.position[2]}));
            const EffectLook::Shading& own = system.look->shadings[static_cast<std::size_t>(drawn.shading)];
            drawn.readsDepth = own.readsFrameDepth;
            if (!own.Constant()) AddConstants(share, system, emitter.material, own, batch, view, nullptr, nullptr);
        }
    } // namespace

    void Prepare(Share& share, const View& view, bool game) {
        for (std::size_t i = share.drawn.size(); i < share.frame.batches.size(); ++i) {
            const Effects::Batch& batch = share.frame.batches[i];
            const Effects::System& system = *batch.system;
            Share::Drawn& drawn = share.drawn.emplace_back();
            drawn.firstConstants = static_cast<std::uint32_t>(share.constants.size());
            if (system.emitters[static_cast<std::size_t>(batch.emitter)].kind == Effects::Kind::Mesh) {
                PrepareMeshes(share, system, batch, view, game, drawn);
            } else {
                PrepareQuads(share, system, batch, view, game, drawn);
            }
        }
    }

    void Renderer::Upload(std::span<Share> shares) {
        constexpr UINT GameStride = sizeof(EffectLook::ParticleVertex), PlainStride = sizeof(Share::PlainVertex);
        std::uint32_t game = 0, plain = 0, instances = 0, constants = 0;
        for (Share& share : shares) {
            share.gameStart = game;
            share.plainStart = plain;
            share.instancesStart = instances;
            share.constantsStart = constants;
            game += static_cast<std::uint32_t>(share.game.size());
            plain += static_cast<std::uint32_t>(share.plain.size());
            instances += static_cast<std::uint32_t>(share.frame.meshes.size());
            constants += static_cast<std::uint32_t>(share.constants.size());
            if (share.plain.empty()) continue;
            for (std::size_t i = 0; i < share.drawn.size(); ++i) {
                Share::Drawn& drawn = share.drawn[i];
                if (drawn.game || !drawn.vertices) continue;
                const Effects::System& system = *share.frame.batches[i].system;
                const auto& emitter = system.emitters[static_cast<std::size_t>(share.frame.batches[i].emitter)];
                MadeSystem* made = MadeOf(system);
                const int slice = made ? SliceOf(*made, system.materials[static_cast<std::size_t>(emitter.material)].image) : -1;
                for (Share::PlainVertex& vertex : std::span(share.plain).subspan(drawn.firstVertex, drawn.vertices))
                    vertex.look |= slice < 0 ? Procedural : static_cast<std::uint32_t>(slice);
                // Its image isn't there yet, though it may be by the draw.
                if (!made) drawn.vertices = 0;
            }
        }

        const auto write = [&](ComPtr<ID3D11Buffer>& buffer, UINT& capacity, std::uint32_t count, UINT stride, UINT bind, auto&& copy) {
            if (!count) return true;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (!D3D11Util::EnsureDynamicBuffer(device_.Get(), buffer, capacity, std::size_t{count} * stride, bind) || FAILED(context_->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
            auto* out = static_cast<std::byte*>(mapped.pData);
            for (const Share& share : shares)
                out += copy(share, out);
            context_->Unmap(buffer.Get(), 0);
            return true;
        };
        const auto whole = [](const auto& from, std::byte* out) {
            const std::size_t bytes = std::span(from).size_bytes();
            std::memcpy(out, from.data(), bytes);
            return bytes;
        };
        const auto transforms = [](const Share& share, std::byte* out) {
            for (const Effects::MeshParticle& particle : share.frame.meshes) {
                std::memcpy(out, particle.transform, sizeof(EffectLook::MeshInstance));
                out += sizeof(EffectLook::MeshInstance);
            }
            return share.frame.meshes.size() * sizeof(EffectLook::MeshInstance);
        };

        quadsUploaded_ = EnsureQuadIndices((std::max)(game, plain) / 4) && write(gameVertices_, gameCapacity_, game, GameStride, D3D11_BIND_VERTEX_BUFFER, [&whole](const Share& share, std::byte* out) { return whole(share.game, out); }) && write(quadVertices_, quadCapacity_, plain, PlainStride, D3D11_BIND_VERTEX_BUFFER, [&whole](const Share& share, std::byte* out) { return whole(share.plain, out); });
        meshesUploaded_ = write(gameInstances_, gameInstanceCapacity_, instances, sizeof(EffectLook::MeshInstance), D3D11_BIND_VERTEX_BUFFER, transforms);
#ifdef _WIN32
        constantsUploaded_ = offsetting_ && write(shareConstants_, shareConstantsCapacity_, constants, sizeof(std::array<float, 4>), D3D11_BIND_CONSTANT_BUFFER, [&whole](const Share& share, std::byte* out) { return whole(share.constants, out); });
#endif
    }

    bool Renderer::EnsureQuadIndices(std::size_t needed) {
        if (needed > MostQuads) return false;
        const auto quads = static_cast<UINT>(needed);
        if (quads > indexCapacity_) {
            const UINT capacity = (std::min)(MostQuads, (std::max)(quads * 2, 1024u));
            std::vector<std::uint32_t> indices(capacity * 6);
            for (UINT q = 0; q < capacity; ++q) {
                const std::uint32_t base = q * 4;
                const std::uint32_t corners[6] = {base, base + 1, base + 2, base + 2, base + 1, base + 3};
                std::copy(corners, corners + 6, indices.begin() + q * 6);
            }
            D3D11_BUFFER_DESC description{};
            description.Usage = D3D11_USAGE_IMMUTABLE;
            description.BindFlags = D3D11_BIND_INDEX_BUFFER;
            description.ByteWidth = capacity * 6 * sizeof(std::uint32_t);
            const D3D11_SUBRESOURCE_DATA contents{indices.data()};
            quadIndices_.Reset();
            indexCapacity_ = 0;
            if (FAILED(device_->CreateBuffer(&description, &contents, &quadIndices_))) return false;
            indexCapacity_ = capacity;
        }
        return true;
    }

    void Renderer::UseTarget(bool linear) {
        const int wanted = linear ? 1 : 0;
        if (boundTarget_ == wanted) return;
        boundTarget_ = wanted;
        context_->OMSetRenderTargets(1, linear ? &targets_->linear : &targets_->encoded, targets_->depth);
    }

    void Renderer::DrawPlainQuads(std::uint32_t firstVertex, std::uint32_t vertices) {
        UseTarget(false);
        binder_.Shaders(quadVs_.Get(), quadLayout_.Get(), floatCopy_ ? quadLinearPs_.Get() : quadPs_.Get());
        binder_.Vertices(quadVertices_.Get(), sizeof(Share::PlainVertex));
        binder_.Indices(quadIndices_.Get());
        binder_.VertexConstants(0, callerCamera_.Get());
        binder_.View(0, arrayView_.Get());
        binder_.Sampler(0, sampler_.Get());
        binder_.Textures();
        binder_.Rasterizer(callerRaster_.Get());
        binder_.Depth(testOnly_.Get());
        binder_.Blend(premultiplied_.Get());
        context_->DrawIndexed(vertices / 4 * 6, 0, static_cast<INT>(firstVertex));
        quads_ += vertices / 4;
        ++draws_;
    }

    void Renderer::DrawMeshes(const Seen& seen, bool solid) {
        const Effects::System& system = *seen.made->system;
        const Effects::Emitter& emitter = seen.Emitter();
        const Effects::Mesh& mesh = system.meshes[static_cast<std::size_t>(emitter.mesh)];
        const bool described = emitter.material >= 0 && system.materials[static_cast<std::size_t>(emitter.material)].described;
        if (!described && mesh.image < 0) return;
        const GpuMesh* gpu = MeshOf(*seen.made, emitter.mesh);
        const auto particles = seen.Meshes();
        if (!gpu || particles.empty()) return;
        UseTarget(false);
        std::uint32_t look = 0;
        if (described) {
            const auto& material = system.materials[static_cast<std::size_t>(emitter.material)];
            const int slice = SliceOf(*seen.made, material.image >= 0 ? material.image : mesh.image);
            look = (slice < 0 ? Procedural : static_cast<std::uint32_t>(slice)) | (material.blend == Effects::Blend::Additive ? AdditiveBit : 0) | (solid ? SolidBit : 0) | (material.mirrored ? MirrorBit : 0);
        } else {
            const int slice = SliceOf(*seen.made, mesh.image);
            look = (slice < 0 ? Procedural : static_cast<std::uint32_t>(slice)) | SolidBit;
        }

        const auto instances = static_cast<UINT>(particles.size());
        const UINT bytes = instances * sizeof(MeshInstance);
        if (!D3D11Util::EnsureDynamicBuffer(device_.Get(), meshInstances_, instanceCapacity_, bytes, D3D11_BIND_VERTEX_BUFFER)) return;
        // Each mesh batch is drawn from the start of the buffer: the discard gives every draw its own copy.
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(meshInstances_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
        auto* out = static_cast<MeshInstance*>(mapped.pData);
        for (const auto& particle : particles) {
            std::memcpy(out->rows, particle.transform, sizeof(out->rows));
            const auto color = Effects::FallbackColor(system, emitter, particle.color);
            std::copy(color.begin(), color.end(), out->color);
            ++out;
        }

        context_->Unmap(meshInstances_.Get(), 0);
        context_->UpdateSubresource(look_.Get(), 0, nullptr, &look, 0, 0);
        binder_.Shaders(meshVs_.Get(), meshLayout_.Get(), floatCopy_ ? meshLinearPs_.Get() : meshPs_.Get());
        binder_.Vertices(gpu->vertices.Get(), sizeof(MapScene::Vertex), meshInstances_.Get(), sizeof(MeshInstance));
        binder_.Indices(gpu->indices.Get());
        binder_.VertexConstants(0, callerCamera_.Get());
        binder_.PixelConstants(1, look_.Get());
        binder_.View(0, arrayView_.Get());
        binder_.Sampler(0, sampler_.Get());
        binder_.Textures();
        binder_.Rasterizer(callerRaster_.Get());
        binder_.Depth(solid ? testAndWrite_.Get() : testOnly_.Get());
        binder_.Blend(solid ? solid_.Get() : premultiplied_.Get());
        context_->DrawIndexedInstanced(gpu->indexCount, instances, 0, 0, 0);
        ++draws_;
    }

    ID3D11SamplerState* Renderer::SamplerFor(const StoredImage* image) const {
        if (!image) return samplers_[0].Get();
        return D3D11Util::SamplerFor(samplers_, image->addressU, image->addressV);
    }

    bool Renderer::BindConstantsOf(const MadeSystem& made, int shading, const Share& share, std::size_t first) {
        const EffectLook::Shading& own = made.system->look->shadings[static_cast<std::size_t>(shading)];
        if (own.Constant()) {
            const ComPtr<ID3D11Buffer>& constants = made.constants[static_cast<std::size_t>(shading)];
            if (!own.constants.empty() && !constants) return false;
            binder_.PixelConstants(0, constants.Get());
            return true;
        }
#ifdef _WIN32
        if (constantsUploaded_) {
            binder_.PixelConstants(0, offsetting_.Get(), shareConstants_.Get(), static_cast<UINT>(share.constantsStart + first), static_cast<UINT>(Padded(own.constants.size())));
            return true;
        }
#endif
        return BindConstants(std::span(share.constants).subspan(first, own.constants.size()));
    }

    bool Renderer::BindConstants(std::span<const std::array<float, 4>> constants) {
        if (!D3D11Util::WriteDynamicBuffer(device_.Get(), context_.Get(), constants_, constantsCapacity_, constants.data(), constants.size_bytes(), D3D11_BIND_CONSTANT_BUFFER, 4096)) return false;
        binder_.PixelConstants(0, constants_.Get());
        return true;
    }

    bool Renderer::BindShading(const MadeSystem& gpu, const EffectLook::Material& lookMaterial, int shading) {
        const EffectLook::Look& look = *gpu.system->look;
        const EffectLook::Shading& own = look.shadings[static_cast<std::size_t>(shading)];
        const auto pixel = static_cast<std::size_t>(own.pixelShader), vertex = static_cast<std::size_t>(own.vertexShader);
        if (!gpu.pixel[pixel] || !gpu.vertex[vertex] || !gpu.layouts[vertex]) return false;

        std::uint32_t claimed = 0; // Samplers.
        for (const auto& slot : own.textures) {
            if (slot.slot >= TextureSlots || slot.sampler >= SamplerSlots) continue;
            ID3D11ShaderResourceView* view = grey_.Get();
            const StoredImage* image = nullptr;
            if (slot.texture >= 0 && static_cast<std::size_t>(slot.texture) < look.textures.size()) {
                const auto index = static_cast<std::size_t>(slot.texture);
                image = &look.textures[index];
                if (gpu.textures[index]) {
                    view = gpu.textures[index].Get();
                } else {
                    image = nullptr;
                }
            }
            binder_.View(slot.slot, view);
            binder_.Sampler(slot.sampler, SamplerFor(image));
            claimed |= 1u << slot.sampler;
        }

        // The declared samplers no texture claims are those of what is behind, when the shader reads it.
        for (std::uint32_t slot = 0; slot < SamplerSlots; ++slot)
            if ((own.samplers & ~claimed) >> slot & 1) binder_.Sampler(slot, own.readsFrameDepth || own.sceneColorSlot ? pointClamp_.Get() : samplers_[0].Get());
        if (own.readsFrameDepth) binder_.View(1, depthForFrame_ ? depthForFrame_ : farDepth_.Get());
        if (own.sceneColorSlot) binder_.View(own.sceneColorSlot, targets_ && targets_->sceneColor ? targets_->sceneColor : grey_.Get());
        binder_.Textures();
        if (own.readsGlobals) binder_.PixelConstants(2, globals_.Get());
        binder_.Shaders(gpu.vertex[vertex].Get(), gpu.layouts[vertex].Get(), gpu.pixel[pixel].Get());
        binder_.VertexConstants(0, camera_.Get());
        switch (lookMaterial.blend) {
            case EffectLook::Blend::Translucent:
                binder_.Blend(translucent_.Get());
                break;
            case EffectLook::Blend::Additive:
                binder_.Blend(additive_.Get());
                break;
            case EffectLook::Blend::Modulate:
                binder_.Blend(modulate_.Get());
                break;
            default:
                binder_.Blend(solid_.Get());
                break;
        }
        return true;
    }

    void Renderer::DrawGameQuads(const Seen& seen) {
        UseTarget(true);
        const Share::Drawn& drawn = *seen.drawn;
        const EffectLook::Material& lookMaterial = LookMaterialOf(*seen.made->system, seen.Emitter().material);
        if (!BindShading(*seen.made, lookMaterial, drawn.shading) || !BindConstantsOf(*seen.made, drawn.shading, *seen.share, drawn.firstConstants)) return;
        binder_.Vertices(gameVertices_.Get(), sizeof(EffectLook::ParticleVertex));
        binder_.Indices(quadIndices_.Get());
        binder_.Rasterizer(bothSides_.Get());
        binder_.Depth(lookMaterial.ignoresDepth ? depthOff_.Get() : testOnly_.Get());
        context_->DrawIndexed(drawn.vertices / 4 * 6, 0, static_cast<INT>(seen.share->gameStart + drawn.firstVertex));
        quads_ += drawn.vertices / 4;
        ++draws_;
    }

    void Renderer::DrawGameMeshes(const Seen& seen, bool solid) {
        const Effects::System& system = *seen.made->system;
        const Effects::Emitter& emitter = seen.Emitter();
        const Effects::Mesh& mesh = system.meshes[static_cast<std::size_t>(emitter.mesh)];
        const GpuMesh* gpu = MeshOf(*seen.made, emitter.mesh);
        const UINT instances = seen.batch->count;
        if (!gpu || !instances) return;
        const UINT firstInstance = seen.share->instancesStart + seen.batch->first;
        std::size_t constants = seen.drawn->firstConstants;
        UseTarget(true);
        for (std::size_t s = 0; s < mesh.sections.size(); ++s) {
            const int material = emitter.sectionMaterials[s];
            const int shading = ShadingOf(system, material, EffectLook::Factory::Mesh);
            if (shading < 0) continue;
            const EffectLook::Shading& own = system.look->shadings[static_cast<std::size_t>(shading)];
            const bool perParticle = !own.moving.empty();
            const UINT draws = perParticle ? instances : 1;
            const std::size_t prepared = constants, each = Padded(own.constants.size());
            if (!own.Constant()) constants += draws * each;
            const auto& lookMaterial = LookMaterialOf(system, material);
            if (IsSolid(lookMaterial.blend) != solid || !BindShading(*seen.made, lookMaterial, shading)) continue;
            const auto& section = mesh.sections[s];
            binder_.Vertices(gpu->vertices.Get(), sizeof(MapScene::Vertex), gameInstances_.Get(), sizeof(EffectLook::MeshInstance));
            binder_.Indices(gpu->indices.Get());
            binder_.Rasterizer(lookMaterial.twoSided ? bothSides_.Get() : frontOnly_.Get());
            binder_.Depth(solid ? testAndWrite_.Get() : lookMaterial.ignoresDepth ? depthOff_.Get() : testOnly_.Get());
            for (UINT i = 0; i < draws; ++i) {
                if (!BindConstantsOf(*seen.made, shading, *seen.share, prepared + i * each)) break;
                context_->DrawIndexedInstanced(section.count, perParticle ? 1 : instances, section.first, 0, firstInstance + i);
                ++draws_;
            }
        }
    }

    D3D11_RECT Renderer::Reach(std::span<const Seen> batches, const Targets& targets) {
        const LONG width = static_cast<LONG>(targets.width), height = static_cast<LONG>(targets.height);
        float low[2] = {1, 1}, high[2] = {-1, -1};
        for (const Seen& seen : batches) {
            const Share::Drawn& drawn = *seen.drawn;
            if (drawn.wraps) return {0, 0, width, height};
            for (int axis = 0; axis < 2; ++axis) {
                low[axis] = (std::min)(low[axis], drawn.low[axis]);
                high[axis] = (std::max)(high[axis], drawn.high[axis]);
            }
        }
        if (low[0] > high[0]) return {};

        const auto across = [width](float x) { return std::clamp(static_cast<LONG>(std::floor((x * 0.5f + 0.5f) * static_cast<float>(width))), LONG{0}, width); };
        const auto down = [height](float y) { return std::clamp(static_cast<LONG>(std::floor((0.5f - y * 0.5f) * static_cast<float>(height))), LONG{0}, height); };
        return {(std::max)(across(low[0]) - 1, LONG{0}), (std::max)(down(high[1]) - 1, LONG{0}), (std::min)(across(high[0]) + 2, width), (std::min)(down(low[1]) + 2, height)};
    }

    bool Renderer::ResolveFrameDepth(const Targets& targets, const D3D11_RECT& within) {
        if (!targets.depthView || !targets.frameDepthTarget || !targets.frameDepth) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC source{};
        targets.depthView->GetDesc(&source);
        D3D11Util::Discard(context_.Get(), targets.frameDepthTarget);
        context_->OMSetRenderTargets(1, &targets.frameDepthTarget, nullptr);
        boundTarget_ = -1;
        context_->OMSetDepthStencilState(depthOff_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->RSSetState(scissored_.Get());
        context_->RSSetScissorRects(1, &within);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->IASetInputLayout(nullptr);
        context_->VSSetShader(screenVs_.Get(), nullptr, 0);
        context_->PSSetShader(source.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ? depthMsPs_.Get() : depthPs_.Get(), nullptr, 0);
        context_->PSSetShaderResources(0, 1, &targets.depthView);
        context_->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context_->PSSetShaderResources(0, 1, &none);
        return true;
    }

    bool Renderer::CopyIntoFloat(const Targets& targets, const D3D11_RECT& within) {
        if (targets.floatCopy && targets.floatCopy == targets.linear) return true;
        if (!targets.picture || !targets.linear || !targets.floatCopy || !targets.floatCopyView) return false;
        if (!Ready()) {
            drawOwed_ = true;
            return false;
        }
        CopyPicture(targets.picture, targets.floatCopy, within);
        return true;
    }

    void Renderer::CopyBack(const Targets& targets, const D3D11_RECT& within) {
        if (targets.floatCopy != targets.linear) CopyPicture(targets.floatCopyView, targets.linear, within);
    }

    void Renderer::CopyPicture(ID3D11ShaderResourceView* from, ID3D11RenderTargetView* to, const D3D11_RECT& within) {
        D3D11_SHADER_RESOURCE_VIEW_DESC source{};
        from->GetDesc(&source);
        context_->OMSetRenderTargets(1, &to, nullptr);
        boundTarget_ = -1;
        context_->OMSetDepthStencilState(depthOff_.Get(), 0);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->RSSetState(scissored_.Get());
        context_->RSSetScissorRects(1, &within);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->IASetInputLayout(nullptr);
        context_->VSSetShader(screenVs_.Get(), nullptr, 0);
        context_->PSSetShader(source.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ? copyMsPs_.Get() : copyPs_.Get(), nullptr, 0);
        context_->PSSetShaderResources(0, 1, &from);
        context_->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context_->PSSetShaderResources(0, 1, &none);
    }

    void Renderer::SetCamera(const View& view, float nearer) {
        CameraConstants camera{};
        std::memcpy(camera.worldToClip, view.worldToClip, sizeof(camera.worldToClip));
        for (int column = 0; column < 4; ++column)
            camera.worldToClip[2][column] -= camera.worldToClip[3][column] * nearer;
        camera.eye[0] = view.eye[0] / MetresPerUnit;
        camera.eye[1] = view.eye[2] / MetresPerUnit;
        camera.eye[2] = view.eye[1] / MetresPerUnit;
        camera.eye[3] = 1;
        context_->UpdateSubresource(camera_.Get(), 0, nullptr, &camera, 0, 0);
        // As the map's look sets them: the screen's scale and bias, depth to distance in engine units, no colour override.
        GlobalConstants globals{};
        globals[0] = {0.5f, -0.5f, 0.5f, 0.5f};
        globals[1] = {0, 0, -(view.farPlane - view.nearPlane) / (100 * view.nearPlane * view.farPlane), -1 / (100 * view.nearPlane)};
        globals[3] = {0, 0, 0, 1};
        globals[4] = {0, 0, 0, 1};
        globals[9] = {view.seconds, view.seconds, view.seconds, view.seconds};
        context_->UpdateSubresource(globals_.Get(), 0, nullptr, globals.data(), 0, 0);
    }

    void Renderer::KeepDepth(const Targets& targets) {
        if (Ready()) ResolveFrameDepth(targets, {0, 0, static_cast<LONG>(targets.width), static_cast<LONG>(targets.height)});
    }

    void Renderer::Draw(std::span<const BatchAt> batches, std::span<const std::shared_ptr<const Effects::System>> systems, const View& view, const Targets& targets) {
        quads_ = 0;
        draws_ = 0;
        if (batches.empty()) return;
        if (!Ready()) {
            drawOwed_ = true;
            return;
        }
        whole_.clear();
        for (const auto& system : systems)
            if (MadeSystem* made = Made(system)) whole_.push_back(made);

        const Point eye{view.eye[0], view.eye[1], view.eye[2]};
        seen_.clear();
        for (std::uint32_t order = 0; order < batches.size(); ++order) {
            const auto& [share, index] = batches[order];
            const Effects::Batch& batch = share->frame.batches[index];
            const auto made = std::ranges::find_if(whole_, [&batch](const MadeSystem* each) { return each->system.get() == batch.system; });
            if (made == whole_.end()) continue;
            const Point away = ToMap(batch.origin) - eye;
            seen_.push_back({Dot(away, away), order, share, &batch, &share->drawn[index], *made});
        }
        // Farthest first, as the game sorts its translucent components.
        std::ranges::sort(seen_, [](const Seen& a, const Seen& b) { return a.distance != b.distance ? a.distance > b.distance : a.order < b.order; });

        targets_ = &targets;
        boundTarget_ = -1;
        callerCamera_.Reset();
        callerSampler_.Reset();
        callerRaster_.Reset();
        context_->VSGetConstantBuffers(0, 1, &callerCamera_);
        context_->PSGetSamplers(0, 1, &callerSampler_);
        context_->RSGetState(&callerRaster_);
        const bool game = targets.linear != nullptr;
        SetCamera(view, 0);

        const bool depthWanted = std::ranges::any_of(seen_, [](const Seen& seen) { return seen.drawn->readsDepth; });

        StageProbe::Mark(context_.Get(), "effects-copy");
        depthForFrame_ = nullptr;
        // Every pass over the whole picture keeps to what the effects can cover: the float copy is read nowhere else.
        const D3D11_RECT within = Reach(seen_, targets);
        const bool onScreen = within.left < within.right && within.top < within.bottom;
        // The game blends its effects in a range that goes past white and stops at white only after: a flame's colour is
        // many times white at a fraction of full opacity. Blended into the picture itself, each would stop at white first.
        Targets blended = targets;
        floatCopy_ = game && onScreen && CopyIntoFloat(targets, within);
        if (floatCopy_) blended.encoded = blended.linear = targets.floatCopy;
        targets_ = &blended;
        boundTarget_ = -1;
        const auto resolveDepth = [&] { return depthWanted && onScreen && ResolveFrameDepth(targets, within) ? targets.frameDepth : nullptr; };
        if (targets.overScene) depthForFrame_ = targets.frameDepth;
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        StageProbe::Mark(context_.Get(), "effects-blend");
        const auto drawMeshes = [this](const Seen& seen, bool solid) {
            if (!seen.drawn->game) return DrawMeshes(seen, solid);
            if (meshesUploaded_) DrawGameMeshes(seen, solid);
        };
        // Solid meshes first, writing depth so that the glows around them fall behind or in front as they should.
        binder_ = D3D11Util::DrawBinder(context_.Get());
        for (const Seen& seen : seen_)
            if (seen.drawn->solid) drawMeshes(seen, true);

        // After the solid meshes, as the game's depth holds them: Betty's bag outline shows only where the scene behind its
        // shell is farther than the bag inside it.
        if (!targets.overScene) depthForFrame_ = resolveDepth();
        binder_ = D3D11Util::DrawBinder(context_.Get());
        for (const Seen& seen : seen_) {
            const Share::Drawn& drawn = *seen.drawn;
            if (drawn.blended) {
                drawMeshes(seen, false);
            } else if (drawn.vertices && quadsUploaded_) {
                drawn.game ? DrawGameQuads(seen) : DrawPlainQuads(seen.share->plainStart + drawn.firstVertex, drawn.vertices);
            }
        }

        ID3D11ShaderResourceView* none[TextureSlots]{};
        context_->PSSetShaderResources(0, TextureSlots, none);
        StageProbe::Mark(context_.Get(), "effects-copy");
        if (floatCopy_) CopyBack(targets, within);
        context_->OMSetRenderTargets(1, &targets.encoded, targets.depth);
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context_->VSSetConstantBuffers(0, 1, callerCamera_.GetAddressOf());
        context_->PSSetSamplers(0, 1, callerSampler_.GetAddressOf());
        context_->RSSetState(callerRaster_.Get());
        targets_ = nullptr;
    }
} // namespace MatchLedger::EffectsGpu
