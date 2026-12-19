#pragma once

#ifdef _WIN32
#include <windows.h>

#include <wincodec.h>
#include <wrl/client.h>
#endif

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "Support/MatchLedgerImage.h"
#include "ext/json.hpp"

// Binary glTF, as Tempest's tool writes it.
namespace MatchLedger::Glb {
    struct Slice {
        const std::uint8_t* data = nullptr;
        std::size_t count = 0, stride = 0;
    };

    struct File {
        nlohmann::json root;
        std::vector<std::uint8_t> bytes;
        const std::uint8_t* binary = nullptr;
        std::size_t binarySize = 0;

        // Both throw when the file's numbers lead outside it.
        std::pair<const std::uint8_t*, std::size_t> View(const nlohmann::json& view) const;
        Slice Accessor(int index, std::size_t elementSize) const;
    };

    // Throws when the bytes aren't such a file.
    File Open(std::vector<std::uint8_t> bytes);
    // A file with another's animations, which take the place of its own of the same name. Both are exported against one
    // skeleton, whose joints are matched by name. Throws as Open does.
    std::vector<std::uint8_t> WithAnimations(std::vector<std::uint8_t> file, std::vector<std::uint8_t> other);
    // The names of a file's materials, read from its description alone. None when it can't be read.
    std::vector<std::string> MaterialNames(std::span<const std::uint8_t> bytes);

    // Decodes each image the materials of a file use for their colour, once, into a list.
    class MaterialImages {
    public:
        // Throws when images can't be decoded on this thread.
        MaterialImages(const File& file, std::vector<Image>& images);
        // The material's place in the list, or -1 when it has no such image.
        int Of(int material);
        // The same for the image that bends its surface's normals.
        int Normal(int material);
        // The image the tool names for one of the material's texture parameters, as "specular", decoded and not
        // put in the list. No mips when the material has none of that name.
        Image Parameter(int material, const char* parameter);

    private:
        int Listed(int source);
        Image Decode(const std::uint8_t* data, std::size_t size) const;
        const File& file_;
        std::vector<Image>& images_;
#ifdef _WIN32
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory_;
#endif
        std::map<int, int> decoded_;
    };
} // namespace MatchLedger::Glb
