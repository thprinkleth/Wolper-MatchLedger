#include "Support/MatchLedgerGlb.h"

#ifdef _WIN32
#include <objbase.h>
#endif

#include <cstring>
#include <set>
#include <stdexcept>

namespace MatchLedger::Glb {
    using Json = nlohmann::json;

    std::pair<const std::uint8_t*, std::size_t> File::View(const Json& view) const {
        const std::size_t offset = view.value("byteOffset", std::size_t{0}), length = view.at("byteLength").get<std::size_t>();
        if (offset > binarySize || length > binarySize - offset) throw std::runtime_error("view");
        return {binary + offset, length};
    }

    Slice File::Accessor(int index, std::size_t elementSize) const {
        const auto& accessor = root.at("accessors").at(index);
        const auto& view = root.at("bufferViews").at(accessor.at("bufferView").get<int>());
        const auto [data, length] = View(view);
        const std::size_t offset = accessor.value("byteOffset", std::size_t{0}), count = accessor.at("count").get<std::size_t>();
        const std::size_t stride = view.value("byteStride", elementSize);
        if (!count) return {};
        if (offset > length || elementSize > length - offset || (count - 1) > (length - offset - elementSize) / stride) throw std::runtime_error("accessor");
        return {data + offset, count, stride};
    }

    File Open(std::vector<std::uint8_t> bytes) {
        File file;
        file.bytes = std::move(bytes);
        const auto& data = file.bytes;
        const auto u32 = [&](std::size_t at) {
            std::uint32_t value = 0;
            std::memcpy(&value, data.data() + at, 4);
            return value;
        };

        if (data.size() < 20 || u32(0) != 0x46546C67) throw std::runtime_error("header");
        std::size_t at = 12;
        while (at + 8 <= data.size()) {
            const std::size_t length = u32(at);
            const std::uint32_t type = u32(at + 4);
            at += 8;
            if (length > data.size() - at) throw std::runtime_error("chunk");
            if (type == 0x4E4F534A) file.root = Json::parse(data.begin() + at, data.begin() + at + length);
            if (type == 0x004E4942) {
                file.binary = data.data() + at;
                file.binarySize = length;
            }
            at += length;
        }
        if (!file.binary || !file.root.is_object()) throw std::runtime_error("chunks");
        return file;
    }

    std::vector<std::uint8_t> WithAnimations(std::vector<std::uint8_t> file, std::vector<std::uint8_t> other) {
        const File base = Open(std::move(file));
        const File added = Open(std::move(other));
        Json root = base.root;
        const Json& addedAnimations = added.root.value("animations", Json::array());
        std::set<std::string> replaced;
        for (const auto& animation : addedAnimations)
            replaced.insert(animation.value("name", std::string()));
        Json animations = Json::array();
        for (const auto& animation : root.value("animations", Json::array()))
            if (!replaced.contains(animation.value("name", std::string()))) animations.push_back(animation);

        // The added file's binary follows the base's, aligned, and its views and accessors follow the base's.
        const std::size_t binaryAt = (base.binarySize + 3) & ~std::size_t{3};
        Json& views = root["bufferViews"];
        Json& accessors = root["accessors"];
        const std::size_t firstView = views.size(), firstAccessor = accessors.size();
        for (Json view : added.root.at("bufferViews")) {
            view["buffer"] = 0;
            view["byteOffset"] = view.value("byteOffset", std::size_t{0}) + binaryAt;
            views.push_back(std::move(view));
        }
        for (Json accessor : added.root.at("accessors")) {
            if (accessor.contains("bufferView")) accessor["bufferView"] = accessor.at("bufferView").get<std::size_t>() + firstView;
            accessors.push_back(std::move(accessor));
        }

        std::map<std::string, std::size_t> nodeNamed;
        const Json& nodes = root.at("nodes");
        for (std::size_t node = 0; node < nodes.size(); ++node)
            nodeNamed.try_emplace(nodes[node].value("name", std::string()), node);
        const Json& addedNodes = added.root.at("nodes");
        for (Json animation : addedAnimations) {
            for (Json& sampler : animation.at("samplers")) {
                sampler["input"] = sampler.at("input").get<std::size_t>() + firstAccessor;
                sampler["output"] = sampler.at("output").get<std::size_t>() + firstAccessor;
            }

            Json channels = Json::array();
            for (Json channel : animation.at("channels")) {
                const auto node = nodeNamed.find(addedNodes.at(channel.at("target").at("node").get<std::size_t>()).value("name", std::string()));
                if (node == nodeNamed.end()) continue;
                channel["target"]["node"] = node->second;
                channels.push_back(std::move(channel));
            }
            animation["channels"] = std::move(channels);
            animations.push_back(std::move(animation));
        }

        root["animations"] = std::move(animations);
        const std::size_t binarySize = (binaryAt + added.binarySize + 3) & ~std::size_t{3};
        root.at("buffers").at(0)["byteLength"] = binaryAt + added.binarySize;

        std::string text = root.dump();
        text.resize((text.size() + 3) & ~std::size_t{3}, ' ');
        std::vector<std::uint8_t> bytes(12 + 8 + text.size() + 8 + binarySize);
        const auto put = [&bytes](std::size_t at, std::uint32_t value) { std::memcpy(bytes.data() + at, &value, 4); };
        put(0, 0x46546C67);
        put(4, 2);
        put(8, static_cast<std::uint32_t>(bytes.size()));
        put(12, static_cast<std::uint32_t>(text.size()));
        put(16, 0x4E4F534A);
        std::memcpy(bytes.data() + 20, text.data(), text.size());
        const std::size_t binary = 20 + text.size();
        put(binary, static_cast<std::uint32_t>(binarySize));
        put(binary + 4, 0x004E4942);
        std::memcpy(bytes.data() + binary + 8, base.binary, base.binarySize);
        std::memcpy(bytes.data() + binary + 8 + binaryAt, added.binary, added.binarySize);
        return bytes;
    }

    std::vector<std::string> MaterialNames(std::span<const std::uint8_t> bytes) {
        std::uint32_t header[5]{};
        if (bytes.size() < sizeof(header)) return {};
        std::memcpy(header, bytes.data(), sizeof(header));
        // The description is the first chunk.
        if (header[0] != 0x46546C67 || header[4] != 0x4E4F534A || header[3] > bytes.size() - sizeof(header)) return {};
        const Json root = Json::parse(bytes.begin() + sizeof(header), bytes.begin() + sizeof(header) + header[3], nullptr, false);
        std::vector<std::string> names;
        if (!root.is_object() || !root.contains("materials") || !root["materials"].is_array()) return names;
        for (const auto& material : root["materials"])
            if (material.is_object()) names.push_back(material.value("name", std::string()));
        return names;
    }

    MaterialImages::MaterialImages(const File& file, std::vector<Image>& images) : file_(file), images_(images) {
#ifdef _WIN32
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory_)))) throw std::runtime_error("codecs");
#endif
    }

    Image MaterialImages::Decode(const std::uint8_t* data, std::size_t size) const {
#ifdef _WIN32
        return DecodeImage(factory_.Get(), data, size);
#else
        return DecodeImage(data, size);
#endif
    }

    int MaterialImages::Of(int material) {
        if (material < 0) return -1;
        const auto& root = file_.root;
        const auto& pbr = root.at("materials").at(material).value("pbrMetallicRoughness", Json::object());
        const auto base = pbr.find("baseColorTexture");
        if (base == pbr.end()) return -1;
        return Listed(root.at("textures").at(base->at("index").get<int>()).at("source").get<int>());
    }

    int MaterialImages::Normal(int material) {
        if (material < 0) return -1;
        const auto& root = file_.root;
        const auto& described = root.at("materials").at(material);
        const auto normal = described.find("normalTexture");
        if (normal == described.end()) return -1;
        return Listed(root.at("textures").at(normal->at("index").get<int>()).at("source").get<int>());
    }

    int MaterialImages::Listed(int source) {
        if (const auto known = decoded_.find(source); known != decoded_.end()) return known->second;
        const auto& root = file_.root;
        const auto [data, size] = file_.View(root.at("bufferViews").at(root.at("images").at(source).at("bufferView").get<int>()));
        auto image = Decode(data, size);
        const int slot = image.mips.empty() ? -1 : static_cast<int>(images_.size());
        if (slot >= 0) images_.push_back(std::move(image));
        decoded_[source] = slot;
        return slot;
    }

    Image MaterialImages::Parameter(int material, const char* parameter) {
        if (material < 0) return {};
        const auto& root = file_.root;
        const auto& described = root.at("materials").at(material);
        const auto extras = described.find("extras");
        if (extras == described.end() || !extras->is_object()) return {};
        const auto textures = extras->find("textures");
        if (textures == extras->end() || !textures->is_object()) return {};
        const auto named = textures->find(parameter);
        if (named == textures->end() || !named->is_string()) return {};
        const auto images = root.find("images");
        if (images == root.end() || !images->is_array()) return {};
        const std::string name = named->get<std::string>();
        for (const auto& image : *images) {
            if (image.value("name", std::string()) != name || !image.contains("bufferView")) continue;
            const auto [data, size] = file_.View(root.at("bufferViews").at(image.at("bufferView").get<int>()));
            return Decode(data, size);
        }
        return {};
    }
} // namespace MatchLedger::Glb
