#include "FightView/MatchLedgerMapScene.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>
#include "Assets/MatchLedgerGameFiles.h"
#include "Support/MatchLedgerGlb.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerText.h"
#include "ext/json.hpp"

namespace MatchLedger::MapScene {
    namespace {
        namespace fs = std::filesystem;
        using Json = nlohmann::json;
        using Matrix = std::array<float, 16>; // glTF order: columns.

        constexpr int TextureSize = 256;
        // Wider than any playable area, in map metres: backdrops and sky planes.
        constexpr float WidestPiece = 900;

        std::string Export(const GameFiles::Call& call, const std::string& map, const fs::path& out) {
            if (map.empty() || map.find_first_of("\\/:") != std::string::npos) return "This map's files were not found.";
            const auto package = Runtime::CookedFolder() / (fs::path(map).wstring() + L".upk");
            std::error_code missing;
            if (!fs::exists(package, missing)) return "This map's files were not found.";
            return call("map.export", {{"path", GameFiles::Utf8(package)}, {"out", GameFiles::Utf8(out)}, {"textures", true}, {"textureSize", TextureSize}}).error;
        }

        Matrix Multiply(const Matrix& a, const Matrix& b) {
            Matrix result{};
            for (int column = 0; column < 4; ++column)
                for (int row = 0; row < 4; ++row)
                    for (int k = 0; k < 4; ++k)
                        result[column * 4 + row] += a[k * 4 + row] * b[column * 4 + k];
            return result;
        }

        std::array<float, 3> Transform(const Matrix& m, const float* p) {
            return {m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12], m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13], m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14]};
        }

        // Cofactors keep normals right under the uneven scales placements use.
        std::array<std::int8_t, 4> TransformNormal(const Matrix& m, const float* n) {
            const float cx0 = m[5] * m[10] - m[9] * m[6], cx1 = m[9] * m[2] - m[1] * m[10], cx2 = m[1] * m[6] - m[5] * m[2];
            const float cy0 = m[8] * m[6] - m[4] * m[10], cy1 = m[0] * m[10] - m[8] * m[2], cy2 = m[4] * m[2] - m[0] * m[6];
            const float cz0 = m[4] * m[9] - m[8] * m[5], cz1 = m[8] * m[1] - m[0] * m[9], cz2 = m[0] * m[5] - m[4] * m[1];
            float x = cx0 * n[0] + cx1 * n[1] + cx2 * n[2], y = cy0 * n[0] + cy1 * n[1] + cy2 * n[2], z = cz0 * n[0] + cz1 * n[1] + cz2 * n[2];
            const float length = std::sqrt(x * x + y * y + z * z);
            if (length <= 0) return {0, 127, 0, 0};
            x /= length;
            y /= length;
            z /= length;
            return {static_cast<std::int8_t>(std::lround(x * 127)), static_cast<std::int8_t>(std::lround(y * 127)), static_cast<std::int8_t>(std::lround(z * 127)), 0};
        }

        bool Contains(const std::string& text, std::initializer_list<const char*> words) {
            return Text::ContainsAny(text, words);
        }

        struct Placement {
            Matrix matrix;
            const Json* primitive;
        };

        std::shared_ptr<const Scene> Bake(const Glb::File& glb, GameFiles::LoadProgress* progress) {
            const auto& root = glb.root;
            const auto& nodes = root.at("nodes");
            const auto& meshes = root.at("meshes");
            const auto& materials = root.at("materials");
            std::map<int, std::vector<Placement>> byMaterial;
            const Matrix identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::vector<std::pair<int, Matrix>> pending;
            for (const auto& start : root.at("scenes").at(root.value("scene", 0)).at("nodes"))
                pending.push_back({start.get<int>(), identity});
            while (!pending.empty()) {
                const auto [index, parent] = pending.back();
                pending.pop_back();
                const auto& node = nodes.at(index);
                Matrix world = parent;
                if (const auto matrix = node.find("matrix"); matrix != node.end()) {
                    Matrix local{};
                    for (int i = 0; i < 16; ++i)
                        local[i] = matrix->at(i).get<float>();
                    world = Multiply(parent, local);
                }
                if (const auto children = node.find("children"); children != node.end())
                    for (const auto& child : *children)
                        pending.push_back({child.get<int>(), world});
                const auto mesh = node.find("mesh");
                if (mesh == node.end()) continue;
                const auto& meshJson = meshes.at(mesh->get<int>());
                if (Contains(meshJson.value("name", std::string()), {"arealightcard", "skydome", "skybox", "clouds", "lightblocker", "distanceblocker"})) continue;
                for (const auto& primitive : meshJson.at("primitives")) {
                    const int material = primitive.value("material", -1);
                    if (material >= 0 && Contains(materials.at(material).value("name", std::string()), {"skydome", "skybox", "lightcard", "invisible"})) continue;
                    const auto& position = root.at("accessors").at(primitive.at("attributes").at("POSITION").get<int>());
                    const auto low = position.find("min"), high = position.find("max");
                    if (low != position.end() && high != position.end()) {
                        const std::array<float, 3> a{low->at(0).get<float>(), low->at(1).get<float>(), low->at(2).get<float>()}, b{high->at(0).get<float>(), high->at(1).get<float>(), high->at(2).get<float>()};
                        float minX = FLT_MAX, maxX = -FLT_MAX, minZ = FLT_MAX, maxZ = -FLT_MAX;
                        for (int corner = 0; corner < 8; ++corner) {
                            const float p[3] = {corner & 1 ? a[0] : b[0], corner & 2 ? a[1] : b[1], corner & 4 ? a[2] : b[2]};
                            const auto placed = Transform(world, p);
                            minX = (std::min)(minX, placed[0]);
                            maxX = (std::max)(maxX, placed[0]);
                            minZ = (std::min)(minZ, placed[2]);
                            maxZ = (std::max)(maxZ, placed[2]);
                        }
                        if ((std::max)(maxX - minX, maxZ - minZ) > WidestPiece) continue;
                    }
                    byMaterial[material].push_back({world, &primitive});
                }
            }

            auto scene = std::make_shared<Scene>();
            Glb::MaterialImages images(glb, scene->images);
            std::size_t materialsDone = 0;
            for (const auto& [material, placements] : byMaterial) {
                Batch batch;
                batch.image = images.Of(material);
                batch.firstIndex = static_cast<std::uint32_t>(scene->indices.size());
                for (const auto& placement : placements) {
                    const auto& attributes = placement.primitive->at("attributes");
                    const auto positions = glb.Accessor(attributes.at("POSITION").get<int>(), 12);
                    const auto normals = glb.Accessor(attributes.at("NORMAL").get<int>(), 12);
                    const auto uvs = glb.Accessor(attributes.at("TEXCOORD_0").get<int>(), 8);
                    if (normals.count != positions.count || uvs.count != positions.count) continue;
                    const auto base = static_cast<std::uint32_t>(scene->vertices.size());
                    for (std::size_t i = 0; i < positions.count; ++i) {
                        float position[3], normal[3];
                        Vertex vertex{};
                        std::memcpy(position, positions.data + i * positions.stride, 12);
                        std::memcpy(normal, normals.data + i * normals.stride, 12);
                        std::memcpy(vertex.uv, uvs.data + i * uvs.stride, 8);
                        const auto placed = Transform(placement.matrix, position);
                        std::copy(placed.begin(), placed.end(), vertex.position);
                        const auto pointing = TransformNormal(placement.matrix, normal);
                        std::copy(pointing.begin(), pointing.end(), vertex.normal);
                        scene->vertices.push_back(vertex);
                    }
                    const int indexAccessor = placement.primitive->at("indices").get<int>();
                    const int componentType = root.at("accessors").at(indexAccessor).at("componentType").get<int>();
                    const auto indices = glb.Accessor(indexAccessor, componentType == 5123 ? 2 : 4);
                    for (std::size_t i = 0; i < indices.count; ++i) {
                        std::uint32_t value = 0;
                        std::memcpy(&value, indices.data + i * indices.stride, componentType == 5123 ? 2 : 4);
                        if (value >= positions.count) throw std::runtime_error("index");
                        scene->indices.push_back(base + value);
                    }
                }
                batch.indexCount = static_cast<std::uint32_t>(scene->indices.size()) - batch.firstIndex;
                if (batch.indexCount) scene->batches.push_back(batch);
                if (progress) progress->within.store(static_cast<float>(++materialsDone) / static_cast<float>(byMaterial.size()));
            }
            if (scene->batches.empty()) throw std::runtime_error("empty");
            return scene;
        }

        class Service {
        public:
            void Request(const std::string& map) {
                std::scoped_lock lock(mutex_);
                if (wanted_ == map) return;
                wanted_ = map;
                done_.clear();
                result_ = {};
                auto progress = std::make_shared<GameFiles::LoadProgress>();
                result_.progress = progress;
                // First, so that the view has its map before anything that stands on it.
                GameFiles::Run([this, map, progress](const GameFiles::Call& call) { Load(call, map, *progress); }, GameFiles::Priority::Urgent);
            }
            Result Read() {
                std::scoped_lock lock(mutex_);
                return result_;
            }

            void Release() {
                std::scoped_lock lock(mutex_);
                wanted_.clear();
                done_.clear();
                GameFiles::FreeInBackground(std::move(result_.scene));
                result_ = {};
            }

        private:
            void Load(const GameFiles::Call& call, const std::string& map, GameFiles::LoadProgress& progress) {
                {
                    std::scoped_lock lock(mutex_);
                    if (wanted_ != map || done_ == map) return;
                }
                progress.Begin(Exporting);
                GameFiles::ReportExportTo(&progress);
                wchar_t folder[MAX_PATH];
                const DWORD length = GetTempPathW(MAX_PATH, folder);
                const auto out = fs::path(std::wstring(folder, length)) / (L"wolper-map-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetCurrentThreadId()) + L".glb");
                Result result;
                try {
                    result.error = Export(call, map, out);
                } catch (const std::exception&) {
                    result.error = "The map tool gave an answer that could not be read.";
                }
                GameFiles::ReportExportTo(nullptr);
                if (result.error.empty()) {
                    progress.Begin(Baking);
                    result = LoadFile(out.wstring(), &progress);
                }
                std::error_code ignored;
                fs::remove(out, ignored);
                std::scoped_lock lock(mutex_);
                if (wanted_ == map) {
                    result_.scene = std::move(result.scene);
                    result_.error = std::move(result.error);
                    done_ = map;
                }
            }

            std::mutex mutex_;
            std::string wanted_, done_;
            Result result_;
        };

        // Never destroyed: waiting jobs point at it.
        Service& Instance() {
            static Service* service = new Service;
            return *service;
        }
    } // namespace

    void Request(const std::string& map) {
        Instance().Request(map);
    }

    Result Read() {
        return Instance().Read();
    }

    void Release() {
        Instance().Release();
    }

    Result LoadFile(const std::wstring& path, GameFiles::LoadProgress* progress) {
        Result result;
        try {
            std::ifstream input{fs::path(path), std::ios::binary};
            result.scene = Bake(Glb::Open({std::istreambuf_iterator<char>(input), {}}), progress);
        } catch (const std::exception&) {
            result.error = "This map could not be read.";
        }
        return result;
    }
} // namespace MatchLedger::MapScene
