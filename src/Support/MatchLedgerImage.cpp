#include "Support/MatchLedgerImage.h"

#ifdef _WIN32
#include <windows.h>

#include <wincodec.h>
#include <wrl/client.h>
#endif

#include <algorithm>
#include <climits>
#include <utility>

#ifndef _WIN32
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "ext/stb/stb_image.h"
#endif

namespace MatchLedger {
    namespace {
        Image WithCutout(Mip top) {
            std::size_t clear = 0, solid = 0;
            for (std::size_t i = 3; i < top.rgba.size(); i += 4) {
                clear += top.rgba[i] < 32;
                solid += top.rgba[i] > 224;
            }

            // Masks stored for other uses fade smoothly; cut-outs are mostly fully on or off.
            const std::size_t pixels = std::size_t{top.width} * top.height;
            const bool cutout = clear >= pixels / 10 && solid >= pixels / 10;
            Image image = WithSmallerCopies(std::move(top));
            image.cutout = cutout;
            return image;
        }
    } // namespace

#ifdef _WIN32
    Image DecodeImage(IWICImagingFactory* factory, const std::uint8_t* data, std::size_t size) {
        using Microsoft::WRL::ComPtr;
        Image image;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;
        UINT width = 0, height = 0;
        if (FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size))) || FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || FAILED(decoder->GetFrame(0, &frame)) || FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) || FAILED(converter->GetSize(&width, &height)) || !width || !height)
            return image;
        Mip top{width, height, std::vector<std::uint8_t>(std::size_t{width} * height * 4)};
        if (FAILED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(top.rgba.size()), top.rgba.data()))) return image;
        return WithCutout(std::move(top));
    }
#else
    Mip DecodePixels(const std::uint8_t* data, std::size_t size) {
        if (!data || !size || size > INT_MAX) return {};
        int width = 0, height = 0;
        stbi_uc* pixels = stbi_load_from_memory(data, static_cast<int>(size), &width, &height, nullptr, 4);
        if (!pixels) return {};
        Mip top{static_cast<unsigned>(width), static_cast<unsigned>(height), {}};
        top.rgba.assign(pixels, pixels + std::size_t{top.width} * top.height * 4);
        stbi_image_free(pixels);
        return top;
    }

    Image DecodeImage(const std::uint8_t* data, std::size_t size) {
        Mip top = DecodePixels(data, size);
        if (top.rgba.empty()) return {};
        return WithCutout(std::move(top));
    }
#endif

    Image WithSmallerCopies(Mip top) {
        Image image;
        if (!top.width || !top.height || top.rgba.size() != std::size_t{top.width} * top.height * 4) return image;
        image.mips.push_back(std::move(top));
        while (image.mips.back().width > 1 || image.mips.back().height > 1) {
            const Mip& from = image.mips.back();
            Mip next{(std::max)(from.width / 2, 1u), (std::max)(from.height / 2, 1u), {}};
            next.rgba.resize(std::size_t{next.width} * next.height * 4);
            for (unsigned y = 0; y < next.height; ++y) {
                for (unsigned x = 0; x < next.width; ++x) {
                    const unsigned x0 = x * from.width / next.width, y0 = y * from.height / next.height;
                    const unsigned x1 = (std::min)(x0 + 1, from.width - 1), y1 = (std::min)(y0 + 1, from.height - 1);
                    for (unsigned c = 0; c < 4; ++c) {
                        const auto at = [&](unsigned px, unsigned py) { return static_cast<unsigned>(from.rgba[(std::size_t{py} * from.width + px) * 4 + c]); };
                        next.rgba[(std::size_t{y} * next.width + x) * 4 + c] = static_cast<std::uint8_t>((at(x0, y0) + at(x1, y0) + at(x0, y1) + at(x1, y1) + 2) / 4);
                    }
                }
            }
            image.mips.push_back(std::move(next));
        }
        return image;
    }
} // namespace MatchLedger
