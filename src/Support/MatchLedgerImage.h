#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

struct IWICImagingFactory;

namespace MatchLedger {
    struct Mip {
        unsigned width = 0, height = 0;
        std::vector<std::uint8_t> rgba;
    };

    struct Image {
        std::vector<Mip> mips; // Largest first.
        bool cutout = false;   // Its alpha cuts holes, as in leaves.
    };

    // Pixels as the game stores them, in a format the GPU reads directly.
    struct StoredImage {
        enum class Address : std::uint8_t {
            Wrap,
            Clamp,
            Mirror
        };

        struct Level {
            std::uint32_t rowPitch = 0;
            std::vector<std::uint8_t> bytes;
        };

        unsigned format = 0; // DXGI_FORMAT.
        unsigned width = 0, height = 0;
        Address addressU = Address::Wrap, addressV = Address::Wrap;
        std::vector<Level> levels; // Largest first.
    };

    // An encoded image with every smaller copy made, or no mips when it can't be read.
#ifdef _WIN32
    Image DecodeImage(IWICImagingFactory* factory, const std::uint8_t* data, std::size_t size);
#else
    Image DecodeImage(const std::uint8_t* data, std::size_t size);
    // A PNG or JPEG's pixels alone, or none when it can't be read.
    Mip DecodePixels(const std::uint8_t* data, std::size_t size);

    // For code shared with Windows, whose WIC factory is a stand-in here (runtime/src/Web/D3D11/include/wincodec.h).
    inline Image DecodeImage(IWICImagingFactory*, const std::uint8_t* data, std::size_t size) {
        return DecodeImage(data, size);
    }
#endif
    // Pixels with every smaller copy made, or no mips when the pixels don't fill their size.
    Image WithSmallerCopies(Mip top);
} // namespace MatchLedger
