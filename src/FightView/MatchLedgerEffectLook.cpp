#include "FightView/MatchLedgerEffectLook.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerMaterialUtil.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerText.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::EffectLook {
    namespace {
        namespace fs = std::filesystem;
        namespace Shaders = GameShaders;
        namespace Objects = PackageObjects;
        using GameShaders::ParticleFactory;
        using Text::LastName;
        using Text::Lower;

        constexpr std::uint32_t PackageVersion = MaterialUtil::PackageVersion;
        constexpr std::uint32_t FrameDepthSlot = 1u << 1;
        constexpr std::uint32_t GlobalsBuffer = 1u << 2;

        const D3D11_INPUT_ELEMENT_DESC ParticleElements[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},     {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                             {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TEXCOORD", 2, DXGI_FORMAT_R32G32B32_FLOAT, 0, 60, D3D11_INPUT_PER_VERTEX_DATA, 0},    {"TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 0, 72, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                             {"TEXCOORD", 4, DXGI_FORMAT_R32_FLOAT, 0, 84, D3D11_INPUT_PER_VERTEX_DATA, 0}};
        const D3D11_INPUT_ELEMENT_DESC MeshElements[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                                         {"ROW", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1}, {"ROW", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1}, {"ROW", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1}};

        // What the game's base pass vertex shaders hand its pixel shaders, read from their code: TEXCOORD0 the texture
        // coordinates, 1 the particle's colour, 2 its dynamic parameter, 4 the fog, 5 the screen position with w in engine
        // units, 6 the way to the eye in tangent space, 10 and 11 the tangent basis's x and z rows, 10's w the sub-image blend.
        constexpr const char* VertexSource = R"(
cbuffer Camera : register(b0) {
    row_major float4x4 worldToClip;
    float4 eye;
};
#if MESH
struct In { float3 position : POSITION; float4 normal : NORMAL; float2 uv : TEXCOORD0; float4 row0 : ROW0; float4 row1 : ROW1; float4 row2 : ROW2; };
#else
struct In { float3 position : POSITION; float4 uv : TEXCOORD0; float4 color : COLOR; float4 dynamic : TEXCOORD1; float3 right : TEXCOORD2; float3 up : TEXCOORD3; float blend : TEXCOORD4; };
#endif
struct Out { OUTPUTS float4 position : SV_Position; };
Out main(In input) {
#if MESH
    const float4 local = float4(input.position, 1);
    const float3 world = float3(dot(input.row0, local), dot(input.row1, local), dot(input.row2, local));
    const float3 a = float3(input.row0.x, input.row1.x, input.row2.x), c1 = float3(input.row0.y, input.row1.y, input.row2.y), c2 = float3(input.row0.z, input.row1.z, input.row2.z);
    // The inverse transpose up to its scale, which keeps a normal square to a squashed surface.
    const float3 n = normalize(cross(c1, c2) * input.normal.x + cross(c2, a) * input.normal.y + cross(a, c1) * input.normal.z + 1e-7);
    const float3 t = normalize(cross(n, abs(n.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0)));
    const float3 b = cross(n, t);
    // As the map's static meshes hand them over: the first two sets, the second turned. The exported mesh keeps one set.
    const float4 uv = float4(input.uv, input.uv.yx), color = float4(1, 1, 1, 1), particleColor = float4(0, 0, 0, 0), dynamic = float4(1, 1, 1, 1);
    const float blend = 0;
#else
    const float3 world = input.position;
    const float3 t = normalize(input.right + 1e-7), b = normalize(input.up + 1e-7);
    float3 n = normalize(cross(t, b) + 1e-7);
    if (dot(n, eye.xyz - world) < 0) n = -n;
    const float4 uv = input.uv, color = input.color, particleColor = input.color, dynamic = input.dynamic;
    const float blend = input.blend;
#endif
    const float3 toEye = eye.xyz - world;
    const float handed = dot(cross(t, b), n) < 0 ? -1 : 1;
    const float4 clip = mul(worldToClip, float4(float3(world.x, world.z, world.y) * 0.01, 1));
    Out output;
    ASSIGNS
    output.position = clip;
    return output;
}
)";
        std::string VertexOutput(const Shaders::ShaderInput& input) {
            if (input.semantic == "COLOR") return "color";
            if (input.semantic != "TEXCOORD") return "float4(0, 0, 0, 0)";
            switch (input.index) {
                case 0:
                    return "uv";
                case 1:
                    return "particleColor";
                case 2:
                    return "dynamic";
                case 4:
                    return "float4(0, 0, 0, 1)"; // No fog.
                case 5:
                    return "clip * 100";
                case 6:
                    return "float4(dot(t, toEye), dot(b, toEye), dot(n, toEye), 1)";
                case 7:
                    return "float4(0, 0, 1, 0)";
                case 10:
                    return "float4(t.x, b.x, n.x, blend)";
                case 11:
                    return "float4(t.z, b.z, n.z, handed)";
                default:
                    return "float4(0, 0, 0, 0)";
            }
        }

        // Kept between systems, as a fight's effects share packages and vertex shaders.
        struct Kept {
            std::mutex mutex;
            std::map<std::string, std::shared_ptr<const Shaders::MaterialMaps>> maps; // By the package's lowercase path.
            std::map<std::string, std::vector<std::uint8_t>> vertexShaders;           // By signature.
        };

        Kept& Shared() {
            static Kept* kept = new Kept;
            return *kept;
        }

        std::optional<std::vector<std::uint8_t>> VertexShaderFor(const std::vector<Shaders::ShaderInput>& inputs, bool mesh) {
            std::string signature = mesh ? "mesh;" : "particle;", outputs, assigns;
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                signature += inputs[i].semantic + std::to_string(inputs[i].index) + ";";
                const std::string name = "a" + std::to_string(i);
                outputs += "float4 " + name + " : " + inputs[i].semantic + std::to_string(inputs[i].index) + "; ";
                assigns += "output." + name + " = " + VertexOutput(inputs[i]) + "; ";
            }
            Kept& kept = Shared();
            {
                std::scoped_lock lock(kept.mutex);
                if (const auto known = kept.vertexShaders.find(signature); known != kept.vertexShaders.end()) return known->second;
            }
            const D3D_SHADER_MACRO macros[] = {{"MESH", mesh ? "1" : "0"}, {"OUTPUTS", outputs.c_str()}, {"ASSIGNS", assigns.c_str()}, {nullptr, nullptr}};
            Microsoft::WRL::ComPtr<ID3DBlob> code;
            if (FAILED(D3DCompile(VertexSource, std::strlen(VertexSource), nullptr, macros, nullptr, "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, nullptr))) return std::nullopt;
            const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            std::vector<std::uint8_t> compiled(bytes, bytes + code->GetBufferSize());
            std::scoped_lock lock(kept.mutex);
            kept.vertexShaders.emplace(signature, compiled);
            return compiled;
        }

        bool IsInstance(const std::string& className) {
            return className.starts_with("materialinstance");
        }

        using Catalogue = std::unordered_map<std::string, std::size_t>; // By lowercase path and by last name.
        void AddToCatalogues(const GamePackage::Package& package, Catalogue& materials, Catalogue& textures, std::vector<std::size_t>* caches) {
            for (std::size_t i = 0; i < package.exports.size(); ++i) {
                const auto& entry = package.exports[i];
                const std::string className = package.ClassName(entry);
                if (className == "material" || className == "decalmaterial" || IsInstance(className)) {
                    materials.try_emplace(Lower(package.ObjectPath(entry)), i);
                    materials.try_emplace(entry.name, i);
                } else if (className == "texture2d") {
                    textures.try_emplace(Lower(package.ObjectPath(entry)), i);
                    textures.try_emplace(entry.name, i);
                } else if (className == "shadercache" && caches) {
                    caches->push_back(i);
                }
            }
        }

        // Startup.upk, which every map loads and generic effects take their materials from: its tables and the exports a
        // system needs, as Tempest's tool reads them.
        struct StartupTable {
            GamePackage::Package package; // Tables only.
            Catalogue materials, textures;
            std::shared_ptr<const Shaders::MaterialMaps> maps; // Its own and the script package's.
            std::string note;
        };
    } // namespace
    struct Fetched {
        std::shared_ptr<const StartupTable> table;
        std::map<std::size_t, std::shared_ptr<const Shaders::Bytes>> exports;
        // Textures as the tool decodes them, since their pixels lie where only it reads.
        std::map<std::size_t, std::shared_ptr<const Shaders::Bytes>> pngs;
        double milliseconds = 0; // Spent on the tool's thread.
    };

    namespace {
        struct Opened {
            std::string name; // The file's stem, lowercase, as texture files name it.
            std::unique_ptr<GamePackage::Package> own;
            const GamePackage::Package* package = nullptr;
            const Fetched* fetched = nullptr; // For Startup: the exports read through the tool.
            Catalogue materials, textures;
            std::shared_ptr<const Shaders::MaterialMaps> maps;
            std::optional<Shaders::Bytes> Data(std::size_t index) {
                if (fetched) {
                    const auto found = fetched->exports.find(index);
                    if (found == fetched->exports.end() || !found->second) return std::nullopt;
                    return *found->second;
                }
                return own->ExportData(index);
            }
        };

        struct ObjectRef {
            Opened* opened = nullptr;
            std::size_t index = 0;
            explicit operator bool() const {
                return opened != nullptr;
            }
            friend bool operator<(const ObjectRef& a, const ObjectRef& b) {
                return std::tie(a.opened, a.index) < std::tie(b.opened, b.index);
            }
        };

        struct Resolved {
            Shaders::ParameterValues values;
            std::map<std::string, ObjectRef> textures;
            std::vector<ObjectRef> uniformTextures;
            const Shaders::MaterialMap* shaders = nullptr;
            Blend blend = Blend::Opaque;
            bool twoSided = false, ignoresDepth = false;
            bool usesSceneColor = false, usesSceneDepth = false;
            std::vector<std::array<float, 2>> trimmed;
            // The base material's name, lowercase, when every object up to it was read and one has a compiled resource.
            std::string base;
            std::string chain; // The objects walked, for notes.
        };

        // One of the objects a material is an instance of, with what it sets itself.
        struct Link {
            ObjectRef object;
            Objects::Material material;
            std::optional<MaterialCurves::Instance> curves; // Of a time-varying instance.
        };

        // The names a decal's script sets on its own instance (UTgSpecialFx::LoadDecalMaterial, InitDecalFadeOut).
        constexpr const char* TeamColor = "teamcolor";
        constexpr const char* Opacity = "alpha";

        Blend BlendOfName(const std::string& name) {
            if (name == "blend_translucent" || name == "blend_alphacomposite") return Blend::Translucent;
            if (name == "blend_additive") return Blend::Additive;
            if (name == "blend_modulate" || name == "blend_modulateandadd") return Blend::Modulate;
            if (name == "blend_masked" || name == "blend_softmasked") return Blend::Masked;
            return Blend::Opaque;
        }

        Blend BlendOfNumber(int number) {
            static constexpr Blend Values[] = {Blend::Opaque, Blend::Masked, Blend::Translucent, Blend::Additive, Blend::Modulate, Blend::Modulate, Blend::Masked};
            return number >= 0 && number < static_cast<int>(std::size(Values)) ? Values[number] : Blend::Opaque;
        }

        class Loader {
        public:
            Loader(std::shared_ptr<const Fetched> startup, const Quality::TextureSizing& textures, int materialQuality) : folder_(Runtime::CookedFolder()), textureFiles_(folder_), textures_(textures), materialQuality_(materialQuality), startup_(std::move(startup)) {}

            std::shared_ptr<Look> Load(const std::string& packagePath, const std::vector<Wanted>& wanted) {
                const fs::path homePath(std::u8string(packagePath.begin(), packagePath.end()));
                Opened* home = Open(homePath);
                // Generic effects live in Startup itself or, a few, in TgGame: theirs are Startup's materials either way.
                if (!home) home = Startup();
                if (!home) return nullptr;
                home_ = home;
                look_ = std::make_shared<Look>();
                look_->materials.resize(wanted.size());
                struct Pending {
                    std::size_t material;
                    Factory factory;
                    const Shaders::PixelShader* shader;
                    const Resolved* resolved;
                };
                std::vector<Pending> pending;
                for (std::size_t i = 0; i < wanted.size(); ++i) {
                    if (!wanted[i].factories) continue;
                    const bool decal = (wanted[i].factories & Bit(Factory::Decal)) != 0;
                    const ObjectRef named = MaterialIn(wanted[i].package, wanted[i].material);
                    const ObjectRef start = decal ? DecalParent(named, MaterialIn(wanted[i].rowPackage, wanted[i].rowMaterial)) : named;
                    const Resolved* resolved = Resolve(start);
                    if (!start || !resolved || !resolved->shaders || !resolved->shaders->table) {
                        if (resolved && !resolved->shaders && !resolved->base.empty() && start.opened->maps && !start.opened->maps->empty()) look_->materials[i].uncompiled = !BaseCompiled(start, resolved->base);
                        continue;
                    }
                    Material& material = look_->materials[i];
                    material.blend = wanted[i].blend.empty() ? resolved->blend : BlendOfName(wanted[i].blend);
                    material.twoSided = resolved->twoSided;
                    material.ignoresDepth = resolved->ignoresDepth;
                    if (resolved->trimmed.size() > 2) material.trimmed = resolved->trimmed;
                    material.table = std::make_shared<const Shaders::UniformTable>(*resolved->shaders->table);
                    material.values = resolved->values;
                    if (decal) SetDecalValues(material, start, TeamColorOf(named));
                    for (const auto& node : material.table->nodes) {
                        if (node.kind != Shaders::Expression::Kind::VectorParameter) continue;
                        if (node.name == "meshemittervertexcolor") material.meshColor = node.name;
                        if (node.name == "meshemitterdynamicparameter") material.meshDynamic = node.name;
                    }
                    for (std::size_t f = 0; f < FactoryCount; ++f) {
                        if (!(wanted[i].factories & (1u << f))) continue;
                        if (const auto* shader = ShaderFor(*resolved->shaders, wanted[i].ofMesh ? Factory::Mesh : static_cast<Factory>(f))) {
                            pending.push_back({i, static_cast<Factory>(f), shader, resolved});
                        }
                    }
                }
                std::vector<Shaders::Guid> guids;
                for (const Pending& each : pending)
                    if (each.shader->code.empty()) guids.push_back(each.shader->guid);
                std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash> code;
                if (!Shaders::ReadCode(folder_, guids, code)) return nullptr;
                std::map<std::pair<const Shaders::PixelShader*, const Resolved*>, int> shadingOf;
                for (const Pending& each : pending) {
                    int& shading = look_->materials[each.material].shadings[static_cast<std::size_t>(each.factory)];
                    // Two versions of a decal can share a parent and differ in their team colour.
                    if (each.factory == Factory::Decal) {
                        shading = Bind(*each.shader, *each.resolved, look_->materials[each.material], code, false, wanted[each.material].reach);
                        continue;
                    }
                    const auto key = std::make_pair(each.shader, each.resolved);
                    auto known = shadingOf.find(key);
                    if (known == shadingOf.end()) known = shadingOf.emplace(key, Bind(*each.shader, *each.resolved, look_->materials[each.material], code, each.factory == Factory::Mesh)).first;
                    shading = known->second;
                }
                return look_;
            }

        private:
            Opened* Open(const fs::path& file) {
                const std::string key = Lower(GameFiles::Utf8(file));
                if (const auto known = opened_.find(key); known != opened_.end()) return known->second.get();
                auto opened = std::make_unique<Opened>();
                opened->name = Lower(GameFiles::Utf8(file.stem()));
                opened->own = std::make_unique<GamePackage::Package>();
                opened->package = opened->own.get();
                Opened* result = nullptr;
                if (opened->own->Open(file) && (opened->own->version & 0xFFFF) == PackageVersion) {
                    result = opened.get();
                    Catalogue(*result, key);
                }
                opened_[key] = result ? std::move(opened) : nullptr;
                return result;
            }

            void Catalogue(Opened& opened, const std::string& key) {
                std::vector<std::size_t> caches;
                AddToCatalogues(*opened.package, opened.materials, opened.textures, &caches);
                Kept& kept = Shared();
                {
                    std::scoped_lock lock(kept.mutex);
                    if (const auto known = kept.maps.find(key); known != kept.maps.end()) {
                        opened.maps = known->second;
                        return;
                    }
                }
                auto maps = std::make_shared<Shaders::MaterialMaps>();
                for (const std::size_t index : caches)
                    if (const auto data = opened.Data(index)) Shaders::ReadCache(*data, opened.package->names, *maps);
                opened.maps = maps;
                std::scoped_lock lock(kept.mutex);
                kept.maps[key] = maps;
            }

            // Effects of the generic kind import their materials and textures from the package every map loads.
            Opened* Startup() {
                if (!startup_ || !startup_->table) return nullptr;
                if (!startupOpened_) {
                    startupOpened_ = std::make_unique<Opened>();
                    startupOpened_->name = "startup";
                    startupOpened_->package = &startup_->table->package;
                    startupOpened_->fetched = startup_.get();
                    startupOpened_->materials = startup_->table->materials;
                    startupOpened_->textures = startup_->table->textures;
                    startupOpened_->maps = startup_->table->maps;
                }
                return startupOpened_.get();
            }

            // Under its whole path anywhere before its last name: a skin's package can hold a material of its own that is
            // called as the shared one it imports.
            ObjectRef Named(Opened& opened, const std::string& path, bool texture) {
                for (const std::string& key : {path, LastName(path)}) {
                    for (Opened* in : {&opened, Startup()}) {
                        if (!in) continue;
                        const auto& catalogue = texture ? in->textures : in->materials;
                        if (const auto found = catalogue.find(key); found != catalogue.end()) return {in, found->second};
                    }
                }
                return {};
            }

            // In a file of its own, or in the system's where none is given.
            ObjectRef MaterialIn(const std::string& file, const std::string& name) {
                Opened* opened = file.empty() ? home_ : Open(fs::path(std::u8string(file.begin(), file.end())));
                if (!opened) opened = Startup();
                return opened && !name.empty() ? Named(*opened, Lower(name), false) : ObjectRef{};
            }

            // The material and what it is an instance of, nearest first.
            std::vector<Link> LinksOf(ObjectRef at) {
                std::vector<Link> links;
                while (at && links.size() < 16) {
                    const auto& package = *at.opened->package;
                    const auto& entry = package.exports[at.index];
                    const std::string className = package.ClassName(entry);
                    const auto data = at.opened->Data(at.index);
                    auto object = data ? Objects::ReadMaterial(package, entry, *data, IsInstance(className), materialQuality_) : std::nullopt;
                    if (!object) break;
                    const std::int32_t parent = object->parent;
                    Link link{at, std::move(*object)};
                    if (className == "materialinstancetimevarying") link.curves = MaterialCurves::Read(package, entry, *data);
                    links.push_back(std::move(link));
                    at = parent ? At(*at.opened, parent, false) : ObjectRef{};
                }
                return links;
            }

            // What the game makes a decal's own instance from: the time-varying one that the version for who looks is, or is
            // an instance of, else the one the row's own material is; without any, the version as it stands.
            ObjectRef DecalParent(const ObjectRef& version, const ObjectRef& row) {
                for (const ObjectRef& each : {version, row}) {
                    const auto links = LinksOf(each);
                    for (std::size_t i = 0; i < links.size() && i < 2; ++i)
                        if (links[i].curves) return links[i].object;
                }
                return version ? version : row;
            }

            // The version's team colour, which the game copies to the decal's own instance.
            std::optional<std::array<float, 4>> TeamColorOf(const ObjectRef& version) {
                const auto links = LinksOf(version);
                const auto in = [](const std::vector<MaterialCurves::Parameter>& parameters) -> std::optional<std::array<float, 4>> {
                    for (const auto& parameter : parameters)
                        if (parameter.name == TeamColor && (parameter.keys.empty() || parameter.active)) return MaterialCurves::ValueAt(parameter, 0);
                    return std::nullopt;
                };

                for (const Link& link : links) {
                    if (!link.curves) break;
                    if (const auto color = in(link.curves->colors)) return color;
                }
                for (const Link& link : links) {
                    if (link.curves) {
                        if (const auto color = in(link.curves->vectors)) return color;
                        continue;
                    }
                    for (const auto& [name, value] : link.material.vectors)
                        if (name == TeamColor) return value;
                }
                return std::nullopt;
            }

            // A decal's values: its own instance has the team colour alone, and of a time-varying parent only what it has
            // started counts, the rest coming from further up.
            void SetDecalValues(Material& material, const ObjectRef& parent, const std::optional<std::array<float, 4>>& teamColor) {
                material.values = {};
                if (teamColor) material.values.vectors[TeamColor] = *teamColor;
                const auto take = [](const std::vector<MaterialCurves::Parameter>& parameters, auto& values, std::vector<MaterialCurves::Parameter>& aging, auto valueOf) {
                    for (const auto& parameter : parameters) {
                        const bool nearer = values.contains(parameter.name) || std::any_of(aging.begin(), aging.end(), [&](const auto& each) { return each.name == parameter.name; });
                        if (!parameter.active || nearer) continue;
                        if (parameter.keys.empty()) {
                            values.emplace(parameter.name, valueOf(parameter.value));
                        } else {
                            aging.push_back(parameter);
                        }
                    }
                };

                const auto links = LinksOf(parent);
                const auto still = std::find_if(links.begin(), links.end(), [](const Link& link) { return !link.curves; });
                const auto whole = [](const MaterialCurves::Value& value) { return value; };
                for (auto link = links.begin(); link != still; ++link)
                    take(link->curves->colors, material.values.vectors, material.agingVectors, whole);
                for (auto link = links.begin(); link != still; ++link) {
                    take(link->curves->vectors, material.values.vectors, material.agingVectors, whole);
                    take(link->curves->scalars, material.values.scalars, material.agingScalars, [](const MaterialCurves::Value& value) { return value[0]; });
                }
                for (auto link = still; link != links.end(); ++link) {
                    material.values.scalars.insert(link->material.scalars.begin(), link->material.scalars.end());
                    material.values.vectors.insert(link->material.vectors.begin(), link->material.vectors.end());
                }
            }

            // Whether a cache the game loads the material with holds shaders of its base material in any permutation. With
            // none, the game itself can't draw it (Evie's Witch trail, mat_procedural_gradient_a).
            bool BaseCompiled(const ObjectRef& start, const std::string& base) {
                for (Opened* in : {start.opened, home_, Startup()}) {
                    if (!in || !in->maps) continue;
                    for (const auto& [permutation, map] : *in->maps)
                        if (Lower(map.name) == base) return true;
                }
                return false;
            }

            ObjectRef At(Opened& opened, std::int32_t index, bool texture) {
                if (index > 0 && static_cast<std::size_t>(index) <= opened.package->exports.size()) return {&opened, static_cast<std::size_t>(index) - 1};
                const std::string path = index < 0 ? Objects::PathOf(*opened.package, index) : std::string();
                return path.empty() ? ObjectRef{} : Named(opened, path, texture);
            }

            const Resolved* Resolve(const ObjectRef& start) {
                if (!start) return nullptr;
                const auto [known, added] = resolved_.try_emplace(start);
                if (!added) return &known->second;
                Resolved& result = known->second;
                std::optional<Blend> blend;
                std::optional<bool> twoSided;
                ObjectRef at = start;
                bool anyResource = false;
                for (int depth = 0; depth < 16 && at; ++depth) {
                    const auto& package = *at.opened->package;
                    const auto& entry = package.exports[at.index];
                    const auto data = at.opened->Data(at.index);
                    const auto object = data ? Objects::ReadMaterial(package, entry, *data, IsInstance(package.ClassName(entry)), materialQuality_) : std::nullopt;
                    result.chain += " " + at.opened->name + ":" + entry.name + (data ? "" : "(no data)") + (object && object->hasResource ? "(resource)" : "");
                    if (!object) break;
                    for (const auto& [name, value] : object->scalars)
                        result.values.scalars.try_emplace(name, value);
                    for (const auto& [name, value] : object->vectors)
                        result.values.vectors.try_emplace(name, value);
                    for (const auto& [name, value] : object->textures)
                        result.textures.try_emplace(name, At(*at.opened, value, true));
                    if (!blend && !object->blendMode.empty()) blend = BlendOfName(object->blendMode);
                    if (!twoSided && object->twoSided) twoSided = object->twoSided;
                    result.ignoresDepth = result.ignoresDepth || object->ignoresDepth;
                    // The game asks no further than the parent.
                    if (depth < 2 && result.trimmed.empty()) result.trimmed = object->trimmed;
                    anyResource = anyResource || object->hasResource;
                    if (!result.shaders && object->hasResource) {
                        // The system's own package compiles what it uses of Startup's materials too.
                        for (Opened* in : {at.opened, start.opened, home_, Startup()}) {
                            if (!in || !in->maps) continue;
                            if (const auto map = in->maps->find(object->permutation); map != in->maps->end()) {
                                result.shaders = &map->second;
                                result.usesSceneColor = object->usesSceneColor;
                                result.usesSceneDepth = object->usesSceneDepth;
                                if (object->blendOverride >= 0) blend = BlendOfNumber(object->blendOverride);
                                for (const std::int32_t index : object->uniformTextures)
                                    result.uniformTextures.push_back(At(*at.opened, index, true));
                                break;
                            }
                        }
                    }
                    if (object->parent == 0) {
                        if (anyResource) result.base = Lower(entry.name);
                        break;
                    }
                    at = At(*at.opened, object->parent, false);
                }
                result.blend = blend.value_or(Blend::Opaque);
                result.twoSided = twoSided.value_or(false);
                return &result;
            }

            // The material's shader for a factory, or for the nearest one it was compiled for: a sub-image or dynamic
            // parameter it wasn't compiled with is left out, as the game itself would draw it then.
            static const Shaders::PixelShader* ShaderFor(const Shaders::MaterialMap& map, Factory factory) {
                if (factory == Factory::Mesh) return map.shaders[static_cast<std::size_t>(Shaders::LightPolicy::None)] ? &*map.shaders[static_cast<std::size_t>(Shaders::LightPolicy::None)] : nullptr;
                if (factory == Factory::Decal) return map.decalShader ? &*map.decalShader : nullptr;
                std::vector<ParticleFactory> order;
                switch (factory) {
                    case Factory::SubUvDynamic:
                        order = {ParticleFactory::SubUvDynamic, ParticleFactory::SubUv, ParticleFactory::SpriteDynamic, ParticleFactory::Sprite, ParticleFactory::PointSprite};
                        break;
                    // Without the emitter's dynamic parameters the vertices carry ones, which is what the game's other factories hand the material.
                    case Factory::SubUv:
                        order = {ParticleFactory::SubUv, ParticleFactory::SubUvDynamic, ParticleFactory::Sprite, ParticleFactory::SpriteDynamic, ParticleFactory::PointSprite};
                        break;
                    case Factory::SpriteDynamic:
                        order = {ParticleFactory::SpriteDynamic, ParticleFactory::Sprite, ParticleFactory::PointSprite};
                        break;
                    case Factory::TrailDynamic:
                        order = {ParticleFactory::TrailDynamic, ParticleFactory::Trail};
                        break;
                    case Factory::Trail:
                        order = {ParticleFactory::Trail, ParticleFactory::TrailDynamic};
                        break;
                    default:
                        order = {ParticleFactory::Sprite, ParticleFactory::PointSprite, ParticleFactory::SpriteDynamic};
                        break;
                }
                for (const ParticleFactory each : order)
                    if (const auto& shader = map.particleShaders[static_cast<std::size_t>(each)]) return &*shader;
                return nullptr;
            }

            int TextureIndex(const ObjectRef& texture) {
                if (!texture) return -1;
                const auto [known, added] = textureIndex_.try_emplace(texture, -1);
                if (!added) return known->second;
                const auto& package = *texture.opened->package;
                const auto data = texture.opened->Data(texture.index);
                auto image = data ? textureFiles_.Read(package, texture.opened->name, package.exports[texture.index], *data, textures_) : std::nullopt;
                if (!image) image = FromPng(*texture.opened, texture.index);
                if (!image) return -1;
                known->second = static_cast<int>(look_->textures.size());
                look_->textures.push_back(std::move(*image));
                return known->second;
            }

            std::optional<StoredImage> FromPng(Opened& opened, std::size_t index) {
                if (!opened.fetched) return std::nullopt;
                const auto png = opened.fetched->pngs.find(index);
                if (png == opened.fetched->pngs.end() || !png->second) return std::nullopt;
                if (!wic_ && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_)))) return std::nullopt;

                bool srgb = true;
                StoredImage::Address addressU = StoredImage::Address::Wrap;
                StoredImage::Address addressV = StoredImage::Address::Wrap;
                Objects::TextureLod lod;
                const auto& package = *opened.package;
                if (const auto data = opened.Data(index)) {
                    lod = Objects::ReadTextureLod(package, package.exports[index], *data);
                    const auto address = [&package](const Objects::Property& property) {
                        GamePackage::Reader reader(property.value);
                        const std::string mode = package.ReadName(reader);
                        return mode == "ta_clamp" ? StoredImage::Address::Clamp : mode == "ta_mirror" ? StoredImage::Address::Mirror : StoredImage::Address::Wrap;
                    };
                    Objects::ReadObjectProperties(package, package.exports[index], *data, [&](const Objects::Property& property) {
                        if (property.name == "srgb") srgb = property.flag;
                        if (property.name == "addressx") addressU = address(property);
                        if (property.name == "addressy") addressV = address(property);
                    });
                }

                StoredImage stored = MaterialUtil::DecodePngToStoredImage(wic_.Get(), *png->second, srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM);
                stored.addressU = addressU;
                stored.addressV = addressV;
                if (lod.surface == 0) lod.surface = (std::max)(stored.width, stored.height);
                return MaterialUtil::ClampStoredImage(std::move(stored), Objects::LargestSize(textures_, lod));
            }

            // The shading's index, or -1 when what the cache says doesn't match the code. reach is a decal's.
            int Bind(const Shaders::PixelShader& shader, const Resolved& resolved, const Material& material, const std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash>& code, bool mesh, float reach = 0) {
                const Shaders::UniformTable& table = *material.table;
                const auto stored = code.find(shader.guid);
                const Shaders::Bytes* bytes = !shader.code.empty() ? &shader.code : stored != code.end() ? &stored->second : nullptr;
                if (!bytes) return -1;
                const auto declared = Shaders::ReadDeclarations(*bytes);
                if (!declared || !shader.cubes.empty() || declared->texturesCube) return -1;
                if (declared->constantBuffers & ~(1u | GlobalsBuffer)) return -1;
                std::uint32_t bound2d = 0;
                for (const auto& texture : shader.textures) {
                    if (texture.base >= 32 || texture.count != 1 || texture.extra >= 32 || texture.expression >= table.textures.size()) return -1;
                    bound2d |= 1u << texture.base;
                }
                Shading shading;
                // What is behind it comes before its own textures: the depth, the colour, or the one and then the other.
                const std::uint32_t behind = declared->textures2d & ~bound2d;
                const bool both = behind == (FrameDepthSlot | FrameDepthSlot << 1) && resolved.usesSceneColor;
                if (bound2d & ~declared->textures2d || (behind && behind != FrameDepthSlot && !both)) return -1;
                const bool colorAlone = behind == FrameDepthSlot && resolved.usesSceneColor && !resolved.usesSceneDepth;
                shading.readsFrameDepth = behind && !colorAlone;
                shading.sceneColorSlot = both ? 2 : colorAlone ? 1 : 0;
                for (std::size_t i = 1; i < declared->inputs.size(); ++i)
                    if (declared->inputs[i].reg == declared->inputs[i - 1].reg) return -1;
                shading.readsGlobals = (declared->constantBuffers & GlobalsBuffer) != 0;
                shading.constants.assign(declared->buffer0Registers, {});
                const auto registerOf = [&declared](std::uint16_t base) -> std::optional<std::size_t> {
                    if (base % 16 || base / 16u >= declared->buffer0Registers) return std::nullopt;
                    return base / 16u;
                };
                const auto ages = [&](int root) {
                    if (!shader.decalPlanesBase) return false;
                    if (Shaders::ReadsScalar(table, root, Opacity)) return true;
                    return std::any_of(material.agingScalars.begin(), material.agingScalars.end(), [&](const auto& each) { return Shaders::ReadsScalar(table, root, each.name); }) || std::any_of(material.agingVectors.begin(), material.agingVectors.end(), [&](const auto& each) { return Shaders::ReadsVector(table, root, each.name); });
                };

                const auto moves = [&](int root) { return Shaders::ReadsTime(table, root) || (!material.meshColor.empty() && Shaders::ReadsVector(table, root, material.meshColor)) || (!material.meshDynamic.empty() && Shaders::ReadsVector(table, root, material.meshDynamic)) || ages(root); };
                for (const auto& vector : shader.vectors) {
                    const auto reg = registerOf(vector.base);
                    if (!reg || vector.expression >= table.vectors.size()) return -1;
                    const int root = table.vectors[vector.expression];
                    shading.constants[*reg] = Shaders::Evaluate(table, root, material.values);
                    if (moves(root)) shading.moving.push_back({static_cast<std::uint16_t>(*reg), -1, root});
                }
                for (const auto& scalars : shader.scalars) {
                    const auto reg = registerOf(scalars.base);
                    if (!reg || scalars.expression * std::size_t{4} >= table.scalars.size()) return -1;
                    for (std::size_t k = 0; k < 4; ++k) {
                        const std::size_t index = scalars.expression * std::size_t{4} + k;
                        if (index >= table.scalars.size()) continue;
                        const int root = table.scalars[index];
                        shading.constants[*reg][k] = Shaders::Evaluate(table, root, material.values)[0];
                        if (moves(root)) shading.moving.push_back({static_cast<std::uint16_t>(*reg), static_cast<std::int8_t>(k), root});
                    }
                }
                if (shader.objectBoundsBase && !registerOf(shader.objectBoundsBase)) return -1;
                if (shader.decalPlanesBase) {
                    const auto planes = registerOf(*shader.decalPlanesBase);
                    if (!planes) return -1;
                    shading.constants[*planes] = {-reach, reach, 0, 0};
                }
                if (const auto ambient = shader.ambientBase ? registerOf(shader.ambientBase) : std::nullopt) shading.ambientRegister = static_cast<int>(*ambient);
                if (shader.macroScalesBase) {
                    const auto scales = registerOf(*shader.macroScalesBase), place = registerOf(*shader.screenPlaceBase);
                    if (!scales || !place) return -1;
                    shading.macroScalesRegister = static_cast<int>(*scales);
                    shading.screenPlaceRegister = static_cast<int>(*place);
                }
                for (const auto& texture : shader.textures) {
                    const int root = table.textures[texture.expression];
                    ObjectRef target;
                    if (root >= 0 && static_cast<std::size_t>(root) < table.nodes.size()) {
                        const Shaders::Expression& node = table.nodes[static_cast<std::size_t>(root)];
                        if (node.kind == Shaders::Expression::Kind::TextureParameter)
                            if (const auto parameter = resolved.textures.find(node.name); parameter != resolved.textures.end()) target = parameter->second;
                        if (!target && node.number >= 0 && static_cast<std::size_t>(node.number) < resolved.uniformTextures.size()) target = resolved.uniformTextures[static_cast<std::size_t>(node.number)];
                    }
                    shading.textures.push_back({static_cast<std::uint8_t>(texture.base), static_cast<std::uint8_t>(texture.extra), TextureIndex(target)});
                }
                shading.samplers = declared->samplers;
                const auto vertex = VertexShaderFor(declared->inputs, mesh);
                if (!vertex) return -1;
                const auto [vertexAt, addedVertex] = vertexIndex_.try_emplace(*vertex, static_cast<int>(look_->vertexShaders.size()));
                if (addedVertex) {
                    look_->vertexShaders.push_back(*vertex);
                    look_->meshVertexShader.push_back(mesh);
                }
                shading.vertexShader = vertexAt->second;
                const auto [pixelAt, addedPixel] = pixelIndex_.try_emplace(shader.guid, static_cast<int>(look_->pixelShaders.size()));
                if (addedPixel) look_->pixelShaders.push_back(*bytes);
                shading.pixelShader = pixelAt->second;
                look_->shadings.push_back(std::move(shading));
                return static_cast<int>(look_->shadings.size()) - 1;
            }

            fs::path folder_;
            Objects::TextureFiles textureFiles_;
            Quality::TextureSizing textures_;
            int materialQuality_ = 0;
            std::shared_ptr<const Fetched> startup_;
            std::unique_ptr<Opened> startupOpened_;
            Opened* home_ = nullptr;
            Microsoft::WRL::ComPtr<IWICImagingFactory> wic_;
            std::map<std::string, std::unique_ptr<Opened>> opened_;
            std::map<ObjectRef, Resolved> resolved_;
            std::map<ObjectRef, int> textureIndex_;
            std::map<std::vector<std::uint8_t>, int> vertexIndex_;
            std::unordered_map<Shaders::Guid, int, Shaders::GuidHash> pixelIndex_;
            std::shared_ptr<Look> look_;
        };
    } // namespace

    std::pair<const D3D11_INPUT_ELEMENT_DESC*, unsigned> InputElements(bool mesh) {
        if (mesh) return {MeshElements, static_cast<unsigned>(std::size(MeshElements))};
        return {ParticleElements, static_cast<unsigned>(std::size(ParticleElements))};
    }

    std::shared_ptr<const Look> Read(const std::string& package, const std::vector<Wanted>& wanted, std::shared_ptr<const Fetched> startup, const Quality::TextureSizing& textures, int materialQuality) {
        try {
            Loader loader(std::move(startup), textures, materialQuality);
            return loader.Load(package, wanted);
        } catch (const std::exception&) {
            return nullptr;
        }
    }

    namespace {
        // A system's own package, read for its materials' parents and textures that live in Startup.
        struct HomePackage {
            GamePackage::Package package;
            Catalogue materials, textures;
            bool read = false;
        };

        // What has been read of Startup through the tool, kept until Forget. Its tables and caches are read once.
        struct StartupState {
            std::mutex mutex;
            bool tried = false;
            std::shared_ptr<const StartupTable> table;
            std::map<std::size_t, std::shared_ptr<const Shaders::Bytes>> exports, pngs;
            // The latest systems' own packages, the last used last: a fight's effects come from a few, and opening one
            // costs more than the rest of a system's fetch.
            std::vector<std::pair<std::string, std::unique_ptr<HomePackage>>> homes;
        };

        StartupState& StartupKept() {
            static StartupState* state = new StartupState;
            return *state;
        }

        // Under state's lock.
        HomePackage& HomeOf(StartupState& state, const std::string& path) {
            constexpr std::size_t HomesKept = 8;
            auto& homes = state.homes;
            if (const auto found = std::find_if(homes.begin(), homes.end(), [&path](const auto& each) { return each.first == path; }); found != homes.end()) {
                std::rotate(found, found + 1, homes.end());
                return *homes.back().second;
            }
            auto home = std::make_unique<HomePackage>();
            home->read = home->package.Open(fs::path(std::u8string(path.begin(), path.end()))) && (home->package.version & 0xFFFF) == PackageVersion;
            if (home->read) AddToCatalogues(home->package, home->materials, home->textures, nullptr);
            if (homes.size() == HomesKept) homes.erase(homes.begin());
            homes.emplace_back(path, std::move(home));
            return *homes.back().second;
        }

        // An export's bytes through a file the tool writes, as it has no other way to hand them over.
        std::shared_ptr<const Shaders::Bytes> Extract(const GameFiles::Call& call, const std::string& package, std::size_t index) {
            static const fs::path file = fs::temp_directory_path() / (L"wolper-effect-" + std::to_wstring(GetCurrentProcessId()) + L".bin");
            const auto reply = call("object.extract", {{"path", package}, {"index", index}, {"out", GameFiles::Utf8(file)}});
            if (!reply.error.empty()) return nullptr;
            std::ifstream in(file, std::ios::binary | std::ios::ate);
            if (!in) return nullptr;
            auto bytes = std::make_shared<Shaders::Bytes>(static_cast<std::size_t>((std::max<std::streamoff>)(in.tellg(), 0)));
            in.seekg(0);
            in.read(reinterpret_cast<char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
            in.close();
            std::error_code ignored;
            fs::remove(file, ignored);
            return bytes;
        }

        // A package's tables as the tool lists them.
        bool ReadTables(const GameFiles::Call& call, const std::string& path, GamePackage::Package& package) {
            using Json = nlohmann::json;
            const auto opened = call("package.open", {{"path", path}});
            const auto names = call("package.names", {{"path", path}});
            if (!opened.error.empty() || !names.error.empty() || !names.result.is_array()) return false;
            const Json& exports = opened.result.value("exports", Json::object());
            const Json& imports = opened.result.value("imports", Json::array());
            package.version = PackageVersion;
            for (const auto& name : names.result)
                package.names.push_back(Lower(name.is_string() ? name.get<std::string>() : std::string()));
            for (const auto& each : imports)
                package.imports.push_back({Lower(each.value("class", std::string())), each.value("outer", 0), Lower(each.value("name", std::string()))});
            const Json& exportNames = exports.value("names", Json::array());
            const Json& classes = exports.value("classes", Json::array());
            const Json& outers = exports.value("outers", Json::array());
            const Json& flags = exports.value("objectFlags", Json::array());
            if (classes.size() != exportNames.size() || outers.size() != exportNames.size() || flags.size() != exportNames.size()) return false;
            for (std::size_t i = 0; i < exportNames.size(); ++i) {
                GamePackage::Export entry;
                entry.name = Lower(exportNames[i].get<std::string>());
                entry.classIndex = classes[i].get<std::int32_t>();
                entry.outerIndex = outers[i].get<std::int32_t>();
                entry.objectFlags = flags[i].is_string() ? std::stoull(flags[i].get<std::string>(), nullptr, 16) : 0;
                package.exports.push_back(std::move(entry));
            }
            return true;
        }

        void ReadCaches(const GameFiles::Call& call, const std::string& path, const GamePackage::Package& package, std::span<const std::size_t> caches, Shaders::MaterialMaps& maps, std::string& note) {
            for (const std::size_t index : caches) {
                const auto data = Extract(call, path, index);
                const auto result = data ? Shaders::ReadCache(*data, package.names, maps) : Shaders::CacheResult::Unreadable;
                note += " cache " + std::to_string(index) + " of " + std::to_string(data ? data->size() : 0) + " bytes: " + std::to_string(static_cast<int>(result));
            }
        }

        // The game's script package, always loaded as Startup is, holds the compiled shaders of the materials its
        // classes name: most of Startup's generic effect materials, which then no other cache has.
        void ReadScriptCaches(const GameFiles::Call& call, Shaders::MaterialMaps& maps, std::string& note) {
            const std::string path = GameFiles::Utf8(Runtime::CookedFolder() / L"TgGame.upk");
            GamePackage::Package package;
            if (!ReadTables(call, path, package)) return;
            std::vector<std::size_t> caches;
            for (std::size_t i = 0; i < package.exports.size(); ++i)
                if (package.ClassName(package.exports[i]) == "shadercache") caches.push_back(i);
            ReadCaches(call, path, package, caches, maps, note);
            call("package.close", {{"path", path}});
        }

        std::shared_ptr<const StartupTable> ReadStartupTable(const GameFiles::Call& call, const std::string& path) {
            auto table = std::make_shared<StartupTable>();
            if (!ReadTables(call, path, table->package)) return nullptr;
            std::vector<std::size_t> caches;
            AddToCatalogues(table->package, table->materials, table->textures, &caches);
            auto maps = std::make_shared<Shaders::MaterialMaps>();
            ReadCaches(call, path, table->package, caches, *maps, table->note);
            ReadScriptCaches(call, *maps, table->note);
            table->maps = maps;
            return table;
        }
    } // namespace

    std::shared_ptr<const Fetched> Prefetch(const GameFiles::Call& call, const std::string& homePackage, const std::vector<std::string>& materials, int materialQuality, const std::shared_ptr<const Fetched>& before) {
        const auto started = std::chrono::steady_clock::now();
        StartupState& state = StartupKept();
        std::scoped_lock lock(state.mutex);
        const std::string path = GameFiles::Utf8(Runtime::CookedFolder() / L"Startup.upk");
        if (!state.tried) {
            state.tried = true;
            try {
                state.table = ReadStartupTable(call, path);
            } catch (const std::exception&) {
                state.table = nullptr;
            }
        }
        if (!state.table) return nullptr;
        const StartupTable& table = *state.table;
        auto fetched = before ? std::make_shared<Fetched>(*before) : std::make_shared<Fetched>();
        fetched->table = state.table;
        const auto bytesOf = [&](std::size_t index) -> std::shared_ptr<const Shaders::Bytes> {
            auto known = state.exports.find(index);
            if (known == state.exports.end()) known = state.exports.emplace(index, Extract(call, path, index)).first;
            fetched->exports[index] = known->second;
            return known->second;
        };

        const auto under = [](const Catalogue& catalogue, const std::string& key) -> std::optional<std::size_t> {
            const auto found = catalogue.find(key);
            return found == catalogue.end() ? std::nullopt : std::optional(found->second);
        };
        const auto importOf = [&under](const GamePackage::Package& from, std::int32_t reference, const Catalogue& catalogue) -> std::optional<std::size_t> {
            if (reference >= 0) return std::nullopt;
            const std::string imported = Objects::PathOf(from, reference);
            const auto whole = under(catalogue, imported);
            return whole ? whole : under(catalogue, LastName(imported));
        };

        const auto& package = table.package;
        const auto indexOf = [&](std::int32_t reference, const Catalogue& catalogue) -> std::optional<std::size_t> {
            if (reference > 0 && static_cast<std::size_t>(reference) <= package.exports.size()) return static_cast<std::size_t>(reference) - 1;
            return importOf(package, reference, catalogue);
        };

        const auto textureOf = [&](std::size_t index) {
            bytesOf(index);
            auto known = state.pngs.find(index);
            if (known == state.pngs.end()) {
                auto reply = call("texture.preview", {{"path", path}, {"index", index}});
                std::shared_ptr<const Shaders::Bytes> png;
                if (reply.error.empty() && !reply.payloads.empty()) png = std::make_shared<const Shaders::Bytes>(std::move(reply.payloads[0]));
                known = state.pngs.emplace(index, std::move(png)).first;
            }
            fetched->pngs[index] = known->second;
        };

        HomePackage& kept = HomeOf(state, homePackage);
        GamePackage::Package& home = kept.package;
        for (const std::string& name : materials) {
            // As the loader's Named finds it.
            std::optional<std::size_t> inHome, at;
            for (const std::string& key : {Lower(name), LastName(Lower(name))}) {
                if (inHome || at) break;
                inHome = under(kept.materials, key);
                if (!inHome) at = under(table.materials, key);
            }
            for (int depth = 0; depth < 16 && (inHome || at); ++depth) {
                if (inHome) {
                    const auto& entry = home.exports[*inHome];
                    const auto data = home.ExportData(*inHome);
                    const auto object = data ? Objects::ReadMaterial(home, entry, *data, IsInstance(home.ClassName(entry)), materialQuality) : std::nullopt;
                    if (!object) break;
                    for (const auto& [unused, texture] : object->textures)
                        if (const auto index = importOf(home, texture, table.textures)) textureOf(*index);
                    for (const std::int32_t texture : object->uniformTextures)
                        if (const auto index = importOf(home, texture, table.textures)) textureOf(*index);
                    if (object->parent == 0) break;
                    if (object->parent > 0) {
                        inHome = static_cast<std::size_t>(object->parent) - 1;
                    } else {
                        inHome = std::nullopt;
                        at = importOf(home, object->parent, table.materials);
                    }
                    continue;
                }
                const auto data = bytesOf(*at);
                if (!data) break;
                const auto& entry = package.exports[*at];
                const auto object = Objects::ReadMaterial(package, entry, *data, IsInstance(package.ClassName(entry)), materialQuality);
                if (!object) break;
                for (const auto& [unused, texture] : object->textures)
                    if (const auto index = indexOf(texture, table.textures)) textureOf(*index);
                for (const std::int32_t texture : object->uniformTextures)
                    if (const auto index = indexOf(texture, table.textures)) textureOf(*index);
                if (object->parent == 0) break;
                at = indexOf(object->parent, table.materials);
            }
        }

        call("package.close", {{"path", path}});
        fetched->milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        return fetched;
    }

    void Forget() {
        {
            Kept& kept = Shared();
            std::scoped_lock lock(kept.mutex);
            kept.maps.clear();
        }

        StartupState& state = StartupKept();
        std::scoped_lock lock(state.mutex);
        state.exports.clear();
        state.pngs.clear();
        state.homes.clear();
        state.table = nullptr;
        state.tried = false;
    }

    namespace {
        void WriteMoving(const Material& material, const Shading& shading, GameShaders::ParameterValues& values, std::vector<std::array<float, 4>>& out) {
            values.under = &material.values;
            for (const Moving& moving : shading.moving) {
                if (moving.reg >= out.size()) continue;
                const auto value = GameShaders::Evaluate(*material.table, moving.root, values);
                if (moving.lane < 0) {
                    out[moving.reg] = value;
                } else {
                    out[moving.reg][static_cast<std::size_t>(moving.lane)] = value[0];
                }
            }
        }
    } // namespace

    void Constants(const Material& material, const Shading& shading, float seconds, const std::array<float, 4>* meshColor, const std::array<float, 4>* meshDynamic, GameShaders::ParameterValues& scratch, std::vector<std::array<float, 4>>& out) {
        out.assign(shading.constants.begin(), shading.constants.end());
        if (shading.moving.empty() || !material.table) return;
        scratch.vectors.clear();
        scratch.time = seconds;
        if (meshColor && !material.meshColor.empty()) scratch.vectors[material.meshColor] = *meshColor;
        if (meshDynamic && !material.meshDynamic.empty()) scratch.vectors[material.meshDynamic] = *meshDynamic;
        WriteMoving(material, shading, scratch, out);
    }

    void DecalConstants(const Material& material, const Shading& shading, float seconds, float age, const float* opacity, GameShaders::ParameterValues& scratch, std::vector<std::array<float, 4>>& out) {
        out.assign(shading.constants.begin(), shading.constants.end());
        if (shading.moving.empty() || !material.table) return;
        // Marks of one material come one after another and set the same names, which then need no clearing away.
        if (scratch.under != &material.values) {
            scratch.scalars.clear();
            scratch.vectors.clear();
        }
        scratch.time = seconds;
        for (const auto& scalar : material.agingScalars)
            scratch.scalars[scalar.name] = MaterialCurves::ValueAt(scalar, age)[0];
        for (const auto& vector : material.agingVectors)
            scratch.vectors[vector.name] = MaterialCurves::ValueAt(vector, age);
        if (opacity) scratch.scalars[Opacity] = *opacity;
        WriteMoving(material, shading, scratch, out);
        if (opacity) scratch.scalars.erase(Opacity);
    }
} // namespace MatchLedger::EffectLook
