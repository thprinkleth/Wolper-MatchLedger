#pragma once

#include <d3d11.h>
#ifdef _WIN32
#include <wincodec.h>
#endif
#include <wrl/client.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include "Assets/MatchLedgerPackageObjects.h"
#include "Support/MatchLedgerDxgiFormat.h"
#include "Support/MatchLedgerImage.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::MaterialUtil {

    // Paladins UPK package format version shared across package/shader/look readers.
    inline constexpr std::uint32_t PackageVersion = 893;

    // Reads a fixed-size POD value from a UPK tagged property payload.
    template<class T>
    std::optional<T> PropertyValue(const PackageObjects::Property& property) {
        if (property.value.size() < sizeof(T)) return std::nullopt;
        T value{};
        std::memcpy(&value, property.value.data(), sizeof(T));
        return value;
    }

    // Skips `count` fixed-stride entries in a UPK binary reader with overflow checking.
    inline bool SkipEntries(GamePackage::Reader& reader, std::size_t count, std::size_t entrySize) {
        if (entrySize == 0) return true;
        if (count > reader.Remaining() / entrySize) return false;
        reader.Skip(count * entrySize);
        return !reader.Failed();
    }

    inline StoredImage ToStoredImage(Image image, unsigned format) {
        StoredImage stored;
        stored.format = format;
        if (!image.mips.empty()) {
            stored.width = image.mips.front().width;
            stored.height = image.mips.front().height;
        }
        for (auto& mip : image.mips) {
            stored.levels.push_back({mip.width * 4, std::move(mip.rgba)});
        }
        return stored;
    }

    // Decodes a PNG byte buffer into a StoredImage with a full mip chain clamped to maxSize.
    inline StoredImage DecodePngToStoredImage(IWICImagingFactory* factory, std::span<const std::uint8_t> png, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        if (!factory || png.empty()) return ToStoredImage({}, format);
        return ToStoredImage(DecodeImage(factory, png.data(), png.size()), format);
    }

    inline std::optional<StoredImage> ClampStoredImage(StoredImage image, unsigned maxSize) {
        while (image.levels.size() > 1 && image.width > maxSize) {
            image.levels.erase(image.levels.begin());
            image.width = (std::max)(image.width / 2, 1u);
            image.height = (std::max)(image.height / 2, 1u);
        }
        if (image.levels.empty()) return std::nullopt;
        return image;
    }

} // namespace MatchLedger::MaterialUtil
