#include "Assets/MatchLedgerChampionAssetsInternal.h"

#ifdef _WIN32
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "Support/MatchLedgerGlb.h"

namespace MatchLedger::ChampionAssets::Detail {

#ifdef _WIN32
    using Microsoft::WRL::ComPtr;
#endif

    // An image the files give apart from the mesh's own. Throws when images can't be decoded on this thread.
    Image DecodeGiven(std::span<const std::uint8_t> encoded) {
#ifdef _WIN32
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) throw std::runtime_error("codecs");
        return DecodeImage(factory.Get(), encoded.data(), encoded.size());
#else
        return DecodeImage(encoded.data(), encoded.size());
#endif
    }

    struct EffectMesh {
        Found mesh;
        std::vector<std::uint8_t> image; // The emitter's material's colour, encoded. Empty for the mesh's own.
    };

    // Every object reference of a name anywhere inside, in order.
    void FindReferences(const Json& value, std::string_view name, std::vector<std::string>& found) {
        if (value.is_object()) {
            const auto named = value.find("name");
            if (named != value.end() && named->is_string() && named->get_ref<const std::string&>() == name)
                if (const auto inner = value.find("value"); inner != value.end() && inner->is_object() && inner->contains("v") && inner->at("v").is_object() && inner->at("v").contains("path")) found.push_back(inner->at("v").at("path").get<std::string>());
            for (const auto& [key, child] : value.items())
                FindReferences(child, name, found);
        } else if (value.is_array()) {
            for (const auto& child : value)
                FindReferences(child, name, found);
        }
    }

    std::optional<EffectMesh> SolidEffectMesh(const Json& system, const std::vector<std::vector<std::uint8_t>>& payloads) {
        const Json materials = system.value("materials", Json::object()), meshes = system.value("meshes", Json::object());
        std::optional<EffectMesh> generic;
        for (const auto& emitter : system.value("emitters", Json::array())) {
            std::vector<std::string> meshNames, materialNames;
            FindReferences(emitter, "mesh", meshNames);
            FindReferences(emitter, "material", materialNames);
            if (meshNames.empty() || materialNames.empty()) continue;
            const auto material = materials.find(materialNames.front());
            const auto where = meshes.find(meshNames.front());
            if (material == materials.end() || where == meshes.end()) continue;
            const Json blend = material->value("blendMode", Json());
            if (!blend.is_null() && blend != "blend_opaque" && blend != "blend_masked") continue;
            EffectMesh found{{where->value("path", std::string()), where->value("index", -1)}, {}};
            if (found.mesh.package.empty() || found.mesh.index < 0) continue;
            if (const auto png = material->find("png"); png != material->end() && png->is_object() && png->contains("$bin")) {
                const auto bin = png->at("$bin").get<std::size_t>();
                if (bin < payloads.size()) found.image = payloads[bin];
            }
            if (!meshNames.front().starts_with("fx_gen_meshes.")) return found;
            if (!generic) generic = std::move(found);
        }
        return generic;
    }

    std::optional<ProjectileFiles> ReadProjectileFiles(const Call& call, int projectileId, int wornAssembly) {
        constexpr int TextureSize = 128;
        OpenTables(call);
        const Json projectile = RowOf(call, "DATA_SET_PROJECTILES", "DEVICE_PROJECTILE_ID", projectileId);
        if (!projectile.is_object()) return std::nullopt;
        const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", wornAssembly ? wornAssembly : IntOf(projectile, "ASM_ID"));
        if (!assembly.is_object()) return std::nullopt;
        ProjectileFiles files;
        files.scale = FloatOf(projectile, "DRAW_SCALE", 1);
        std::optional<Found> mesh;
        const Json own = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(assembly, "MESH_RES_ID"));
        const std::string ownName = own.is_object() ? TextOf(own, "NAME") : std::string();
        if (!ownName.empty() && Lower(ownName).find("invisible") == std::string::npos) {
            mesh = FindObject(call, ownName, "StaticMesh");
            if (!mesh) mesh = FindObject(call, ownName, "SkeletalMesh");
            files.scale *= FloatOf(assembly, "SCALE", 1);
            files.ownMesh = mesh.has_value();
            if (files.ownMesh) {
                files.scale *= ReadTreeScale(call, IntOf(assembly, "ANIM_TREE_RES_ID"));
                files.turn = ReadProjectileTurn(call, assembly);
            }
        }

        const Json effects = assembly.contains("DATA_SET_ASM_MESH_FXS") && assembly.at("DATA_SET_ASM_MESH_FXS").is_array() ? assembly.at("DATA_SET_ASM_MESH_FXS") : Json::array();
        for (const auto& effect : mesh ? Json::array() : effects) {
            const Json group = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(effect, "DISPLAY_GROUP_RES_ID"));
            if (!group.is_object() || TextOf(group, "NAME") != "AlwaysOn" || !IntOf(effect, "FX_ID")) continue;
            const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", IntOf(effect, "FX_ID"));
            for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                const auto found = FindResource(call, IntOf(system, "PSC_TEMPLATE_RES_ID"), "ParticleSystem");
                if (!found) continue;
                auto reply = call("particle.system", {{"path", found->package}, {"index", found->index}, {"lods", 1}});
                call("package.close", {{"path", found->package}});
                if (!reply.error.empty()) continue;
                if (auto solid = SolidEffectMesh(reply.result, reply.payloads)) {
                    mesh = solid->mesh;
                    files.image = std::move(solid->image);
                    break;
                }
            }
            if (mesh) break;
        }
        if (!mesh) return std::nullopt;
        auto reply = call("mesh.preview", {{"path", mesh->package}, {"index", mesh->index}, {"lod", 0}, {"textures", files.image.empty()}, {"textureSize", TextureSize}, {"skin", false}});
        call("package.close", {{"path", mesh->package}});
        if (!reply.error.empty() || reply.payloads.empty()) return std::nullopt;
        files.mesh = std::move(reply.payloads[0]);
        return files;
    }

    // As the file has it, unscaled, with its own image when the files give none.
    std::shared_ptr<ProjectileMesh> PropGeometry(ProjectileFiles& files) {
        const Glb::File glb = Glb::Open(std::move(files.mesh));
        const auto& root = glb.root;
        auto mesh = std::make_shared<ProjectileMesh>();
        if (!files.image.empty()) {
            if (auto image = DecodeGiven(files.image); !image.mips.empty()) mesh->images.push_back(std::move(image));
        }

        Glb::MaterialImages images(glb, mesh->images);
        constexpr int ComponentUnsignedShort = 5123;
        for (const auto& gltfMesh : root.at("meshes"))
            for (const auto& primitive : gltfMesh.at("primitives")) {
                const auto& attributes = primitive.at("attributes");
                const auto positions = glb.Accessor(attributes.at("POSITION").get<int>(), 12);
                const auto normals = attributes.contains("NORMAL") ? glb.Accessor(attributes.at("NORMAL").get<int>(), 12) : Glb::Slice{};
                const auto uvs = attributes.contains("TEXCOORD_0") ? glb.Accessor(attributes.at("TEXCOORD_0").get<int>(), 8) : Glb::Slice{};
                // Its own material's colour only when the effect gave none.
                if (files.image.empty() && mesh->images.empty()) images.Of(primitive.value("material", -1));
                const auto first = static_cast<std::uint32_t>(mesh->vertices.size());
                for (std::size_t i = 0; i < positions.count; ++i) {
                    MapScene::Vertex vertex{};
                    std::memcpy(vertex.position, positions.data + i * positions.stride, 12);
                    float normal[3] = {0, 1, 0};
                    if (i < normals.count) std::memcpy(normal, normals.data + i * normals.stride, 12);
                    for (int axis = 0; axis < 3; ++axis)
                        vertex.normal[axis] = static_cast<std::int8_t>(std::lround(std::clamp(normal[axis], -1.0f, 1.0f) * 127));
                    if (i < uvs.count) std::memcpy(vertex.uv, uvs.data + i * uvs.stride, 8);
                    mesh->vertices.push_back(vertex);
                }
                const int indexAccessor = primitive.at("indices").get<int>();
                const std::size_t indexSize = root.at("accessors").at(indexAccessor).at("componentType").get<int>() == ComponentUnsignedShort ? 2 : 4;
                const auto indices = glb.Accessor(indexAccessor, indexSize);
                for (std::size_t i = 0; i < indices.count; ++i) {
                    std::uint32_t value = 0;
                    std::memcpy(&value, indices.data + i * indices.stride, indexSize);
                    if (value >= positions.count) throw std::runtime_error("index");
                    mesh->indices.push_back(first + value);
                }
            }
        if (mesh->indices.empty()) throw std::runtime_error("empty");
        mesh->images.resize((std::min)(mesh->images.size(), std::size_t{1}));
        return mesh;
    }

    // Turned so that its longest side runs along +X, as a projectile flies, and centred on its middle.
    std::shared_ptr<const ProjectileMesh> BakeProjectile(ProjectileFiles files) {
        auto mesh = PropGeometry(files);
        float low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
        for (const auto& vertex : mesh->vertices)
            for (int axis = 0; axis < 3; ++axis) {
                low[axis] = (std::min)(low[axis], vertex.position[axis]);
                high[axis] = (std::max)(high[axis], vertex.position[axis]);
            }
        int longest = 0;
        for (int axis = 1; axis < 3; ++axis)
            if (high[axis] - low[axis] > high[longest] - low[longest]) longest = axis;
        // A turn that keeps the axes right-handed: the longest goes to X and the others follow in order. One that turns as it
        // flies has its broad face in the plane it turns in: up (Y) for end over end, the side (Z) for flat.
        int order[3] = {longest, (longest + 1) % 3, (longest + 2) % 3};
        float flip = 1;
        if (files.turn.seconds > 0) {
            const bool firstBroader = high[order[1]] - low[order[1]] >= high[order[2]] - low[order[2]];
            if (firstBroader == files.turn.flat) {
                std::swap(order[1], order[2]);
                flip = -1; // Swapping two axes mirrors; turning one round keeps it a turn.
            }
        }

        float radius = 0;
        for (auto& vertex : mesh->vertices) {
            float position[3], normal[3];
            for (int axis = 0; axis < 3; ++axis) {
                const float sign = axis == 2 ? flip : 1;
                position[axis] = sign * (vertex.position[order[axis]] - (low[order[axis]] + high[order[axis]]) / 2) * files.scale;
                normal[axis] = sign * vertex.normal[order[axis]];
            }
            for (int axis = 0; axis < 3; ++axis) {
                vertex.position[axis] = position[axis];
                vertex.normal[axis] = static_cast<std::int8_t>(normal[axis]);
            }
            radius = (std::max)(radius, std::sqrt(position[0] * position[0] + position[1] * position[1] + position[2] * position[2]));
        }

        mesh->radius = radius;
        mesh->ownMesh = files.ownMesh;
        mesh->turnSeconds = files.turn.seconds;
        mesh->turnsFlat = files.turn.flat;
        return mesh;
    }

    // A deployable's or pet's meshes as the tool gives them, with which of them the game draws see-through.

    bool NamesNoMesh(const std::string& name) {
        const auto lower = Lower(name);
        return lower.empty() || lower.find("_gen_invisible") != std::string::npos || lower.find("pseudomesh") != std::string::npos;
    }

    bool InvisibleMaterial(const Json& root) {
        for (const auto& material : root.value("materials", Json::array())) {
            const auto name = Lower(material.value("name", std::string()));
            if (name.find("invis") == std::string::npos && name.find("collision") == std::string::npos) return false;
        }
        return true;
    }

    // Whether a material draws solid (opaque or masked), from its BlendMode, an instance taking its parent's. Opaque is the default.
    bool SolidMaterial(const Call& call, std::string name) {
        constexpr int LongestChain = 8;
        for (int step = 0; step < LongestChain && !name.empty(); ++step) {
            auto found = FindObject(call, name, "MaterialInstanceConstant");
            const bool instance = found.has_value();
            if (!found) found = FindObject(call, name, "Material");
            if (!found) return true;
            const Json object = ObjectAt(call, found->package, found->index);
            call("package.close", {{"path", found->package}});
            if (const auto blend = Property(object, "blendmode"); blend && blend->contains("v")) return blend->at("v") == "blend_opaque" || blend->at("v") == "blend_masked";
            const auto parent = Property(object, "parent");
            if (!instance || !parent || !parent->contains("v") || !parent->at("v").is_object()) return true;
            name = parent->at("v").value("path", std::string());
        }
        return true;
    }

    // A mesh every one of whose materials draws see-through, as the game's effect surfaces do.
    bool SeeThroughMesh(const Call& call, const Json& root) {
        const Json materials = root.value("materials", Json::array());
        return !materials.empty() && std::none_of(materials.begin(), materials.end(), [&call](const Json& material) { return SolidMaterial(call, material.value("name", std::string())); });
    }

    std::optional<Found> FindAnyMesh(const Call& call, const std::string& name) {
        auto mesh = FindObject(call, name, "StaticMesh");
        return mesh ? mesh : FindObject(call, name, "SkeletalMesh");
    }

    // In the mesh's own pose and space, as its component places it, so a recorded mesh place puts it where the game did.
    std::vector<std::uint8_t> ReadPieceMesh(const Call& call, const Found& mesh, bool textures) {
        auto reply = call("mesh.preview", {{"path", mesh.package}, {"index", mesh.index}, {"lod", 0}, {"textures", textures}, {"textureSize", TextureSize}, {"skin", false}});
        call("package.close", {{"path", mesh.package}});
        if (!reply.error.empty() || reply.payloads.empty()) return {};
        return std::move(reply.payloads[0]);
    }

    std::optional<ProjectileFiles> ReadChainFiles(const Call& call, int assembly) {
        OpenTables(call);
        const Json row = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", assembly);
        if (!row.is_object()) return std::nullopt;
        const Json resource = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(row, "MESH_RES_ID"));
        const auto mesh = resource.is_object() && !NamesNoMesh(TextOf(resource, "NAME")) ? FindAnyMesh(call, TextOf(resource, "NAME")) : std::nullopt;
        if (!mesh) return std::nullopt;
        ProjectileFiles files;
        files.scale = FloatOf(row, "SCALE", 1);
        files.mesh = ReadPieceMesh(call, *mesh, true);
        if (files.mesh.empty()) return std::nullopt;
        return files;
    }

    // The chain's far end, at its skeleton's root, stays at the origin, and the chain turns to run along +X in its bind pose.
    // Triangles go in order of how far along it they reach, so that a shorter chain is a leading run of them, as the game's
    // TgSkelCon_HookChain shrinks the links past its owner to nothing.
    std::shared_ptr<const ProjectileMesh> BakeChain(ProjectileFiles files) {
        auto mesh = PropGeometry(files);
        float low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
        for (const auto& vertex : mesh->vertices)
            for (int axis = 0; axis < 3; ++axis) {
                low[axis] = (std::min)(low[axis], vertex.position[axis]);
                high[axis] = (std::max)(high[axis], vertex.position[axis]);
            }
        int longest = 0;
        for (int axis = 1; axis < 3; ++axis)
            if (high[axis] - low[axis] > high[longest] - low[longest]) longest = axis;
        // Turning the long way round flips a second axis too, which keeps the axes right-handed.
        const float sign = high[longest] >= -low[longest] ? 1.0f : -1.0f;
        const int order[3] = {longest, (longest + 1) % 3, (longest + 2) % 3};
        const float signs[3] = {sign, sign, 1};
        float radius = 0;
        for (auto& vertex : mesh->vertices) {
            float position[3], normal[3];
            for (int axis = 0; axis < 3; ++axis) {
                position[axis] = vertex.position[order[axis]] * signs[axis] * files.scale;
                normal[axis] = vertex.normal[order[axis]] * signs[axis];
            }
            for (int axis = 0; axis < 3; ++axis) {
                vertex.position[axis] = position[axis];
                vertex.normal[axis] = static_cast<std::int8_t>(normal[axis]);
            }
            radius = (std::max)(radius, std::sqrt(position[0] * position[0] + position[1] * position[1] + position[2] * position[2]));
        }

        mesh->radius = radius;
        std::vector<std::pair<float, std::size_t>> triangles(mesh->indices.size() / 3);
        for (std::size_t triangle = 0; triangle < triangles.size(); ++triangle) {
            float reach = -1e30f;
            for (std::size_t corner = 0; corner < 3; ++corner)
                reach = (std::max)(reach, mesh->vertices[mesh->indices[triangle * 3 + corner]].position[0]);
            triangles[triangle] = {reach, triangle};
        }

        std::stable_sort(triangles.begin(), triangles.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<std::uint32_t> indices;
        indices.reserve(mesh->indices.size());
        mesh->reach.reserve(triangles.size());
        for (const auto& [reach, triangle] : triangles) {
            for (std::size_t corner = 0; corner < 3; ++corner)
                indices.push_back(mesh->indices[triangle * 3 + corner]);
            mesh->reach.push_back(reach);
        }

        mesh->indices = std::move(indices);
        return mesh;
    }

    std::string EffectGroupName(const Call& call, const Json& effect) {
        const Json group = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(effect, "DISPLAY_GROUP_RES_ID"));
        return group.is_object() ? Lower(TextOf(group, "NAME")) : std::string();
    }

    // The particle systems of an assembly's rows in one display group (lowercase), as a skin swaps them, at the assembly's scale.
    std::vector<Effects::Placed> GroupSystems(const Call& call, const Json& assembly, std::string_view group, const std::map<int, int>& swaps) {
        std::vector<Effects::Placed> systems;
        const float scale = FloatOf(assembly, "SCALE", 1);
        for (const auto& effect : assembly.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
            if (!IntOf(effect, "FX_ID") || EffectGroupName(call, effect) != group) continue;
            const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
            for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                const Json resource = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(system, "PSC_TEMPLATE_RES_ID"));
                const std::string name = resource.is_object() ? TextOf(resource, "NAME") : std::string();
                if (!name.empty() && Lower(name) != "none") systems.push_back({Effects::Intern(name), FloatOf(system, "SCALE", 1) * scale});
            }
        }
        return systems;
    }

    // The display groups a deployable shows while it stands, lowercase. Fernando's shield turns its own on natively (FernandoAegis,
    // Generic2, Generic3, one effect in all three), so a shield without the usual groups shows its first group.
    const std::set<std::string> UsualAliveGroups{"alwayson", "onwhendeployed", "whilealive"};
    std::set<std::string> AliveGroupsOf(const Call& call, const Json& assembly, bool shield) {
        std::set<std::string> alive;
        std::string first;
        for (const auto& effect : assembly.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
            if (!IntOf(effect, "FX_ID")) continue;
            const std::string name = EffectGroupName(call, effect);
            if (UsualAliveGroups.contains(name)) alive.insert(name);
            if (first.empty()) first = name;
        }
        if (alive.empty() && shield && !first.empty()) alive.insert(first);
        return alive;
    }

    // The first effect mesh of what a deployable shows while alive that isn't one of the game's generic shapes, which are glows:
    // a solid one for a body, a see-through one for a barrier. A see-through copy of the body's own mesh is an outline around
    // it, as Betty's bomb bag's, and no barrier.
    void ReadEffectMeshes(const Call& call, const Json& assembly, const std::set<std::string>& aliveGroups, PieceFiles& files, bool wantBody, bool wantBarrier) {
        const Json effects = assembly.contains("DATA_SET_ASM_MESH_FXS") && assembly.at("DATA_SET_ASM_MESH_FXS").is_array() ? assembly.at("DATA_SET_ASM_MESH_FXS") : Json::array();
        std::string bodyMesh, barrierMesh;
        for (const auto& effect : effects) {
            if (!wantBody && !wantBarrier) return;
            if (!IntOf(effect, "FX_ID") || !aliveGroups.contains(EffectGroupName(call, effect))) continue;
            const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", IntOf(effect, "FX_ID"));
            for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                const auto found = FindResource(call, IntOf(system, "PSC_TEMPLATE_RES_ID"), "ParticleSystem");
                if (!found) continue;
                auto reply = call("particle.system", {{"path", found->package}, {"index", found->index}, {"lods", 1}});
                call("package.close", {{"path", found->package}});
                if (!reply.error.empty()) continue;
                const Json materials = reply.result.value("materials", Json::object()), meshes = reply.result.value("meshes", Json::object());
                for (const auto& emitter : reply.result.value("emitters", Json::array())) {
                    std::vector<std::string> meshNames, materialNames;
                    FindReferences(emitter, "mesh", meshNames);
                    FindReferences(emitter, "material", materialNames);
                    if (meshNames.empty() || meshNames.front().starts_with("fx_gen_meshes.")) continue;
                    const auto where = meshes.find(meshNames.front());
                    if (where == meshes.end()) continue;
                    const auto material = materialNames.empty() ? materials.end() : materials.find(materialNames.front());
                    const Json blend = material != materials.end() ? material->value("blendMode", Json()) : Json();
                    const bool solid = blend.is_null() || blend == "blend_opaque" || blend == "blend_masked";
                    if (solid ? !wantBody : !wantBarrier) continue;
                    if (!solid && meshNames.front() == bodyMesh) continue;
                    auto file = ReadPieceMesh(call, {where->value("path", std::string()), where->value("index", -1)}, solid);
                    if (file.empty()) continue;
                    if (solid) {
                        files.body = std::move(file);
                        files.look->bodyInEffect = true;
                        if (material != materials.end())
                            if (const auto png = material->find("png"); png != material->end() && png->is_object() && png->contains("$bin") && png->at("$bin").get<std::size_t>() < reply.payloads.size()) files.bodyImage = reply.payloads[png->at("$bin").get<std::size_t>()];
                        wantBody = false;
                        bodyMesh = meshNames.front();
                        if (bodyMesh == barrierMesh) {
                            files.barrier.clear();
                            files.look->barrierSeen = false;
                            wantBarrier = true;
                        }
                    } else {
                        files.barrier = std::move(file);
                        files.look->barrierSeen = true;
                        wantBarrier = false;
                        barrierMesh = meshNames.front();
                    }
                    if (!wantBody && !wantBarrier) return;
                }
            }
        }
    }

    namespace {
        // The rows of a table, within others' or not, that hold this value in a field.
        std::vector<Json> RowsWith(const Call& call, const char* table, const char* field, int value) {
            std::vector<Json> rows;
            const auto uses = call("mcts.usages", {{"field", field}, {"value", value}});
            for (const auto& use : uses.error.empty() ? uses.result.value("usages", Json::array()) : Json::array()) {
                const Json path = use.value("path", Json::array());
                if (path.empty() || !path.back().is_array() || path.back().empty() || path.back()[0] != table) continue;
                rows.push_back(Ask(call, "mcts.rowFull", {{"path", path}}));
            }
            return rows;
        }
    } // namespace

    // A shield the game bases on the pawn that made it: its class collides as a shield, and either is a blocker that moves
    // (m_bMovableProjBlocker: Fernando's, Khan's, Vivian's), or a fire mode that makes it puts it at its owner's own place,
    // by targeting its user or by deploying on its owner (Makoa's shell). One that moves itself, whose place the server
    // sends on (bUpdateSimulatedPosition), only starts there: Ash's Siege Shield drives ahead of her.
    bool CarriedByOwner(const Call& call, int type, int classResource) {
        constexpr int TargetsSelf = 214; // TARGET_TYPE_VALUE_ID "Self".
        const auto collision = ReadClassDefaults(call, classResource, {"m_collisionsettings", "bupdatesimulatedposition", "m_bmovableprojblocker"});
        if (const auto moves = collision.find("bupdatesimulatedposition"); moves != collision.end() && moves->second == true) return false;
        const auto settings = collision.find("m_collisionsettings");
        if (settings == collision.end() || !settings->second.is_array()) return false;
        const bool shield = std::any_of(settings->second.begin(), settings->second.end(), [](const Json& member) { return Lower(member.value("name", std::string())) == "mcollisionmode" && member.value("value", Json::object()).value("v", Json()) == "ACM_Shield"; });
        if (!shield) return false;
        if (const auto movable = collision.find("m_bmovableprojblocker"); movable != collision.end() && movable->second == true) return true;
        for (const Json& mode : RowsWith(call, "DATA_SET_DEVICE_MODES", "DEPLOYABLE_ID", type)) {
            if (IntOf(mode, "TARGET_TYPE_VALUE_ID") == TargetsSelf) return true;
            const auto fire = ReadClassDefaults(call, IntOf(mode, "CLASS_RES_ID"), {"m_bdeployonownerlocation"});
            if (const auto found = fire.find("m_bdeployonownerlocation"); found != fire.end() && found->second == true) return true;
        }
        return false;
    }

    std::string ResourceName(const Call& call, int resource) {
        const Json row = resource ? RowOf(call, "DATA_SET_RESOURCES", "RES_ID", resource) : Json();
        return row.is_object() ? TextOf(row, "NAME") : std::string();
    }

    namespace {
        // MATERIAL_RES_TYPE_VALUE_ID.
        constexpr int OwnersVersion = 10007;
        constexpr int FriendlyVersion = 511;
        constexpr int EnemyVersion = 747;

        // A material group's versions in its own order, each with whom it is for. Names as the resources hold them.
        std::vector<std::pair<int, std::string>> VersionsIn(const Call& call, int group) {
            std::vector<std::pair<int, std::string>> versions;
            if (!group) return versions;
            for (const Json& version : RowsWith(call, "DATA_SET_MATERIAL_RESOURCES", "MATERIAL_RES_GROUP_ID", group))
                versions.emplace_back(IntOf(version, "MATERIAL_RES_TYPE_VALUE_ID"), ResourceName(call, IntOf(version, "RES_ID")));
            return versions;
        }
    } // namespace

    // A material group's versions for the owner, their team and their opponents, and the row's own material for whoever
    // the group has none for. Names as the resources hold them.
    OverlayMaterials MaterialVersions(const Call& call, int group, const std::string& own) {
        OverlayMaterials materials;
        for (auto& [type, name] : VersionsIn(call, group))
            if (std::string* which = type == OwnersVersion ? &materials.owner : type == FriendlyVersion ? &materials.friendly : type == EnemyVersion ? &materials.enemy : nullptr) *which = std::move(name);
        if (materials.owner.empty() && materials.friendly.empty() && materials.enemy.empty()) {
            materials.everyone = own;
        } else {
            if (materials.friendly.empty()) materials.friendly = own;
            if (materials.enemy.empty()) materials.enemy = own;
        }
        return materials;
    }

    OverlayMaterials Lowered(OverlayMaterials materials) {
        for (std::string* name : {&materials.everyone, &materials.owner, &materials.friendly, &materials.enemy})
            *name = Lower(*name);
        return materials;
    }

    // The decals a special effect lays on the map (TgSpecialFx's c_DecalList).
    std::vector<Effects::Decal> DecalRowsOf(const Call& call, const Json& special) {
        constexpr float UnitsPerTableUnit = 16;
        std::vector<Effects::Decal> decals;
        for (const auto& row : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_DECALS", Json::array()) : Json::array()) {
            Effects::Decal decal;
            decal.width = FloatOf(row, "DECAL_WIDTH") * UnitsPerTableUnit;
            decal.height = FloatOf(row, "DECAL_HEIGHT") * UnitsPerTableUnit;
            decal.thickness = FloatOf(row, "DECAL_THICKNESS");
            decal.lifetime = FloatOf(row, "LIFETIME_SEC");
            decal.fadeOut = FloatOf(row, "FADE_OUT_TIME_SECS");
            decal.attached = TextOf(row, "ATTACH_FLAG") == "y";
            decal.surfaceColor = TextOf(row, "NO_CLIP_FLAG") == "y";
            decal.material = ResourceName(call, IntOf(row, "MIC_RES_ID"));
            // The game takes the first of several for friends, and the last for the others.
            for (auto& [type, name] : VersionsIn(call, IntOf(row, "MATERIAL_RES_GROUP_ID"))) {
                if (type == OwnersVersion) decal.owner = std::move(name);
                if (type == EnemyVersion) decal.enemy = std::move(name);
                if (type == FriendlyVersion && decal.friendly.empty()) decal.friendly = std::move(name);
            }
            const bool named = !decal.material.empty() || !decal.owner.empty() || !decal.friendly.empty() || !decal.enemy.empty();
            if (decal.width > 0 && decal.height > 0 && named) decals.push_back(std::move(decal));
        }
        return decals;
    }

    // The same, each as an effect of its own.
    std::vector<Effects::Placed> DecalsOf(const Call& call, const Json& special) {
        std::vector<Effects::Placed> placed;
        for (const Effects::Decal& decal : DecalRowsOf(call, special))
            placed.push_back({Effects::InternDecal(decal), 1});
        return placed;
    }

    // 0 for a mode without the property.
    float ModeValue(const Json& mode, int propertyId) {
        for (const auto& property : mode.value("DATA_SET_DEVICE_MODE_PROPERTIES", Json::array()))
            if (IntOf(property, "PROP_ID") == propertyId) return FloatOf(property, "BASE_VALUE");
        return 0;
    }

    // A property of the fire modes a deployable acts through: its device's first mode with the property above 0. 0 for none.
    float DeployableModeValue(const Call& call, const Json& deployable, int propertyId) {
        const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(deployable, "DEVICE_ID"));
        if (!device.is_object()) return 0;
        Json modes = device.value("DATA_SET_DEVICE_MODES", Json::array());
        std::stable_sort(modes.begin(), modes.end(), [](const Json& a, const Json& b) { return IntOf(a, "FIRE_MODE_SEQUENCE") < IntOf(b, "FIRE_MODE_SEQUENCE"); });
        for (const auto& mode : modes)
            if (const float value = ModeValue(mode, propertyId); value > 0) return value;
        return 0;
    }

    constexpr int EffectRadius = 6; // PROP_ID, in table units.

    // How much wider each level of a talent or card makes the area of what the ability it is for sets down: by the totem's
    // own script (TgDevice_WindTotem.ActivateTotemMod), as a multiple of the area's radius
    // (TgDevice_DeployMod_PropertyMult), or as an effect on it. 0 for one that doesn't.
    float WidensArea(const Call& call, const Json& device) {
        constexpr int CustomValue2 = 1050, Percent = 68;
        const std::string form = ResourceName(call, IntOf(device, "FORM_CLASS_RES_ID"));
        for (const auto& mode : device.value("DATA_SET_DEVICE_MODES", Json::array())) {
            if (form.ends_with(".TgDevice_WindTotem")) return ModeValue(mode, CustomValue2) / 100;
            if (form.ends_with(".TgDevice_DeployMod_PropertyMult"))
                if (const float times = ModeValue(mode, EffectRadius); times > 0) return times - 1;
            for (const auto& link : mode.value("DATA_SET_DEVICE_MODE_EFFECT_GROUPS", Json::array())) {
                const Json group = RowOf(call, "DATA_SET_EFFECT_GROUPS", "EFFECT_GROUP_ID", IntOf(link, "EFFECT_GROUP_ID"));
                for (const auto& effect : group.is_object() ? group.value("DATA_SET_EFFECTS", Json::array()) : Json::array())
                    if (IntOf(effect, "PROP_ID") == EffectRadius && IntOf(effect, "CALC_METHOD_VALUE_ID") == Percent && ResourceName(call, IntOf(effect, "CLASS_RES_ID")).ends_with(".TgEffectModifyProperty_Child")) return FloatOf(effect, "BASE_VALUE") / 100;
            }
        }
        return 0;
    }

    // The radius a deployable acts in, and what its owner can take to widen it.
    void ReadArea(const Call& call, int type, const Json& deployable, PieceLook& look) {
        look.radius = DeployableModeValue(call, deployable, EffectRadius);
        if (!(look.radius > 0)) return;
        std::set<int> abilities;
        for (const Json& mode : RowsWith(call, "DATA_SET_DEVICE_MODES", "DEPLOYABLE_ID", type))
            abilities.insert(IntOf(mode, "DEVICE_ID"));
        for (const int ability : abilities)
            for (const Json& device : RowsWith(call, "DATA_SET_DEVICES", "REF_DEVICE_ID", ability))
                if (const float share = WidensArea(call, device); share > 0) look.widenedBy[IntOf(device, "DEVICE_ID")] = share;
    }

    // Inara's Impasse: the pillar assemblies its class lines up, and the seconds it rises over. False for any other.
    bool ReadWall(const Call& call, const Json& deployable, PieceLook& look) {
        constexpr int CustomValue1 = 1049;
        const auto defaults = ReadClassDefaults(call, IntOf(deployable, "CLASS_RES_ID"), {"m_wallmeshidcenter", "m_wallmeshidendcap"});
        const auto assembly = [&defaults](const char* name) {
            const auto found = defaults.find(name);
            return found != defaults.end() && found->second.is_number() ? found->second.get<int>() : 0;
        };
        look.wallMiddle = assembly("m_wallmeshidcenter");
        look.wallEnd = assembly("m_wallmeshidendcap");
        if (!look.wallMiddle || !look.wallEnd) return false;
        look.wallRiseSeconds = DeployableModeValue(call, deployable, CustomValue1);
        return true;
    }

    // A deployable's device's first fire mode with a refire time: its pre-hit delay and refire time, in seconds.
    void ReadDeployableFireTimes(const Call& call, const Json& deployable, PieceLook& look) {
        constexpr int RefireTime = 53, PreHitDelay = 1016;
        const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(deployable, "DEVICE_ID"));
        if (!device.is_object()) return;
        Json modes = device.value("DATA_SET_DEVICE_MODES", Json::array());
        std::stable_sort(modes.begin(), modes.end(), [](const Json& a, const Json& b) { return IntOf(a, "FIRE_MODE_SEQUENCE") < IntOf(b, "FIRE_MODE_SEQUENCE"); });
        for (const auto& mode : modes) {
            float refire = 0, preHit = 0;
            for (const auto& property : mode.value("DATA_SET_DEVICE_MODE_PROPERTIES", Json::array())) {
                if (IntOf(property, "PROP_ID") == RefireTime) refire = FloatOf(property, "BASE_VALUE", 0);
                if (IntOf(property, "PROP_ID") == PreHitDelay) preHit = FloatOf(property, "BASE_VALUE", 0);
            }
            if (!(refire > 0)) continue;
            look.refire = refire;
            look.firstFire = (std::max)(preHit, 0.0f);
            return;
        }
    }

    void ReadOutline(const Call& call, int classResource, const char* asksForOne, PieceLook& look) {
        // Of the overlay's nine bits, the three for opponents (4, 32 and 256).
        constexpr int ForOpponents = 0x124;
        constexpr float UsuallyWithin = 1600;
        try {
            const ClassValues values = ReadClassDefaults(call, classResource, {asksForOne, "m_ninithudoverlaydisplaymask", "m_inithudoverlayenemyviewdist"});
            look.outlined = FlagIn(values, asksForOne, false);
            if (static_cast<int>(NumberIn(values, "m_ninithudoverlaydisplaymask", 0)) & ForOpponents) look.opponentsOutlineWithin = NumberIn(values, "m_inithudoverlayenemyviewdist", UsuallyWithin);
        } catch (const std::exception&) {
            // No outline.
        }
    }

    void ReadDeployableEffects(const Call& call, const Json& assembly, const std::set<std::string>& aliveGroups, PieceLook& look);
    PieceFiles ReadDeployableFiles(const Call& call, int type) {
        OpenTables(call);
        PieceFiles files;
        files.look = std::make_shared<PieceLook>();
        auto& look = *files.look;
        const Json row = RowOf(call, "DATA_SET_DEPLOYABLES", "DEPLOYABLE_ID", type);
        if (!row.is_object()) return files;
        const Json classRow = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(row, "CLASS_RES_ID"));
        const auto className = classRow.is_object() ? TextOf(classRow, "NAME") : std::string();
        look.name = className.substr(className.rfind('.') + 1);
        look.illusion = look.name.find("Illusion") != std::string::npos;
        look.setOffBySlot = look.name == "TgDeploy_BombKingStickyBomb" ? StickyBombSetOffBySlot : look.name == "TgDeploy_PoppyBomb" ? PoppyBombSetOffBySlot : std::uint8_t{0};
        ReadOutline(call, IntOf(row, "CLASS_RES_ID"), "m_busesilhouettesoverride", look);
        if (look.illusion || ReadWall(call, row, look)) return files;
        look.carried = CarriedByOwner(call, type, IntOf(row, "CLASS_RES_ID"));
        ReadDeployableFireTimes(call, row, look);
        const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", IntOf(row, "ASM_ID"));
        if (!assembly.is_object()) return files;
        look.scale = FloatOf(assembly, "SCALE", 1);
        const Json meshRow = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(assembly, "MESH_RES_ID"));
        const auto meshName = meshRow.is_object() ? TextOf(meshRow, "NAME") : std::string();
        const bool shield = look.name.find("Shield") != std::string::npos;
        const auto aliveGroups = AliveGroupsOf(call, assembly, shield);
        look.effectOnShape = !aliveGroups.empty() && std::ranges::none_of(aliveGroups, [](const std::string& group) { return UsualAliveGroups.contains(group); });
        ReadArea(call, type, row, look);
        ReadDeployableEffects(call, assembly, aliveGroups, look);
        // A creature of an effect's material, as Mal'Damba's serpent: its material group dresses its skinned mesh, which plays
        // its tree's clips.
        if (const int group = IntOf(assembly, "MATERIAL_RES_GROUP_ID"))
            if (const auto [intro, loop] = ReadIntroAndLoop(call, assembly); !intro.empty() || !loop.empty()) {
                look.animated = IntOf(assembly, "ASM_ID");
                look.intro = intro;
                look.loop = loop;
                look.overlay = Lowered(MaterialVersions(call, group, {}));
                return files;
            }
        // One in its own materials whose tree plays clips of its own arrives and stands on them, as Grohk's totem rises and
        // Vivian's drones hover. Its mesh at rest stands in until the model is read.
        if (!IntOf(assembly, "MATERIAL_RES_GROUP_ID"))
            if (const auto [intro, loop] = ReadDeployedClips(call, assembly); !intro.empty() || !loop.empty()) {
                look.animated = IntOf(assembly, "ASM_ID");
                look.intro = intro;
                look.loop = loop;
            }
        if (!NamesNoMesh(meshName))
            if (const auto mesh = FindAnyMesh(call, meshName)) {
                if (auto file = ReadPieceMesh(call, *mesh, true); !file.empty()) {
                    const Json root = Glb::Open(std::vector<std::uint8_t>(file)).root;
                    if (InvisibleMaterial(root)) {
                        files.barrier = std::move(file);
                    } else if (!SeeThroughMesh(call, root)) {
                        files.body = std::move(file);
                    } else if (look.alive.empty()) {
                        // A surface in an effect's material, as Omen's dash trail: its effects stand for it, or with none it
                        // shows see-through.
                        files.barrier = std::move(file);
                        look.barrierSeen = true;
                    }
                }
            }
        // A shield with a solid body of its own, as Ash's, has its barrier in an effect.
        ReadEffectMeshes(call, assembly, aliveGroups, files, files.body.empty() && files.barrier.empty(), files.barrier.empty() && (files.body.empty() || shield));
        return files;
    }

    // The particle systems of the display groups a deployable shows while it stands and when it goes, each group's first row
    // with a system: other rows are for talents (Barik's bunker, Ash's larger shield), which aren't recorded. The systems'
    // own scale only, as they are made to the size of the deployable already. Its effects' decals lie on the ground under it.
    void ReadDeployableEffects(const Call& call, const Json& assembly, const std::set<std::string>& aliveGroups, PieceLook& look) {
        const auto area = AreaParameters(look.radius);
        constexpr std::string_view BrokenGroups[] = {"destroyed", "destroyedbykill"};
        // A Barrage shell's blast is its Generic1 (Generic2 bursts in the air, which isn't recorded), and its scorch
        // (OnWhenDeployed) comes with the blast rather than with the target mark.
        const bool barrage = look.name == "TgDeploy_Barrage";
        if (barrage) look.deployedLead = 0.2f;
        std::set<std::string> taken;
        for (const auto& effect : assembly.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
            if (!IntOf(effect, "FX_ID")) continue;
            const auto groupName = EffectGroupName(call, effect);
            const bool broken = std::find(std::begin(BrokenGroups), std::end(BrokenGroups), groupName) != std::end(BrokenGroups);
            std::vector<Effects::Placed>* into = nullptr;
            if (broken)
                into = &look.broken;
            else if (groupName == "deploying")
                into = &look.deploying;
            else if (barrage && (groupName == "generic1" || groupName == "onwhendeployed"))
                into = &look.deployed;
            else if (aliveGroups.contains(groupName))
                into = &look.alive;
            if (!into || taken.contains(groupName) || (broken && !look.broken.empty())) continue;
            const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", IntOf(effect, "FX_ID"));
            for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                const Json resource = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(system, "PSC_TEMPLATE_RES_ID"));
                const std::string name = resource.is_object() ? TextOf(resource, "NAME") : std::string();
                if (name.empty()) continue;
                into->push_back({look.radius > 0 ? Effects::Intern(name, area) : Effects::Intern(name), FloatOf(system, "SCALE", 1)});
                taken.insert(groupName);
            }
            if (broken) continue;
            for (const Effects::Placed& decal : DecalsOf(call, special)) {
                into->push_back(decal);
                taken.insert(groupName);
            }
        }
    }

    // The assembly whose clips a bot moves by: its core skeleton's, or with none its body's own, as Io's Luna and the
    // chickens and dogs that pets are. Null when neither has clips.
    Json SkeletonOf(const Call& call, const Json& bot) {
        const auto withClips = [&call](int id) {
            const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", id);
            return assembly.is_object() && !assembly.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array()).empty() ? assembly : Json();
        };

        if (const int core = IntOf(bot, "CORE_ASM_ID")) return withClips(core);
        return withClips(IntOf(bot, "BODY_ASM_ID"));
    }

    PieceFiles ReadPetFiles(const Call& call, int bot) {
        OpenTables(call);
        PieceFiles files;
        files.look = std::make_shared<PieceLook>();
        auto& look = *files.look;
        const Json row = RowOf(call, "DATA_SET_BOTS", "BOT_ID", bot);
        if (!row.is_object()) return files;
        const Json classRow = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(row, "PAWN_CLASS_RES_ID"));
        const auto className = classRow.is_object() ? TextOf(classRow, "NAME") : std::string();
        look.name = className.substr(className.rfind('.') + 1);
        look.champion = SkeletonOf(call, row).is_object() && IntOf(row, "BODY_ASM_ID");
        ReadOutline(call, IntOf(row, "PAWN_CLASS_RES_ID"), "m_busesilhouettes", look);
        if (look.champion && IntOf(row, "CORE_ASM_ID")) return files;
        const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", IntOf(row, "BODY_ASM_ID"));
        if (!assembly.is_object()) return files;
        look.scale = FloatOf(assembly, "SCALE", 1);
        // The payload's team ring round it (PushObjective Prox Active), and a body-only pet's own glow, as Luna's.
        ReadDeployableEffects(call, assembly, {"alwayson"}, look);
        if (const auto mesh = FindResource(call, IntOf(assembly, "MESH_RES_ID"), "SkeletalMesh")) files.body = ReadPieceMesh(call, *mesh, true);
        return files;
    }

    // A barrier takes the team's colour, never its images.
    std::shared_ptr<const PieceMesh> BakePieceMesh(std::vector<std::uint8_t> file, const std::vector<std::uint8_t>& image, bool withImages) {
        if (file.empty()) return nullptr;
        const Glb::File glb = Glb::Open(std::move(file));
        const auto& root = glb.root;
        auto mesh = std::make_shared<PieceMesh>();
        int given = -1;
        if (withImages && !image.empty()) {
            if (auto decoded = DecodeGiven(image); !decoded.mips.empty()) {
                mesh->images.push_back(std::move(decoded));
                given = 0;
            }
        }

        Glb::MaterialImages images(glb, mesh->images);
        constexpr int ComponentUnsignedShort = 5123;
        mesh->low = {1e30f, 1e30f, 1e30f};
        mesh->high = {-1e30f, -1e30f, -1e30f};
        for (const auto& gltfMesh : root.at("meshes"))
            for (const auto& primitive : gltfMesh.at("primitives")) {
                const auto& attributes = primitive.at("attributes");
                const auto positions = glb.Accessor(attributes.at("POSITION").get<int>(), 12);
                const auto normals = attributes.contains("NORMAL") ? glb.Accessor(attributes.at("NORMAL").get<int>(), 12) : Glb::Slice{};
                const auto uvs = attributes.contains("TEXCOORD_0") ? glb.Accessor(attributes.at("TEXCOORD_0").get<int>(), 8) : Glb::Slice{};
                const auto first = static_cast<std::uint32_t>(mesh->vertices.size());
                for (std::size_t i = 0; i < positions.count; ++i) {
                    MapScene::Vertex vertex{};
                    std::memcpy(vertex.position, positions.data + i * positions.stride, 12);
                    float normal[3] = {0, 1, 0};
                    if (i < normals.count) std::memcpy(normal, normals.data + i * normals.stride, 12);
                    for (int axis = 0; axis < 3; ++axis) {
                        vertex.normal[axis] = static_cast<std::int8_t>(std::lround(std::clamp(normal[axis], -1.0f, 1.0f) * 127));
                        mesh->low[axis] = (std::min)(mesh->low[axis], vertex.position[axis]);
                        mesh->high[axis] = (std::max)(mesh->high[axis], vertex.position[axis]);
                    }
                    if (i < uvs.count) std::memcpy(vertex.uv, uvs.data + i * uvs.stride, 8);
                    mesh->vertices.push_back(vertex);
                }
                const int indexAccessor = primitive.at("indices").get<int>();
                const std::size_t indexSize = root.at("accessors").at(indexAccessor).at("componentType").get<int>() == ComponentUnsignedShort ? 2 : 4;
                const auto indices = glb.Accessor(indexAccessor, indexSize);
                PieceMesh::Section section{static_cast<std::uint32_t>(mesh->indices.size()), static_cast<std::uint32_t>(indices.count), !withImages ? -1 : given >= 0 ? given : images.Of(primitive.value("material", -1))};
                for (std::size_t i = 0; i < indices.count; ++i) {
                    std::uint32_t value = 0;
                    std::memcpy(&value, indices.data + i * indices.stride, indexSize);
                    if (value >= positions.count) throw std::runtime_error("index");
                    mesh->indices.push_back(first + value);
                }
                if (section.indexCount) mesh->sections.push_back(section);
            }
        if (mesh->indices.empty()) throw std::runtime_error("empty");
        return mesh;
    }

    std::shared_ptr<const PieceLook> BakePiece(PieceFiles& files) {
        try {
            files.look->body = BakePieceMesh(std::move(files.body), files.bodyImage, true);
        } catch (const std::exception&) {
        }
        try {
            files.look->barrier = BakePieceMesh(std::move(files.barrier), {}, false);
        } catch (const std::exception&) {
        }
        return files.look;
    }

    WallPillarFiles ReadWallPillarFiles(const Call& call, int assembly, int skin) {
        OpenTables(call);
        WallPillarFiles files;
        files.pillar = std::make_shared<WallPillar>();
        const Json row = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", WornAssembly(call, assembly, skin));
        if (!row.is_object()) return files;
        Look owner;
        owner.skin = skin;
        const auto swaps = SkinEffectSwaps(call, owner);
        WallPillar& pillar = *files.pillar;
        pillar.scale = FloatOf(row, "SCALE", 1);
        pillar.deploying = GroupSystems(call, row, "buildup", swaps);
        pillar.rising = GroupSystems(call, row, "generic3", swaps);
        pillar.standing = GroupSystems(call, row, "alwayson", swaps);
        pillar.broken = GroupSystems(call, row, "generic1", swaps);
        pillar.expired = GroupSystems(call, row, "generic2", swaps);
        const std::string meshName = ResourceName(call, IntOf(row, "MESH_RES_ID"));
        if (!NamesNoMesh(meshName))
            if (const auto mesh = FindAnyMesh(call, meshName)) files.mesh = ReadPieceMesh(call, *mesh, true);
        return files;
    }

    std::shared_ptr<const WallPillar> BakeWallPillar(WallPillarFiles& files) {
        try {
            files.pillar->mesh = BakePieceMesh(std::move(files.mesh), {}, true);
        } catch (const std::exception&) {
        }
        return files.pillar;
    }

    // Properties by their lowercase names.

} // namespace MatchLedger::ChampionAssets::Detail
