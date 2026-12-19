#include "FightView/MatchLedgerMapLookInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "Support/MatchLedgerMath.h"

namespace MatchLedger::MapLook::Detail {
    namespace {
        namespace Objects = PackageObjects;

        std::array<std::int8_t, 4> PackDirection(const double* v, double w) {
            const double length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            const double scale = length > 0 ? 127 / length : 0;
            return {static_cast<std::int8_t>(std::lround(v[0] * scale)), static_cast<std::int8_t>(std::lround(v[1] * scale)), static_cast<std::int8_t>(std::lround(v[2] * scale)), static_cast<std::int8_t>(w)};
        }

        // Linear light in eight bits per channel: square root colour with a shared brightness.
        void EncodeLight(const float* light, std::uint8_t* out) {
            const float largest = (std::max)({light[0], light[1], light[2]});
            if (largest <= 0) {
                std::memset(out, 0, 4);
                return;
            }
            const int brightness = (std::min)(255, static_cast<int>(std::ceil(largest / LightRange * 255)));
            const float scale = 1 / (brightness / 255.0f * LightRange);
            for (int c = 0; c < 3; ++c)
                out[c] = static_cast<std::uint8_t>((std::min)(255L, std::lround(std::sqrt((std::max)(light[c] * scale, 0.0f)) * 255)));
            out[3] = static_cast<std::uint8_t>(brightness);
        }

    } // namespace

    std::optional<std::array<double, 16>> ReadMatrix(const Json& value) {
        if (!value.is_array() || value.size() != 16) return std::nullopt;
        std::array<double, 16> matrix{};
        for (std::size_t i = 0; i < 16; ++i) {
            if (!value[i].is_number()) return std::nullopt;
            matrix[i] = value[i].get<double>();
        }
        return matrix;
    }

    std::array<double, 16> Multiply(const std::array<double, 16>& a, const std::array<double, 16>& b) {
        std::array<double, 16> out{};
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                for (int k = 0; k < 4; ++k)
                    out[i * 4 + j] += a[i * 4 + k] * b[k * 4 + j];
        return out;
    }

    Placement MakePlacement(const std::array<double, 16>& view) {
        static constexpr int Swap[3] = {0, 2, 1};
        Placement placement{};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c)
                placement.linear[r][c] = view[Swap[c] * 4 + Swap[r]];
            placement.offset[r] = view[12 + Swap[r]] * 100;
        }
        const auto& m = placement.linear;
        placement.cofactor[0][0] = m[1][1] * m[2][2] - m[1][2] * m[2][1];
        placement.cofactor[0][1] = m[1][2] * m[2][0] - m[1][0] * m[2][2];
        placement.cofactor[0][2] = m[1][0] * m[2][1] - m[1][1] * m[2][0];
        placement.cofactor[1][0] = m[0][2] * m[2][1] - m[0][1] * m[2][2];
        placement.cofactor[1][1] = m[0][0] * m[2][2] - m[0][2] * m[2][0];
        placement.cofactor[1][2] = m[0][1] * m[2][0] - m[0][0] * m[2][1];
        placement.cofactor[2][0] = m[0][1] * m[1][2] - m[0][2] * m[1][1];
        placement.cofactor[2][1] = m[0][2] * m[1][0] - m[0][0] * m[1][2];
        placement.cofactor[2][2] = m[0][0] * m[1][1] - m[0][1] * m[1][0];
        placement.flipped = m[0][0] * placement.cofactor[0][0] + m[0][1] * placement.cofactor[0][1] + m[0][2] * placement.cofactor[0][2] < 0;
        return placement;
    }

    // A mesh in the same form as a static one, made from the tool's export of a skeletal mesh in its
    // resting pose: its compiled shaders are for another vertex factory, so it ends up in the plain look.
    std::optional<Objects::Mesh> MeshFromGlb(const Glb::File& glb, std::vector<std::string>& sectionMaterials) {
        const auto& root = glb.root;
        const auto& primitives = root.at("meshes").at(0).at("primitives");
        if (primitives.empty()) return std::nullopt;
        const auto& attributes = primitives[0].at("attributes");
        const auto positions = glb.Accessor(attributes.at("POSITION").get<int>(), 12);
        const auto normals = glb.Accessor(attributes.at("NORMAL").get<int>(), 12);
        const auto uvs = glb.Accessor(attributes.at("TEXCOORD_0").get<int>(), 8);
        if (positions.count == 0 || normals.count != positions.count || uvs.count != positions.count) return std::nullopt;
        static constexpr std::uint32_t Stride = 12;
        Objects::Mesh mesh;
        mesh.vertices = static_cast<std::uint32_t>(positions.count);
        mesh.uvSets = 1;
        mesh.vertexStride = Stride;
        mesh.indexBytes = 4;
        std::vector<std::uint32_t> indices;
        for (const auto& primitive : primitives) {
            const auto& accessor = root.at("accessors").at(primitive.at("indices").get<int>());
            const auto bytes = accessor.at("componentType").get<int>() == 5123 ? std::size_t{2} : std::size_t{4};
            const auto slice = glb.Accessor(primitive.at("indices").get<int>(), bytes);
            Objects::MeshSection section;
            section.firstIndex = static_cast<std::uint32_t>(indices.size());
            section.triangles = static_cast<std::uint32_t>(slice.count / 3);
            section.slot = -1;
            for (std::size_t i = 0; i < slice.count; ++i) {
                std::uint32_t value = 0;
                std::memcpy(&value, slice.data + i * slice.stride, bytes);
                if (value >= mesh.vertices) return std::nullopt;
                indices.push_back(value);
            }
            mesh.sections.push_back(section);
            const auto& material = root.at("materials").at(primitive.value("material", 0));
            sectionMaterials.push_back(material.value("name", std::string()));
        }
        const std::size_t positionBytes = positions.count * 12, vertexBytes = positions.count * Stride, indexBytes = indices.size() * 4;
        mesh.data.resize(positionBytes + vertexBytes + indexBytes);
        std::uint8_t* out = mesh.data.data();
        for (std::size_t i = 0; i < positions.count; ++i) {
            float view[3], normal[3], uv[2];
            std::memcpy(view, positions.data + i * positions.stride, 12);
            std::memcpy(normal, normals.data + i * normals.stride, 12);
            std::memcpy(uv, uvs.data + i * uvs.stride, 8);
            const float game[3] = {view[0] * 100, view[2] * 100, view[1] * 100};
            std::memcpy(out + i * 12, game, 12);
            std::uint8_t* row = out + positionBytes + i * Stride;
            const auto toByte = [](float value) { return static_cast<std::uint8_t>(std::clamp(std::lround(value * 127.5f + 127.5f), 0L, 255L)); };
            // No shader in this form reads the tangent, but it has to be some direction.
            row[0] = toByte(normal[1]);
            row[1] = toByte(-normal[0]);
            row[2] = toByte(0);
            row[3] = 255;
            row[4] = toByte(normal[0]);
            row[5] = toByte(normal[2]);
            row[6] = toByte(normal[1]);
            row[7] = 255;
            const std::uint16_t halves[2] = {Math::FloatToHalf(uv[0]), Math::FloatToHalf(uv[1])};
            std::memcpy(row + 8, halves, 4);
        }

        std::memcpy(out + positionBytes + vertexBytes, indices.data(), indexBytes);
        mesh.positions = {out, positionBytes};
        mesh.vertexData = {out + positionBytes, vertexBytes};
        mesh.indices = {out + positionBytes + vertexBytes, indexBytes};
        return mesh;
    }

    void BakeVertices(std::vector<Vertex>& vertices, const Objects::Mesh& mesh, const Placement& placement, const Objects::Component* component, Light light) {
        const std::size_t base = vertices.size();
        vertices.resize(base + mesh.vertices);
        Vertex* out = vertices.data() + base;
        const std::uint8_t* colors = nullptr;
        if (component && component->colorCount == mesh.vertices) {
            colors = component->colors.data();
        } else if (!mesh.colors.empty()) {
            colors = mesh.colors.data();
        }
        const std::uint32_t uvBytes = mesh.fullPrecisionUvs ? 8 : 4;
        const std::uint32_t uvSets = (std::min)(mesh.uvSets, 4u);
        const std::uint32_t lightSet = (std::min)(static_cast<std::uint32_t>((std::max)(mesh.lightMapUvSet, 0)), uvSets - 1);
        const std::size_t sampleStride = light == Light::Vertex ? component->samples.size() / mesh.vertices : 0;
        static const std::array<float, 256> Gamma = [] {
            std::array<float, 256> table{};
            for (int i = 0; i < 256; ++i)
                table[static_cast<std::size_t>(i)] = std::pow(i / 255.0f, 2.2f);
            return table;
        }();
        const bool flipped = placement.flipped;
        for (std::uint32_t i = 0; i < mesh.vertices; ++i) {
            Vertex& vertex = out[i];
            float position[3];
            std::memcpy(position, mesh.positions.data() + std::size_t{i} * 12, 12);
            const auto placed = placement.Apply(position);
            std::copy(placed.begin(), placed.end(), vertex.position);

            const std::uint8_t* source = mesh.vertexData.data() + std::size_t{i} * mesh.vertexStride;
            const double t[3] = {(source[0] - 127.5) / 127.5, (source[1] - 127.5) / 127.5, (source[2] - 127.5) / 127.5};
            const double n[3] = {(source[4] - 127.5) / 127.5, (source[5] - 127.5) / 127.5, (source[6] - 127.5) / 127.5};
            double worldNormal[3], worldTangent[3];
            for (int r = 0; r < 3; ++r) {
                worldNormal[r] = placement.cofactor[r][0] * n[0] + placement.cofactor[r][1] * n[1] + placement.cofactor[r][2] * n[2];
                worldTangent[r] = placement.linear[r][0] * t[0] + placement.linear[r][1] * t[1] + placement.linear[r][2] * t[2];
            }
            if (flipped)
                for (double& value : worldNormal)
                    value = -value;
            // Uneven scales lean the tangent over; the binormal is worked out from these two.
            const double normalLength = worldNormal[0] * worldNormal[0] + worldNormal[1] * worldNormal[1] + worldNormal[2] * worldNormal[2];
            if (normalLength > 0) {
                const double along = (worldTangent[0] * worldNormal[0] + worldTangent[1] * worldNormal[1] + worldTangent[2] * worldNormal[2]) / normalLength;
                for (int r = 0; r < 3; ++r)
                    worldTangent[r] -= worldNormal[r] * along;
            }
            const auto normalPacked = PackDirection(worldNormal, ((source[7] >= 128) != flipped) ? 127 : -127);
            const auto tangentPacked = PackDirection(worldTangent, 0);
            std::copy(normalPacked.begin(), normalPacked.end(), vertex.normal);
            std::copy(tangentPacked.begin(), tangentPacked.end(), vertex.tangent);

            if (colors) {
                const std::uint8_t* color = colors + std::size_t{i} * 4;
                vertex.color[0] = color[2];
                vertex.color[1] = color[1];
                vertex.color[2] = color[0];
                vertex.color[3] = color[3];
            } else {
                std::memset(vertex.color, 255, 4);
            }
            std::memset(vertex.uv, 0, sizeof(vertex.uv));
            const std::uint8_t* uvs = source + 8;
            if (mesh.fullPrecisionUvs) {
                for (std::uint32_t set = 0; set < uvSets; ++set) {
                    float uv[2];
                    std::memcpy(uv, uvs + std::size_t{set} * uvBytes, 8);
                    vertex.uv[set][0] = Math::FloatToHalf(uv[0]);
                    vertex.uv[set][1] = Math::FloatToHalf(uv[1]);
                }
            } else {
                std::memcpy(vertex.uv, uvs, std::size_t{uvSets} * 4);
            }
            if (light == Light::Texture) {
                float uv[2];
                if (mesh.fullPrecisionUvs) {
                    std::memcpy(uv, uvs + std::size_t{lightSet} * 8, 8);
                } else {
                    uv[0] = Math::HalfToFloat(vertex.uv[lightSet][0]);
                    uv[1] = Math::HalfToFloat(vertex.uv[lightSet][1]);
                }
                const float lightUv[2] = {uv[0] * component->uvScale[0] + component->uvBias[0], uv[1] * component->uvScale[1] + component->uvBias[1]};
                std::memcpy(vertex.light, lightUv, 8);
            } else if (light == Light::Vertex) {
                const std::uint8_t* sample = component->samples.data() + std::size_t{i} * sampleStride;
                for (int k = 0; k < 2; ++k) {
                    float color[3];
                    for (int c = 0; c < 3; ++c)
                        color[c] = Gamma[sample[k * 4 + 2 - c]] * component->scales[static_cast<std::size_t>(k)][static_cast<std::size_t>(c)];
                    EncodeLight(color, vertex.light + k * 4);
                }
            } else {
                std::memset(vertex.light, 0, sizeof(vertex.light));
            }
        }
    }

} // namespace MatchLedger::MapLook::Detail
