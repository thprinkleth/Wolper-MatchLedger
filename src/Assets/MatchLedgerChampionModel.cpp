#include "Assets/MatchLedgerChampionModel.h"

#include <emmintrin.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numbers>
#include <set>
#include <stdexcept>
#include <utility>
#include "Assets/MatchLedgerChampionLook.h"
#include "Support/MatchLedgerGlb.h"
#include "Support/MatchLedgerMath.h"

namespace MatchLedger::ChampionModel {
    namespace {
        using Json = nlohmann::json;

        constexpr std::size_t MaxJoints = 255; // A vertex names its joints in a byte.
        constexpr float RotationSteps = 32767;
        // Values this close count as not moving: about 0.01 degrees, or 0.2 mm on the largest sets.
        constexpr int StillSteps = 2;
        constexpr int ComponentUnsignedByte = 5121, ComponentUnsignedShort = 5123;

        int Lower(char c) {
            return std::tolower(static_cast<unsigned char>(c));
        }

        std::array<std::int8_t, 4> PackNormal(const float* normal) {
            const auto pack = [](float value) { return static_cast<std::int8_t>(std::lround(std::clamp(value, -1.0f, 1.0f) * 127)); };
            return {pack(normal[0]), pack(normal[1]), pack(normal[2]), 0};
        }

        // The largest takes the rounding, so that they still add up exactly.
        std::array<std::uint8_t, 4> PackWeights(const float* weights) {
            std::array<std::uint8_t, 4> packed{};
            int sum = 0, largest = 0;
            for (int i = 0; i < 4; ++i) {
                packed[i] = static_cast<std::uint8_t>(std::lround(std::clamp(weights[i], 0.0f, 1.0f) * 255));
                sum += packed[i];
                if (weights[i] > weights[largest]) largest = i;
            }
            packed[largest] = static_cast<std::uint8_t>(packed[largest] + 255 - sum);
            return packed;
        }

        std::array<std::uint16_t, 4> ReadJoints(const Glb::Slice& joints, int componentType, std::size_t vertex) {
            const std::uint8_t* at = joints.data + vertex * joints.stride;
            std::array<std::uint16_t, 4> read{};
            if (componentType == ComponentUnsignedShort) {
                std::memcpy(read.data(), at, 8);
            } else {
                for (int i = 0; i < 4; ++i)
                    read[i] = at[i];
            }
            return read;
        }

        // The file's skin: joints as nodes, and who hangs from whom.
        struct FileSkeleton {
            std::vector<int> nodes;
            std::vector<int> parents;
            std::vector<std::vector<int>> children;
        };

        FileSkeleton ReadSkeleton(const Json& root) {
            FileSkeleton skeleton;
            const auto& nodes = root.at("nodes");
            std::vector<int> jointOfNode(nodes.size(), -1);
            for (const auto& node : root.at("skins").at(0).at("joints")) {
                jointOfNode.at(node.get<std::size_t>()) = static_cast<int>(skeleton.nodes.size());
                skeleton.nodes.push_back(node.get<int>());
            }
            skeleton.parents.assign(skeleton.nodes.size(), -1);
            skeleton.children.resize(skeleton.nodes.size());
            for (std::size_t joint = 0; joint < skeleton.nodes.size(); ++joint) {
                const auto& node = nodes.at(skeleton.nodes[joint]);
                const auto children = node.find("children");
                if (children == node.end()) continue;
                for (const auto& child : *children) {
                    const int childJoint = jointOfNode.at(child.get<std::size_t>());
                    if (childJoint < 0) continue;
                    skeleton.parents[childJoint] = static_cast<int>(joint);
                    skeleton.children[joint].push_back(childJoint);
                }
            }
            return skeleton;
        }

        // Keeps what the vertices hang from and renumbers it, parents first.
        std::vector<int> KeepJoints(const Json& root, const FileSkeleton& skeleton, const std::vector<bool>& used, JointTree& tree) {
            std::vector<bool> keep(skeleton.nodes.size(), false);
            for (std::size_t joint = 0; joint < used.size(); ++joint)
                if (used[joint])
                    for (int at = static_cast<int>(joint); at >= 0 && !keep[at]; at = skeleton.parents[at])
                        keep[at] = true;

            std::vector<int> renumbered(skeleton.nodes.size(), -1);
            const Json& nodes = root.at("nodes");
            const auto visit = [&](auto& self, int joint, int parent) -> void {
                const int kept = static_cast<int>(tree.parents.size());
                renumbered[joint] = kept;
                tree.parents.push_back(parent);
                tree.ends.push_back(0);
                tree.joints[nodes.at(skeleton.nodes[joint]).value("name", std::string())] = kept;
                for (const int child : skeleton.children[joint])
                    if (keep[child]) self(self, child, kept);
                tree.ends[kept] = static_cast<int>(tree.parents.size());
            };

            for (std::size_t joint = 0; joint < keep.size(); ++joint)
                if (keep[joint] && (skeleton.parents[joint] < 0 || !keep[skeleton.parents[joint]])) visit(visit, static_cast<int>(joint), -1);
            if (tree.parents.size() > MaxJoints) throw std::runtime_error("joints");
            return renumbered;
        }

        // Strix's rifle and pistol hang from joints with these words, whatever a skin's materials do:
        // one skin puts both weapons in one material and another has a third material across both.
        WeaponForm FormNamed(std::string_view joint) {
            return joint.find("pistol") != std::string_view::npos ? WeaponForm::Swapped : joint.find("sniper") != std::string_view::npos ? WeaponForm::Main : WeaponForm::Any;
        }

        std::vector<std::string_view> NamesInOrder(const Body& mesh) {
            std::vector<std::string_view> names(mesh.parents.size());
            for (const auto& [name, joint] : mesh.joints)
                names[joint] = name;
            return names;
        }

        // By the kept joints' new places, each joint's inverse bind matrix from the file's skin.
        std::vector<JointRows> ReadInverseBind(const Glb::File& glb, const std::vector<int>& renumbered, std::size_t kept) {
            const auto matrices = glb.Accessor(glb.root.at("skins").at(0).at("inverseBindMatrices").get<int>(), 64);
            if (matrices.count != renumbered.size()) throw std::runtime_error("inverse bind");
            std::vector<JointRows> inverseBind(kept);
            for (std::size_t joint = 0; joint < renumbered.size(); ++joint) {
                if (renumbered[joint] < 0) continue;
                float columns[16];
                std::memcpy(columns, matrices.data + joint * matrices.stride, 64);
                auto& rows = inverseBind[renumbered[joint]].rows;
                for (int row = 0; row < 3; ++row)
                    for (int column = 0; column < 4; ++column)
                        rows[row][column] = columns[column * 4 + row];
            }
            return inverseBind;
        }

        // How the exporter turned a joint of a mesh: the game's axes of it at rest along the exported ones, which are the rows
        // of its inverse bind.
        Axes ExportedTurn(const Axes& rest, const JointRows& inverseBind) {
            Axes turn{};
            for (int axis = 0; axis < 3; ++axis)
                for (int row = 0; row < 3; ++row)
                    turn[axis][row] = rest[axis][0] * inverseBind.rows[row][0] + rest[axis][1] * inverseBind.rows[row][1] + rest[axis][2] * inverseBind.rows[row][2];
            return turn;
        }

        // Clips::gameAxes, from the rest of the mesh that plays the clips.
        std::vector<Axes> GameAxesOf(const Clips& clips, const std::vector<JointRows>& inverseBind, const JointAxes& rest) {
            constexpr Axes OnlySwapped{{{1, 0, 0}, {0, 0, 1}, {0, 1, 0}}};
            std::vector<Axes> axes(clips.parents.size(), OnlySwapped);
            for (const auto& [name, joint] : clips.joints)
                if (const auto found = rest.find(name); found != rest.end()) axes[static_cast<std::size_t>(joint)] = ExportedTurn(found->second, inverseBind[static_cast<std::size_t>(joint)]);
            return axes;
        }

        // The body's joints and then the weapon's, each to the joint of the clips with its name, as the game hangs a weapon or
        // a pair of arms on the joints of the mesh that plays the clips, whose rest clipsRest is.
        void FillPalette(Clips& clips, const Body& body, const Body* weapon, const JointAxes& clipsRest) {
            const auto boundTo = [&](const Body& mesh, std::size_t joint, std::string_view name, int clipsJoint) {
                const JointRows& own = mesh.inverseBind[joint];
                const auto rest = mesh.restAxes.find(name);
                if (rest == mesh.restAxes.end() || !clipsRest.contains(name)) return own;
                const Axes from = ExportedTurn(rest->second, own), &to = clips.gameAxes[static_cast<std::size_t>(clipsJoint)];
                JointRows bound{};
                for (int row = 0; row < 3; ++row)
                    for (int axis = 0; axis < 3; ++axis)
                        for (int each = 0; each < 3; ++each)
                            for (int column = 0; column < 4; ++column)
                                bound.rows[row][column] += to[axis][row] * from[axis][each] * own.rows[each][column];
                return bound;
            };

            clips.bodyEntries = body.parents.size();
            clips.palette.resize(clips.bodyEntries + (weapon ? weapon->parents.size() : 0));
            const std::vector<std::string_view> bodyNames = NamesInOrder(body);
            for (std::size_t joint = 0; joint < bodyNames.size(); ++joint) {
                PaletteEntry& entry = clips.palette[joint];
                const int parent = body.parents[joint];
                entry.joint = clips.FindJoint(bodyNames[joint]);
                if (entry.joint >= 0) {
                    entry.inverseBind = boundTo(body, joint, bodyNames[joint], entry.joint);
                } else if (parent >= 0) {
                    // First-person clips are the weapon's, and some arms have a twist joint of their own.
                    entry.joint = clips.palette[parent].joint;
                    entry.inverseBind = clips.palette[parent].inverseBind;
                } else {
                    throw std::runtime_error("missing joint");
                }
            }
            if (!weapon) return;
            const std::vector<std::string_view> names = NamesInOrder(*weapon);
            PaletteEntry* const entries = clips.palette.data() + clips.bodyEntries;
            for (std::size_t joint = 0; joint < names.size(); ++joint) {
                PaletteEntry& entry = entries[joint];
                const int parent = weapon->parents[joint];
                entry.joint = clips.FindJoint(names[joint]);
                if (entry.joint >= 0) {
                    entry.inverseBind = boundTo(*weapon, joint, names[joint], entry.joint);
                } else if (parent >= 0) {
                    // Some skins' extras aren't in the body's skeleton at all, and go with what they hang from.
                    entry.joint = entries[parent].joint;
                    entry.inverseBind = entries[parent].inverseBind;
                }
                if (parent >= 0 && entries[parent].form != WeaponForm::Any) {
                    entry.form = entries[parent].form;
                    entry.collapsesTo = entries[parent].collapsesTo;
                } else if (const WeaponForm form = FormNamed(names[joint]); form != WeaponForm::Any) {
                    entry.form = form;
                    entry.collapsesTo = entry.joint;
                }
            }
            for (const auto& [name, joint] : clips.joints)
                if (name.starts_with("prop") || name.find("wep_root") != std::string::npos) clips.weaponPlacers.push_back(joint);
        }

        std::vector<int> FindHands(const Clips& clips) {
            const auto either = [&clips](std::string_view plain, std::string_view marked) {
                const int joint = clips.FindJoint(plain);
                return joint >= 0 ? joint : clips.FindJoint(marked);
            };

            const int right = either("r_hand", "r_hand_bn"), left = either("l_hand", "l_hand_bn");
            return right >= 0 && left >= 0 ? std::vector<int>{right, left} : std::vector<int>{};
        }
    } // namespace

    bool NameOrder::operator()(std::string_view a, std::string_view b) const {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) { return Lower(x) < Lower(y); });
    }

    int JointTree::FindJoint(std::string_view name) const {
        const auto found = joints.find(name);
        return found == joints.end() ? -1 : found->second;
    }

    int Clips::Find(std::string_view name) const {
        const auto found = names.find(name);
        return found == names.end() ? -1 : found->second;
    }

    namespace {
        // One image at half the size of two decoded ones, each of its pixels made from theirs at the same place. A
        // missing one reads as black, and with both missing there is no image.
        template<typename Pick>
        Image Combined(const Image& first, const Image& second, Pick&& pick) {
            const Image& sized = first.mips.empty() ? second : first;
            if (sized.mips.empty()) return {};
            const Mip& like = sized.mips[sized.mips.size() > 1 ? 1 : 0];
            Mip top{like.width, like.height, std::vector<std::uint8_t>(std::size_t{like.width} * like.height * 4)};
            const auto levelOf = [&top](const Image& image) -> const Mip* {
                if (image.mips.empty()) return nullptr;
                for (const Mip& mip : image.mips)
                    if (mip.width == top.width && mip.height == top.height) return &mip;
                return &image.mips.front();
            };

            const Mip* const from[2] = {levelOf(first), levelOf(second)};
            static constexpr std::uint8_t Black[4] = {};
            for (unsigned y = 0; y < top.height; ++y) {
                for (unsigned x = 0; x < top.width; ++x) {
                    const std::uint8_t* pixel[2];
                    for (int i = 0; i < 2; ++i)
                        pixel[i] = from[i] ? from[i]->rgba.data() + (std::size_t{y * from[i]->height / top.height} * from[i]->width + x * from[i]->width / top.width) * 4 : Black;
                    pick(pixel[0], pixel[1], top.rgba.data() + (std::size_t{y} * top.width + x) * 4);
                }
            }
            return WithSmallerCopies(std::move(top));
        }

        // Into the order Body keeps its sections in, with look following. A solid one with no colour of its own goes.
        void ArrangeSections(Body& body, ChampionLook::Look* look) {
            const std::vector<Section> sections = std::exchange(body.sections, {});
            const std::vector<std::uint32_t> indices = std::exchange(body.indices, {});
            std::vector<ChampionLook::Material> materials;
            enum Layer {
                Solid,
                SeeThrough,
                OnDemand
            };
            const auto addLayer = [&](Layer wanted) {
                for (std::size_t at = 0; at < sections.size(); ++at) {
                    Section section = sections[at];
                    section.seeThrough = look && look->materials[at].pixelShader >= 0 && look->materials[at].blend >= ChampionLook::Blend::Translucent;
                    const Layer layer = section.onDemand ? OnDemand : section.seeThrough ? SeeThrough : Solid;
                    if (layer != wanted || (layer == Solid && section.image < 0)) continue;
                    const auto first = indices.begin() + section.firstIndex;
                    section.firstIndex = static_cast<std::uint32_t>(body.indices.size());
                    body.indices.insert(body.indices.end(), first, first + section.indexCount);
                    body.sections.push_back(section);
                    if (look) materials.push_back(std::move(look->materials[at]));
                }
                return static_cast<std::uint32_t>(body.indices.size());
            };

            body.solidIndices = addLayer(Solid);
            body.steadyIndices = addLayer(SeeThrough);
            addLayer(OnDemand);
            if (look) look->materials = std::move(materials);
        }

        // With the sections and the look in Body's order.
        bool DrawnByLook(const ChampionLook::Look* look, std::size_t section) {
            return look && look->materials[section].pixelShader >= 0;
        }

        // The rest of what the sections the look doesn't draw are lit with, made once for those that share a material.
        void AddLitImages(Body& body, Glb::MaterialImages& images, const ChampionLook::Look* look) {
            std::map<int, Section> litOf;
            std::set<int> halvedNormals;
            const auto keep = [&body](Image image) {
                if (image.mips.empty()) return -1;
                body.images.push_back(std::move(image));
                return static_cast<int>(body.images.size()) - 1;
            };

            for (std::size_t at = 0; at < body.sections.size(); ++at) {
                if (DrawnByLook(look, at)) continue;
                Section& section = body.sections[at];
                const int material = section.slot;
                auto lit = litOf.find(material);
                if (lit == litOf.end()) {
                    Section made;
                    // Another material gives these images other meanings, or has none.
                    if (section.shading.character || section.shading.secondMaster) {
                        made.normal = images.Normal(material);
                        // At half size, as the other two: from where the view stands the rest can't be told, and it is three quarters of the memory.
                        if (made.normal >= 0 && body.images[static_cast<std::size_t>(made.normal)].mips.size() > 1 && halvedNormals.insert(made.normal).second) body.images[static_cast<std::size_t>(made.normal)].mips.erase(body.images[static_cast<std::size_t>(made.normal)].mips.begin());
                    }
                    if (section.shading.secondMaster) {
                        // Its first mask's blue sets the highlight's power, as 3 + 37 x blue.
                        const Image specular = images.Parameter(material, "specular"), mask = images.Parameter(material, "mask_01");
                        made.specular = keep(Combined(specular, mask, [](const std::uint8_t* color, const std::uint8_t* first, std::uint8_t* out) {
                            std::copy_n(color, 3, out);
                            out[3] = first[2];
                        }));
                    } else if (section.shading.character) {
                        // The character material's parameters by the names the game gives them: the first mask's blue picks the
                        // tighter highlight, its red is metal and its green glows; the second's green takes the rim and its blue is skin.
                        const Image specular = images.Parameter(material, "specular"), mask = images.Parameter(material, "rgbmask"), secondMask = images.Parameter(material, "rgbmask 2");
                        made.specular = keep(Combined(specular, mask, [](const std::uint8_t* color, const std::uint8_t* first, std::uint8_t* out) {
                            std::copy_n(color, 3, out);
                            out[3] = first[2];
                        }));
                        made.masks = keep(Combined(mask, secondMask, [](const std::uint8_t* first, const std::uint8_t* second, std::uint8_t* out) {
                            out[0] = first[0];
                            out[1] = first[1];
                            out[2] = second[1];
                            out[3] = second[2];
                        }));
                    }
                    lit = litOf.emplace(material, std::move(made)).first;
                }
                section.normal = lit->second.normal;
                section.specular = lit->second.specular;
                section.masks = lit->second.masks;
            }
        }

        // Where the look draws a section, its own image is only for a device that refuses the look's shaders: a small copy
        // does, for a small part of the memory.
        void ShrinkCoveredImages(Body& body, const ChampionLook::Look& look) {
            constexpr unsigned Largest = 64;
            std::vector<bool> drawn(body.images.size(), false);
            for (std::size_t at = 0; at < body.sections.size(); ++at) {
                if (DrawnByLook(&look, at)) continue;
                const Section& section = body.sections[at];
                for (const int image : {section.image, section.normal, section.specular, section.masks})
                    if (image >= 0) drawn[static_cast<std::size_t>(image)] = true;
            }
            for (std::size_t i = 0; i < drawn.size(); ++i)
                if (!drawn[i]) std::erase_if(body.images[i].mips, [](const Mip& mip) { return (std::max)(mip.width, mip.height) > Largest; });
        }

        // The files carry no tangents. Each vertex takes the image's directions across the triangles drawn with it.
        void AddTangents(Body& body) {
            std::vector<std::array<float, 6>> sums(body.vertices.size());
            for (std::size_t i = 0; i + 2 < body.indices.size(); i += 3) {
                const Vertex& a = body.vertices[body.indices[i]];
                const Vertex& b = body.vertices[body.indices[i + 1]];
                const Vertex& c = body.vertices[body.indices[i + 2]];
                const float du1 = b.uv[0] - a.uv[0], dv1 = b.uv[1] - a.uv[1], du2 = c.uv[0] - a.uv[0], dv2 = c.uv[1] - a.uv[1];
                const float det = du1 * dv2 - du2 * dv1;
                if (std::fabs(det) < 1e-12f) continue;
                std::array<float, 6> along{};
                for (int axis = 0; axis < 3; ++axis) {
                    const float e1 = b.position[axis] - a.position[axis], e2 = c.position[axis] - a.position[axis];
                    along[static_cast<std::size_t>(axis)] = (e1 * dv2 - e2 * dv1) / det;
                    along[static_cast<std::size_t>(axis) + 3] = (e2 * du1 - e1 * du2) / det;
                }
                for (std::size_t corner = 0; corner < 3; ++corner)
                    for (std::size_t k = 0; k < 6; ++k)
                        sums[body.indices[i + corner]][k] += along[k];
            }
            for (std::size_t v = 0; v < body.vertices.size(); ++v) {
                Vertex& vertex = body.vertices[v];
                const float n[3] = {vertex.normal[0] / 127.0f, vertex.normal[1] / 127.0f, vertex.normal[2] / 127.0f};
                const auto& sum = sums[v];
                const float onNormal = sum[0] * n[0] + sum[1] * n[1] + sum[2] * n[2];
                float t[3] = {sum[0] - n[0] * onNormal, sum[1] - n[1] * onNormal, sum[2] - n[2] * onNormal};
                float length = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                if (length < 1e-8f) {
                    // No image runs across it: any direction along the surface.
                    const float helper[3] = {std::fabs(n[2]) < 0.9f ? 0.0f : 1.0f, 0, std::fabs(n[2]) < 0.9f ? 1.0f : 0.0f};
                    t[0] = n[1] * helper[2] - n[2] * helper[1];
                    t[1] = n[2] * helper[0] - n[0] * helper[2];
                    t[2] = n[0] * helper[1] - n[1] * helper[0];
                    length = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                }
                const float side[3] = {n[1] * t[2] - n[2] * t[1], n[2] * t[0] - n[0] * t[2], n[0] * t[1] - n[1] * t[0]};
                const bool flipped = side[0] * sum[3] + side[1] * sum[4] + side[2] * sum[5] < 0;
                const float unit[3] = {t[0] / length, t[1] / length, t[2] / length};
                const auto packed = PackNormal(unit);
                std::copy(packed.begin(), packed.begin() + 3, vertex.tangent);
                vertex.tangent[3] = flipped ? -127 : 127;
            }
        }
    } // namespace

    std::shared_ptr<const Body> BakeMesh(std::vector<std::uint8_t> file, MeshKind kind, const ShadingOf& shadingOf, const LookOf& lookOf, JointAxes restAxes, const std::optional<ShownOnDemand>& onDemand) {
        const Glb::File glb = Glb::Open(std::move(file));
        const auto& root = glb.root;
        const FileSkeleton skeleton = ReadSkeleton(root);
        auto body = std::make_shared<Body>();
        std::vector<std::array<std::uint16_t, 4>> fileJoints;
        std::vector<bool> used(skeleton.nodes.size(), false);
        // Primitives usually share one set of vertices and differ in their indices.
        std::map<int, std::uint32_t> firstVertexOf;
        Glb::MaterialImages images(glb, body->images);
        std::map<int, Shading> shadings; // By material.
        std::vector<std::string> sectionMaterials;
        const auto add = [&](const Json& primitive) {
            const auto& attributes = primitive.at("attributes");
            const int positionAccessor = attributes.at("POSITION").get<int>();
            const auto positions = glb.Accessor(positionAccessor, 12);
            auto known = firstVertexOf.find(positionAccessor);
            if (known == firstVertexOf.end()) {
                const auto normals = glb.Accessor(attributes.at("NORMAL").get<int>(), 12);
                const auto uvs = glb.Accessor(attributes.at("TEXCOORD_0").get<int>(), 8);
                const auto secondUvs = attributes.contains("TEXCOORD_1") ? glb.Accessor(attributes.at("TEXCOORD_1").get<int>(), 8) : uvs;
                const int jointsAccessor = attributes.at("JOINTS_0").get<int>();
                const int jointType = root.at("accessors").at(jointsAccessor).at("componentType").get<int>();
                if (jointType != ComponentUnsignedByte && jointType != ComponentUnsignedShort) throw std::runtime_error("joint type");
                const auto joints = glb.Accessor(jointsAccessor, jointType == ComponentUnsignedShort ? 8 : 4);
                const auto weights = glb.Accessor(attributes.at("WEIGHTS_0").get<int>(), 16);
                if (normals.count != positions.count || uvs.count != positions.count || secondUvs.count != positions.count || joints.count != positions.count || weights.count != positions.count) throw std::runtime_error("attributes");
                known = firstVertexOf.emplace(positionAccessor, static_cast<std::uint32_t>(body->vertices.size())).first;
                for (std::size_t i = 0; i < positions.count; ++i) {
                    Vertex vertex{};
                    float normal[3], weight[4], secondUv[2];
                    std::memcpy(vertex.position, positions.data + i * positions.stride, 12);
                    std::memcpy(normal, normals.data + i * normals.stride, 12);
                    std::memcpy(vertex.uv, uvs.data + i * uvs.stride, 8);
                    std::memcpy(secondUv, secondUvs.data + i * secondUvs.stride, 8);
                    vertex.secondUv[0] = Math::FloatToHalf(secondUv[0]);
                    vertex.secondUv[1] = Math::FloatToHalf(secondUv[1]);
                    std::memcpy(weight, weights.data + i * weights.stride, 16);
                    const auto packedNormal = PackNormal(normal);
                    std::copy(packedNormal.begin(), packedNormal.end(), vertex.normal);
                    const auto packedWeights = PackWeights(weight);
                    std::copy(packedWeights.begin(), packedWeights.end(), vertex.weights);
                    fileJoints.push_back(ReadJoints(joints, jointType, i));
                    body->vertices.push_back(vertex);
                }
            }

            // Not what a player looks like to others: first-person props held out of the way until an
            // ability shows them, like Viktor's binoculars. A weapon's third-person mesh is itself made of
            // materials named for first person.
            const int material = primitive.value("material", -1);
            const std::string name = material >= 0 ? root.at("materials").at(material).value("name", std::string()) : std::string();
            if (kind == MeshKind::Body && name.ends_with("_1p")) return;
            const std::string* demandedIn = nullptr;
            if (onDemand)
                if (const auto found = onDemand->drawnIn.find(material); found != onDemand->drawnIn.end()) demandedIn = &found->second;
            Section section;
            section.image = images.Of(material);
            section.slot = material;
            section.onDemand = demandedIn != nullptr;
            const std::string& drawnIn = demandedIn ? *demandedIn : name;
            if (shadingOf) {
                auto shading = shadings.find(material);
                if (shading == shadings.end()) shading = shadings.emplace(material, shadingOf(drawnIn)).first;
                section.shading = shading->second;
            }
            section.firstIndex = static_cast<std::uint32_t>(body->indices.size());
            const int indexAccessor = primitive.at("indices").get<int>();
            const int indexType = root.at("accessors").at(indexAccessor).at("componentType").get<int>();
            const std::size_t indexSize = indexType == ComponentUnsignedShort ? 2 : 4;
            const auto indices = glb.Accessor(indexAccessor, indexSize);
            for (std::size_t i = 0; i < indices.count; ++i) {
                std::uint32_t value = 0;
                std::memcpy(&value, indices.data + i * indices.stride, indexSize);
                if (value >= positions.count) throw std::runtime_error("index");
                body->indices.push_back(known->second + value);
            }
            section.indexCount = static_cast<std::uint32_t>(body->indices.size()) - section.firstIndex;
            if (!section.indexCount) return;
            body->sections.push_back(section);
            sectionMaterials.push_back(drawnIn);
        };
        for (const auto& primitive : root.at("meshes").at(0).at("primitives"))
            add(primitive);
        const std::shared_ptr<ChampionLook::Look> look = lookOf ? lookOf(sectionMaterials) : nullptr;
        ArrangeSections(*body, look.get());
        AddLitImages(*body, images, look.get());
        if (look) ShrinkCoveredImages(*body, *look);
        body->look = look;
        if (body->sections.empty()) throw std::runtime_error("empty");
        AddTangents(*body);

        for (const std::uint32_t index : body->indices)
            for (int slot = 0; slot < 4; ++slot)
                if (body->vertices[index].weights[slot]) used.at(fileJoints[index][slot]) = true;
        const std::vector<int> renumbered = KeepJoints(root, skeleton, used, *body);
        for (std::size_t i = 0; i < body->vertices.size(); ++i) {
            for (int slot = 0; slot < 4; ++slot) {
                // A vertex no section draws can hang from a joint that wasn't kept.
                const int kept = body->vertices[i].weights[slot] ? renumbered.at(fileJoints[i][slot]) : 0;
                body->vertices[i].joints[slot] = static_cast<std::uint8_t>((std::max)(kept, 0));
            }
        }

        body->inverseBind = ReadInverseBind(glb, renumbered, body->parents.size());
        body->restAxes = std::move(restAxes);
        body->vertices.shrink_to_fit();
        body->indices.shrink_to_fit();
        return body;
    }

    std::shared_ptr<const Clips> BakeClips(std::vector<std::uint8_t> file, const Body& body, const Body* weapon, Viewpoint viewpoint, std::span<const std::string> keepJoints) {
        const Glb::File glb = Glb::Open(std::move(file));
        const auto& root = glb.root;
        const auto animations = root.find("animations");
        if (animations == root.end() || animations->empty()) throw std::runtime_error("no clips");
        const auto& nodes = root.at("nodes");
        const FileSkeleton skeleton = ReadSkeleton(root);
        std::vector<bool> used(skeleton.nodes.size(), false);
        const NameOrder order;
        std::vector<int> asked;
        for (std::size_t joint = 0; joint < used.size(); ++joint) {
            const std::string name = nodes.at(skeleton.nodes[joint]).value("name", std::string());
            used[joint] = body.FindJoint(name) >= 0 || (weapon && weapon->FindJoint(name) >= 0);
            if (!used[joint] && std::any_of(keepJoints.begin(), keepJoints.end(), [&](const std::string& kept) { return !order(name, kept) && !order(kept, name); })) asked.push_back(static_cast<int>(joint));
        }

        // What is only asked for stays while it fits: a set at the limit keeps what it draws.
        std::vector<bool> staying(used.size(), false);
        std::size_t count = 0;
        const auto addWithParents = [&](int joint, bool really) {
            std::size_t added = 0;
            for (int at = joint; at >= 0 && !staying[at]; at = skeleton.parents[at], ++added)
                if (really) staying[at] = true;
            return added;
        };

        for (std::size_t joint = 0; joint < used.size(); ++joint)
            if (used[joint]) count += addWithParents(static_cast<int>(joint), true);
        for (const int joint : asked) {
            if (count + addWithParents(joint, false) > MaxJoints) continue;
            count += addWithParents(joint, true);
            used[joint] = true;
        }

        auto clips = std::make_shared<Clips>();
        const std::vector<int> renumbered = KeepJoints(root, skeleton, used, *clips);
        std::vector<int> jointOfNode(nodes.size(), -1);
        for (std::size_t joint = 0; joint < renumbered.size(); ++joint)
            jointOfNode.at(skeleton.nodes[joint]) = renumbered[joint];
        const std::size_t jointCount = clips->parents.size();
        const Body& playing = viewpoint == Viewpoint::FirstPerson && weapon ? *weapon : body;
        clips->gameAxes = GameAxesOf(*clips, ReadInverseBind(glb, renumbered, jointCount), playing.restAxes);
        FillPalette(*clips, body, weapon, playing.restAxes);
        if (viewpoint == Viewpoint::FirstPerson) {
            clips->firstPerson = true;
            clips->hands = FindHands(*clips);
        }

        // The whole set's reach decides the fixed point of its translations.
        float reach = 0;
        for (const auto& animation : *animations) {
            const auto& samplers = animation.at("samplers");
            for (const auto& channel : animation.at("channels")) {
                const auto& target = channel.at("target");
                if (jointOfNode.at(target.at("node").get<std::size_t>()) < 0 || target.at("path") != "translation") continue;
                const auto values = glb.Accessor(samplers.at(channel.at("sampler").get<int>()).at("output").get<int>(), 12);
                for (std::size_t i = 0; i < values.count; ++i) {
                    float value[3];
                    std::memcpy(value, values.data + i * values.stride, 12);
                    for (const float component : value)
                        reach = (std::max)(reach, std::abs(component));
                }
            }
        }

        clips->metresPerStep = (std::max)(reach, 0.001f) / RotationSteps;
        std::map<PackedValue, std::uint32_t> stillValues;
        std::vector<PackedValue> run;
        const auto store = [&]() -> std::pair<std::uint32_t, bool> {
            const bool moves = std::any_of(run.begin(), run.end(), [&](const PackedValue& value) {
                for (int i = 0; i < 4; ++i)
                    if (std::abs(value[i] - run[0][i]) > StillSteps) return true;
                return false;
            });
            if (moves) {
                const auto at = static_cast<std::uint32_t>(clips->values.size());
                clips->values.insert(clips->values.end(), run.begin(), run.end());
                return {at, true};
            }
            const auto [known, added] = stillValues.try_emplace(run[0], static_cast<std::uint32_t>(clips->values.size()));
            if (added) clips->values.push_back(run[0]);
            return {known->second, false};
        };

        constexpr std::uint32_t NoValue = 0x7fffffff;
        for (const auto& animation : *animations) {
            const auto& samplers = animation.at("samplers");
            Clip clip;
            clip.name = animation.value("name", std::string());
            clip.firstTrack = clips->tracks.size();
            const auto times = glb.Accessor(samplers.at(0).at("input").get<int>(), 4);
            clip.frames = static_cast<int>(times.count);
            if (clip.frames < 1) throw std::runtime_error("clip");
            std::memcpy(&clip.seconds, times.data + (times.count - 1) * times.stride, 4);
            clips->tracks.resize(clips->tracks.size() + jointCount, Track{NoValue, 0, NoValue, 0});
            Track* tracks = clips->tracks.data() + clip.firstTrack;
            for (const auto& channel : animation.at("channels")) {
                const auto& target = channel.at("target");
                const int joint = jointOfNode.at(target.at("node").get<std::size_t>());
                if (joint < 0) continue;
                const bool rotation = target.at("path") == "rotation";
                if (!rotation && target.at("path") != "translation") continue;
                const auto values = glb.Accessor(samplers.at(channel.at("sampler").get<int>()).at("output").get<int>(), rotation ? 16 : 12);
                if (static_cast<int>(values.count) != clip.frames) throw std::runtime_error("track");
                run.resize(values.count);
                for (std::size_t i = 0; i < values.count; ++i) {
                    float value[4]{};
                    std::memcpy(value, values.data + i * values.stride, rotation ? 16 : 12);
                    // The two signs of a quaternion are one rotation, but only one blends the short way.
                    if (rotation && i && value[0] * run[i - 1][0] + value[1] * run[i - 1][1] + value[2] * run[i - 1][2] + value[3] * run[i - 1][3] < 0)
                        for (float& component : value)
                            component = -component;
                    const float perStep = rotation ? RotationSteps : 1 / clips->metresPerStep;
                    for (int c = 0; c < 4; ++c)
                        run[i][c] = static_cast<std::int16_t>(std::lround(std::clamp(value[c] * perStep, -RotationSteps, RotationSteps)));
                }
                const auto [at, moves] = store();
                if (rotation) {
                    tracks[joint].rotationAt = at;
                    tracks[joint].rotationMoves = moves;
                } else {
                    tracks[joint].translationAt = at;
                    tracks[joint].translationMoves = moves;
                }
            }
            for (std::size_t joint = 0; joint < jointCount; ++joint)
                if (tracks[joint].rotationAt == NoValue || tracks[joint].translationAt == NoValue) throw std::runtime_error("missing track");
            clips->names.try_emplace(clip.name, static_cast<int>(clips->all.size()));
            clips->all.push_back(std::move(clip));
        }

        clips->tracks.shrink_to_fit();
        clips->values.shrink_to_fit();
        return clips;
    }

    namespace {
        __m128 Unpack(const PackedValue& value) {
            const __m128i packed = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(value.data()));
            return _mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpacklo_epi16(packed, packed), 16));
        }

        __m128 Mix(__m128 from, __m128 to, __m128 amount) {
            return _mm_add_ps(from, _mm_mul_ps(_mm_sub_ps(to, from), amount));
        }

        float Dot(__m128 a, __m128 b) {
            const __m128 product = _mm_mul_ps(a, b);
            const __m128 pairs = _mm_add_ps(product, _mm_shuffle_ps(product, product, _MM_SHUFFLE(2, 3, 0, 1)));
            return _mm_cvtss_f32(_mm_add_ss(pairs, _mm_shuffle_ps(pairs, pairs, _MM_SHUFFLE(1, 0, 3, 2))));
        }

        // Blends the short way round. The result needn't be unit length: it stays in steps and
        // RowsOf normalises.
        __m128 MixRotation(__m128 from, __m128 to, float amount) {
            if (Dot(from, to) < 0) to = _mm_sub_ps(_mm_setzero_ps(), to);
            return Mix(from, to, _mm_set1_ps(amount));
        }

        // a * b of two quaternions: b first, then a.
        __m128 MultiplyRotations(__m128 a, __m128 b) {
            alignas(16) float p[4], q[4], r[4];
            _mm_store_ps(p, a);
            _mm_store_ps(q, b);
            r[0] = p[3] * q[0] + p[0] * q[3] + p[1] * q[2] - p[2] * q[1];
            r[1] = p[3] * q[1] - p[0] * q[2] + p[1] * q[3] + p[2] * q[0];
            r[2] = p[3] * q[2] + p[0] * q[1] - p[1] * q[0] + p[2] * q[3];
            r[3] = p[3] * q[3] - p[0] * q[0] - p[1] * q[1] - p[2] * q[2];
            return _mm_load_ps(r);
        }

        __m128 Unit(__m128 rotation) {
            return _mm_div_ps(rotation, _mm_set1_ps(std::sqrt(Dot(rotation, rotation))));
        }

        // A joint's turn against the model, from its own and those of everything it hangs from.
        template<typename Turn>
        __m128 ModelTurn(const Clips& clips, int joint, const Turn& turnOf) {
            int chain[MaxJoints], length = 0;
            for (int at = joint; at >= 0; at = clips.parents[at])
                chain[length++] = at;
            __m128 turn = _mm_setr_ps(0, 0, 0, 1);
            while (length > 0)
                turn = MultiplyRotations(turn, Unit(turnOf(chain[--length])));
            return turn;
        }

        struct Sample {
            __m128 rotation, translation;
        };

        class Sampler {
        public:
            Sampler(const Clips& clips, const Clip& clip, float time) : values_(clips.values.data()), tracks_(clips.tracks.data() + clip.firstTrack), perStep_(_mm_setr_ps(clips.metresPerStep, clips.metresPerStep, clips.metresPerStep, 0)) {
                const float position = clip.seconds > 0 ? std::clamp(time / clip.seconds, 0.0f, 1.0f) * static_cast<float>(clip.frames - 1) : 0;
                frame_ = (std::min)(static_cast<int>(position), clip.frames - 1);
                next_ = (std::min)(frame_ + 1, clip.frames - 1);
                amount_ = _mm_set1_ps(position - static_cast<float>(frame_));
            }
            Sample At(int joint) const {
                const Track& track = tracks_[joint];
                return {Value(track.rotationAt, track.rotationMoves), _mm_mul_ps(Value(track.translationAt, track.translationMoves), perStep_)};
            }

        private:
            __m128 Value(std::uint32_t at, bool moves) const {
                const PackedValue* values = values_ + at;
                return moves ? Mix(Unpack(values[frame_]), Unpack(values[next_]), amount_) : Unpack(*values);
            }
            const PackedValue* values_;
            const Track* tracks_;
            __m128 perStep_, amount_;
            int frame_ = 0, next_ = 0;
        };

        // Any length of quaternion gives a pure rotation.
        void RowsOf(__m128 rotation, __m128 translation, __m128* rows) {
            alignas(16) float q[4], t[4];
            _mm_store_ps(q, rotation);
            _mm_store_ps(t, translation);
            const float scale = 2 / (q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            const float xx = q[0] * q[0] * scale, yy = q[1] * q[1] * scale, zz = q[2] * q[2] * scale;
            const float xy = q[0] * q[1] * scale, xz = q[0] * q[2] * scale, yz = q[1] * q[2] * scale;
            const float wx = q[3] * q[0] * scale, wy = q[3] * q[1] * scale, wz = q[3] * q[2] * scale;
            rows[0] = _mm_setr_ps(1 - yy - zz, xy - wz, xz + wy, t[0]);
            rows[1] = _mm_setr_ps(xy + wz, 1 - xx - zz, yz - wx, t[1]);
            rows[2] = _mm_setr_ps(xz - wy, yz + wx, 1 - xx - yy, t[2]);
        }

        void Multiply(const __m128* a, const __m128* b, __m128* out) {
            const __m128 lastColumn = _mm_castsi128_ps(_mm_setr_epi32(0, 0, 0, -1));
            for (int i = 0; i < 3; ++i) {
                const __m128 row = a[i];
                __m128 sum = _mm_mul_ps(_mm_shuffle_ps(row, row, _MM_SHUFFLE(0, 0, 0, 0)), b[0]);
                sum = _mm_add_ps(sum, _mm_mul_ps(_mm_shuffle_ps(row, row, _MM_SHUFFLE(1, 1, 1, 1)), b[1]));
                sum = _mm_add_ps(sum, _mm_mul_ps(_mm_shuffle_ps(row, row, _MM_SHUFFLE(2, 2, 2, 2)), b[2]));
                out[i] = _mm_add_ps(sum, _mm_and_ps(row, lastColumn));
            }
        }

        void Resize(__m128* rows, float size) {
            const __m128 by = _mm_setr_ps(size, size, size, 1);
            for (int row = 0; row < 3; ++row)
                rows[row] = _mm_mul_ps(rows[row], by);
        }

        // Between where two joints' matrices put them.
        float DistanceSquared(const __m128* a, const __m128* b) {
            float sum = 0;
            for (int row = 0; row < 3; ++row) {
                const __m128 difference = _mm_sub_ps(a[row], b[row]);
                const float along = _mm_cvtss_f32(_mm_shuffle_ps(difference, difference, _MM_SHUFFLE(3, 3, 3, 3)));
                sum += along * along;
            }
            return sum;
        }

        // A vector turned by a unit quaternion.
        __m128 Turned(__m128 rotation, __m128 vector) {
            alignas(16) float q[4], v[4];
            _mm_store_ps(q, rotation);
            _mm_store_ps(v, vector);
            const float cx = q[1] * v[2] - q[2] * v[1] + q[3] * v[0], cy = q[2] * v[0] - q[0] * v[2] + q[3] * v[1], cz = q[0] * v[1] - q[1] * v[0] + q[3] * v[2];
            return _mm_setr_ps(v[0] + 2 * (q[1] * cz - q[2] * cy), v[1] + 2 * (q[2] * cx - q[0] * cz), v[2] + 2 * (q[0] * cy - q[1] * cx), 0);
        }

        // As the engine's aim offset node: in joint order, each of the profile's bones turns in the model's space on top of
        // what the bones above it took, keeps its place and moves by the offset's translation.
        void ApplyAim(const Clips& clips, const PoseAim& aim, Sample* local) {
            constexpr std::size_t Centre = 1, Down = 2, Middle = 3, Right = 6;
            const AimProfile& profile = *aim.profile;
            const int jointCount = static_cast<int>(clips.parents.size());
            const float share = (std::min)(std::abs(aim.pitch), 1.0f), aside = (std::min)(std::abs(aim.side), 1.0f);
            const std::size_t row = aim.pitch >= 0 ? 0 : Down, column = aim.side >= 0 ? Right : 0;
            // One column's offset at this pitch.
            const auto offsetIn = [&](const AimBone& bone, std::size_t of) {
                const AimBone::Offset& centre = bone.offsets[of + Centre];
                const AimBone::Offset& toward = bone.offsets[of + row];
                const __m128 moved = Mix(_mm_setr_ps(centre.move[0], centre.move[1], centre.move[2], 0), _mm_setr_ps(toward.move[0], toward.move[1], toward.move[2], 0), _mm_set1_ps(share));
                return Sample{MixRotation(_mm_loadu_ps(centre.turn.data()), _mm_loadu_ps(toward.turn.data()), share), moved};
            };

            const __m128 inverse = _mm_setr_ps(-1, -1, -1, 1), steps = _mm_set1_ps(RotationSteps);
            __m128 turn[MaxJoints], place[MaxJoints];
            std::size_t next = 0;
            for (int joint = 0; joint < jointCount && next < profile.bones.size(); ++joint) {
                const int parent = clips.parents[joint];
                const __m128 own = Unit(local[joint].rotation);
                turn[joint] = parent < 0 ? own : MultiplyRotations(turn[parent], own);
                place[joint] = parent < 0 ? local[joint].translation : _mm_add_ps(place[parent], Turned(turn[parent], local[joint].translation));
                const AimBone& bone = profile.bones[next];
                if (bone.joint != joint) continue;
                ++next;
                Sample offset = offsetIn(bone, Middle);
                if (aside > 0) {
                    const Sample side = offsetIn(bone, column);
                    offset = {MixRotation(offset.rotation, side.rotation, aside), Mix(offset.translation, side.translation, _mm_set1_ps(aside))};
                }
                turn[joint] = MultiplyRotations(Unit(offset.rotation), turn[joint]);
                place[joint] = _mm_add_ps(place[joint], offset.translation);
                if (parent < 0) {
                    local[joint] = {_mm_mul_ps(turn[joint], steps), place[joint]};
                    continue;
                }
                const __m128 undo = _mm_mul_ps(turn[parent], inverse);
                local[joint] = {_mm_mul_ps(MultiplyRotations(undo, turn[joint]), steps), Turned(undo, _mm_sub_ps(place[joint], place[parent]))};
            }
        }

        void TurnInModel(const Clips& clips, const Pose::ModelSpaceTurn& by, Sample* local) {
            Sample& joint = local[by.joint];
            const int parent = clips.parents[by.joint];
            const __m128 above = parent < 0 ? _mm_setr_ps(0, 0, 0, 1) : ModelTurn(clips, parent, [&](int at) { return local[at].rotation; });
            const __m128 undo = _mm_mul_ps(above, _mm_setr_ps(-1, -1, -1, 1));
            const __m128 turned = MultiplyRotations(MultiplyRotations(MultiplyRotations(undo, _mm_loadu_ps(by.turn.data())), above), Unit(joint.rotation));
            joint.rotation = _mm_mul_ps(turned, _mm_set1_ps(RotationSteps));
            joint.translation = _mm_add_ps(joint.translation, Turned(undo, _mm_setr_ps(by.move[0], by.move[1], by.move[2], 0)));
        }

        // A move, or the axis of a turn, by the game's axes of a joint with y and z swapped, along the joint's axes in the clips.
        __m128 AlongJoint(const Clips& clips, int joint, __m128 by) {
            const Axes& axes = clips.gameAxes[static_cast<std::size_t>(joint)];
            alignas(16) float along[4];
            _mm_store_ps(along, by);
            const float x = along[0], z = along[1], y = along[2];
            for (int row = 0; row < 3; ++row)
                along[row] = axes[0][row] * x + axes[1][row] * y + axes[2][row] * z;
            return _mm_load_ps(along);
        }

        void MoveJoint(const Clips& clips, const Pose::JointMove& by, Sample* local) {
            const auto turnOf = [&](int at) { return local[at].rotation; };
            const __m128 moved = Turned(ModelTurn(clips, by.frame, turnOf), AlongJoint(clips, by.frame, _mm_setr_ps(by.move[0], by.move[1], by.move[2], 0)));
            const __m128 undo = _mm_mul_ps(ModelTurn(clips, clips.parents[by.joint], turnOf), _mm_setr_ps(-1, -1, -1, 1));
            local[by.joint].translation = _mm_add_ps(local[by.joint].translation, Turned(undo, moved));
        }

        // A joint in the frame another one is in, from its own turn and place against that one.
        Sample Under(const Sample& parent, const Sample& own) {
            return {MultiplyRotations(parent.rotation, own.rotation), _mm_add_ps(parent.translation, Turned(parent.rotation, own.translation))};
        }

        Sample UnitSample(const Sample& local) {
            return {Unit(local.rotation), local.translation};
        }

        Sample InModel(const Clips& clips, int joint, const Sample* local) {
            Sample at = UnitSample(local[joint]);
            for (int parent = clips.parents[joint]; parent >= 0; parent = clips.parents[parent])
                at = Under(UnitSample(local[parent]), at);
            return at;
        }

        // The turn that brings one direction to another, or as far there as `most` radians go.
        __m128 TurnBetween(__m128 from, __m128 to, float most) {
            alignas(16) float a[4], b[4];
            _mm_store_ps(a, from);
            _mm_store_ps(b, to);
            const __m128 across = _mm_setr_ps(a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0], 0);
            const float sine = std::sqrt(Dot(across, across));
            if (sine <= 0) return _mm_setr_ps(0, 0, 0, 1);
            const float half = (std::min)(std::atan2(sine, Dot(from, to)), most) / 2;
            return _mm_add_ps(_mm_mul_ps(across, _mm_set1_ps(std::sin(half) / sine)), _mm_setr_ps(0, 0, 0, std::cos(half)));
        }

        // A joint's turn and place against its parent, from those of both in the model's space.
        Sample Against(const Sample& parent, const Sample& own) {
            const __m128 undo = _mm_mul_ps(parent.rotation, _mm_setr_ps(-1, -1, -1, 1));
            return {_mm_mul_ps(MultiplyRotations(undo, own.rotation), _mm_set1_ps(RotationSteps)), Turned(undo, _mm_sub_ps(own.translation, parent.translation))};
        }

        // By `strength` of the way in the model's space, as the engine blends its skeletal controls.
        Sample Toward(const Sample& from, const Sample& to, float strength) {
            return {Unit(MixRotation(from.rotation, to.rotation, strength)), Mix(from.translation, to.translation, _mm_set1_ps(strength))};
        }

        // As the engine's USkelControlSingleBone in the space of another joint. The clips' export gave each joint axes of its
        // own, so it is the game's that come to point the same way.
        void ApplyLock(const Clips& clips, const Pose::JointLock& lock, Sample* local) {
            const Sample above = InModel(clips, clips.parents[lock.joint], local);
            const Sample before = Under(above, UnitSample(local[lock.joint]));
            const Sample target = InModel(clips, lock.target, local);
            Sample locked{before.rotation, lock.turnsOnly ? before.translation : target.translation};
            for (int axis = 0; axis < 2; ++axis) {
                const __m128 along = axis ? _mm_setr_ps(0, 1, 0, 0) : _mm_setr_ps(1, 0, 0, 0);
                const __m128 own = Turned(locked.rotation, AlongJoint(clips, lock.joint, along)), wanted = Turned(target.rotation, AlongJoint(clips, lock.target, along));
                locked.rotation = MultiplyRotations(TurnBetween(own, wanted, std::numbers::pi_v<float>), locked.rotation);
            }
            local[lock.joint] = Against(above, Toward(before, locked, lock.strength));
        }

        // As the engine's USkelControl_CCD_IK, each joint blended by the strength in the model's space.
        void ApplyReach(const Clips& clips, const Reach& reach, float strength, Sample* local) {
            const Sample target = InModel(clips, reach.target, local);
            __m128 goal = _mm_add_ps(target.translation, Turned(target.rotation, AlongJoint(clips, reach.target, _mm_setr_ps(reach.offset[0], reach.offset[1], reach.offset[2], 0))));

            const int last = reach.joints - 1;
            int chain[Reach::MostJoints];
            for (int each = last, joint = reach.joint; each >= 0; --each, joint = clips.parents[joint])
                chain[each] = joint;
            const Sample above = InModel(clips, clips.parents[chain[0]], local);
            Sample before[Reach::MostJoints], now[Reach::MostJoints];
            float longest = -reach.slack;
            for (int each = 0; each <= last; ++each) {
                const Sample own = UnitSample(local[chain[each]]);
                before[each] = now[each] = Under(each ? now[each - 1] : above, own);
                longest += std::sqrt(Dot(own.translation, own.translation));
            }

            const __m128 away = _mm_sub_ps(goal, now[0].translation);
            if (const float distance = std::sqrt(Dot(away, away)); distance > longest) goal = _mm_add_ps(now[0].translation, _mm_mul_ps(away, _mm_set1_ps(longest / distance)));

            int turning = reach.fromTop ? 0 : last - 1;
            for (int step = 0; step < reach.steps; ++step) {
                const __m128 left = _mm_sub_ps(goal, now[last].translation);
                if (Dot(left, left) <= reach.close) break;
                const __m128 at = now[turning].translation;
                const __m128 by = TurnBetween(_mm_sub_ps(now[last].translation, at), _mm_sub_ps(goal, at), reach.mostTurn);
                for (int each = turning; each <= last; ++each)
                    now[each] = {MultiplyRotations(by, now[each].rotation), _mm_add_ps(at, Turned(by, _mm_sub_ps(now[each].translation, at)))};
                turning = (turning + (reach.fromTop ? 1 : last - 1)) % last;
            }

            Sample parent = above;
            for (int each = 0; each <= last; ++each) {
                const Sample shown = Toward(before[each], now[each], strength);
                local[chain[each]] = Against(parent, shown);
                parent = shown;
            }
        }

        bool LayeredPose(const Clips& clips, const Pose& pose, Sample* local);
        void BlendFrom(const PoseLeft& left, Sample* local);

        // Each joint's turn and place against its parent. False with no usable layer.
        bool LocalPose(const Clips& clips, const Pose& pose, Sample* local) {
            if (!LayeredPose(clips, pose, local)) return false;
            for (const PoseAim& aim : pose.aims)
                if (aim.profile) ApplyAim(clips, aim, local);
            for (int each = 0; each < pose.modelSpaceTurnCount; ++each)
                if (const auto& turned = pose.modelSpaceTurns[static_cast<std::size_t>(each)]; turned.joint >= 0 && turned.joint < static_cast<int>(clips.parents.size())) TurnInModel(clips, turned, local);
            for (int each = 0; each < pose.lockCount; ++each)
                ApplyLock(clips, pose.locks[static_cast<std::size_t>(each)], local);
            for (int each = 0; each < pose.turnCount; ++each)
                if (const auto& turned = pose.turns[static_cast<std::size_t>(each)]; turned.joint >= 0 && turned.joint < static_cast<int>(clips.parents.size())) local[turned.joint].rotation = MultiplyRotations(local[turned.joint].rotation, AlongJoint(clips, turned.joint, _mm_loadu_ps(turned.turn.data())));
            for (int each = 0; each < pose.moveCount; ++each)
                MoveJoint(clips, pose.moves[static_cast<std::size_t>(each)], local);
            for (const PoseReach& each : pose.reaches)
                if (each.reach) ApplyReach(clips, *each.reach, each.strength, local);
            if (pose.left) BlendFrom(*pose.left, local);
            return true;
        }

        void BlendFrom(const PoseLeft& left, Sample* local) {
            Sample before[MaxJoints];
            if (!LocalPose(*left.clips, left.pose, before)) return;
            for (std::size_t joint = 0; joint < left.joints->size(); ++joint) {
                const int same = (*left.joints)[joint];
                if (same < 0) continue;
                local[joint].rotation = _mm_mul_ps(Unit(MixRotation(Unit(before[same].rotation), Unit(local[joint].rotation), left.share)), _mm_set1_ps(RotationSteps));
                local[joint].translation = Mix(before[same].translation, local[joint].translation, _mm_set1_ps(left.share));
            }
        }

        // One clip over the pose so far, by a share of each joint. Where a part begins, the joint goes from the turn it had in
        // the model's space to the one its clip gives it there, whatever becomes of those above it (as LayeredPose's branches):
        // an arm left to the run swings on as it did.
        void MixParts(const Clips& clips, std::span<const int> keepTurn, const Sampler& sampler, const float* shares, Sample* local) {
            constexpr float SameShare = 0.001f;
            const auto turnOf = [&](int joint) { return local[joint].rotation; };
            __m128 turns[MaxJoints];
            int kept[MaxJoints], keptCount = 0;
            for (const int joint : keepTurn) {
                const int parent = clips.parents[joint];
                if (std::abs(shares[joint] - shares[parent]) < SameShare) continue;
                const __m128 before = MultiplyRotations(ModelTurn(clips, parent, turnOf), Unit(local[joint].rotation));
                const __m128 own = MultiplyRotations(ModelTurn(clips, parent, [&](int at) { return sampler.At(at).rotation; }), Unit(sampler.At(joint).rotation));
                turns[keptCount] = Unit(MixRotation(before, own, shares[joint]));
                kept[keptCount++] = joint;
            }

            const int jointCount = static_cast<int>(clips.parents.size());
            int next = 0;
            for (int joint = 0; joint < jointCount; ++joint) {
                const bool keeps = next < keptCount && kept[next] == joint;
                if (shares[joint] <= 0 && !keeps) continue;
                const Sample sample = sampler.At(joint);
                local[joint].translation = Mix(local[joint].translation, sample.translation, _mm_set1_ps(shares[joint]));
                if (!keeps) {
                    local[joint].rotation = MixRotation(local[joint].rotation, sample.rotation, shares[joint]);
                    continue;
                }
                const __m128 undo = _mm_mul_ps(ModelTurn(clips, clips.parents[joint], turnOf), _mm_setr_ps(-1, -1, -1, 1));
                local[joint].rotation = _mm_mul_ps(MultiplyRotations(undo, turns[next++]), _mm_set1_ps(RotationSteps));
            }
        }

        // What a layer's part takes of every joint, by the ways the body goes.
        void TakenBy(const Pose& pose, const PoseLayer& layer, int jointCount, float* taken) {
            std::fill_n(taken, jointCount, 0.0f);
            const BodyParts::Part& part = pose.bodyParts->parts[static_cast<std::size_t>(layer.part)];
            for (std::size_t way = 0; way < BodyWay::Count; ++way) {
                const float weight = layer.weight * pose.going[way];
                if (weight <= 0 || part[way] < 0) continue;
                const float* const shares = pose.bodyParts->shares[static_cast<std::size_t>(part[way])].data();
                for (int joint = 0; joint < jointCount; ++joint)
                    taken[joint] += weight * shares[joint];
            }
        }

        // Layers beside one another over the pose so far, which keeps of each joint what they leave.
        void AddBeside(const Clips& clips, const Pose& pose, int first, int last, Sample* local) {
            constexpr float Nothing = 0.0001f;
            const int jointCount = static_cast<int>(clips.parents.size());
            float taken[Pose::MaxLayers][MaxJoints], there[MaxJoints];
            std::fill_n(there, jointCount, 1.0f);
            for (int index = first; index < last; ++index) {
                float* const of = taken[index - first];
                TakenBy(pose, pose.layers[index], jointCount, of);
                for (int joint = 0; joint < jointCount; ++joint)
                    there[joint] -= of[joint];
            }

            // Each goes over those before it by its part of all there is with it.
            for (int index = first; index < last; ++index) {
                const PoseLayer& layer = pose.layers[index];
                float* const of = taken[index - first];
                for (int joint = 0; joint < jointCount; ++joint) {
                    there[joint] += of[joint];
                    of[joint] = there[joint] > Nothing ? (std::min)(of[joint] / there[joint], 1.0f) : 0;
                }
                if (layer.clip >= 0 && layer.clip < static_cast<int>(clips.all.size())) MixParts(clips, pose.bodyParts->keepTurn, Sampler(clips, clips.all[layer.clip], layer.time), of, local);
            }
        }

        bool LayeredPose(const Clips& clips, const Pose& pose, Sample* local) {
            const int jointCount = static_cast<int>(clips.parents.size());
            bool started = false;
            for (int index = 0; index < pose.count; ++index) {
                const PoseLayer& layer = pose.layers[index];
                if (layer.clip < 0 || layer.clip >= static_cast<int>(clips.all.size())) continue;
                if (layer.part >= 0 && started) {
                    const int first = index;
                    while (index + 1 < pose.count && pose.layers[index + 1].beside)
                        ++index;
                    AddBeside(clips, pose, first, index + 1, local);
                    continue;
                }
                const bool wholeBody = !started || layer.startJoint < 0 || layer.startJoint >= jointCount;
                const int first = wholeBody ? 0 : layer.startJoint, last = wholeBody ? jointCount : clips.ends[layer.startJoint];
                const Sampler sampler(clips, clips.all[layer.clip], layer.time);
                if (!started) {
                    for (int joint = 0; joint < jointCount; ++joint)
                        local[joint] = sampler.At(joint);
                    started = true;
                    continue;
                }
                if (layer.additiveTo >= 0 && layer.additiveTo < static_cast<int>(clips.all.size())) {
                    const Sampler reference(clips, clips.all[layer.additiveTo], 0);
                    const __m128 steps = _mm_set1_ps(RotationSteps), identity = _mm_setr_ps(0, 0, 0, RotationSteps), inverse = _mm_setr_ps(-1, -1, -1, 1);
                    const __m128 weight = _mm_set1_ps(layer.weight);
                    for (int joint = first; joint < last; ++joint) {
                        const Sample sample = sampler.At(joint), from = reference.At(joint);
                        // In the parent's frame, which is the one the exporter's turn of each joint leaves alone.
                        const __m128 change = _mm_div_ps(MultiplyRotations(sample.rotation, _mm_mul_ps(from.rotation, inverse)), steps);
                        const __m128 applied = MixRotation(identity, change, layer.weight);
                        local[joint].rotation = _mm_div_ps(MultiplyRotations(applied, local[joint].rotation), steps);
                        local[joint].translation = _mm_add_ps(local[joint].translation, _mm_mul_ps(_mm_sub_ps(sample.translation, from.translation), weight));
                    }
                    continue;
                }
                const __m128 weight = _mm_set1_ps(layer.weight);
                // The trees' per-bone blends work in the model's space (LocalToCompReqBones): a branch keeps the turn its own
                // clip gives it, so an upper body over a strafing run faces where it shoots instead of turning with the hips.
                const bool keepsTurn = !wholeBody && clips.parents[first] >= 0;
                __m128 branchTurn = _mm_setzero_ps();
                if (keepsTurn) {
                    const int parent = clips.parents[first];
                    const __m128 under = ModelTurn(clips, parent, [&](int joint) { return local[joint].rotation; });
                    const __m128 own = ModelTurn(clips, parent, [&](int joint) { return sampler.At(joint).rotation; });
                    const __m128 undo = _mm_mul_ps(under, _mm_setr_ps(-1, -1, -1, 1));
                    branchTurn = _mm_mul_ps(MultiplyRotations(MultiplyRotations(undo, own), Unit(sampler.At(first).rotation)), _mm_set1_ps(RotationSteps));
                }
                for (int joint = first; joint < last; ++joint) {
                    const Sample sample = sampler.At(joint);
                    local[joint].rotation = MixRotation(local[joint].rotation, keepsTurn && joint == first ? branchTurn : sample.rotation, layer.weight);
                    local[joint].translation = Mix(local[joint].translation, sample.translation, weight);
                }
            }
            return started;
        }

        // A picture asks for the same body's pose for each socket something hangs on and again to draw it.
        struct KeptPose {
            const Clips* clips = nullptr;
            // A set made where a released one was holds its values elsewhere.
            const PackedValue* values = nullptr;
            Pose pose;
            bool started = false;
            Sample local[MaxJoints];
        };

        template<std::size_t Count>
        class KeptPoses {
        public:
            std::shared_ptr<const KeptPose> Find(const Clips& clips, const Pose& pose) const {
                for (const auto& kept : kept_)
                    if (kept && kept->clips == &clips && kept->values == clips.values.data() && kept->pose == pose) return kept;
                return nullptr;
            }

            void Keep(std::shared_ptr<const KeptPose> pose) {
                kept_[next_] = std::move(pose);
                next_ = (next_ + 1) % Count;
            }

        private:
            std::array<std::shared_ptr<const KeptPose>, Count> kept_;
            std::size_t next_ = 0;
        };

        // Valid until the next call on this thread; null with no usable layer.
        const Sample* KeptLocalPose(const Clips& clips, const Pose& pose) {
            // What one thread posed another hangs things on and draws. Each has its latest at hand without the lock.
            static std::mutex mutex;
            static KeptPoses<32> ofAll;
            thread_local KeptPoses<8> own;
            auto kept = own.Find(clips, pose);
            if (!kept) {
                {
                    std::scoped_lock lock(mutex);
                    kept = ofAll.Find(clips, pose);
                }
                if (!kept) {
                    auto made = std::make_shared<KeptPose>();
                    made->clips = &clips;
                    made->values = clips.values.data();
                    made->pose = pose;
                    made->started = LocalPose(clips, pose, made->local);
                    kept = std::move(made);
                    std::scoped_lock lock(mutex);
                    ofAll.Keep(kept);
                }
                own.Keep(kept);
            }
            return kept->started ? kept->local : nullptr;
        }
    } // namespace

    std::shared_ptr<const Clips> RestClips(const Body& body) {
        auto clips = std::make_shared<Clips>();
        clips->palette.resize(body.parents.size());
        clips->bodyEntries = clips->palette.size();
        return clips;
    }

    std::vector<int> SameJoints(const Clips& clips, const Clips& others) {
        std::vector<int> joints(clips.parents.size(), -1);
        for (const auto& [name, joint] : clips.joints)
            joints[static_cast<std::size_t>(joint)] = others.FindJoint(name);
        return joints;
    }

    void PosePalette(const Clips& clips, const Pose& pose, JointRows* palette) {
        const int jointCount = static_cast<int>(clips.parents.size());
        const auto entries = clips.palette.size();
        const Sample* const local = KeptLocalPose(clips, pose);
        constexpr JointRows Rest{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
        if (!local) {
            std::fill_n(palette, entries, Rest);
            return;
        }

        // A clip throws a weapon by moving the joint that places it, Azaan's hammer 11 m out and Maeve's
        // blades one at a time. Anything held keeps closer than this, over every skin and clip that a pose
        // can choose. Dying clips also throw weapons, and those stay in sight.
        constexpr float FurthestPlaced = 1;
        int thrown[MaxJoints], thrownCount = 0;
        if (!pose.dying && !clips.firstPerson)
            for (const int joint : clips.weaponPlacers)
                if (Dot(local[joint].translation, local[joint].translation) > FurthestPlaced * FurthestPlaced) thrown[thrownCount++] = joint;
        __m128 world[MaxJoints][3];
        // In first person what's placed stays put and a joint flies by itself, Azaan's hammer 43 m out,
        // and parts of what is held reach up to this far from the hands.
        constexpr float FurthestFromHands = 2;
        const auto leftTheHands = [&](int joint) {
            if (clips.hands.empty()) return false;
            for (const int hand : clips.hands)
                if (DistanceSquared(world[joint], world[hand]) <= FurthestFromHands * FurthestFromHands) return false;
            return true;
        };

        const auto thrownFrom = [&](int joint) {
            if (clips.firstPerson) return leftTheHands(joint) ? joint : -1;
            for (int index = 0; index < thrownCount; ++index)
                if (thrown[index] <= joint && joint < clips.ends[thrown[index]]) return thrown[index];
            return -1;
        };

        for (int joint = 0; joint < jointCount; ++joint) {
            __m128 rows[3];
            RowsOf(local[joint].rotation, local[joint].translation, rows);
            const int parent = clips.parents[joint];
            if (parent < 0) {
                std::copy(rows, rows + 3, world[joint]);
            } else {
                Multiply(world[parent], rows, world[joint]);
            }
            for (int each = 0; each < pose.sizeCount; ++each)
                if (pose.sizes[each].joint == joint) Resize(world[joint], pose.sizes[each].size);
        }

        const WeaponForm shown = pose.swappedWeapon ? WeaponForm::Swapped : WeaponForm::Main;
        const __m128 lastColumn = _mm_castsi128_ps(_mm_setr_epi32(0, 0, 0, -1));
        for (std::size_t index = 0; index < entries; ++index) {
            const PaletteEntry& entry = clips.palette[index];
            __m128 result[3];
            if (entry.joint < 0) {
                palette[index] = Rest;
                continue;
            }

            const int collapseTo = entry.form != WeaponForm::Any && entry.form != shown ? entry.collapsesTo : index >= clips.bodyEntries ? thrownFrom(entry.joint) : -1;
            if (collapseTo >= 0) {
                // To one point, as the game scales the weapon not in use down to nothing.
                for (int row = 0; row < 3; ++row)
                    result[row] = _mm_and_ps(world[collapseTo][row], lastColumn);
            } else {
                const __m128 inverseBind[3] = {_mm_load_ps(entry.inverseBind.rows[0]), _mm_load_ps(entry.inverseBind.rows[1]), _mm_load_ps(entry.inverseBind.rows[2])};
                Multiply(world[entry.joint], inverseBind, result);
            }
            for (int row = 0; row < 3; ++row)
                _mm_store_ps(palette[index].rows[row], result[row]);
        }
    }

    float ShareAt(const Pose& pose, int layer, int joint) {
        const auto taken = [&](const PoseLayer& each) {
            const BodyParts& body = *pose.bodyParts;
            const BodyParts::Part& part = body.parts[static_cast<std::size_t>(each.part)];
            float share = 0;
            for (std::size_t way = 0; way < BodyWay::Count; ++way)
                if (pose.going[way] > 0 && part[way] >= 0) share += pose.going[way] * (joint < 0 ? 1 : body.shares[static_cast<std::size_t>(part[way])][static_cast<std::size_t>(joint)]);
            return each.weight * share;
        };

        const PoseLayer& own = pose.layers[static_cast<std::size_t>(layer)];
        if (own.part < 0) return own.weight;
        const float share = taken(own);
        float there = 1;
        for (int after = layer + 1; after < pose.count && pose.layers[static_cast<std::size_t>(after)].beside; ++after)
            there -= taken(pose.layers[static_cast<std::size_t>(after)]);
        return share <= 0 ? 0 : share < there ? share / there : 1;
    }

    std::array<float, 3> JointPosition(const Clips& clips, const Pose& pose, int joint) {
        const auto rows = JointMatrix(clips, pose, joint);
        if (!rows) return {};
        return {rows->rows[0][3], rows->rows[1][3], rows->rows[2][3]};
    }

    std::optional<JointRows> JointMatrix(const Clips& clips, const Pose& pose, int joint) {
        if (joint < 0 || joint >= static_cast<int>(clips.parents.size())) return std::nullopt;
        const Sample* const local = KeptLocalPose(clips, pose);
        if (!local) return std::nullopt;
        int chain[MaxJoints], length = 0;
        for (int at = joint; at >= 0; at = clips.parents[at])
            chain[length++] = at;
        __m128 world[3], rows[3], next[3];
        RowsOf(local[chain[length - 1]].rotation, local[chain[length - 1]].translation, world);
        // Where a hidden joint would be still counts, as the eyes of a body hidden behind its scope.
        constexpr float Shown = 0.5f;
        float size = 1;
        for (int step = length - 1; step >= 0; --step) {
            if (step < length - 1) {
                RowsOf(local[chain[step]].rotation, local[chain[step]].translation, rows);
                Multiply(world, rows, next);
                std::copy(next, next + 3, world);
            }
            for (int each = 0; each < pose.sizeCount; ++each)
                if (const auto& own = pose.sizes[each]; own.joint == chain[step] && own.size >= Shown) {
                    Resize(world, own.size);
                    size *= own.size;
                }
        }
        if (size != 1) Resize(world, 1 / size);

        JointRows placed;
        for (int index = 0; index < 3; ++index)
            _mm_store_ps(placed.rows[index], world[index]);
        return placed;
    }

    bool Hidden(const Clips& clips, const Pose& pose, int joint) {
        return std::any_of(pose.sizes.begin(), pose.sizes.begin() + pose.sizeCount, [&](const Pose::JointSize& each) { return each.size < 0.5f && each.joint >= 0 && each.joint <= joint && joint < clips.ends[each.joint]; });
    }
} // namespace MatchLedger::ChampionModel
