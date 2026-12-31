#include "Assets/MatchLedgerPackageObjects.h"

#ifdef _WIN32
#include <windows.h>

#include <bcrypt.h>
#include <winioctl.h>
#endif

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <map>
#include <mutex>
#include <string_view>
#include "Assets/MatchLedgerMaterialUtil.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerDxgiFormat.h"
#include "Support/MatchLedgerFileUtil.h"

namespace MatchLedger::PackageObjects {
    using GamePackage::Export;
    using GamePackage::Package;
    using GamePackage::Reader;

    namespace {
        constexpr std::uint64_t ObjectHasStack = 0x0200000000000000ull;
        constexpr std::uint32_t BulkSeparate = 0x1, BulkZlib = 0x2, BulkLzo = 0x10, BulkUnused = 0x20, BulkLzx = 0x80, BulkMerged = 0x100;
        constexpr int MaxProperties = 4096;
        constexpr std::size_t MaxSections = 4096, MaxListEntries = 1u << 20, MaxMips = 16, MaxTextures = 4096;
        constexpr std::uint32_t MaxVertices = 1u << 24;

        // A state frame only comes on actors, and a template name only on class defaults: none are read here.
        bool OpenObject(const Export& entry, bool component, Reader& reader) {
            if (entry.objectFlags & ObjectHasStack) return false;
            if (component) reader.Skip(4); // template owner class
            reader.Skip(4);                // net index
            return !reader.Failed();
        }

        void SkipEntries(Reader& reader, std::size_t entrySize, std::size_t limit = MaxListEntries) {
            const std::size_t count = reader.ReadSize();
            if (count > limit || !MaterialUtil::SkipEntries(reader, count, entrySize)) reader.Fail();
        }

        struct Bulk {
            std::uint32_t flags = 0;
            std::int32_t count = 0, sizeOnDisk = 0;
            std::span<const std::uint8_t> payload; // Empty when stored elsewhere or not at all.
        };

        Bulk ReadBulk(Reader& reader) {
            Bulk bulk;
            bulk.flags = reader.Read<std::uint32_t>();
            bulk.count = reader.Read<std::int32_t>();
            bulk.sizeOnDisk = reader.Read<std::int32_t>();
            reader.Skip(4); // offset in file
            if (!(bulk.flags & (BulkSeparate | BulkUnused)) && bulk.sizeOnDisk > 0) bulk.payload = reader.Take(static_cast<std::size_t>(bulk.sizeOnDisk));
            return bulk;
        }

        struct BulkArray {
            std::size_t elementSize = 0, count = 0;
            std::span<const std::uint8_t> bytes;
        };

        BulkArray ReadBulkArray(Reader& reader) {
            BulkArray array;
            array.elementSize = reader.ReadSize();
            array.count = reader.ReadSize();
            if (reader.Failed()) return array;
            if (array.elementSize && array.count > reader.Remaining() / array.elementSize) {
                reader.Fail();
                return array;
            }
            array.bytes = reader.Take(array.elementSize * array.count);
            return array;
        }

        bool ReadRenderData(Reader& reader, Mesh& mesh) {
            ReadBulk(reader); // raw triangles
            const std::size_t sectionCount = reader.ReadSize();
            if (reader.Failed() || sectionCount > MaxSections) return false;
            mesh.sections.clear();
            for (std::size_t i = 0; i < sectionCount; ++i) {
                MeshSection section;
                section.material = reader.Read<std::int32_t>();
                section.collides = reader.Read<std::int32_t>() != 0;
                reader.Skip(8); // another collision flag and the shadow's
                section.firstIndex = reader.Read<std::uint32_t>();
                section.triangles = reader.Read<std::uint32_t>();
                reader.Skip(8); // vertex range
                section.slot = reader.Read<std::int32_t>();
                SkipEntries(reader, 8); // fragments
                if (reader.Read<std::uint8_t>() != 0 || reader.Failed()) return false;
                mesh.sections.push_back(section);
            }
            reader.Skip(8); // position stride and count, which the array repeats
            const BulkArray positions = ReadBulkArray(reader);
            mesh.uvSets = reader.Read<std::uint32_t>();
            mesh.vertexStride = reader.Read<std::uint32_t>();
            const auto vertexCount = reader.Read<std::uint32_t>();
            mesh.fullPrecisionUvs = reader.Read<std::int32_t>() != 0;
            const BulkArray vertexData = ReadBulkArray(reader);
            reader.Skip(4); // color stride
            const auto colorCount = reader.Read<std::int32_t>();
            BulkArray colors;
            if (colorCount > 0) colors = ReadBulkArray(reader);
            mesh.vertices = reader.Read<std::uint32_t>();
            const BulkArray indices = ReadBulkArray(reader);
            ReadBulkArray(reader); // wireframe
            ReadBulkArray(reader); // adjacency
            if (reader.Failed()) return false;
            if (positions.elementSize != 12 || positions.count != mesh.vertices || vertexCount != mesh.vertices || vertexData.count != mesh.vertices || vertexData.elementSize != mesh.vertexStride) return false;
            mesh.positions = positions.bytes;
            mesh.vertexData = vertexData.bytes;
            mesh.colors = colors.elementSize == 4 && colors.count == mesh.vertices ? colors.bytes : std::span<const std::uint8_t>{};
            mesh.indices = indices.bytes;
            mesh.indexBytes = static_cast<std::uint32_t>(indices.elementSize);
            return true;
        }

        bool MeshAddsUp(const Mesh& mesh) {
            if (mesh.vertices == 0 || mesh.vertices > MaxVertices || mesh.uvSets == 0 || mesh.uvSets > 8) return false;
            if (mesh.vertexStride != 8 + mesh.uvSets * (mesh.fullPrecisionUvs ? 8u : 4u)) return false;
            if (mesh.indexBytes != 2 && mesh.indexBytes != 4) return false;
            const std::size_t indexCount = mesh.indices.size() / mesh.indexBytes;
            for (const MeshSection& section : mesh.sections)
                if (section.firstIndex > indexCount || section.triangles > (indexCount - section.firstIndex) / 3) return false;
            for (std::size_t i = 0; i < indexCount; ++i) {
                std::uint32_t value = 0;
                std::memcpy(&value, mesh.indices.data() + i * mesh.indexBytes, mesh.indexBytes);
                if (value >= mesh.vertices) return false;
            }
            return true;
        }

        bool ReadResource(Reader& reader, Material& material) {
            const std::size_t errors = reader.ReadSize();
            for (std::size_t i = 0; i < errors && !reader.Failed(); ++i)
                reader.ReadString();
            SkipEntries(reader, 8); // texture dependency lengths
            reader.Skip(4);         // longest dependency
            GameShaders::Guid id;
            const auto idBytes = reader.Take(id.bytes.size());
            if (reader.Failed()) return false;
            std::copy(idBytes.begin(), idBytes.end(), id.bytes.begin());
            material.permutation = GameShaders::PermutationOf(id);
            reader.Skip(4); // user texture coordinates
            const std::size_t textures = reader.ReadSize();
            if (reader.Failed() || textures > MaxTextures) return false;
            material.uniformTextures.reserve(textures);
            for (std::size_t i = 0; i < textures; ++i)
                material.uniformTextures.push_back(reader.Read<std::int32_t>());
            material.usesSceneColor = reader.Read<std::uint32_t>() != 0;
            material.usesSceneDepth = reader.Read<std::uint32_t>() != 0;
            reader.Skip(3 * 4 + 4); // the other usage flags
            SkipEntries(reader, 16);
            reader.Skip(4); // dropped fallback components
            const auto blend = reader.Read<std::int32_t>();
            if (reader.Read<std::int32_t>() != 0) material.blendOverride = blend;
            reader.Skip(4); // masked override
            material.hasResource = !reader.Failed();
            return material.hasResource;
        }

        std::string EnginePath(const Package& package, const std::string& packageName, const Export& entry) {
            const Export* top = &entry;
            for (std::size_t depth = 0; top->outerIndex > 0 && static_cast<std::size_t>(top->outerIndex) <= package.exports.size() && depth < package.exports.size(); ++depth)
                top = &package.exports[static_cast<std::size_t>(top->outerIndex) - 1];
            // An object copied into a map keeps its original package as its outermost object.
            if (top != &entry && package.ClassName(*top) == "package") return package.ObjectPath(entry);
            return packageName + "." + package.ObjectPath(entry);
        }

#ifndef _WIN32
        // RFC 1321, which BCrypt gives on Windows.
        std::array<std::uint8_t, 16> Md5(std::string_view text) {
            static constexpr int Shifts[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
            static constexpr std::uint32_t Sines[64] = {0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
                                                        0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
                                                        0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
            std::vector<std::uint8_t> message(text.begin(), text.end());
            const std::uint64_t bits = std::uint64_t{text.size()} * 8;
            message.push_back(0x80);
            while (message.size() % 64 != 56)
                message.push_back(0);
            for (int i = 0; i < 8; ++i)
                message.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));

            std::uint32_t state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
            for (std::size_t block = 0; block < message.size(); block += 64) {
                std::uint32_t words[16]{};
                for (std::size_t i = 0; i < 16; ++i) {
                    const std::uint8_t* at = message.data() + block + i * 4;
                    words[i] = at[0] | at[1] << 8 | at[2] << 16 | static_cast<std::uint32_t>(at[3]) << 24;
                }
                std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
                for (std::uint32_t i = 0; i < 64; ++i) {
                    const std::uint32_t round = i / 16;
                    std::uint32_t mixed = 0, word = 0;
                    if (round == 0) {
                        mixed = (b & c) | (~b & d);
                        word = i;
                    } else if (round == 1) {
                        mixed = (d & b) | (~d & c);
                        word = (5 * i + 1) % 16;
                    } else if (round == 2) {
                        mixed = b ^ c ^ d;
                        word = (3 * i + 5) % 16;
                    } else {
                        mixed = c ^ (b | ~d);
                        word = (7 * i) % 16;
                    }
                    const std::uint32_t sum = a + mixed + Sines[i] + words[word];
                    a = d;
                    d = c;
                    c = b;
                    b += std::rotl(sum, Shifts[round][i % 4]);
                }
                state[0] += a;
                state[1] += b;
                state[2] += c;
                state[3] += d;
            }

            std::array<std::uint8_t, 16> digest{};
            for (std::size_t i = 0; i < digest.size(); ++i)
                digest[i] = static_cast<std::uint8_t>(state[i / 4] >> (8 * (i % 4)));
            return digest;
        }
#endif

        // The game's texture file index finds a texture by the MD5 of its upper case path.
        std::optional<GameShaders::Guid> PathGuid(std::string path) {
            std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
#ifdef _WIN32
            BCRYPT_ALG_HANDLE algorithm = nullptr;
            if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0) return std::nullopt;
            GameShaders::Guid guid;
            BCRYPT_HASH_HANDLE hash = nullptr;
            bool done = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0;
            if (done) {
                done = BCryptHashData(hash, reinterpret_cast<PUCHAR>(path.data()), static_cast<ULONG>(path.size()), 0) == 0 && BCryptFinishHash(hash, guid.bytes.data(), static_cast<ULONG>(guid.bytes.size()), 0) == 0;
                BCryptDestroyHash(hash);
            }
            BCryptCloseAlgorithmProvider(algorithm, 0);
            return done ? std::optional(guid) : std::nullopt;
#else
            GameShaders::Guid guid;
            guid.bytes = Md5(path);
            return guid;
#endif
        }

        struct PixelFormat {
            unsigned plain = 0, srgb = 0;
            unsigned blockBytes = 0, blockSize = 1;
        };

        std::optional<PixelFormat> FormatOf(const std::string& name) {
            if (name == "pf_dxt1") return PixelFormat{DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB, 8, 4};
            if (name == "pf_dxt3") return PixelFormat{DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB, 16, 4};
            if (name == "pf_dxt5") return PixelFormat{DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB, 16, 4};
            if (name == "pf_bc5") return PixelFormat{DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_UNORM, 16, 4};
            if (name == "pf_a8r8g8b8") return PixelFormat{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4, 1};
            if (name == "pf_g8") return PixelFormat{DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, 1, 1};
            if (name == "pf_v8u8") return PixelFormat{DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SNORM, 2, 1};
            if (name == "pf_g16r16") return PixelFormat{DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_UNORM, 4, 1};
            if (name == "pf_a16b16g16r16") return PixelFormat{DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, 8, 1};
            if (name == "pf_floatrgba") return PixelFormat{DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 1};
            if (name == "pf_r16f") return PixelFormat{DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, 2, 1};
            if (name == "pf_r32f") return PixelFormat{DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, 4, 1};
            return std::nullopt;
        }

        StoredImage::Address AddressOf(const std::string& name) {
            if (name == "ta_clamp") return StoredImage::Address::Clamp;
            if (name == "ta_mirror") return StoredImage::Address::Mirror;
            return StoredImage::Address::Wrap;
        }

        // Light and shadow map textures set their group in their native classes' constructors, which cooked data leaves out.
        TextureLod DefaultLodOf(const std::string& className) {
            TextureLod lod;
            if (className == "lightmaptexture2d") lod.group = Quality::TextureGroupIndex("texturegroup_lightmap").value_or(0);
            if (className == "shadowmaptexture2d") lod.group = Quality::TextureGroupIndex("texturegroup_shadowmap").value_or(0);
            return lod;
        }

        void NoteLod(const Package& package, const Property& property, TextureLod& lod, std::int32_t& sizeX, std::int32_t& sizeY) {
            if (property.name == "lodgroup") {
                Reader value(property.value);
                if (const auto group = Quality::TextureGroupIndex(package.ReadName(value))) lod.group = *group;
            }
            if (property.name == "lodbias" && property.value.size() == 4) std::memcpy(&lod.bias, property.value.data(), 4);
            if (property.name == "sizex" && property.value.size() == 4) std::memcpy(&sizeX, property.value.data(), 4);
            if (property.name == "sizey" && property.value.size() == 4) std::memcpy(&sizeY, property.value.data(), 4);
        }
    } // namespace

    TextureLod ReadTextureLod(const Package& package, const Export& entry, std::span<const std::uint8_t> data) {
        TextureLod lod = DefaultLodOf(package.ClassName(entry));
        std::int32_t sizeX = 0, sizeY = 0;
        ReadObjectProperties(package, entry, data, [&](const Property& property) { NoteLod(package, property, lod, sizeX, sizeY); });
        lod.surface = static_cast<unsigned>((std::max)({sizeX, sizeY, 0}));
        return lod;
    }

    unsigned LargestSize(const Quality::TextureSizing& sizing, const TextureLod& lod) {
        if (!sizing.groups || lod.surface == 0 || lod.group >= sizing.groups->size()) return sizing.largest;
        const Quality::TextureGroup& group = (*sizing.groups)[lod.group];
        int mips = 0;
        while (mips < 15 && (1u << mips) < lod.surface)
            ++mips;
        // Held as the engine's Clamp holds it, the lower bound first.
        const auto hold = [](int value, int low, int high) { return value < low ? low : value < high ? value : high; };
        const int wanted = hold(hold(mips - group.lodBias - lod.bias, group.minMips, group.maxMips), 0, mips);
        return (std::min)(sizing.largest, 1u << wanted);
    }

    std::string PathOf(const Package& package, std::int32_t index) {
        constexpr int DeepestObject = 16;
        std::string path;
        for (int depth = 0; index != 0 && depth < DeepestObject; ++depth) {
            const bool exported = index > 0;
            const auto at = static_cast<std::size_t>(exported ? index - 1 : -(index + 1));
            if (at >= (exported ? package.exports.size() : package.imports.size())) return {};
            const std::string& name = exported ? package.exports[at].name : package.imports[at].name;
            path = path.empty() ? name : name + '.' + path;
            index = exported ? package.exports[at].outerIndex : package.imports[at].outerIndex;
        }
        return path;
    }

    bool ReadProperties(const Package& package, Reader& reader, const std::function<void(const Property&)>& visit) {
        for (int i = 0; i < MaxProperties; ++i) {
            Property property;
            property.name = package.ReadName(reader);
            if (reader.Failed()) return false;
            if (property.name == "none") return true;
            property.type = package.ReadName(reader);
            const std::size_t size = reader.ReadSize();
            property.element = reader.Read<std::int32_t>();
            if (property.type == "boolproperty") {
                property.flag = reader.Read<std::uint8_t>() != 0;
            } else if (property.type == "structproperty" || property.type == "byteproperty") {
                property.detail = package.ReadName(reader);
            }
            property.value = reader.Take(size);
            if (reader.Failed()) return false;
            visit(property);
        }
        return false;
    }

    void ReadList(const Package& package, const Property& property, const std::function<void(const Property&)>& visit, const std::function<void()>& endOfElement) {
        Reader reader(property.value);
        const std::size_t count = reader.ReadSize();
        for (std::size_t i = 0; i < count && !reader.Failed(); ++i) {
            if (!ReadProperties(package, reader, visit)) return;
            endOfElement();
        }
    }

    bool ReadObjectProperties(const Package& package, const Export& entry, std::span<const std::uint8_t> data, const std::function<void(const Property&)>& visit) {
        Reader reader(data);
        return OpenObject(entry, false, reader) && ReadProperties(package, reader, visit);
    }

    bool ReadComponentProperties(const Package& package, const Export& entry, std::span<const std::uint8_t> data, const std::function<void(const Property&)>& visit) {
        Reader reader(data);
        return OpenObject(entry, true, reader) && ReadProperties(package, reader, visit);
    }

    bool ReadActorProperties(const Package& package, const Export& entry, std::span<const std::uint8_t> data, const std::function<void(const Property&)>& visit) {
        Reader reader(data);
        // An actor's state frame: its node, state, probe mask, latent action, stack and code offset.
        reader.Skip(4 + 4 + 4 + 2);
        if ((entry.objectFlags & ObjectHasStack) == 0 || reader.ReadSize() != 0) return false;
        reader.Skip(4 + 4); // code offset, net index
        return !reader.Failed() && ReadProperties(package, reader, visit);
    }

    std::optional<Mesh> ReadMesh(const Package& package, const Export& entry, Bytes data) {
        Mesh mesh;
        mesh.data = std::move(data);
        Reader reader(mesh.data);
        if (!OpenObject(entry, false, reader)) return std::nullopt;
        const bool properties = ReadProperties(package, reader, [&](const Property& property) {
            if (property.name != "lightmapcoordinateindex" || property.value.size() != 4) return;
            std::memcpy(&mesh.lightMapUvSet, property.value.data(), 4);
        });
        if (!properties) return std::nullopt;
        for (float& value : mesh.boundsOrigin)
            value = reader.Read<float>();
        reader.Skip(3 * 4); // box extent
        mesh.boundsRadius = reader.Read<float>();
        reader.Skip(4 + 6 * 4); // body setup, collision tree's bounds
        ReadBulkArray(reader);  // collision tree nodes
        ReadBulkArray(reader);  // collision tree triangles
        reader.Skip(4);         // internal version
        if (reader.Read<std::int32_t>() != 0 && !ReadRenderData(reader, mesh)) return std::nullopt;
        SkipEntries(reader, 24); // optimization settings
        reader.Skip(8);          // simplified, proxy
        const std::size_t levels = reader.ReadSize();
        if (reader.Failed() || levels == 0 || !ReadRenderData(reader, mesh) || !MeshAddsUp(mesh)) return std::nullopt;
        return mesh;
    }

    std::int32_t ReadBodySetupIndex(const Package& package, const Export& entry, std::span<const std::uint8_t> data) {
        Reader reader(data);
        if (!OpenObject(entry, false, reader) || !ReadProperties(package, reader, [](const Property&) {})) return 0;
        reader.Skip(7 * 4); // bounds
        return reader.Read<std::int32_t>();
    }

    std::vector<std::array<float, 9>> ReadBodySetup(const Package& package, const Export& entry, std::span<const std::uint8_t> data) {
        std::vector<std::array<float, 9>> triangles;
        std::vector<std::array<float, 3>> corners;
        const auto addTriangle = [&](std::size_t a, std::size_t b, std::size_t c) {
            if ((std::max)({a, b, c}) >= corners.size()) return;
            std::array<float, 9>& triangle = triangles.emplace_back();
            std::copy_n(corners[a].begin(), 3, triangle.begin());
            std::copy_n(corners[b].begin(), 3, triangle.begin() + 3);
            std::copy_n(corners[c].begin(), 3, triangle.begin() + 6);
        };

        std::vector<std::array<std::uint32_t, 3>> hullSides;
        const auto readHull = [&](const Property& property) {
            Reader value(property.value);
            const std::size_t count = value.ReadSize();
            if (property.name == "vertexdata") {
                for (std::size_t i = 0; i < count && value.Remaining() >= sizeof(corners[0]); ++i)
                    corners.push_back(value.Read<std::array<float, 3>>());
            } else if (property.name == "facetridata") {
                for (std::size_t i = 0; i < count / 3 && value.Remaining() >= sizeof(hullSides[0]); ++i)
                    hullSides.push_back(value.Read<std::array<std::uint32_t, 3>>());
            }
        };
        const auto addHull = [&] {
            for (const auto& side : hullSides)
                addTriangle(side[0], side[1], side[2]);
            corners.clear();
            hullSides.clear();
        };

        std::array<float, 16> boxPlace{}; // Row vectors.
        std::array<float, 3> boxSize{};
        const auto readBox = [&](const Property& property) {
            if (property.name == "tm" && property.value.size() == sizeof(boxPlace)) std::memcpy(&boxPlace, property.value.data(), sizeof(boxPlace));
            if (property.name.size() == 1 && property.name[0] >= 'x' && property.name[0] <= 'z' && property.value.size() == 4) std::memcpy(&boxSize[static_cast<std::size_t>(property.name[0] - 'x')], property.value.data(), 4);
        };
        const auto addBox = [&] {
            for (int corner = 0; corner < 8; ++corner) {
                auto& at = corners.emplace_back();
                for (std::size_t c = 0; c < 3; ++c) {
                    at[c] = boxPlace[12 + c];
                    for (std::size_t axis = 0; axis < 3; ++axis)
                        at[c] += boxPlace[axis * 4 + c] * boxSize[axis] * (corner >> axis & 1 ? 0.5f : -0.5f);
                }
            }
            for (const std::array<std::size_t, 4> side : {std::array<std::size_t, 4>{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}}) {
                addTriangle(side[0], side[1], side[2]);
                addTriangle(side[0], side[2], side[3]);
            }
            corners.clear();
        };

        ReadObjectProperties(package, entry, data, [&](const Property& property) {
            if (property.name != "agggeom") return;
            Reader shapes(property.value);
            ReadProperties(package, shapes, [&](const Property& list) {
                if (list.name == "convexelems") ReadList(package, list, readHull, addHull);
                if (list.name == "boxelems") ReadList(package, list, readBox, addBox);
            });
        });
        return triangles;
    }

    std::optional<Component> ReadComponent(const Package& package, const Export& entry, Bytes data) {
        Component component;
        component.data = std::move(data);
        Reader reader(component.data);
        if (!OpenObject(entry, true, reader)) return std::nullopt;
        if (!ReadProperties(package, reader, [](const Property&) {})) return std::nullopt;
        const std::size_t levels = reader.ReadSize();
        if (reader.Failed()) return std::nullopt;
        if (levels == 0) return component;
        SkipEntries(reader, 4); // shadow maps
        SkipEntries(reader, 4); // shadow vertex buffers
        const auto kind = reader.Read<std::uint32_t>();
        if (kind == 1) {
            SkipEntries(reader, 16); // lights
            reader.Skip(4);          // owner
            const Bulk samples = ReadBulk(reader);
            for (auto& scale : component.scales)
                for (float& channel : scale)
                    channel = reader.Read<float>();
            ReadBulk(reader); // simple samples
            if (!(samples.flags & (BulkZlib | BulkLzo | BulkLzx)) && samples.count > 0 && !samples.payload.empty()) {
                component.light = LightKind::Vertex;
                component.samples = samples.payload;
                component.sampleCount = static_cast<std::uint32_t>(samples.count);
            }
        } else if (kind == 2) {
            SkipEntries(reader, 16); // lights
            for (std::size_t page = 0; page < component.pages.size(); ++page) {
                component.pages[page] = reader.Read<std::int32_t>();
                for (float& channel : component.scales[page])
                    channel = reader.Read<float>();
            }
            for (float& value : component.uvScale)
                value = reader.Read<float>();
            for (float& value : component.uvBias)
                value = reader.Read<float>();
            component.light = LightKind::Texture;
        } else if (kind != 0) {
            return std::nullopt;
        }
        if (reader.Read<std::uint8_t>() != 0) {
            reader.Skip(4); // stride
            const auto colorCount = reader.Read<std::int32_t>();
            if (colorCount > 0) {
                const BulkArray colors = ReadBulkArray(reader);
                if (colors.elementSize == 4 && colors.count == static_cast<std::size_t>(colorCount)) {
                    component.colors = colors.bytes;
                    component.colorCount = static_cast<std::uint32_t>(colorCount);
                }
            }
        }
        if (reader.Failed()) return std::nullopt;
        return component;
    }

    std::optional<Material> ReadMaterial(const Package& package, const Export& entry, const Bytes& data, bool isInstance, int quality) {
        Material material;
        Reader reader(data);
        if (!OpenObject(entry, false, reader)) return std::nullopt;
        bool hasPermutation = false;
        bool qualitySwitch = false;
        const auto readObject = [](std::span<const std::uint8_t> value) {
            std::int32_t index = 0;
            if (value.size() == 4) std::memcpy(&index, value.data(), 4);
            return index;
        };

        const auto readName = [&package](std::span<const std::uint8_t> value) {
            Reader name(value);
            return GameShaders::WithoutTrailingSpaces(package.ReadName(name));
        };

        const auto readScalars = [&](const Property& property, ScalarParameters& scalars) {
            std::string name;
            float value = 0;
            ReadList(
                package, property,
                [&](const Property& member) {
                    if (member.name == "parametername") name = readName(member.value);
                    if (member.name == "parametervalue" && member.value.size() == 4) std::memcpy(&value, member.value.data(), 4);
                },
                [&] { scalars.emplace_back(name, value); });
        };

        const auto readVectors = [&](const Property& property, VectorParameters& vectors) {
            std::string name;
            std::array<float, 4> value{};
            ReadList(
                package, property,
                [&](const Property& member) {
                    if (member.name == "parametername") name = readName(member.value);
                    if (member.name == "parametervalue" && member.value.size() == sizeof(value)) std::memcpy(value.data(), member.value.data(), sizeof(value));
                },
                [&] { vectors.emplace_back(name, value); });
        };

        const bool properties = ReadProperties(package, reader, [&](const Property& property) {
            if (property.name == "parent") {
                material.parent = readObject(property.value);
            } else if (property.name == "blendmode") {
                material.blendMode = readName(property.value);
            } else if (property.name == "twosided") {
                material.twoSided = property.flag;
            } else if (property.name == "buselittranslucencydepthpass") {
                material.depthFirst = property.flag;
            } else if (property.name == "bdisabledepthtest") {
                material.ignoresDepth = property.flag;
            } else if (property.name == "buseonelayerdistortion") {
                material.mixesItself = property.flag;
            } else if (property.name == "bhasstaticpermutationresource") {
                hasPermutation = property.flag;
            } else if (property.name == "bhasqualityswitch") {
                qualitySwitch = property.flag;
            } else if (property.name == "trimmedvertices") {
                Reader corners(property.value);
                material.trimmed.resize((std::min)(corners.ReadSize(), property.value.size() / sizeof(std::array<float, 2>)));
                for (auto& corner : material.trimmed)
                    corner = {corners.Read<float>(), corners.Read<float>()};
            } else if (property.name == "scalarparametervalues") {
                readScalars(property, material.scalars);
            } else if (property.name == "vectorparametervalues") {
                readVectors(property, material.vectors);
            } else if (property.name == "stateparameters") {
                MaterialState state;
                ReadList(
                    package, property,
                    [&](const Property& member) {
                        if (member.name == "nmstatename") state.name = readName(member.value);
                        if (member.name == "scalarparametervalues") readScalars(member, state.scalars);
                        if (member.name == "vectorparametervalues") readVectors(member, state.vectors);
                    },
                    [&] { material.states.push_back(std::exchange(state, {})); });
            } else if (property.name == "textureparametervalues") {
                std::string name;
                std::int32_t value = 0;
                ReadList(
                    package, property,
                    [&](const Property& member) {
                        if (member.name == "parametername") name = readName(member.value);
                        if (member.name == "parametervalue") value = readObject(member.value);
                    },
                    [&] { material.textures.emplace_back(name, value); });
            }
        });
        if (!properties) return std::nullopt;
        if (isInstance && !hasPermutation) return material;
        const auto qualities = reader.Read<std::uint32_t>();
        if (reader.Failed() || !(qualities & 7)) return material;
        // Each quality's resource follows the last, the highest first. As the engine's UMaterialInterface::GetQualityLevel,
        // only a material with a quality switch takes another quality's.
        const bool otherQuality = qualitySwitch && quality > 0 && quality < 3 && (qualities & (1u << quality));
        for (int each = 0; each < 3; ++each) {
            if (!(qualities & (1u << each))) continue;
            material.uniformTextures.clear();
            material.blendOverride = -1;
            if (!ReadResource(reader, material)) return std::nullopt;
            if (isInstance) {
                material.permutation = GameShaders::ReadPermutation(reader);
                if (material.permutation.empty()) return std::nullopt;
            }
            if (!otherQuality || each == quality) break;
        }
        return material;
    }

    std::optional<WorldTone> ReadWorldTone(const Package& package, const Export& entry, const Bytes& data) {
        WorldTone tone;
        const auto readVector = [](const Property& property, std::array<float, 3>& out) {
            if (property.value.size() == sizeof(out)) std::memcpy(out.data(), property.value.data(), sizeof(out));
        };

        const auto readFloat = [](const Property& property, float& out) {
            if (property.value.size() == 4) std::memcpy(&out, property.value.data(), 4);
        };

        const bool properties = ReadActorProperties(package, entry, data, [&](const Property& settings) {
            if (settings.name != "defaultpostprocesssettings") return;
            tone.hasSettings = true;
            Reader members(settings.value);
            ReadProperties(package, members, [&](const Property& member) {
                if (member.name == "scene_highlights") readVector(member, tone.highlights);
                if (member.name == "scene_midtones") readVector(member, tone.midtones);
                if (member.name == "scene_shadows") readVector(member, tone.shadows);
                if (member.name == "scene_colorize") readVector(member, tone.colorize);
                if (member.name == "scene_desaturation") readFloat(member, tone.desaturation);
                if (member.name == "colorgrading_lookuptable" && member.value.size() == 4) std::memcpy(&tone.lookupTable, member.value.data(), 4);
                if (member.name == "benablebloom") tone.bloom = member.flag;
                if (member.name == "bloom_scale") readFloat(member, tone.bloomScale);
                if (member.name == "bloom_threshold") readFloat(member, tone.bloomThreshold);
                if (member.name == "bloom_screenblendthreshold") readFloat(member, tone.bloomBlendThreshold);
                if (member.name == "dof_blurbloomkernelsize") readFloat(member, tone.bloomKernel);
                if (member.name == "bloom_tint" && member.value.size() == tone.bloomTint.size()) std::memcpy(tone.bloomTint.data(), member.value.data(), tone.bloomTint.size());
            });
        });
        if (!properties) return std::nullopt;
        return tone;
    }

    std::optional<HeightFog> ReadHeightFog(const Package& package, const Export& entry, const Bytes& data) {
        Reader reader(data);
        if (!OpenObject(entry, true, reader)) return std::nullopt;
        HeightFog fog;
        bool usesDirection = false;
        std::array<float, 3> direction = fog.lightDirection;
        const auto readFloat = [](const Property& property, float& out) {
            if (property.value.size() == 4) std::memcpy(&out, property.value.data(), 4);
        };

        const auto readColor = [](const Property& property, std::array<std::uint8_t, 4>& out) {
            if (property.value.size() == 4) std::memcpy(out.data(), property.value.data(), 4);
        };

        const bool properties = ReadProperties(package, reader, [&](const Property& property) {
            if (property.name == "benabled") fog.enabled = property.flag;
            if (property.name == "fogheight") readFloat(property, fog.height);
            if (property.name == "fogdensity") readFloat(property, fog.density);
            if (property.name == "fogheightfalloff") readFloat(property, fog.falloff);
            if (property.name == "fogmaxopacity") readFloat(property, fog.maxOpacity);
            if (property.name == "startdistance") readFloat(property, fog.startDistance);
            if (property.name == "lightterminatorangle") readFloat(property, fog.terminatorAngle);
            if (property.name == "oppositelightbrightness") readFloat(property, fog.oppositeBrightness);
            if (property.name == "lightinscatteringbrightness") readFloat(property, fog.lightBrightness);
            if (property.name == "oppositelightcolor") readColor(property, fog.oppositeColor);
            if (property.name == "lightinscatteringcolor") readColor(property, fog.lightColor);
            if (property.name == "buseactordirectionforlightdirection") usesDirection = property.flag;
            if (property.name == "dominantdirectionallightdirection" && property.value.size() == sizeof(direction)) std::memcpy(direction.data(), property.value.data(), sizeof(direction));
        });
        if (!properties) return std::nullopt;
        if (usesDirection) fog.lightDirection = direction;
        return fog;
    }

    std::optional<CubeFaces> ReadCubeFaces(const Package& package, const Export& entry, const Bytes& data) {
        Reader reader(data);
        if (!OpenObject(entry, false, reader)) return std::nullopt;
        CubeFaces cube;
        cube.lod = DefaultLodOf(package.ClassName(entry));
        std::int32_t sizeX = 0, sizeY = 0;
        const bool properties = ReadProperties(package, reader, [&](const Property& property) {
            static constexpr const char* Names[6] = {"faceposx", "facenegx", "faceposy", "facenegy", "faceposz", "facenegz"};
            for (std::size_t face = 0; face < cube.faces.size(); ++face)
                if (property.name == Names[face] && property.value.size() == 4) std::memcpy(&cube.faces[face], property.value.data(), 4);
            NoteLod(package, property, cube.lod, sizeX, sizeY);
        });
        if (!properties) return std::nullopt;
        return cube;
    }

    namespace {
        // Never closed: a replay reads thousands of levels, on several threads, from some sixty files.
        FileUtil::NativeFile SharedTextureFile(const std::string& name) {
            static std::mutex mutex;
            static auto& files = *new std::map<std::string, FileUtil::FileHandle>;
            std::scoped_lock lock(mutex);
            auto& file = files[name];
            if (!file) file = FileUtil::OpenForReadingAt(Runtime::CookedFolder() / (std::filesystem::path(name).wstring() + L".tfc"));
            return file.Get();
        }

        // Whether the game lies on a hard disk, which would take seconds to go from texture to texture where it takes one
        // read to get the bytes Baked keeps.
        bool GameDiskSeeks() {
#ifdef _WIN32
            static const bool seeks = [] {
                const FileUtil::FileHandle folder(CreateFileW(Runtime::CookedFolder().c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
                wchar_t path[MAX_PATH]{}; // \\?\Volume{...}\ and the folder on it.
                if (!folder || GetFinalPathNameByHandleW(folder.Get(), path, MAX_PATH, VOLUME_NAME_GUID) >= MAX_PATH) return false;
                wchar_t* const volumeEnd = std::wcschr(path, L'}');
                if (!volumeEnd) return false;
                volumeEnd[1] = 0;

                const FileUtil::FileHandle volume(CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
                STORAGE_PROPERTY_QUERY query{};
                query.PropertyId = StorageDeviceSeekPenaltyProperty;
                query.QueryType = PropertyStandardQuery;
                DEVICE_SEEK_PENALTY_DESCRIPTOR answer{};
                DWORD got = 0;
                return volume && DeviceIoControl(volume.Get(), IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &answer, sizeof(answer), &got, nullptr) && got >= sizeof(answer) && answer.IncursSeekPenalty;
            }();
            return seeks;
#else
            return false;
#endif
        }
    } // namespace

    TextureFiles::TextureFiles(std::filesystem::path folder) : folder_(std::move(folder)) {}

    std::shared_ptr<const TextureFiles::Index> TextureFiles::ReadIndex(const std::filesystem::path& folder) {
        std::ifstream file(folder / L"MergedFileIndexCache.bin", std::ios::binary | std::ios::ate);
        if (!file) return nullptr;
        const auto size = static_cast<std::size_t>((std::max<std::streamoff>)(file.tellg(), 0));
        auto index = std::make_shared<Index>();
        index->bytes.resize(size);
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(index->bytes.data()), static_cast<std::streamsize>(size))) return nullptr;
        Reader reader(index->bytes);
        const auto readGuid = [&reader] {
            GameShaders::Guid guid;
            const auto bytes = reader.Take(guid.bytes.size());
            if (!bytes.empty()) std::copy(bytes.begin(), bytes.end(), guid.bytes.begin());
            return guid;
        };

        const std::size_t textures = reader.ReadSize();
        for (std::size_t i = 0; i < textures && !reader.Failed(); ++i) {
            const GameShaders::Guid guid = readGuid();
            index->textureAt.emplace(guid, reader.Position());
            SkipEntries(reader, 32); // mip, size, offset, stored size, file
        }

        const std::size_t files = reader.ReadSize();
        for (std::size_t i = 0; i < files && !reader.Failed(); ++i) {
            const GameShaders::Guid guid = readGuid();
            index->fileNames.emplace(guid, reader.ReadString());
        }
        if (reader.Failed()) {
            index->textureAt.clear();
            index->fileNames.clear();
        }
        return index;
    }

    // Read once and kept: a replay's effects are looked up through a TextureFiles each, hundreds of them.
    std::shared_ptr<const TextureFiles::Index> TextureFiles::SharedIndex(const std::filesystem::path& folder) {
        static std::mutex mutex;
        static auto& indexes = *new std::map<std::filesystem::path, std::shared_ptr<const Index>>;
        std::scoped_lock lock(mutex);
        auto& index = indexes[folder];
        if (!index) index = ReadIndex(folder);
        return index;
    }

    std::optional<StoredImage::Place> TextureFiles::Find(const GameShaders::Guid& texture, int mip) {
        if (!index_) index_ = SharedIndex(folder_);
        if (!index_) return std::nullopt;
        const auto at = index_->textureAt.find(texture);
        if (at == index_->textureAt.end()) return std::nullopt;
        Reader reader(index_->bytes, at->second);
        const std::size_t count = reader.ReadSize();
        for (std::size_t i = 0; i < count && !reader.Failed(); ++i) {
            const auto number = reader.Read<std::int32_t>();
            StoredImage::Place place;
            const auto unpacked = reader.Read<std::int32_t>();
            place.offset = reader.Read<std::uint32_t>();
            const auto stored = reader.Read<std::int32_t>();
            GameShaders::Guid file;
            const auto bytes = reader.Take(file.bytes.size());
            if (bytes.empty()) return std::nullopt;
            std::copy(bytes.begin(), bytes.end(), file.bytes.begin());
            if (number != mip) continue;
            const auto name = index_->fileNames.find(file);
            if (name == index_->fileNames.end() || name->second.find_first_of("\\/:") != std::string::npos || stored <= 0 || unpacked <= 0) return std::nullopt;
            place.file = name->second;
            place.size = static_cast<std::uint32_t>(stored);
            return place;
        }
        return std::nullopt;
    }

    std::optional<StoredImage> TextureFiles::Read(const Package& package, const std::string& packageName, const Export& entry, const Bytes& data, const Quality::TextureSizing& sizing, const std::optional<TextureLod>& sizedBy) {
        Reader reader(data);
        if (!OpenObject(entry, false, reader)) return std::nullopt;
        std::string formatName;
        bool srgb = true;
        StoredImage image;
        TextureLod lod = DefaultLodOf(package.ClassName(entry));
        std::int32_t sizeX = 0, sizeY = 0;
        const auto enumValue = [&package](const Property& property) {
            Reader value(property.value);
            return package.ReadName(value);
        };

        const bool properties = ReadProperties(package, reader, [&](const Property& property) {
            if (property.name == "format") formatName = enumValue(property);
            if (property.name == "srgb") srgb = property.flag;
            if (property.name == "addressx") image.addressU = AddressOf(enumValue(property));
            if (property.name == "addressy") image.addressV = AddressOf(enumValue(property));
            NoteLod(package, property, lod, sizeX, sizeY);
        });
        const auto format = FormatOf(formatName);
        if (!properties || !format) return std::nullopt;
        image.format = srgb ? format->srgb : format->plain;

        ReadBulk(reader); // source art
        const std::size_t mipCount = reader.ReadSize();
        if (reader.Failed() || mipCount == 0 || mipCount > MaxMips) return std::nullopt;
        struct MipRow {
            Bulk bulk;
            std::int32_t width = 0, height = 0;
        };

        std::vector<MipRow> mips(mipCount);
        for (MipRow& mip : mips) {
            mip.bulk = ReadBulk(reader);
            mip.width = reader.Read<std::int32_t>();
            mip.height = reader.Read<std::int32_t>();
        }
        if (reader.Failed()) return std::nullopt;
        lod.surface = static_cast<unsigned>((std::max)({sizeX, sizeY, mips[0].width, mips[0].height, 0}));
        if (sizedBy) {
            lod.group = sizedBy->group;
            lod.bias = sizedBy->bias;
        }
        const unsigned maxSize = LargestSize(sizing, lod);

        std::optional<GameShaders::Guid> pathGuid;
        // Without bytes when they can't be read.
        const auto readLevel = [&](std::size_t index) {
            const Bulk& bulk = mips[index].bulk;
            StoredImage::Level level;
            if (bulk.flags & (BulkUnused | BulkZlib | BulkLzx)) return level;
            const bool packed = (bulk.flags & BulkLzo) != 0;
            if (!bulk.payload.empty()) {
                if (!packed) {
                    level.bytes.assign(bulk.payload.begin(), bulk.payload.end());
                } else if (!GamePackage::DecompressChunk(bulk.payload, 0, level.bytes)) {
                    level.bytes.clear();
                }
                return level;
            }
            if (!(bulk.flags & BulkMerged)) return level;
            if (!pathGuid) pathGuid = PathGuid(EnginePath(package, packageName, entry));
            auto place = pathGuid ? Find(*pathGuid, static_cast<int>(index)) : std::nullopt;
            if (!place) return level;
            place->packed = packed;
            level.bytes = ReadGameTexture(*place);
            // Fewer bytes are read back sooner from where they are kept than each from a place of its own.
            constexpr std::size_t LeastWorthAPlace = 16u << 10;
            if (level.bytes.size() >= LeastWorthAPlace && !GameDiskSeeks()) level.place = std::move(place);
            return level;
        };

        const auto levelBytes = [&format](unsigned width, unsigned height) {
            const std::size_t across = (width + format->blockSize - 1) / format->blockSize, down = (height + format->blockSize - 1) / format->blockSize;
            return across * down * format->blockBytes;
        };

        for (std::size_t index = 0; index < mips.size(); ++index) {
            const auto width = static_cast<unsigned>((std::max)(mips[index].width, 0)), height = static_cast<unsigned>((std::max)(mips[index].height, 0));
            const bool wider = (std::max)(width, height) > maxSize && index + 1 < mips.size();
            if (image.levels.empty() && (wider || width == 0 || height == 0)) continue;
            if (!image.levels.empty()) {
                const unsigned level = static_cast<unsigned>(image.levels.size());
                if (width != (std::max)(image.width >> level, 1u) || height != (std::max)(image.height >> level, 1u)) break;
            }
            StoredImage::Level stored = readLevel(index);
            if (stored.bytes.size() != levelBytes(width, height)) {
                if (image.levels.empty()) continue;
                break;
            }
            if (image.levels.empty()) {
                // The GPU takes block formats only at whole blocks, however small.
                if (format->blockSize > 1 && (width % format->blockSize || height % format->blockSize)) return std::nullopt;
                image.width = width;
                image.height = height;
            }
            stored.rowPitch = static_cast<std::uint32_t>((width + format->blockSize - 1) / format->blockSize * format->blockBytes);
            image.levels.push_back(std::move(stored));
        }
        if (image.levels.empty()) return std::nullopt;
        return image;
    }
} // namespace MatchLedger::PackageObjects

namespace MatchLedger {
    std::vector<std::uint8_t> ReadGameTexture(const StoredImage::Place& place) {
        const FileUtil::NativeFile file = PackageObjects::SharedTextureFile(place.file);
        std::vector<std::uint8_t> stored(place.size);
        if (file == FileUtil::NoFile || !FileUtil::ReadAt(file, place.offset, stored)) return {};
        if (!place.packed) return stored;
        std::vector<std::uint8_t> bytes;
        if (!GamePackage::DecompressChunk(stored, 0, bytes)) return {};
        return bytes;
    }
} // namespace MatchLedger
