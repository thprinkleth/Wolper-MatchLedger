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
#include <tuple>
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
        files.scale = ProjectileScale(projectile, ReadClassDefaults(call, IntOf(projectile, "CLASS_RES_ID"), {"m_fscalemultiplier"}));
        std::optional<Found> mesh;
        const Json own = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(assembly, "MESH_RES_ID"));
        const std::string ownName = own.is_object() ? TextOf(own, "NAME") : std::string();
        if (!ownName.empty() && Lower(ownName).find("invisible") == std::string::npos) {
            mesh = FindObject(call, ownName, "StaticMesh");
            files.skinned = !mesh;
            if (!mesh) mesh = FindObject(call, ownName, "SkeletalMesh");
            files.ownMesh = mesh.has_value();
            if (files.ownMesh) {
                mesh = Dressed(call, std::move(*mesh), assembly);
                files.turn = ReadProjectileTurn(call, assembly);
                // The skinned model has no scale but its assembly's.
                if (!files.turn.guessed && files.scale == 1) files.clips = ReadDeployedClips(call, assembly);
                if (!files.clips.intro.empty() || !files.clips.loop.empty()) files.posed = IntOf(assembly, "ASM_ID");
                files.scale *= FloatOf(assembly, "SCALE", 1) * ReadTreeScale(call, IntOf(assembly, "ANIM_TREE_RES_ID"));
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
        auto reply = call("mesh.preview", {{"path", mesh->package}, {"index", mesh->index}, {"lod", 0}, {"textures", files.image.empty()}, {"textureSize", TextureSize}, {"skin", false}, {"materials", MaterialsOf(*mesh)}});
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

    // Its own mesh as it is. An effect's, which its emitter turns, and one whose turning is guessed at are turned so that their
    // longest side runs along +X, as a projectile flies, and centred on their middle.
    std::shared_ptr<const ProjectileMesh> BakeProjectile(ProjectileFiles files) {
        auto mesh = PropGeometry(files);
        mesh->ownMesh = files.ownMesh;
        mesh->posed = files.posed;
        mesh->intro = files.clips.intro;
        mesh->loop = files.clips.loop;
        mesh->turnSeconds = files.turn.seconds;
        mesh->turnsFlat = files.turn.flat;
        if (files.ownMesh && !files.turn.guessed) {
            for (auto& vertex : mesh->vertices) {
                auto& position = vertex.position;
                auto& normal = vertex.normal;
                for (float& along : position)
                    along *= files.scale;
                // A skinned mesh sits a quarter turn round in its component (USkeletalMesh::RotOrigin).
                if (files.skinned) {
                    position[0] = std::exchange(position[2], -position[0]);
                    normal[0] = std::exchange(normal[2], static_cast<std::int8_t>(-normal[0]));
                }
                mesh->radius = (std::max)(mesh->radius, std::hypot(position[0], position[1], position[2]));
            }
            return mesh;
        }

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
        auto reply = call("mesh.preview", {{"path", mesh.package}, {"index", mesh.index}, {"lod", 0}, {"textures", textures}, {"textureSize", TextureSize}, {"skin", false}, {"materials", MaterialsOf(mesh)}});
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
        files.mesh = ReadPieceMesh(call, Dressed(call, *mesh, row), true);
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

    std::vector<Effects::Placed> SystemsOfEffect(const Call& call, const Json& special) {
        std::vector<Effects::Placed> systems;
        for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array())
            if (const std::string name = ResourceName(call, IntOf(system, "PSC_TEMPLATE_RES_ID")); !name.empty() && Lower(name) != "none") systems.push_back({Effects::Intern(name), FloatOf(system, "SCALE", 1)});
        return systems;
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

    // The display groups a deployable's script turns on (TgDeployable), lowercase, each with the list of what shows then.
    using ShownGroups = std::map<std::string, std::vector<Effects::Placed> PieceLook::*, std::less<>>;

    bool ShowsWhileStanding(std::vector<Effects::Placed> PieceLook::* list) {
        return list == &PieceLook::always || list == &PieceLook::alive || list == &PieceLook::deployed;
    }

    // Those of a deployable's own mesh, with what its class's script does otherwise.
    ShownGroups GroupsOfClass(const std::string& name, std::span<const std::string> chain, bool hiddenAtEnd) {
        ShownGroups groups{
            {"alwayson", &PieceLook::always}, {"whilealive", &PieceLook::alive}, {"onwhendeployed", &PieceLook::deployed}, {"deploying", &PieceLook::deploying}, {"deployablefizzle", &PieceLook::fading}, {"destroyed", &PieceLook::gone}, {"destroyedbykill", &PieceLook::killed}, {"destroyedbytimeout", &PieceLook::timedOut}, {"takehit", &PieceLook::struck},
        };
        const auto isA = [chain](std::string_view parent) { return std::ranges::find(chain, parent) != chain.end(); };
        if (isA("tgdeploy_bomb") || isA("tgdeploy_explosion")) {
            // They skip the usual ends and hang their own blast on themselves.
            groups["destroyed"] = &PieceLook::fading;
            groups.erase("destroyedbykill");
            groups.erase("destroyedbytimeout");
            groups.erase("deployablefizzle");
        }
        // Hiding a mesh hides the effects on it.
        if (hiddenAtEnd) std::erase_if(groups, [](const auto& group) { return group.second == &PieceLook::fading; });
        // A Barrage shell's blast is its Generic1 (Generic2 bursts in the air, which isn't recorded), and its scorch
        // (OnWhenDeployed) comes with the blast rather than with the target mark.
        if (name == "TgDeploy_Barrage") groups["generic1"] = groups["onwhendeployed"] = &PieceLook::blast;
        if (name == "TgDeploy_DeathStamp") groups["deathstampspawned"] = &PieceLook::deployed;
        if (name == "TgDeploy_MoonShardTween") groups["projectileexplosionhitwall"] = &PieceLook::gone;
        if (name == "TgDeploy_BombQueenBombBag" || name.starts_with("TgDeploy_ProxyMine")) groups["fire"] = &PieceLook::fired;
        // The end of a trap that somebody ran into.
        if (name == "TgDeploy_KasumiTrap") groups["destroyed2"] = &PieceLook::fired;
        // It fires as its time is up, and is gone.
        if (name == "TgDeploy_DredgeUlt") groups["fire"] = &PieceLook::gone;
        // It fires as a shot brings it down.
        if (name == "TgDeploy_SaatiCoin") groups["fire"] = &PieceLook::killed;
        if (name == "TgDeploy_DredgeF") {
            groups["inactive"] = &PieceLook::alone;
            groups["active"] = &PieceLook::paired;
        }
        // The fire where Tyra's bomb broke, and wherever it spreads to from there.
        if (name == "TgDeploy_Molotov") {
            groups["generic4"] = &PieceLook::deployed;
            groups["generic1"] = &PieceLook::spots;
        }
        if (name == "TgDeploy_ChurchillTurret") groups["lowhealth"] = &PieceLook::hurt;
        if (name == "TgDeploy_CommanderUlt") groups["octaviault_partb"] = &PieceLook::second;
        if (name == "TgDeploy_OmenUlt") groups["omenultbeamstart"] = &PieceLook::second;
        return groups;
    }

    // The groups a class's script turns on for an owner with a talent, by the talent's device, in place of the ordinary ones
    // of the same lists.
    std::pair<int, ShownGroups> GroupsByTalent(const std::string& name) {
        if (name == "TgDeploy_ShieldSiegeUnit") return {18556, {{"whilealivealternate", &PieceLook::alive}, {"destroyedalternate", &PieceLook::gone}}};
        if (name == "TgDeploy_HealingTotem") return {16377, {{"onwhendeployed", &PieceLook::deployed}, {"totem_windtotem", &PieceLook::deployed}}};
        if (name == "TgDeploy_DistortionField") return {26958, {{"generic1", &PieceLook::deployed}}};
        if (name == "TgDeploy_NyxClaw") return {31890, {{"whilealivealternate", &PieceLook::alive}}};
        return {};
    }

    // Fernando's shield turns its own group on natively (FernandoAegis, Generic2, Generic3, one effect in all three), so a
    // shield with none of the groups that show while it stands shows its first. Whether it was one of those.
    bool AddNativeGroup(const Call& call, const Json& assembly, ShownGroups& groups) {
        std::string first;
        for (const auto& effect : assembly.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
            if (!IntOf(effect, "FX_ID")) continue;
            const std::string name = EffectGroupName(call, effect);
            if (const auto group = groups.find(name); group != groups.end() && ShowsWhileStanding(group->second)) return false;
            if (first.empty()) first = name;
        }
        if (first.empty()) return false;
        groups[first] = &PieceLook::alive;
        return true;
    }

    // The first effect mesh of what a deployable shows while alive that isn't one of the game's generic shapes, which are glows:
    // a solid one for a body, a see-through one for a barrier. A see-through copy of the body's own mesh is an outline around
    // it, as Betty's bomb bag's, and no barrier.
    void ReadEffectMeshes(const Call& call, const Json& assembly, const ShownGroups& groups, const std::map<int, int>& swaps, PieceFiles& files, bool wantBody, bool wantBarrier) {
        const Json effects = assembly.contains("DATA_SET_ASM_MESH_FXS") && assembly.at("DATA_SET_ASM_MESH_FXS").is_array() ? assembly.at("DATA_SET_ASM_MESH_FXS") : Json::array();
        std::string bodyMesh, barrierMesh;
        for (const auto& effect : effects) {
            if (!wantBody && !wantBarrier) return;
            if (!IntOf(effect, "FX_ID")) continue;
            if (const auto group = groups.find(EffectGroupName(call, effect)); group == groups.end() || !ShowsWhileStanding(group->second)) continue;
            const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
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

    // An assembly's mesh in what it dresses it in (its material group), which is all that tells a skin's colours, a golden
    // weapon or another mount from the one whose mesh it shares. The mesh is then its copy beside those materials where a
    // package holds both, since the game's look of them is read from one package.
    Found Dressed(const Call& call, Found mesh, const Json& assembly) {
        std::map<int, std::string> names; // By slot.
        if (const int group = IntOf(assembly, "MATERIAL_RES_GROUP_ID"))
            for (const Json& version : RowsWith(call, "DATA_SET_MATERIAL_RESOURCES", "MATERIAL_RES_GROUP_ID", group))
                if (IntOf(version, "MATERIAL_RES_TYPE_VALUE_ID") == FriendlyVersion) names.try_emplace(IntOf(version, "SORT_ORDER"), ResourceName(call, IntOf(version, "RES_ID")));

        const auto copiesOf = [&call](const std::string& name) {
            std::vector<Found> copies;
            const auto reply = call("workspace.search", {{"query", name}});
            for (const auto& hit : reply.error.empty() ? reply.result.value("results", Json::array()) : Json::array())
                if (Lower(hit.at("object").get<std::string>()) == Lower(name)) copies.push_back({hit.at("path").get<std::string>(), hit.at("index").get<int>()});
            return copies;
        };
        std::map<int, std::vector<Found>> copies;
        bool beside = true;
        for (const auto& [slot, name] : names) {
            const auto first = UpkQuery::HitOf(call("workspace.search", {{"query", name}, {"exact", true}}), Lower(name));
            if (!first) continue; // A few are listed before their files ship.
            copies[slot] = {*first};
            beside = beside && first->package == mesh.package;
        }

        const auto in = [](const std::vector<Found>& of, const std::string& package) { return std::find_if(of.begin(), of.end(), [&package](const Found& copy) { return copy.package == package; }); };
        if (!beside) {
            for (auto& [slot, all] : copies)
                all = copiesOf(names[slot]);
            const auto held = [&](const std::string& package) { return std::count_if(copies.begin(), copies.end(), [&](const auto& each) { return in(each.second, package) != each.second.end(); }); };
            if (!GameFiles::ChangedByMod(mesh.package))
                for (const Found& copy : copiesOf(ResourceName(call, IntOf(assembly, "MESH_RES_ID"))))
                    if (held(copy.package) > held(mesh.package)) mesh = copy;
        }
        for (const auto& [slot, all] : copies) {
            if (all.empty()) continue;
            const auto own = in(all, mesh.package);
            const Found& worn = own != all.end() ? *own : all.front();
            if (mesh.dressedIn.size() <= static_cast<std::size_t>(slot)) mesh.dressedIn.resize(static_cast<std::size_t>(slot) + 1);
            mesh.dressedIn[static_cast<std::size_t>(slot)] = {worn.package, worn.index};
        }
        return mesh;
    }

    // An assembly's skinned mesh as above.
    std::optional<Found> FindDressedMesh(const Call& call, const Json& assembly) {
        auto mesh = FindResource(call, IntOf(assembly, "MESH_RES_ID"), "SkeletalMesh");
        return mesh ? std::optional(Dressed(call, std::move(*mesh), assembly)) : std::nullopt;
    }

    // Whether an assembly dresses its mesh in an effect's see-through material and not in other colours of its own.
    bool DressedInEffect(const Call& call, const Json& assembly) {
        const int group = IntOf(assembly, "MATERIAL_RES_GROUP_ID");
        return group && !SolidMaterial(call, MaterialVersions(call, group, {}).friendly);
    }

    // As mesh.preview takes them.
    Json MaterialsOf(const Found& mesh) {
        Json materials = Json::array();
        for (const auto& worn : mesh.dressedIn)
            materials.push_back(worn.package.empty() ? Json() : Json{{"path", worn.package}, {"index", worn.index}});
        return materials;
    }

    OverlayMaterials Lowered(OverlayMaterials materials) {
        for (std::string* name : {&materials.everyone, &materials.owner, &materials.friendly, &materials.enemy})
            *name = Lower(*name);
        return materials;
    }

    // What a special effect's material rows lay over the whole of its owner: one for everything (615), its material
    // group's versions, or the owner's, a teammate's and an opponent's own rows (17279, 17280, 17281).
    OverlayMaterials OverlayOfEffect(const Call& call, const Json& special) {
        constexpr int Everything = 615, OwnersRow = 17279, TeammatesRow = 17280, OpponentsRow = 17281;
        OverlayMaterials materials;
        if (!special.is_object()) return materials;
        for (const auto& row : special.value("DATA_SET_SPECIAL_FX_MATERIALS", Json::array())) {
            const int type = IntOf(row, "FX_MATERIAL_TYPE_VALUE_ID");
            const std::string own = ResourceName(call, IntOf(row, "MATERIAL_RES_ID"));
            if (type == Everything) {
                materials = MaterialVersions(call, IntOf(row, "MATERIAL_RES_GROUP_ID"), own);
            } else if (std::string* which = type == OwnersRow ? &materials.owner : type == TeammatesRow ? &materials.friendly : type == OpponentsRow ? &materials.enemy : nullptr) {
                *which = own;
            }
        }
        if (!materials.Any()) materials.everyone = ResourceName(call, IntOf(special, "MIC_RES_ID"));
        return Lowered(materials);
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

    // Where a shield stands that its owner holds up: made by a fire mode of the attack type that puts it before them
    // (UTgDeviceFire::GetDeployLocationAndRotation), and Vivian's then by her aim (ATgDeploy_ChurchillShield::TickSpecial). None
    // for any other deployable, as the shields Barik and Ash set down.
    std::optional<PieceLook::Held> ReadHeld(const Call& call, const Json& deployable, const Json& assembly) {
        constexpr int BeforeOwner = 10670, Range = 5; // ATTACK_TYPE_VALUE_ID, PROP_ID
        constexpr float UnitsPerTableUnit = 16, DegreesPerUnit = 360.0f / 65536;
        const auto ofClass = ReadClassDefaults(call, IntOf(deployable, "CLASS_RES_ID"), {"m_collisionsettings", "m_fminpitch"});
        const auto settings = ofClass.find("m_collisionsettings");
        if (settings == ofClass.end() || !settings->second.is_array()) return std::nullopt;
        if (std::ranges::none_of(settings->second, [](const Json& member) { return Lower(member.value("name", std::string())) == "mcollisionmode" && member.value("value", Json::object()).value("v", Json()) == "ACM_Shield"; })) return std::nullopt;

        std::optional<PieceLook::Held> held;
        for (const Json& mode : RowsWith(call, "DATA_SET_DEVICE_MODES", "DEPLOYABLE_ID", IntOf(deployable, "DEPLOYABLE_ID"))) {
            if (IntOf(mode, "ATTACK_TYPE_VALUE_ID") != BeforeOwner) continue;
            const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(mode, "DEVICE_ID"));
            if (!device.is_object()) continue;
            if (!held) {
                held.emplace();
                held->ahead = ModeValue(mode, Range) * UnitsPerTableUnit;
                held->up = NumberIn(ReadClassDefaults(call, IntOf(device, "FORM_CLASS_RES_ID"), {"m_fdeployzoffset"}), "m_fdeployzoffset", 0);
            }
            held->devices.push_back(IntOf(device, "DEVICE_ID"));
        }
        if (!held) return std::nullopt;

        held->mesh = {FloatOf(assembly, "TRANSLATION_X", 0), FloatOf(assembly, "TRANSLATION_Y", 0), FloatOf(assembly, "TRANSLATION_Z", 0)};
        const Json own = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(deployable, "DEVICE_ID"));
        for (const Json& mode : own.is_object() ? own.value("DATA_SET_DEVICE_MODES", Json::array()) : Json::array()) {
            constexpr std::string_view ByPitch = "tggameplaycurvesset_positionfrompitch";
            const int curves = IntOf(mode, "GAMEPLAY_CURVE_RES_ID");
            held->aheadByPitch = ReadCurveSet(call, curves, ByPitch, "forwardtranslation");
            held->upByPitch = ReadCurveSet(call, curves, ByPitch, "uptranslation");
            held->leastPitch = NumberIn(ofClass, "m_fminpitch", 0) * DegreesPerUnit;
            if (held->aheadByPitch && held->upByPitch) break;
        }
        return held;
    }

    // The effect groups any fire mode of a deployable's device puts on somebody.
    std::vector<int> DeployableEffectGroups(const Call& call, const Json& deployable) {
        std::vector<int> groups;
        const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(deployable, "DEVICE_ID"));
        for (const auto& mode : device.is_object() ? device.value("DATA_SET_DEVICE_MODES", Json::array()) : Json::array())
            for (const auto& link : mode.value("DATA_SET_DEVICE_MODE_EFFECT_GROUPS", Json::array()))
                groups.push_back(IntOf(link, "EFFECT_GROUP_ID"));
        return groups;
    }

    constexpr int EffectRadius = 6, EffectiveRadius = 343; // PROP_ID, in table units.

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

    // Omen's pool grows from one radius of the fire mode that sets it down to another.
    void ReadSpread(const Call& call, int type, PieceLook& look) {
        constexpr int CustomValue1 = 1049;
        constexpr float RadiusInTable = 20;
        if (look.name != "TgDeploy_OmenAltfire") return;
        const std::vector<Json> modes = RowsWith(call, "DATA_SET_DEVICE_MODES", "DEPLOYABLE_ID", type);
        if (modes.empty()) return;
        look.firstSpread = ModeValue(modes.front(), EffectiveRadius) / RadiusInTable;
        look.lastSpread = ModeValue(modes.front(), CustomValue1) / RadiusInTable;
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

    // A property of the fire modes that set a deployable down, the first one's that has it. 0 for none.
    float PlacedByValue(const Call& call, int type, int propertyId) {
        for (const Json& mode : RowsWith(call, "DATA_SET_DEVICE_MODES", "DEPLOYABLE_ID", type))
            if (const float value = ModeValue(mode, propertyId); value > 0) return value;
        return 0;
    }

    // When its second effects show, and how often and when it fires.
    void ReadStages(const Call& call, int type, const Json& deployable, PieceLook& look) {
        constexpr int PulseTime = 151, CustomValue2 = 1050, CustomValue3 = 1594;
        constexpr float UnitsPerTableUnit = 16;
        if (look.name == "TgDeploy_Barrage") {
            // Its script shows its owner the sign until it has come down (Deploy.BeginState, TickDeploy).
            constexpr int DeployTime = 279, OwnersSign = 73;
            look.blastLead = 0.2f;
            look.shellFalls = PlacedByValue(call, type, DeployTime);
            look.sign.shows |= OwnersSign;
        }
        if (look.name == "TgDeploy_CommanderUlt") look.secondAfter = look.refire;
        if (look.name == "TgDeploy_OmenUlt") {
            look.secondAfter = PlacedByValue(call, type, CustomValue3);
            look.secondInstead = true;
        }
        if (look.name == "TgDeploy_BombQueenBombBag") look.shots = static_cast<int>(BombBagBombs);
        if (look.name.starts_with("TgDeploy_ProxyMine")) {
            look.shots = (std::max)(1, static_cast<int>(DeployableModeValue(call, deployable, CustomValue2)));
            look.refire = DeployableModeValue(call, deployable, PulseTime);
            look.firesOnHit = true;
        }
        if (look.name == "TgDeploy_KasumiTrap") {
            look.shots = 1;
            look.trapReach = PlacedByValue(call, type, EffectiveRadius) * UnitsPerTableUnit;
        }
    }

    // The sizes a class's script gives its effects by the area it was set down with (ScaleAbilityFX), once they are read.
    void SizeEffects(const Call& call, int type, const Json& deployable, PieceLook& look) {
        constexpr int CustomValue1 = 1049;
        const bool roots = look.name == "TgDeploy_DeepRoots", bloodPool = look.name == "TgDeploy_VampireBloodPool";
        if (!roots && !bloodPool) return;
        if (roots) {
            constexpr float ParameterPerRadius = 0.4325f;
            const std::array<Effects::Parameter, 1> area{{{"effectiveradius", PlacedByValue(call, type, EffectiveRadius) * ParameterPerRadius}}};
            for (auto& placed : look.deployed)
                placed.system = Effects::WithParameters(placed.system, area);
            for (auto& placed : look.always)
                placed.scale *= DeployableModeValue(call, deployable, CustomValue1);
            return;
        }

        constexpr float RadiusInTable = 25;
        constexpr int WiderTalent = 30807;
        const auto sized = [&look](float share) {
            auto deployed = look.deployed;
            for (auto& placed : deployed)
                placed.scale *= share;
            return deployed;
        };
        // The second fire mode is the one the talent sets it down by.
        const std::vector<Json> modes = RowsWith(call, "DATA_SET_DEVICE_MODES", "DEPLOYABLE_ID", type);
        if (modes.size() < 2) return;
        look.withTalent = {WiderTalent, {}, sized(ModeValue(modes[1], EffectiveRadius) / RadiusInTable), {}};
        look.deployed = sized(ModeValue(modes[0], EffectiveRadius) / RadiusInTable);
    }

    // In the order of the game's EDeployableOverlayIcon.
    int OverlayIcon(std::string_view name) {
        constexpr std::string_view Icons[] = {"doi_blank",          "doi_turret", "doi_grumpy_bomb",  "doi_illusion", "doi_illusion_ult", "doi_time_bomb", "doi_poppy_bomb", "doi_mega_turret", "doi_oppressor_mine", "doi_sticky_bomb",  "doi_frag_grenade", "doi_dynamic",         "doi_dark_convergence", "doi_seedling",
                                              "doi_demon_teleport", "doi_heal",   "doi_death_marker", "doi_flagball", "doi_broadside",    "doi_kraken",    "doi_shortcut",   "doi_druid_fox",   "doi_druid_fox_lit",  "doi_terminus_ult", "doi_saati_decoy",  "doi_cluster_grenade", "doi_kasumi_trap",      "doi_dynamic_kasumi_ult"};
        const auto found = std::ranges::find(Icons, name);
        return found == std::end(Icons) ? 0 : static_cast<int>(found - std::begin(Icons));
    }

    void ReadOutlineAndSign(const Call& call, int classResource, const char* asksForOutline, PieceLook& look) {
        // Of the overlay's nine bits, the three for opponents (4, 32 and 256).
        constexpr int ForOpponents = 0x124;
        constexpr float UsuallyWithin = 1600;
        try {
            const ClassValues values = ReadClassDefaults(call, classResource, {asksForOutline, "m_ninithudoverlaydisplaymask", "m_inithudoverlayenemyviewdist", "m_inithudoverlayicon", "m_inithudoverlayscalefactor", "m_fhudoverlayzoffset"});
            look.outlined = FlagIn(values, asksForOutline, false);
            look.sign.shows = static_cast<int>(NumberIn(values, "m_ninithudoverlaydisplaymask", 0));
            look.sign.icon = OverlayIcon(NameIn(values, "m_inithudoverlayicon"));
            look.sign.scale = NumberIn(values, "m_inithudoverlayscalefactor", 1);
            look.sign.raised = NumberIn(values, "m_fhudoverlayzoffset", 0);
            if (look.sign.shows & ForOpponents) look.opponentsOutlineWithin = NumberIn(values, "m_inithudoverlayenemyviewdist", UsuallyWithin);
        } catch (const std::exception&) {
            // Neither of them.
        }
    }

    // The particle systems and decals of an assembly's rows in the display groups given, each into its group's list. Every
    // row of a group shows at once, as the pools' splash beside their standing part. The systems' own scale only: they hang
    // from the actor, which the mesh's scale doesn't reach. Its effects' decals lie on the ground under it.
    void ReadGroupEffects(const Call& call, const Json& assembly, const ShownGroups& groups, const std::map<int, int>& swaps, PieceLook& look) {
        const auto area = AreaParameters(look.radius);
        for (const auto& effect : assembly.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
            if (!IntOf(effect, "FX_ID")) continue;
            const auto group = groups.find(EffectGroupName(call, effect));
            if (group == groups.end()) continue;
            std::vector<Effects::Placed>& into = look.*group->second;
            const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
            for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                const std::string name = ResourceName(call, IntOf(system, "PSC_TEMPLATE_RES_ID"));
                if (!name.empty() && Lower(name) != "none") into.push_back({look.radius > 0 ? Effects::Intern(name, area) : Effects::Intern(name), FloatOf(system, "SCALE", 1)});
            }
            const auto decals = DecalsOf(call, special);
            into.insert(into.end(), decals.begin(), decals.end());
        }
    }

    // What its class does as it ends. The ones that hide their mesh then each do so in their own script (DestroyIt,
    // SwapMeshToDestroyed).
    void ReadDeployableEnd(const Json& assembly, PieceLook& look) {
        constexpr std::string_view HideThemselves[] = {"TgDeploy_BombKingStickyBomb", "TgDeploy_ChurchillWard", "TgDeploy_MoonShardTween", "TgDeploy_OppressorMine", "TgDeploy_PoppyBomb", "TgDeploy_ToxicTimeBomb", "TgDeploy_UnstableRift"};
        constexpr float LeastAfterlife = 0.1f;
        look.hiddenAtEnd = std::ranges::find(HideThemselves, look.name) != std::end(HideThemselves);
        look.afterlife = (std::max)(FloatOf(assembly, "LIFE_AFTER_DEATH_SECS", 0), LeastAfterlife);
    }

    PieceFiles ReadDeployableFiles(const Call& call, const WornPiece& deployable) {
        OpenTables(call);
        PieceFiles files;
        files.look = std::make_shared<PieceLook>();
        auto& look = *files.look;
        const Json row = RowOf(call, "DATA_SET_DEPLOYABLES", "DEPLOYABLE_ID", deployable.id);
        if (!row.is_object()) return files;
        const int classResource = IntOf(row, "CLASS_RES_ID");
        const std::string className = ResourceName(call, classResource);
        look.name = className.substr(className.rfind('.') + 1);
        look.illusion = look.name.find("Illusion") != std::string::npos;
        look.setOffBySlot = look.name == "TgDeploy_BombKingStickyBomb" ? StickyBombSetOffBySlot : look.name == "TgDeploy_PoppyBomb" ? PoppyBombSetOffBySlot : std::uint8_t{0};
        const auto wornAssembly = [&](int assembly) { return RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", WornAssembly(call, WornAssembly(call, assembly, deployable.weaponSkin), deployable.skin)); };
        const Json assembly = wornAssembly(IntOf(row, "ASM_ID"));
        const bool skinned = assembly.is_object() && FindResource(call, IntOf(assembly, "MESH_RES_ID"), "SkeletalMesh");
        ReadOutlineAndSign(call, classResource, "m_busesilhouettesoverride", look);
        // TgDeployable.GetHudOverlayLocation.
        look.sign.onMesh = skinned;
        look.sign.raised = skinned ? 0 : look.sign.raised + FloatOf(assembly, "COLLISION_HEIGHT", 0);
        if (look.illusion || ReadWall(call, row, look)) return files;
        ReadDeployableFireTimes(call, row, look);
        if (!assembly.is_object()) return files;
        look.scale = FloatOf(assembly, "SCALE", 1);
        // The Halloween boss's shields circle her.
        if (look.name != "TgDeploy_SpinningShield") look.held = ReadHeld(call, row, assembly);
        if (look.held) look.scale *= FloatOf(assembly, "SCALE_3D_X", 1); // Khan's, as the recorded frames have it.
        ReadDeployableEnd(assembly, look);
        std::vector<std::string> chain;
        const auto defaults = ReadClassDefaults(call, classResource, {"m_fradiusvfxscale", "m_nbeamfxid", "bcollideworld", "physics"}, &chain);
        const float radiusScale = NumberIn(defaults, "m_fradiusvfxscale", 1);
        const std::string physics = NameIn(defaults, "physics");
        look.falls = FlagIn(defaults, "bcollideworld", false) && (physics.empty() || physics == "phys_falling");
        ShownGroups groups = GroupsOfClass(look.name, chain, look.hiddenAtEnd);
        const bool shield = look.name.find("Shield") != std::string::npos;
        look.effectOnShape = shield && AddNativeGroup(call, assembly, groups);
        look.tellsHealth = std::ranges::any_of(chain, [](const std::string& of) {
            // Whose scripts hand their health on as it changes (UpdateHealthVisuals).
            constexpr std::string_view Tell[] = {"tgdeploy_azaanwall", "tgdeploy_churchillshield", "tgdeploy_shieldbarik", "tgdeploy_shieldnyx", "tgdeploy_shieldsiegeunit", "tgdeploy_vanguardshield"};
            return std::ranges::find(Tell, of) != std::end(Tell);
        });
        ReadArea(call, deployable.id, row, look);
        ReadSpread(call, deployable.id, look);
        // Octavia's field is drawn wider than it acts; Nyx's claw scales only its decals so.
        if (look.name == "TgDeploy_DistortionField") look.radius *= radiusScale;
        Look owner;
        owner.skin = deployable.skin;
        owner.weaponSkin = deployable.weaponSkin;
        const auto swaps = SkinEffectSwaps(call, owner);
        ReadGroupEffects(call, assembly, groups, swaps, look);
        if (const int beam = static_cast<int>(NumberIn(defaults, "m_nbeamfxid", 0))) {
            look.tether = SystemsOfEffect(call, RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, beam)));
            look.tetherGroups = DeployableEffectGroups(call, row);
        }
        ReadStages(call, deployable.id, row, look);
        SizeEffects(call, deployable.id, row, look);
        if (const auto [talent, ofTalent] = GroupsByTalent(look.name); talent) {
            PieceLook with;
            with.radius = look.radius;
            ReadGroupEffects(call, assembly, ofTalent, swaps, with);
            look.withTalent = {talent, std::move(with.alive), std::move(with.deployed), std::move(with.gone)};
        }
        // The mesh a destroyed one leaves draws nothing itself.
        if (const int destroyed = IntOf(assembly, "DESTROYED_ASM_ID")) {
            const Json left = wornAssembly(destroyed);
            if (left.is_object()) ReadGroupEffects(call, left, {{"alwayson", &PieceLook::fading}, {"deployablefizzle", &PieceLook::fading}}, swaps, look);
        }
        // A skinned mesh in an effect's material: Mal'Damba's serpent, which plays its tree's clips, or the payload's ghost.
        const bool ofEffect = DressedInEffect(call, assembly);
        if (ofEffect && skinned) {
            look.animated = IntOf(assembly, "ASM_ID");
            std::tie(look.intro, look.loop) = ReadIntroAndLoop(call, assembly);
            look.overlay = Lowered(MaterialVersions(call, IntOf(assembly, "MATERIAL_RES_GROUP_ID"), {}));
            return files;
        }
        // One in solid materials whose tree plays clips of its own arrives, stands and falls apart on them, as Grohk's totem
        // rises and Vivian's drones hover. Its mesh at rest stands in until the model is read.
        if (!ofEffect)
            if (const auto clips = ReadDeployedClips(call, assembly); !clips.intro.empty() || !clips.loop.empty()) {
                look.animated = IntOf(assembly, "ASM_ID");
                look.intro = clips.intro;
                look.loop = clips.loop;
                look.outro = clips.outro;
            }
        const std::string meshName = ResourceName(call, IntOf(assembly, "MESH_RES_ID"));
        if (!NamesNoMesh(meshName))
            if (const auto mesh = FindAnyMesh(call, meshName)) {
                if (auto file = ReadPieceMesh(call, Dressed(call, *mesh, assembly), true); !file.empty()) {
                    const Json root = Glb::Open(std::vector<std::uint8_t>(file)).root;
                    if (InvisibleMaterial(root)) {
                        files.barrier = std::move(file);
                    } else if (!SeeThroughMesh(call, root)) {
                        files.body = std::move(file);
                    } else if (!look.ShowsEffects()) {
                        // A surface in an effect's material, as Omen's dash trail: its effects stand for it, or with none it
                        // shows see-through.
                        files.barrier = std::move(file);
                        look.barrierSeen = true;
                    }
                }
            }
        // A shield with a solid body of its own, as Ash's, has its barrier in an effect.
        ReadEffectMeshes(call, assembly, groups, swaps, files, files.body.empty() && files.barrier.empty(), files.barrier.empty() && (files.body.empty() || shield));
        return files;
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

    void ReadRush(const Call& call, const Json& bot, PieceLook& look) {
        constexpr int MovementSlot = 199, PreHitDelay = 1016;
        constexpr float UnitsPerTableUnit = 16;
        const float speed = NumberIn(ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"m_fseekingspeedfeetpersec"}), "m_fseekingspeedfeetpersec", 0);
        if (!(speed > 0)) return;
        for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array())) {
            if (IntOf(entry, "SLOT_USED_VALUE_ID") != MovementSlot) continue;
            const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID"));
            const Json modes = device.is_object() ? device.value("DATA_SET_DEVICE_MODES", Json::array()) : Json::array();
            if (modes.empty()) return;
            look.rushDevice = IntOf(entry, "DEVICE_ID");
            look.rushGathers = (std::max)(ModeValue(modes.front(), PreHitDelay), 0.0f);
            look.rushSpeed = speed * UnitsPerTableUnit;
        }
    }

    void ReadIllusion(const Call& call, const Json& bot, const std::map<int, int>& swaps, PieceLook& look) {
        constexpr int ShatterSlotValue = 204, CustomValue1 = 1049;
        const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", IntOf(bot, "CORE_ASM_ID"));
        if (look.name != "TgPawn_Illusion" || !assembly.is_object()) return;
        for (const auto& effect : assembly.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
            const std::string group = EffectGroupName(call, effect);
            if (OverlayMaterials* const materials = group == "generic3" ? &look.seeThrough : group == "generic2" ? &look.pulsing : nullptr) *materials = OverlayOfEffect(call, RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID"))));
        }
        look.fadeSeconds = NumberIn(ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"m_ftimeddestroyedfxduration"}), "m_ftimeddestroyedfxduration", 0);
        for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array()))
            if (IntOf(entry, "SLOT_USED_VALUE_ID") == ShatterSlotValue) look.shatterSeconds = DeployableModeValue(call, entry, CustomValue1);
        ReadGroupEffects(call, assembly, {{"illusiondestroyed", &PieceLook::gone}, {"illusionshattered", &PieceLook::blast}, {"illusionshattertrail", &PieceLook::shatterTrail}}, swaps, look);
    }

    PieceFiles ReadPetFiles(const Call& call, const WornPiece& pet) {
        OpenTables(call);
        PieceFiles files;
        files.look = std::make_shared<PieceLook>();
        auto& look = *files.look;
        const Json row = RowOf(call, "DATA_SET_BOTS", "BOT_ID", pet.id);
        if (!row.is_object()) return files;
        const std::string className = ResourceName(call, IntOf(row, "PAWN_CLASS_RES_ID"));
        look.name = className.substr(className.rfind('.') + 1);
        look.champion = SkeletonOf(call, row).is_object() && IntOf(row, "BODY_ASM_ID");
        ReadOutlineAndSign(call, IntOf(row, "PAWN_CLASS_RES_ID"), "m_busesilhouettes", look);
        Look worn;
        worn.skin = pet.skin;
        const auto swaps = SkinEffectSwaps(call, worn);
        ReadIllusion(call, row, swaps, look);
        if (look.champion && IntOf(row, "CORE_ASM_ID")) return files;
        const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", WornAssembly(call, IntOf(row, "BODY_ASM_ID"), pet.skin));
        if (!assembly.is_object()) return files;
        look.scale = FloatOf(assembly, "SCALE", 1);
        // The payload's team ring round it (PushObjective Prox Active), and a body-only pet's own glow, as Luna's.
        ReadGroupEffects(call, assembly, {{"alwayson", &PieceLook::always}, {"iofoxwispform", &PieceLook::wisp}}, swaps, look);
        // A pawn's hang from its mesh and grow with it: the payload's ring runs where its push area ends.
        for (Effects::Placed& placed : look.always)
            placed.scale *= look.scale;
        ReadRush(call, row, look);
        if (const auto mesh = FindDressedMesh(call, assembly)) files.body = ReadPieceMesh(call, *mesh, true);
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
            if (const auto mesh = FindAnyMesh(call, meshName)) files.mesh = ReadPieceMesh(call, Dressed(call, *mesh, row), true);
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
