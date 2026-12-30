#include "Assets/MatchLedgerChampionLook.h"

#include <windows.h>

#include <d3dcompiler.h>
#include <dxgiformat.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerGameShaders.h"
#include "Assets/MatchLedgerMaterialCurves.h"
#include "Assets/MatchLedgerMaterialUtil.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerText.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::ChampionLook {
    namespace {
        namespace Shaders = GameShaders;
        namespace Objects = PackageObjects;
        using Text::LastName;
        using Text::Lower;
        using Text::SameName;

        constexpr std::uint32_t PackageVersion = MaterialUtil::PackageVersion;
        constexpr unsigned CubeFaceSize = 128;
        constexpr int DeepestChain = 16;
        constexpr std::uint32_t BufferSlots = (1u << 0) | (1u << 2);
        constexpr std::uint32_t FrameDepthSlot = 1u << 1;

        // The game's base pass interpolants for a skinned mesh, from the view's own skinning. The tangent frame goes as
        // its rows in the game's axes, which swap the map's y and z: that mirrors it, so the tangent's handedness turns over.
        constexpr const char* VertexSource = R"(
cbuffer Scene : register(b0) { row_major float4x4 worldToClip; float4 eyeAndLook; };
cbuffer ModelLight : register(b1) { float4 toLight; };
Buffer<float4> jointRows : register(t1);
struct In {
    float3 position : POSITION; float4 normal : NORMAL; float2 uv : TEXCOORD0; uint4 joints : BLENDINDICES; float4 weights : BLENDWEIGHT;
    float4 tangent : TANGENT; float2 secondUv : TEXCOORD1; float4 rootX : ROOT0; float4 rootY : ROOT1; float4 rootZ : ROOT2; uint firstRow : FIRSTROW;
};
struct Out { OUTPUTS float4 position : SV_Position; };
Out main(In input) {
    float4 x = 0, y = 0, z = 0;
    for (uint i = 0; i < 4; ++i) {
        const int row = input.firstRow + input.joints[i] * 3;
        x += jointRows.Load(row) * input.weights[i];
        y += jointRows.Load(row + 1) * input.weights[i];
        z += jointRows.Load(row + 2) * input.weights[i];
    }
    const float4 rest = float4(input.position, 1);
    const float4 posed = float4(dot(x, rest), dot(y, rest), dot(z, rest), 1);
    const float3 world = float3(dot(input.rootX, posed), dot(input.rootY, posed), dot(input.rootZ, posed));
    const float3x3 placed = float3x3(input.rootX.xyz, input.rootY.xyz, input.rootZ.xyz), joint = float3x3(x.xyz, y.xyz, z.xyz);
    const float3 n = normalize(mul(placed, mul(joint, input.normal.xyz)).xzy);
    const float3 along = mul(placed, mul(joint, input.tangent.xyz)).xzy;
    const float3 side = along - n * dot(along, n);
    const float3 t = dot(side, side) > 1e-12 ? normalize(side) : normalize(cross(n, abs(n.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0)));
    const float handed = input.tangent.w < 0 ? 1 : -1;
    const float3 b = cross(n, t) * handed;
    const float3 light = toLight.xzy;
    const float3 toEye = (eyeAndLook.xyz - world).xzy * 100;
    const float4 clip = mul(worldToClip, float4(world, 1));
    Out output;
    ASSIGNS
    output.position = clip;
    return output;
}
)";
        // What a shader may read of its interpolants. Any other it reads makes the material fall back. An unlit one reads the
        // vertex fog where a lit one reads its light (TEXCOORD4), as the map's and the effects' shaders do: none here. One both
        // lit and see-through reads the fog there too, and its light before it.
        std::optional<std::string> VertexOutput(const Shaders::ShaderInput& input, bool lit, bool seeThrough) {
            constexpr const char* TowardsLight = "float4(dot(t, light), dot(b, light), dot(n, light), 0)";
            if (input.semantic == "TEXCOORD" && !lit) {
                if (input.index == 6) return "float4(dot(t, toEye), dot(b, toEye), dot(n, toEye), 1)";
                if (input.index == 7) return "float4(0, 0, 1, 0)";
            }
            if (input.semantic == "TEXCOORD" && (!lit || seeThrough)) {
                if (input.index == 3 && lit) return TowardsLight;
                if (input.index == 4) return "float4(0, 0, 0, 1)";
            }
            if (input.semantic == "TEXCOORD") {
                switch (input.index) {
                    case 0:
                        return "float4(input.uv, 0, 0)";
                    case 1:
                        return "float4(input.secondUv, input.secondUv.yx)";
                    case 10:
                        return "float4(t.x, b.x, n.x, 0)";
                    case 11:
                        return "float4(t.z, b.z, n.z, handed)";
                    case 4:
                        return TowardsLight;
                    case 7:
                        // Up, which the sky light's upper colour comes from.
                        return "float4(t.z, b.z, n.z, 0)";
                    case 6:
                        return "float4(dot(t, toEye), dot(b, toEye), dot(n, toEye), 0)";
                    case 5:
                        // The point on screen with its w in the game's units, as the map's look gives it.
                        return "clip * 100";
                    default:
                        break;
                }
            }
            if (input.used) return std::nullopt;
            return input.semantic == "COLOR" ? "float4(1, 1, 1, 1)" : "float4(0, 0, 0, 0)";
        }

        // One for each set of inputs, shared by every look: there are only a few.
        std::optional<std::vector<std::uint8_t>> VertexShaderFor(const std::vector<Shaders::ShaderInput>& inputs, bool lit, bool seeThrough) {
            std::string signature = !lit ? "unlit;" : seeThrough ? "lit through;" : "lit;", outputs, assigns;
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                const auto value = VertexOutput(inputs[i], lit, seeThrough);
                if (!value) return std::nullopt;
                const std::string name = "a" + std::to_string(i);
                signature += inputs[i].semantic + std::to_string(inputs[i].index) + ";";
                outputs += "float4 " + name + " : " + inputs[i].semantic + std::to_string(inputs[i].index) + "; ";
                assigns += "output." + name + " = " + *value + "; ";
            }

            static std::mutex mutex;
            static std::map<std::string, std::vector<std::uint8_t>> compiled;
            std::scoped_lock lock(mutex);
            if (const auto known = compiled.find(signature); known != compiled.end()) return known->second;
            const D3D_SHADER_MACRO macros[] = {{"OUTPUTS", outputs.c_str()}, {"ASSIGNS", assigns.c_str()}, {nullptr, nullptr}};
            Microsoft::WRL::ComPtr<ID3DBlob> code;
            if (FAILED(D3DCompile(VertexSource, std::strlen(VertexSource), nullptr, macros, nullptr, "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr))) return std::nullopt;
            const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            return compiled.emplace(signature, std::vector<std::uint8_t>(bytes, bytes + code->GetBufferSize())).first->second;
        }

        // Shader code by id, shared by every look: champions share their master materials' shaders, and each store read
        // goes through the stores' whole tables.
        bool CodeFor(const std::vector<Shaders::Guid>& wanted, std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash>& out) {
            static std::mutex mutex;
            static std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash> known;
            std::scoped_lock lock(mutex);
            std::vector<Shaders::Guid> missing;
            for (const auto& guid : wanted)
                if (!known.contains(guid)) missing.push_back(guid);
            if (!missing.empty() && !Shaders::ReadCode(Runtime::CookedFolder(), missing, known)) return false;
            for (const auto& guid : wanted)
                if (const auto found = known.find(guid); found != known.end()) out.emplace(guid, found->second);
            return true;
        }

        // Where the game always has loaded what champions' packages import.
        constexpr const wchar_t* LoadedPackages[] = {L"TgGame.upk", L"Startup.upk"};

        // What every look reads under one lock: the texture files' index, and the images fetched from LoadedPackages.
        struct SharedFiles {
            // As the tool decodes it, which leaves out its format: these are all colour images, as is the engine's default.
            struct Fetched {
                std::vector<Shaders::Bytes> pngs; // One, or a cube's six faces. None when the tool had none.
                std::vector<StoredImage> decoded;
                std::shared_ptr<const std::array<StoredImage, 6>> cube; // Once made, for every look.
            };

            std::mutex mutex;
            Objects::TextureFiles textures{Runtime::CookedFolder()};
            std::vector<Fetched> fetched;
            std::unordered_map<std::string, int> fetchedByPath;
        };

        SharedFiles& Shared() {
            static auto* shared = new SharedFiles;
            return *shared;
        }

        // An image where the game finds it: in the champion's own package, in one loaded earlier, or fetched from one always
        // loaded.
        struct TextureRef {
            int index = -1; // An export, of the earlier package with earlier, or with fetched one of SharedFiles::fetched. -1 for none.
            bool fetched = false;
            bool earlier = false;
            explicit operator bool() const {
                return index >= 0;
            }
            auto operator<=>(const TextureRef&) const = default;
        };

        std::optional<StoredImage> Decoded(SharedFiles::Fetched& fetched, std::size_t face, const Quality::TextureSizing& sizing) {
            if (face >= fetched.pngs.size()) return std::nullopt;
            if (fetched.decoded.size() != fetched.pngs.size()) {
                Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
                if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return std::nullopt;
                fetched.decoded.clear();
                for (const auto& png : fetched.pngs) {
                    fetched.decoded.push_back(MaterialUtil::DecodePngToStoredImage(factory.Get(), png));
                }
            }
            // The tool gives none of a fetched image's own settings: a champion's group stands in for its.
            const StoredImage& image = fetched.decoded[face];
            Objects::TextureLod lod;
            lod.group = Quality::TextureGroupIndex("texturegroup_character").value_or(0);
            lod.surface = (std::max)(image.width, image.height);
            return MaterialUtil::ClampStoredImage(image, Objects::LargestSize(sizing, lod));
        }

        // The parameters a constant's expression reads, as bits of their places in names, which gains those it hasn't yet
        // while it has room.
        std::uint32_t ParametersOf(const Shaders::UniformTable& table, int root, std::vector<std::string>& names) {
            if (root < 0 || static_cast<std::size_t>(root) >= table.nodes.size()) return 0;
            const Shaders::Expression& node = table.nodes[static_cast<std::size_t>(root)];
            std::uint32_t reads = 0;
            if (node.kind == Shaders::Expression::Kind::ScalarParameter || node.kind == Shaders::Expression::Kind::VectorParameter) {
                constexpr std::size_t MostParameters = 32;
                auto at = std::find_if(names.begin(), names.end(), [&node](const std::string& name) { return SameName(name, node.name); });
                if (at == names.end() && names.size() < MostParameters) at = names.insert(names.end(), node.name);
                if (at != names.end()) reads |= 1u << (at - names.begin());
            }

            // Children are stored before their parents.
            for (const int child : {node.a, node.b, node.c})
                if (child >= 0 && child < root) reads |= ParametersOf(table, child, names);
            return reads;
        }

        Blend BlendOf(const std::string& blendMode, int blendOverride) {
            if (blendOverride >= 0) return blendOverride <= static_cast<int>(Blend::ModulateAndAdd) ? static_cast<Blend>(blendOverride) : Blend::Opaque;
            constexpr std::pair<std::string_view, Blend> Named[] = {{"blend_masked", Blend::Masked}, {"blend_translucent", Blend::Translucent}, {"blend_additive", Blend::Additive}, {"blend_modulate", Blend::Modulate}, {"blend_modulateandadd", Blend::ModulateAndAdd}};
            for (const auto& [name, blend] : Named)
                if (blendMode == name) return blend;
            return Blend::Opaque;
        }

        const Objects::MaterialState* StateOf(std::span<const Objects::MaterialState> states, std::string_view name) {
            const auto found = std::find_if(states.begin(), states.end(), [&](const auto& state) { return SameName(state.name, name); });
            return found != states.end() ? &*found : nullptr;
        }

        // A material's whole parent chain, nearest values first.
        struct Resolved {
            Shaders::ParameterValues values;
            std::vector<MaterialCurves::Parameter> aging;
            std::vector<Objects::MaterialState> states;
            std::map<std::string, TextureRef> textures; // By parameter.
            std::vector<TextureRef> uniformTextures;
            const Shaders::MaterialMap* shaders = nullptr;
            bool usesSceneColor = false, usesSceneDepth = false;
            bool mixesItself = false;
            bool twoSided = false, depthFirst = false;
            Blend blend = Blend::Opaque;
            bool softMasked = false;
            std::string reason;
        };

        class Loader {
        public:
            // Without the shaders, only what is imported can be asked.
            Loader(const std::filesystem::path& path, const Quality::TextureSizing& sizing, int materialQuality, Look& look, bool withShaders = true, bool skyLight = false, const std::filesystem::path& loadedEarlier = {})
                : opened_(GameFiles::OpenPackage(path)), package_(opened_ ? *opened_ : throw std::runtime_error("its package could not be opened")), sizing_(sizing), materialQuality_(materialQuality), skyLight_(skyLight), look_(look) {
                if ((package_.version & 0xFFFF) != PackageVersion) throw std::runtime_error("the game's files have changed");
                packageName_ = Lower(GameFiles::Utf8(path.stem()));
                if (!loadedEarlier.empty()) earlier_ = GameFiles::OpenPackage(loadedEarlier);
                if (earlier_ && (earlier_->version & 0xFFFF) == PackageVersion) {
                    earlierName_ = Lower(GameFiles::Utf8(loadedEarlier.stem()));
                    for (std::size_t i = 0; i < earlier_->exports.size(); ++i)
                        if (earlier_->ClassName(earlier_->exports[i]) == "texture2d") earlierTextures_.try_emplace(Lower(earlier_->ObjectPath(earlier_->exports[i])), static_cast<int>(i));
                }
                bool read = false;
                for (std::size_t i = 0; i < package_.exports.size(); ++i) {
                    const auto& entry = package_.exports[i];
                    const std::string className = package_.ClassName(entry);
                    if (className == "material" || className.starts_with("materialinstance")) {
                        byPath_.try_emplace(Lower(package_.ObjectPath(entry)), static_cast<int>(i));
                        byName_.try_emplace(entry.name, static_cast<int>(i));
                    } else if (className == "texture2d" || className == "texturecube") {
                        texturesByName_.try_emplace(entry.name, static_cast<int>(i));
                    } else if (className == "shadercache" && withShaders) {
                        const auto data = package_.ExportData(i);
                        read = (data && Shaders::ReadCache(*data, package_.names, maps_) == Shaders::CacheResult::Read) || read;
                    }
                }
                if (!read && withShaders) throw std::runtime_error("its package's shaders could not be read");
                // Startup's effect materials have theirs in the script package, whose classes name them.
                if (!withShaders || packageName_ != "startup") return;
                const auto scripts = GameFiles::OpenPackage(path.parent_path() / L"TgGame.upk");
                if (!scripts) return;
                for (std::size_t i = 0; i < scripts->exports.size(); ++i) {
                    if (scripts->ClassName(scripts->exports[i]) != "shadercache") continue;
                    if (const auto data = scripts->ExportData(i)) Shaders::ReadCache(*data, scripts->names, maps_);
                }
            }

            // The images the materials' chains import from elsewhere, by path, and whether each is a cube.
            std::map<std::string, bool> Imported(std::span<const std::string> materials) {
                std::map<std::string, bool> imported;
                const auto note = [&](std::int32_t index) {
                    const auto at = static_cast<std::size_t>(-(static_cast<std::int64_t>(index) + 1));
                    if (index >= 0 || at >= package_.imports.size() || texturesByName_.contains(package_.imports[at].name)) return;
                    imported.try_emplace(Objects::PathOf(package_, index), package_.imports[at].className == "texturecube");
                };
                for (const std::string& name : materials) {
                    int at = MaterialByPath(name);
                    for (int depth = 0; depth < DeepestChain && at >= 0; ++depth) {
                        const auto& entry = package_.exports[static_cast<std::size_t>(at)];
                        const auto data = package_.ExportData(static_cast<std::size_t>(at));
                        const auto object = data ? Objects::ReadMaterial(package_, entry, *data, package_.ClassName(entry) != "material", materialQuality_) : std::nullopt;
                        if (!object) break;
                        for (const auto& [unused, value] : object->textures)
                            note(value);
                        for (const std::int32_t index : object->uniformTextures)
                            note(index);
                        if (object->parent == 0) break;
                        at = MaterialAt(object->parent);
                    }
                }
                return imported;
            }

            Shaders::ParameterValues ValuesOf(const std::string& material) {
                const int start = MaterialByPath(material);
                return start >= 0 ? Resolve(start).values : Shaders::ParameterValues{};
            }

            void ReadAll(std::span<const std::string> materials) {
                struct Pending {
                    const Resolved* resolved = nullptr;
                    const Shaders::PixelShader* shader = nullptr;
                };
                std::vector<Pending> pending(materials.size());
                std::vector<Shaders::Guid> wanted;
                std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash> code;
                for (std::size_t m = 0; m < materials.size(); ++m) {
                    const int start = MaterialByPath(materials[m]);
                    const Resolved* resolved = start >= 0 ? &Resolve(start) : nullptr;
                    if (!resolved || !resolved->reason.empty() || !resolved->shaders->table) continue;
                    const auto& sky = resolved->shaders->skinnedSkyShader;
                    const auto& lit = skyLight_ && sky ? sky : resolved->shaders->skinnedShader;
                    const auto& unlit = resolved->shaders->unlitSkinnedShader;
                    if (!lit && !unlit) continue;
                    pending[m] = {resolved, lit ? &*lit : &*unlit};
                    const Shaders::PixelShader& shader = *pending[m].shader;
                    if (shader.code.empty()) {
                        wanted.push_back(shader.guid);
                    } else {
                        code.emplace(shader.guid, shader.code);
                    }
                }
                if (!CodeFor(wanted, code)) throw std::runtime_error("the game's shader code has changed");
                std::unordered_map<Shaders::Guid, int, Shaders::GuidHash> pixelIndex;
                std::map<std::vector<std::uint8_t>, int> vertexIndex;
                for (std::size_t m = 0; m < materials.size(); ++m) {
                    if (!pending[m].shader) continue;
                    Material material;
                    if (!Bind(*pending[m].resolved, *pending[m].shader, code, material, pixelIndex, vertexIndex).empty()) continue;
                    material.name = Lower(LastName(materials[m]));
                    look_.materials[m] = std::move(material);
                }
            }

        private:
            int MaterialByPath(const std::string& path) const {
                if (const auto found = byPath_.find(Lower(path)); found != byPath_.end()) return found->second;
                const auto named = byName_.find(LastName(Lower(path)));
                return named != byName_.end() ? named->second : -1;
            }

            int MaterialAt(std::int32_t index) const {
                if (index > 0 && static_cast<std::size_t>(index) <= package_.exports.size()) return index - 1;
                const auto imported = static_cast<std::size_t>(-(static_cast<std::int64_t>(index) + 1));
                if (index < 0 && imported < package_.imports.size())
                    if (const auto found = byName_.find(package_.imports[imported].name); found != byName_.end()) return found->second;
                return -1;
            }

            // This package's image, or the one the earlier package holds under its path: the game makes no second object of a
            // path it has loaded.
            TextureRef Held(int index) const {
                if (earlierTextures_.empty()) return {index};
                const auto found = earlierTextures_.find(Lower(package_.ObjectPath(package_.exports[static_cast<std::size_t>(index)])));
                return found == earlierTextures_.end() ? TextureRef{index} : TextureRef{found->second, false, true};
            }

            TextureRef TextureAt(std::int32_t index) const {
                if (index > 0 && static_cast<std::size_t>(index) <= package_.exports.size()) return Held(index - 1);
                const auto imported = static_cast<std::size_t>(-(static_cast<std::int64_t>(index) + 1));
                if (index >= 0 || imported >= package_.imports.size()) return {};
                if (const auto found = texturesByName_.find(package_.imports[imported].name); found != texturesByName_.end()) return Held(found->second);
                SharedFiles& shared = Shared();
                std::scoped_lock lock(shared.mutex);
                const auto found = shared.fetchedByPath.find(Objects::PathOf(package_, index));
                return found != shared.fetchedByPath.end() ? TextureRef{found->second, true} : TextureRef{};
            }

            std::string NameOf(TextureRef texture) const {
                if (!texture) return "nothing";
                if (texture.fetched) return "fetched " + std::to_string(texture.index);
                return (texture.earlier ? *earlier_ : package_).exports[static_cast<std::size_t>(texture.index)].name;
            }

            std::optional<StoredImage> ReadImage(TextureRef texture, const Quality::TextureSizing& sizing, std::size_t face = 0, const std::optional<Objects::TextureLod>& sizedBy = std::nullopt) {
                SharedFiles& shared = Shared();
                std::scoped_lock lock(shared.mutex);
                if (texture.fetched) return Decoded(shared.fetched[static_cast<std::size_t>(texture.index)], face, sizing);
                const GamePackage::Package& package = texture.earlier ? *earlier_ : package_;
                const auto data = package.ExportData(static_cast<std::size_t>(texture.index));
                return data ? shared.textures.Read(package, texture.earlier ? earlierName_ : packageName_, package.exports[static_cast<std::size_t>(texture.index)], *data, sizing, sizedBy) : std::nullopt;
            }

            const Resolved& Resolve(int start) {
                const auto [known, added] = resolved_.try_emplace(start);
                Resolved& result = known->second;
                if (!added) return result;
                std::optional<std::string> blendMode;
                std::optional<bool> twoSided, depthFirst;
                int blendOverride = -1;
                int at = start;
                // A lobby instance's own images, for those its match instance's chain can't give.
                std::map<std::string, TextureRef> lobbyImages;
                for (int depth = 0; depth < DeepestChain && at >= 0; ++depth) {
                    const auto& entry = package_.exports[static_cast<std::size_t>(at)];
                    const auto data = package_.ExportData(static_cast<std::size_t>(at));
                    const auto object = data ? Objects::ReadMaterial(package_, entry, *data, package_.ClassName(entry) != "material", materialQuality_) : std::nullopt;
                    if (!object) {
                        result.reason = "its settings could not be read";
                        return result;
                    }
                    // A lobby mesh's instance is lit and faded in for champion select's own lights: it is drawn as the
                    // champion's match instance, as a match lights it. That is the copy the lobby package keeps under its
                    // name without "_lobby", or else its parent; Makoa's is of the master material, whose own switches glow.
                    constexpr std::string_view LobbySuffix = "_lobby";
                    if (depth == 0 && Lower(entry.name).ends_with(LobbySuffix)) {
                        const auto twin = byName_.find(entry.name.substr(0, entry.name.size() - LobbySuffix.size()));
                        if (const int match = twin != byName_.end() ? twin->second : object->parent != 0 ? MaterialAt(object->parent) : -1; match >= 0) {
                            for (const auto& [name, value] : object->textures)
                                if (const auto image = value != 0 ? TextureAt(value) : TextureRef{}) lobbyImages.emplace(name, image);
                            at = match;
                            continue;
                        }
                    }
                    // An instance's empty image is its parent's (MaterialInstanceConstant.GetTextureParameterValue).
                    for (const auto& [name, value] : object->textures)
                        if (value != 0) result.textures.try_emplace(name, TextureAt(value));
                    if (package_.ClassName(entry) == "materialinstancetimevarying") {
                        const auto curves = MaterialCurves::Read(package_, entry, *data);
                        const auto take = [&result](const std::vector<MaterialCurves::Parameter>& parameters, const auto& nearer) {
                            for (const auto& parameter : parameters)
                                if (parameter.active && !parameter.keys.empty() && !nearer.contains(parameter.name)) result.aging.push_back(parameter);
                        };
                        take(curves.scalars, result.values.scalars);
                        take(curves.vectors, result.values.vectors);
                        take(curves.colors, result.values.vectors);
                    }
                    for (const auto& [name, value] : object->scalars)
                        result.values.scalars.try_emplace(name, value);
                    for (const auto& [name, value] : object->vectors)
                        result.values.vectors.try_emplace(name, value);
                    for (const auto& state : object->states)
                        if (!StateOf(result.states, state.name)) result.states.push_back(state);
                    if (!blendMode && !object->blendMode.empty()) blendMode = object->blendMode;
                    if (!twoSided) twoSided = object->twoSided;
                    if (!depthFirst) depthFirst = object->depthFirst;
                    result.mixesItself |= object->mixesItself;
                    if (!result.shaders && object->hasResource) {
                        if (const auto map = maps_.find(object->permutation); map != maps_.end()) {
                            result.shaders = &map->second;
                            result.usesSceneColor = object->usesSceneColor;
                            result.usesSceneDepth = object->usesSceneDepth;
                            blendOverride = object->blendOverride;
                            for (const std::int32_t index : object->uniformTextures)
                                result.uniformTextures.push_back(TextureAt(index));
                        }
                    }
                    if (object->parent == 0) break;
                    at = MaterialAt(object->parent);
                }
                for (auto& [name, image] : lobbyImages)
                    if (auto& kept = result.textures[name]; !kept) kept = image;
                constexpr int SoftMasked = 6; // In EBlendMode.
                result.blend = BlendOf(blendMode.value_or(std::string()), blendOverride);
                result.softMasked = blendOverride >= 0 ? blendOverride == SoftMasked : blendMode == "blend_softmasked";
                result.twoSided = twoSided.value_or(false);
                result.depthFirst = depthFirst.value_or(false);
                if (!result.shaders) result.reason = "no compiled shaders for it in its package";
                return result;
            }

            int TextureIndex(TextureRef texture) {
                const auto [known, added] = textureIndex_.try_emplace(texture, -1);
                if (!added) return known->second;
                auto image = ReadImage(texture, sizing_);
                if (!image) return -1;
                known->second = static_cast<int>(look_.textures.size());
                look_.textures.push_back(std::move(*image));
                return known->second;
            }

            int CubeIndex(TextureRef texture) {
                const auto [known, added] = cubeIndex_.try_emplace(texture, -1);
                if (!added) return known->second;
                std::optional<Objects::CubeFaces> faces;
                if (texture.fetched) {
                    std::scoped_lock lock(Shared().mutex);
                    if (const auto& kept = Shared().fetched[static_cast<std::size_t>(texture.index)].cube) {
                        known->second = static_cast<int>(look_.cubes.size());
                        look_.cubes.push_back(kept);
                        return known->second;
                    }
                } else {
                    const auto data = package_.ExportData(static_cast<std::size_t>(texture.index));
                    if (data) faces = Objects::ReadCubeFaces(package_, package_.exports[static_cast<std::size_t>(texture.index)], *data);
                    if (!faces) return -1;
                }
                auto cube = std::make_shared<std::array<StoredImage, 6>>();
                const Quality::TextureSizing faceSizing{sizing_.groups ? sizing_.largest : CubeFaceSize, sizing_.groups};
                for (std::size_t face = 0; face < cube->size(); ++face) {
                    auto image = texture.fetched ? ReadImage(texture, faceSizing, face) : std::nullopt;
                    if (!texture.fetched)
                        if (const TextureRef faceRef = TextureAt(faces->faces[face])) image = ReadImage(faceRef, faceSizing, 0, faces->lod);
                    if (!image) return -1;
                    (*cube)[face] = std::move(*image);
                    const StoredImage& first = (*cube)[0];
                    if ((*cube)[face].width != first.width || (*cube)[face].height != first.height || (*cube)[face].format != first.format || (*cube)[face].levels.size() != first.levels.size()) return -1;
                }
                if (texture.fetched) {
                    std::scoped_lock lock(Shared().mutex);
                    auto& fetched = Shared().fetched[static_cast<std::size_t>(texture.index)];
                    fetched.cube = cube;
                    fetched.decoded = {};
                }
                known->second = static_cast<int>(look_.cubes.size());
                look_.cubes.push_back(std::move(cube));
                return known->second;
            }

            // Empty on success, or why the game's shader can't be used for this material.
            std::string Bind(const Resolved& resolved, const Shaders::PixelShader& shader, const std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash>& code, Material& material, std::unordered_map<Shaders::Guid, int, Shaders::GuidHash>& pixelIndex, std::map<std::vector<std::uint8_t>, int>& vertexIndex) {
                const Shaders::UniformTable& table = *resolved.shaders->table;
                const auto found = code.find(shader.guid);
                if (found == code.end()) return "its compiled code was not found";
                const auto declared = Shaders::ReadDeclarations(found->second);
                if (!declared) return "its compiled code could not be read";
                if (declared->constantBuffers & ~BufferSlots) return "it reads constant buffers the view doesn't fill";
                if (shader.objectBoundsBase) return "it reads its placement's bounds";

                // What the cache says is bound has to be what the code declares, or the guess about the layout was wrong.
                std::uint32_t bound2d = 0, boundCube = 0;
                for (const auto& texture : shader.textures) {
                    if (texture.base >= 32 || texture.count != 1 || texture.extra >= 32 || texture.expression >= table.textures.size()) return "its texture slots don't add up";
                    bound2d |= 1u << texture.base;
                }
                for (const auto& cube : shader.cubes) {
                    if (cube.base >= 32 || cube.count != 1 || cube.extra >= 32 || cube.expression >= table.cubes.size()) return "its reflection slots don't add up";
                    boundCube |= 1u << cube.base;
                }
                // A see-through material may read the frame behind it, in the slot effects' shaders read the frame's depth in:
                // its depth for soft edges, or its colour, as Androxus's dragon fades into what is behind it.
                const bool seeThrough = resolved.blend >= Blend::Translucent;
                const bool readsFrame = seeThrough && declared->textures2d == (bound2d | FrameDepthSlot) && !(bound2d & FrameDepthSlot);
                material.readsSceneColor = readsFrame && resolved.usesSceneColor && !resolved.usesSceneDepth;
                material.readsFrameDepth = readsFrame && !material.readsSceneColor;
                material.mixesItself = material.readsSceneColor && resolved.mixesItself;
                if ((bound2d != declared->textures2d && !readsFrame) || boundCube != declared->texturesCube) return "its declared textures aren't its table's";
                for (std::size_t i = 1; i < declared->inputs.size(); ++i)
                    if (declared->inputs[i].reg == declared->inputs[i - 1].reg) return "its inputs share a register";

                const std::uint32_t registers = declared->buffer0Registers;
                const auto registerOf = [registers](std::uint16_t base) -> std::optional<std::uint32_t> {
                    if (base % 16 || base / 16u >= registers) return std::nullopt;
                    return base / 16u;
                };
                material.constants.assign(registers, {});
                if (shader.lit) {
                    const auto lightColor = registerOf(shader.lightColorBase);
                    if (!lightColor) return "its light's constants don't add up";
                    material.lightColorRegister = *lightColor;
                }
                material.skyLight = shader.lit && shader.upperSkyBase;
                if (material.skyLight) {
                    const auto upper = registerOf(shader.upperSkyBase), lower = registerOf(shader.lowerSkyBase), ambient = registerOf(shader.ambientBase);
                    if (!upper || !lower || !ambient) return "its sky light's constants don't add up";
                    material.upperSkyRegister = *upper;
                    material.lowerSkyRegister = *lower;
                    // The sky light counts whole, as it does for a character's base pass, with no ambient colour.
                    material.constants[*ambient] = {0, 0, 0, 1};
                } else if (shader.lit) {
                    const auto harmonics = registerOf(shader.harmonicsBase);
                    if (!harmonics || *harmonics + 7 > registers) return "its light's constants don't add up";
                    material.harmonicsRegister = *harmonics;
                }
                material.lit = shader.lit;
                material.blend = resolved.blend;
                material.softMasked = resolved.softMasked;
                material.twoSided = resolved.twoSided;
                material.depthFirst = resolved.depthFirst;
                material.aging = resolved.aging;
                material.states = resolved.states;
                for (const auto& vector : shader.vectors) {
                    const auto reg = registerOf(vector.base);
                    if (!reg || vector.expression >= table.vectors.size()) return "its constants don't add up";
                    const int root = table.vectors[vector.expression];
                    material.constants[*reg] = Shaders::Evaluate(table, root, resolved.values);
                    if (const std::uint32_t reads = ParametersOf(table, root, material.parameters)) material.driven.push_back({*reg, -1, root, reads});
                    if (Shaders::ReadsTime(table, root)) material.timed.push_back({*reg, -1, root});
                }
                for (const auto& scalars : shader.scalars) {
                    const auto reg = registerOf(scalars.base);
                    if (!reg || scalars.expression * std::size_t{4} >= table.scalars.size()) return "its constants don't add up";
                    for (std::size_t k = 0; k < 4; ++k) {
                        const std::size_t index = scalars.expression * std::size_t{4} + k;
                        if (index >= table.scalars.size()) continue;
                        const int root = table.scalars[index];
                        material.constants[*reg][k] = Shaders::Evaluate(table, root, resolved.values)[0];
                        if (const std::uint32_t reads = ParametersOf(table, root, material.parameters)) material.driven.push_back({*reg, static_cast<int>(k), root, reads});
                        if (Shaders::ReadsTime(table, root)) material.timed.push_back({*reg, static_cast<int>(k), root});
                    }
                }
                if (!material.driven.empty() || !material.timed.empty()) {
                    auto& kept = tables_[resolved.shaders];
                    if (!kept) kept = std::make_shared<const Shaders::UniformTable>(table);
                    material.table = kept;
                    material.values = std::make_shared<const Shaders::ParameterValues>(resolved.values);
                }

                const auto targetOf = [&table, &resolved](int root) {
                    TextureRef target;
                    if (root < 0 || static_cast<std::size_t>(root) >= table.nodes.size()) return target;
                    const Shaders::Expression& node = table.nodes[static_cast<std::size_t>(root)];
                    if (node.kind == Shaders::Expression::Kind::TextureParameter)
                        if (const auto parameter = resolved.textures.find(node.name); parameter != resolved.textures.end()) target = parameter->second;
                    if (!target && node.number >= 0 && static_cast<std::size_t>(node.number) < resolved.uniformTextures.size()) target = resolved.uniformTextures[static_cast<std::size_t>(node.number)];
                    return target;
                };
                for (const auto& texture : shader.textures) {
                    const TextureRef target = targetOf(table.textures[texture.expression]);
                    const int image = target ? TextureIndex(target) : -1;
                    if (image < 0) return "its image " + NameOf(target) + " could not be read";
                    const Shaders::Expression& node = table.nodes[static_cast<std::size_t>(table.textures[texture.expression])];
                    material.textures.push_back({static_cast<std::uint8_t>(texture.base), static_cast<std::uint8_t>(texture.extra), image, node.kind == Shaders::Expression::Kind::TextureParameter ? Lower(node.name) : std::string()});
                }
                for (const auto& cube : shader.cubes) {
                    const TextureRef target = targetOf(table.cubes[cube.expression]);
                    const int image = target ? CubeIndex(target) : -1;
                    if (image < 0) return "its reflection " + NameOf(target) + " could not be read";
                    material.cubes.push_back({static_cast<std::uint8_t>(cube.base), static_cast<std::uint8_t>(cube.extra), image});
                }
                material.samplers = declared->samplers;

                for (const auto& input : declared->inputs)
                    if (!VertexOutput(input, shader.lit, seeThrough)) return "it reads " + input.semantic + std::to_string(input.index) + ", which the view's skinning doesn't give";
                auto vertex = VertexShaderFor(declared->inputs, shader.lit, seeThrough);
                if (!vertex) return "its vertex shader could not be made";
                const auto [vertexAt, newVertex] = vertexIndex.try_emplace(*vertex, static_cast<int>(look_.vertexShaders.size()));
                if (newVertex) look_.vertexShaders.push_back(std::move(*vertex));
                material.vertexShader = vertexAt->second;
                const auto [pixelAt, newPixel] = pixelIndex.try_emplace(shader.guid, static_cast<int>(look_.pixelShaders.size()));
                if (newPixel) look_.pixelShaders.push_back(found->second);
                material.pixelShader = pixelAt->second;
                return {};
            }

            std::shared_ptr<const GamePackage::Package> opened_;
            const GamePackage::Package& package_;
            std::string packageName_;
            std::shared_ptr<const GamePackage::Package> earlier_;
            std::string earlierName_;
            std::unordered_map<std::string, int> earlierTextures_; // By lowercase path; empty with no earlier package.
            Quality::TextureSizing sizing_;
            int materialQuality_ = 0;
            bool skyLight_ = false;
            Look& look_;
            Shaders::MaterialMaps maps_;
            std::unordered_map<std::string, int> byPath_, byName_, texturesByName_;
            std::map<int, Resolved> resolved_;
            std::map<TextureRef, int> textureIndex_, cubeIndex_;
            std::map<const Shaders::MaterialMap*, std::shared_ptr<const Shaders::UniformTable>> tables_;
        };
    } // namespace

    std::string_view SettingName(std::string_view name) {
        static std::mutex mutex;
        static std::set<std::string, std::less<>> names;
        std::scoped_lock lock(mutex);
        const auto known = names.find(name);
        return known != names.end() ? *known : *names.emplace(name).first;
    }

    void AddState(const Look& look, std::string_view name, std::vector<Setting>& settings) {
        for (std::size_t section = 0; section < look.materials.size() && section < 32; ++section) {
            const Objects::MaterialState* state = StateOf(look.materials[section].states, name);
            if (!state) continue;
            const std::uint32_t only = 1u << section;
            for (const auto& [parameter, value] : state->scalars)
                settings.push_back({SettingName(parameter), {value, value, value, value}, only});
            for (const auto& [parameter, value] : state->vectors)
                settings.push_back({SettingName(parameter), value, only});
        }
    }

    void Apply(const Material& material, std::size_t section, std::span<const Setting> settings, float time, std::span<std::array<float, 4>> constants) {
        if (material.timed.empty() && (material.driven.empty() || settings.empty())) return;
        Shaders::ParameterValues set;
        set.time = time;
        set.under = material.values.get();
        std::uint32_t touched = 0;
        for (const Setting& setting : settings) {
            if (setting.sections != Setting::Everywhere && (section >= 32 || !(setting.sections & 1u << section))) continue;
            for (std::size_t at = 0; at < material.parameters.size(); ++at) {
                const std::string& name = material.parameters[at];
                if (!SameName(name, setting.name)) continue;
                touched |= 1u << at;
                set.scalars[name] = setting.value[0];
                set.vectors[name] = setting.value;
            }
        }
        for (const auto& driven : material.driven) {
            if (!(driven.reads & touched) || driven.reg >= constants.size()) continue;
            const auto value = Shaders::Evaluate(*material.table, driven.root, set);
            if (driven.component < 0)
                constants[driven.reg] = value;
            else
                constants[driven.reg][static_cast<std::size_t>(driven.component)] = value[0];
        }
        if (!material.timed.empty()) Shaders::Rewrite(*material.table, material.timed, set, constants);
    }

    void Fetch(const GameFiles::Call& call, const std::filesystem::path& package, std::span<const std::string> materials, int materialQuality) {
        std::map<std::string, bool> imported;
        try {
            Look unused;
            imported = Loader(package, {}, materialQuality, unused, false).Imported(materials);
        } catch (const std::exception&) {
            return;
        }

        SharedFiles& shared = Shared();
        {
            std::scoped_lock lock(shared.mutex);
            std::erase_if(imported, [&shared](const auto& entry) { return shared.fetchedByPath.contains(entry.first); });
        }
        if (imported.empty()) return;
        std::vector<std::string> opened;
        std::vector<std::pair<std::string, SharedFiles::Fetched>> fetched;
        for (const auto& [path, cube] : imported) {
            SharedFiles::Fetched entry;
            for (const wchar_t* file : LoadedPackages) {
                const std::string where = GameFiles::Utf8(Runtime::CookedFolder() / file);
                // A cube's faces are its own objects, named as the engine names them.
                for (int face = 0; face < (cube ? 6 : 1); ++face) {
                    auto reply = call("texture.preview", {{"path", where}, {"object", cube ? path + ".cubemapface" + std::to_string(face) : path}});
                    if (std::find(opened.begin(), opened.end(), where) == opened.end()) opened.push_back(where);
                    if (!reply.error.empty() || reply.payloads.empty()) break;
                    entry.pngs.push_back(std::move(reply.payloads[0]));
                }
                if (entry.pngs.size() == (cube ? 6u : 1u)) break;
                entry.pngs.clear();
            }
            fetched.emplace_back(path, std::move(entry));
        }
        for (const std::string& where : opened)
            call("package.close", {{"path", where}});
        std::scoped_lock lock(shared.mutex);
        for (auto& [path, entry] : fetched) {
            if (shared.fetchedByPath.contains(path)) continue;
            shared.fetchedByPath.emplace(path, static_cast<int>(shared.fetched.size()));
            shared.fetched.push_back(std::move(entry));
        }
    }

    GameShaders::ParameterValues ValuesOf(const std::filesystem::path& package, const std::string& material) {
        try {
            Look unused;
            return Loader(package, {}, 0, unused, false).ValuesOf(material);
        } catch (const std::exception&) {
            return {};
        }
    }

    std::shared_ptr<Look> Read(const std::filesystem::path& package, std::span<const std::string> materials, const Quality::TextureSizing& sizing, int materialQuality, bool skyLight, const std::filesystem::path& loadedEarlier) {
        auto look = std::make_shared<Look>();
        look->materials.resize(materials.size());
        try {
            Loader(package, sizing, materialQuality, *look, true, skyLight, loadedEarlier).ReadAll(materials);
        } catch (const std::exception&) {
            *look = {};
            look->materials.resize(materials.size());
        }
        return look;
    }
} // namespace MatchLedger::ChampionLook
