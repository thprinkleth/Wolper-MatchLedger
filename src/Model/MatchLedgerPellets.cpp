#include "Model/MatchLedgerPellets.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>
#include "Support/MatchLedgerFileUtil.h"
#include "Support/MatchLedgerPeImage.h"

namespace MatchLedger::Pellets {
    namespace {

        // Signature of the game's FRandomStream draw leading up to its 100-entry float table.
        constexpr std::uint8_t DrawCode[] = {0x8b, 0x01, 0x69, 0xc0, 0x35, 0x84, 0xb3, 0x0b, 0x05, 0x6b, 0x63, 0x19, 0x36, 0x89, 0x01, 0x8b, 0xc8, 0x48, 0xb8, 0x15, 0xae, 0x47, 0xe1, 0x7a, 0x14, 0xae, 0x47, 0x48, 0xf7, 0xe1, 0x8b, 0xc1, 0x48, 0x2b, 0xc2, 0x48, 0xd1, 0xe8, 0x48, 0x03, 0xc2, 0x48, 0xc1, 0xe8, 0x06, 0x48, 0x6b, 0xc0, 0x64, 0x48, 0x2b, 0xc8, 0x8b, 0xc1, 0x48, 0x8d, 0x0d};
        constexpr std::uint8_t LookupCode[] = {0xf3, 0x0f, 0x10, 0x04, 0x81};
        constexpr std::uint32_t StepMultiplier = 196314165u;
        constexpr std::uint32_t StepIncrement = 907633515u;

        struct Stream {
            std::uint32_t state;
            const Randoms* randoms;

            float Next() {
                state = state * StepMultiplier + StepIncrement;
                return randoms ? (*randoms)[state % randoms->size()] : static_cast<float>(state >> 8) / 16777216.0f;
            }
        };

        bool FindRandoms(const std::uint8_t* image, Randoms& out) {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;

            const std::size_t imageSize = nt->OptionalHeader.SizeOfImage;
            const auto* section = IMAGE_FIRST_SECTION(nt);
            for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
                if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
                const std::uint8_t* begin = image + section->VirtualAddress;
                const std::uint8_t* end = begin + (std::min<std::size_t>)(section->Misc.VirtualSize, imageSize - section->VirtualAddress);
                const auto found = std::search(begin, end, std::begin(DrawCode), std::end(DrawCode));
                if (end - found < static_cast<std::ptrdiff_t>(sizeof(DrawCode) + sizeof(std::int32_t) + sizeof(LookupCode))) continue;

                const std::uint8_t* after = found + sizeof(DrawCode) + sizeof(std::int32_t);
                if (std::memcmp(after, LookupCode, sizeof(LookupCode)) != 0) continue;

                std::int32_t displacement = 0;
                std::memcpy(&displacement, found + sizeof(DrawCode), sizeof(displacement));
                const std::ptrdiff_t table = (after - image) + displacement;
                if (table < 0 || static_cast<std::size_t>(table) + sizeof(Randoms) > imageSize) return false;

                std::memcpy(out.data(), image + table, sizeof(Randoms));
                return std::all_of(out.begin(), out.end(), [](float value) { return value >= 0.0f && value < 1.0f; });
            }
            return false;
        }

#ifdef _WIN32
        bool FindRandomsGuarded(const std::uint8_t* image, Randoms& out) noexcept {
            __try {
                return FindRandoms(image, out);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
#else
        // The executable laid out as the loader maps it, from its file: headers, then each section at its address.
        // Empty when the file isn't a whole PE image.
        std::vector<std::uint8_t> MappedImage(const std::vector<std::uint8_t>& file) {
            const auto fits = [&file](std::size_t at, std::size_t size) { return at <= file.size() && size <= file.size() - at; };
            if (!fits(0, sizeof(IMAGE_DOS_HEADER))) return {};
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
            if (dos->e_lfanew < 0 || !fits(static_cast<std::size_t>(dos->e_lfanew), sizeof(IMAGE_NT_HEADERS64))) return {};
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
            const std::size_t sections = static_cast<std::size_t>(dos->e_lfanew) + 24 + nt->FileHeader.SizeOfOptionalHeader;
            if (!fits(sections, nt->FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER))) return {};

            std::vector<std::uint8_t> image(nt->OptionalHeader.SizeOfImage);
            const std::size_t headers = (std::min<std::size_t>)({nt->OptionalHeader.SizeOfHeaders, image.size(), file.size()});
            std::memcpy(image.data(), file.data(), headers);
            const auto* section = IMAGE_FIRST_SECTION(nt);
            for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
                if (!fits(section->PointerToRawData, section->SizeOfRawData) || section->VirtualAddress > image.size()) continue;
                const std::size_t size = (std::min<std::size_t>)(section->SizeOfRawData, image.size() - section->VirtualAddress);
                std::memcpy(image.data() + section->VirtualAddress, file.data() + section->PointerToRawData, size);
            }
            return image;
        }
#endif

        std::atomic<const Randoms*> known{nullptr};

        struct Axes {
            float x[3];
            float y[3];
            float z[3];
        };

        int RotationUnits(float y, float x) {
            constexpr double PerTurn = 0.15915494309189535;
            const auto units = static_cast<float>(static_cast<double>(std::atan2(y, x) * 65535.0f) * PerTurn);
            return static_cast<int>(std::nearbyint(units * 2.0f + 0.5f)) >> 1;
        }

        float SineOf(int units) {
            constexpr int Angles = 16384;
            const int index = (units >> 2) & (Angles - 1);
            return static_cast<float>(std::sin(static_cast<double>(static_cast<float>(index) * 2.0f * 3.14159265f / Angles)));
        }

        Axes AxesOf(const Position& aim) {
            constexpr int QuarterTurn = 16384;
            const auto x = static_cast<float>(aim.x);
            const auto y = static_cast<float>(aim.y);
            const auto z = static_cast<float>(aim.z);
            const int yaw = RotationUnits(y, x);
            const int pitch = RotationUnits(z, std::sqrt(x * x + y * y));
            const float sy = SineOf(yaw);
            const float cy = SineOf(yaw + QuarterTurn);
            const float sp = SineOf(pitch);
            const float cp = SineOf(pitch + QuarterTurn);
            return {{cp * cy, cp * sy, sp}, {-sy, cy, 0.0f}, {-(sp * cy), -(sp * sy), cp}};
        }

    } // namespace

    const Randoms* ReadRandoms(const std::filesystem::path& executable) {
        static std::mutex reading;
        static bool tried = false;
        static Randoms table{};

        std::lock_guard lock(reading);
        if (tried) return known.load(std::memory_order_acquire);
        tried = true;

#ifndef _WIN32
        std::vector<std::uint8_t> file;
        const auto image = FileUtil::ReadWholeFile(executable, file) ? MappedImage(file) : std::vector<std::uint8_t>();
        const bool found = !image.empty() && FindRandoms(image.data(), table);
        if (found) known.store(&table, std::memory_order_release);
        return found ? &table : nullptr;
#else
        wchar_t own[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, own, MAX_PATH);
        HMODULE module = length && length < MAX_PATH && _wcsicmp(own, executable.c_str()) == 0 ? GetModuleHandleW(nullptr) : nullptr;
        HMODULE loaded = module ? nullptr : LoadLibraryExW(executable.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);

        // Resource mappings tag the low two bits of the HMODULE handle.
        const auto* image = reinterpret_cast<const std::uint8_t*>(reinterpret_cast<std::uintptr_t>(module ? module : loaded) & ~std::uintptr_t{3});
        const bool found = image && FindRandomsGuarded(image, table);
        if (loaded) FreeLibrary(loaded);
        if (found) known.store(&table, std::memory_order_release);
        return found ? &table : nullptr;
#endif
    }

    const Randoms* KnownRandoms() {
        return known.load(std::memory_order_acquire);
    }

    float Curve::At(float t) const {
        constexpr std::size_t Bounds = 2;
        if (table.size() <= Bounds) return 0.0f;

        const float place = (std::max)((t - start) * scale, 0.0f);
        const auto last = table.size() - 1;
        const auto first = (std::min)(Bounds + static_cast<std::size_t>(place), last);
        const auto second = (std::min)(first + 1, last);
        const float mix = place - std::floor(place);
        return table[first] + (table[second] - table[first]) * mix;
    }

    std::vector<Position> Directions(const Position& aim, std::size_t count, std::int32_t seed, std::size_t skip, const Spread& spread, const Randoms* randoms) {
        constexpr double Pi = 3.141592653589793;
        std::vector<Position> ways;
        const double length = std::hypot(aim.x, aim.y, aim.z);
        if (!(length > 0.0)) return ways;

        const Axes axes = AxesOf(aim);
        Stream stream{static_cast<std::uint32_t>(seed), randoms};
        for (std::size_t drawn = 0; drawn < skip * 2; ++drawn) {
            stream.Next();
        }

        const float radius = (1.0f - spread.accuracy) * 0.5f;
        ways.reserve(count);
        for (std::size_t pellet = 0; pellet < count; ++pellet) {
            float out = stream.Next();
            const float around = stream.Next();
            if (radius == 0.0f) {
                ways.push_back({aim.x / length, aim.y / length, aim.z / length});
                continue;
            }
            if (spread.tendency) out = 1.0f - spread.tendency->At(out);

            const float shift = radius * out;
            const auto angle = static_cast<float>(static_cast<double>(around * 2.0f) * Pi);
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            float way[3]{};
            for (int axis = 0; axis < 3; ++axis) {
                way[axis] = (c * axes.y[axis] + s * axes.z[axis]) * shift + axes.x[axis];
            }
            const double size = std::hypot(way[0], way[1], way[2]);
            ways.push_back({way[0] / size, way[1] / size, way[2] / size});
        }
        return ways;
    }

    double Reach(std::uint8_t packed, float range) {
        constexpr float Steps = 255.0f;
        return std::clamp(static_cast<float>(packed) - 1.0f, 0.0f, Steps) * (range / Steps);
    }

    double TraceOn(float range) {
        constexpr float Steps = 255.0f;
        constexpr float Units = 64.0f;
        return range / Steps * Units;
    }

} // namespace MatchLedger::Pellets
