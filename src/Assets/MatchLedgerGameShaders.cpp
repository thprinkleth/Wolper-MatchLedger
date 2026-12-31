#include "Assets/MatchLedgerGameShaders.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include "Assets/MatchLedgerMaterialUtil.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::GameShaders {
    using GamePackage::Reader;

    std::size_t GuidHash::operator()(const Guid& guid) const noexcept {
        std::size_t value = 0;
        std::memcpy(&value, guid.bytes.data(), sizeof(value));
        return value;
    }

    namespace {
        constexpr std::uint32_t PlatformSm5 = 4;
        constexpr std::uint32_t PackageVersion = MaterialUtil::PackageVersion;
        constexpr std::uint8_t PixelFrequency = 3;
        constexpr std::size_t MaxListedParameters = 64;
        constexpr std::size_t MaxTableRoots = 1024;
        constexpr std::size_t MaxTableNodes = 8192;
        constexpr std::size_t MaxStaticParameters = 4096;
        constexpr int MaxExpressionDepth = 48;
        constexpr std::size_t MaxInlineWords = 1u << 16, MaxInlineCode = 1u << 20;

        constexpr const char* PolicyShaderNames[LightPolicyCount] = {"tbasepasspixelshaderfnolightmappolicynoskylight", "tbasepasspixelshaderfdirectionalvertexlightmappolicynoskylight", "tbasepasspixelshaderfdirectionallightmaptexturepolicynoskylight", "tbasepasspixelshaderfsimplelightmaptexturepolicynoskylight"};
        constexpr const char* ParticleFactoryNames[ParticleFactoryCount] = {"fparticlevertexfactory", "fparticlesubuvvertexfactory", "fparticledynamicparametervertexfactory", "fparticlesubuvdynamicparametervertexfactory", "fparticlebeamtrailvertexfactory", "fparticlebeamtraildynamicparametervertexfactory", "fparticlepointspritevertexfactory"};
        constexpr std::string_view SkinnedFactoryName = "fgpuskinvertexfactory", SkinnedShaderName = "tbasepasspixelshaderfshlightlightmappolicynoskylight";
        constexpr std::string_view SkinnedSkyShaderName = "tbasepasspixelshaderfdirectionallightlightmappolicyskylight";
        constexpr std::string_view DecalFactoryName = "flocaldecalvertexfactory";

        struct Name {
            std::uint32_t index = 0, number = 0;
            friend bool operator==(const Name&, const Name&) = default;
        };

        Name ReadName(Reader& reader) {
            Name name;
            name.index = reader.Read<std::uint32_t>();
            name.number = reader.Read<std::uint32_t>();
            return name;
        }

        Guid ReadGuid(Reader& reader) {
            Guid guid;
            const auto bytes = reader.Take(guid.bytes.size());
            if (!bytes.empty()) std::copy(bytes.begin(), bytes.end(), guid.bytes.begin());
            return guid;
        }

        void SkipEntries(Reader& reader, std::size_t entrySize, std::size_t limit) {
            const std::size_t count = reader.ReadSize();
            if (count > limit || !MaterialUtil::SkipEntries(reader, count, entrySize)) reader.Fail();
        }

        // The id is read apart: a map's first one isn't its material's.
        void SkipStaticParameterLists(Reader& reader) {
            SkipEntries(reader, 32, MaxStaticParameters); // Switches: name, value, override, expression.
            SkipEntries(reader, 44, MaxStaticParameters); // Masks: name, four channels, override, expression.
            SkipEntries(reader, 29, MaxStaticParameters); // Normals: name, settings, override, expression.
            SkipEntries(reader, 32, MaxStaticParameters); // Terrain layers: name, index, override, expression.
        }

        struct NameFacts {
            std::array<std::uint32_t, LightPolicyCount> policyShader{};
            std::array<bool, LightPolicyCount> policyPresent{};
            std::uint32_t localFactory = 0;
            bool localPresent = false;
            std::array<std::uint32_t, ParticleFactoryCount> particleFactory{};
            std::array<bool, ParticleFactoryCount> particlePresent{};
            std::optional<std::uint32_t> skinnedFactory, skinnedShader, skinnedSkyShader, decalFactory;
            std::unordered_map<std::uint32_t, Expression::Kind> expressions;

            explicit NameFacts(const std::vector<std::string>& names) {
                static constexpr std::string_view Prefix = "fmaterialuniformexpression";
                static const std::unordered_map<std::string_view, Expression::Kind> Kinds = {
                    {"constant", Expression::Kind::Constant},
                    {"vectorparameter", Expression::Kind::VectorParameter},
                    {"scalarparameter", Expression::Kind::ScalarParameter},
                    {"texture", Expression::Kind::Texture},
                    {"textureparameter", Expression::Kind::TextureParameter},
                    {"appendvector", Expression::Kind::Append},
                    {"foldedmath", Expression::Kind::FoldedMath},
                    {"time", Expression::Kind::Time},
                    {"realtime", Expression::Kind::Time},
                    {"periodic", Expression::Kind::Periodic},
                    {"frac", Expression::Kind::Frac},
                    {"floor", Expression::Kind::Floor},
                    {"ceil", Expression::Kind::Ceil},
                    {"abs", Expression::Kind::Abs},
                    {"squareroot", Expression::Kind::SquareRoot},
                    {"length", Expression::Kind::Length},
                    {"sine", Expression::Kind::Sine},
                    {"clamp", Expression::Kind::Clamp},
                    {"min", Expression::Kind::Min},
                    {"max", Expression::Kind::Max},
                };
                for (std::uint32_t index = 0; index < names.size(); ++index) {
                    const std::string_view name = names[index];
                    if (name == "flocalvertexfactory") {
                        localFactory = index;
                        localPresent = true;
                    } else if (name == SkinnedFactoryName) {
                        skinnedFactory = index;
                    } else if (name == SkinnedShaderName) {
                        skinnedShader = index;
                    } else if (name == SkinnedSkyShaderName) {
                        skinnedSkyShader = index;
                    } else if (name == DecalFactoryName) {
                        decalFactory = index;
                    } else if (const auto particle = std::find(std::begin(ParticleFactoryNames), std::end(ParticleFactoryNames), name); particle != std::end(ParticleFactoryNames)) {
                        const auto at = static_cast<std::size_t>(particle - std::begin(ParticleFactoryNames));
                        particleFactory[at] = index;
                        particlePresent[at] = true;
                    } else if (name.starts_with(Prefix)) {
                        if (const auto kind = Kinds.find(name.substr(Prefix.size())); kind != Kinds.end()) expressions.emplace(index, kind->second);
                    } else {
                        for (std::size_t policy = 0; policy < LightPolicyCount; ++policy) {
                            if (name != PolicyShaderNames[policy]) continue;
                            policyShader[policy] = index;
                            policyPresent[policy] = true;
                        }
                    }
                }
            }

            [[nodiscard]] int PolicyOf(const Name& type) const {
                for (std::size_t policy = 0; policy < LightPolicyCount; ++policy)
                    if (policyPresent[policy] && type.number == 0 && type.index == policyShader[policy]) return static_cast<int>(policy);
                return -1;
            }

            [[nodiscard]] bool IsLocalFactory(const Name& factory) const {
                return localPresent && factory.number == 0 && factory.index == localFactory;
            }

            [[nodiscard]] bool IsSkinnedFactory(const Name& factory) const {
                return skinnedFactory && factory.number == 0 && factory.index == *skinnedFactory;
            }

            [[nodiscard]] bool IsSkinnedShader(const Name& type) const {
                return skinnedShader && type.number == 0 && type.index == *skinnedShader;
            }

            [[nodiscard]] bool IsSkinnedSkyShader(const Name& type) const {
                return skinnedSkyShader && type.number == 0 && type.index == *skinnedSkyShader;
            }

            [[nodiscard]] bool IsDecalFactory(const Name& factory) const {
                return decalFactory && factory.number == 0 && factory.index == *decalFactory;
            }

            [[nodiscard]] int ParticleFactoryOf(const Name& factory) const {
                for (std::size_t at = 0; at < ParticleFactoryCount; ++at)
                    if (particlePresent[at] && factory.number == 0 && factory.index == particleFactory[at]) return static_cast<int>(at);
                return -1;
            }
        };

        class TableReader {
        public:
            TableReader(Reader& reader, const NameFacts& facts, const std::vector<std::string>& names, UniformTable& table, std::string& unknown) : reader_(reader), facts_(facts), names_(names), table_(table), unknown_(unknown) {}
            void ReadRoots(std::vector<int>& roots) {
                const std::size_t count = reader_.ReadSize();
                if (count > MaxTableRoots) reader_.Fail();
                for (std::size_t i = 0; i < count && !reader_.Failed(); ++i)
                    roots.push_back(ReadNode(0));
            }

        private:
            std::string ReadParameterName() {
                const Name name = ReadName(reader_);
                if (reader_.Failed() || name.index >= names_.size()) {
                    reader_.Fail();
                    return {};
                }
                return WithoutTrailingSpaces(name.number == 0 ? names_[name.index] : names_[name.index] + "_" + std::to_string(name.number - 1));
            }

            void ReadColor(Expression& node) {
                for (float& channel : node.value)
                    channel = reader_.Read<float>();
            }

            int ReadNode(int depth) {
                const Name className = ReadName(reader_);
                if (reader_.Failed() || depth > MaxExpressionDepth || table_.nodes.size() >= MaxTableNodes) {
                    reader_.Fail();
                    return -1;
                }
                const auto kind = facts_.expressions.find(className.index);
                if (kind == facts_.expressions.end()) {
                    if (className.index < names_.size()) unknown_ = names_[className.index];
                    reader_.Fail();
                    return -1;
                }
                Expression node;
                node.kind = kind->second;
                switch (node.kind) {
                    case Expression::Kind::Constant:
                        ReadColor(node);
                        reader_.Skip(1); // value type
                        break;
                    case Expression::Kind::VectorParameter:
                        node.name = ReadParameterName();
                        ReadColor(node);
                        break;
                    case Expression::Kind::ScalarParameter:
                        node.name = ReadParameterName();
                        node.value[0] = reader_.Read<float>();
                        node.value[1] = node.value[2] = node.value[3] = node.value[0];
                        break;
                    case Expression::Kind::Texture:
                        node.number = reader_.Read<std::int32_t>();
                        break;
                    case Expression::Kind::TextureParameter:
                        node.name = ReadParameterName();
                        node.number = reader_.Read<std::int32_t>();
                        break;
                    case Expression::Kind::Append:
                        node.a = ReadNode(depth + 1);
                        node.b = ReadNode(depth + 1);
                        node.number = reader_.Read<std::int32_t>();
                        break;
                    case Expression::Kind::FoldedMath:
                        node.a = ReadNode(depth + 1);
                        node.b = ReadNode(depth + 1);
                        node.number = reader_.Read<std::uint8_t>();
                        break;
                    case Expression::Kind::Time:
                        break;
                    case Expression::Kind::Sine:
                        node.a = ReadNode(depth + 1);
                        node.number = reader_.Read<std::int32_t>();
                        break;
                    case Expression::Kind::Clamp:
                        node.a = ReadNode(depth + 1);
                        node.b = ReadNode(depth + 1);
                        node.c = ReadNode(depth + 1);
                        break;
                    case Expression::Kind::Min:
                    case Expression::Kind::Max:
                        node.a = ReadNode(depth + 1);
                        node.b = ReadNode(depth + 1);
                        break;
                    default:
                        node.a = ReadNode(depth + 1);
                        break;
                }
                if (reader_.Failed()) return -1;
                table_.nodes.push_back(std::move(node));
                return static_cast<int>(table_.nodes.size()) - 1;
            }
            Reader& reader_;
            const NameFacts& facts_;
            const std::vector<std::string>& names_;
            UniformTable& table_;
            std::string& unknown_;
        };

        struct RecordSpan {
            std::size_t start = 0, end = 0; // After the skip offset, to the next record.
            Name type;
        };

        bool ReadParameterList(Reader& reader, std::vector<Parameter>& list) {
            const std::size_t count = reader.ReadSize();
            if (reader.Failed() || count > MaxListedParameters) return false;
            for (std::size_t i = 0; i < count; ++i) {
                Parameter parameter;
                parameter.expression = reader.Read<std::uint32_t>();
                parameter.base = reader.Read<std::uint16_t>();
                parameter.count = reader.Read<std::uint16_t>();
                parameter.extra = reader.Read<std::uint16_t>();
                list.push_back(parameter);
            }
            return !reader.Failed();
        }

        // The vertex factory and light policy a record has to be for.
        struct Wanted {
            LightPolicy policy = LightPolicy::None;
            int particle = -1;      // A particle vertex factory, or -1 for a mesh one.
            bool skinned = false;   // The skinned mesh factory with the one-light-and-harmonics policy, whatever policy says.
            bool unlitSkin = false; // The skinned mesh factory with no light at all, as effect materials laid over a model are.
            bool skyLight = false;  // With skinned: the one-light-and-sky-light policy instead.
            bool decal = false;     // The factory that projects a decal onto a static mesh.
        };

        // The parameters are positional: each shader type writes its own, and the lengths of
        // the lists come from the data. Unknown blocks are checked for size only, and what the
        // lists say is compared with what the shader declares before it is ever bound.
        std::optional<PixelShader> ReadPixelShader(std::span<const std::uint8_t> bytes, const RecordSpan& record, const Guid& guid, const NameFacts& facts, const Wanted& wanted) {
            static constexpr std::size_t HeadZeros = 24, FactoryHash = 20, PolicyPad = 4, ParametersBeforeLists = 7, BlockBeforeCubes = 42, AmbientFromEnd = 30;
            // Of the engine's parameters before the lists, those maps' shaders bind: the camera's place and a placement's bounds.
            static constexpr std::size_t CameraPlaceParameter = 0, ObjectBoundsParameter = 2;
            Reader reader(bytes.first(record.end), record.start);
            PixelShader shader;
            shader.guid = guid;
            // Startup.upk keeps its shaders' code here, after a list of 16-bit words; other packages keep it in the store files.
            const std::size_t words = reader.ReadSize();
            if (words > MaxInlineWords) return std::nullopt;
            reader.Skip(words * 2);
            if (reader.Read<std::uint8_t>() != PlatformSm5 || reader.Read<std::uint8_t>() != PixelFrequency) return std::nullopt;
            const std::size_t codeSize = reader.ReadSize();
            if (codeSize > MaxInlineCode) return std::nullopt;
            const auto code = reader.Take(codeSize);
            shader.code.assign(code.begin(), code.end());
            reader.Skip(4); // checksum
            if (!(ReadGuid(reader) == guid) || !(ReadName(reader) == record.type)) return std::nullopt;
            reader.Skip(HeadZeros);
            const Name factory = ReadName(reader);
            const auto factoryMatches = [&] {
                if (wanted.skinned || wanted.unlitSkin) return facts.IsSkinnedFactory(factory);
                if (wanted.decal) return facts.IsDecalFactory(factory);
                // Particle factories whose shaders compile to the same code share one record, which names the first of them.
                return wanted.particle < 0 ? facts.IsLocalFactory(factory) : facts.ParticleFactoryOf(factory) >= 0;
            };

            shader.lit = !wanted.unlitSkin;
            if (!factoryMatches()) return std::nullopt;
            reader.Skip(FactoryHash);
            const std::int32_t factorySkip = reader.Read<std::int32_t>();
            if (factorySkip > 0) return std::nullopt;
            reader.Skip(static_cast<std::size_t>(-static_cast<std::int64_t>(factorySkip)));
            reader.Skip(PolicyPad);
            const LightPolicy policy = wanted.policy;
            if (wanted.skinned) {
                // The policy's parameters, of which a character's base pass binds the first, its light's colour, and with
                // harmonics the last of eight, their seven registers; the sky light's policy has seven, without them. Seen in
                // every such record of the champion packages read.
                static constexpr std::size_t HarmonicsBytes = 7 * 16;
                const std::size_t policyParameters = wanted.skyLight ? 7 : 8;
                for (std::size_t i = 0; i < policyParameters; ++i) {
                    const auto base = reader.Read<std::uint16_t>(), size = reader.Read<std::uint16_t>(), buffer = reader.Read<std::uint16_t>();
                    if (i == 0 && (size != 16 || buffer != 0)) return std::nullopt;
                    if (i == 0) shader.lightColorBase = base;
                    if (wanted.skyLight || i != policyParameters - 1) continue;
                    if (size != HarmonicsBytes || buffer != 0) return std::nullopt;
                    shader.harmonicsBase = base;
                }
            } else if (policy == LightPolicy::Texture || policy == LightPolicy::SimpleTexture) {
                shader.hasLightMap = true;
                shader.lightMapSlot = reader.Read<std::uint16_t>();
                shader.lightMapSlots = reader.Read<std::uint16_t>();
                shader.lightMapSampler = reader.Read<std::uint16_t>();
                shader.lightMapScaleBase = reader.Read<std::uint16_t>();
                shader.lightMapScaleBytes = reader.Read<std::uint16_t>();
                reader.Skip(2); // buffer
                const std::uint16_t expected = policy == LightPolicy::Texture ? 2 : 1;
                if (shader.lightMapSlots != expected || shader.lightMapScaleBytes != expected * 16) return std::nullopt;
            }
            for (std::size_t i = 0; i < ParametersBeforeLists; ++i) {
                const auto base = reader.Read<std::uint16_t>(), size = reader.Read<std::uint16_t>(), buffer = reader.Read<std::uint16_t>();
                if (i == CameraPlaceParameter && size == 12 && buffer == 0) shader.cameraPlaceBase = base;
                if (i == ObjectBoundsParameter && size == 16 && buffer == 0) shader.objectBoundsBase = base;
            }
            if (reader.Failed() || !ReadParameterList(reader, shader.scalars) || !ReadParameterList(reader, shader.vectors) || !ReadParameterList(reader, shader.textures)) return std::nullopt;
            reader.Skip(BlockBeforeCubes);
            if (reader.Failed() || !ReadParameterList(reader, shader.cubes)) return std::nullopt;
            if (record.end < AmbientFromEnd || record.end - AmbientFromEnd < reader.Position()) return std::nullopt;
            Reader tail(bytes.first(record.end), record.end - AmbientFromEnd);
            const std::uint16_t ambientBase = tail.Read<std::uint16_t>();
            if (tail.Read<std::uint16_t>() == 16) shader.ambientBase = ambientBase;
            if (wanted.skyLight) {
                // The sky light's upper and lower colours, 18 and 12 bytes before the end, after the ambient colour.
                static constexpr std::size_t SkyFromEnd = 18, ColorBytes = 12;
                Reader sky(bytes.first(record.end), record.end - SkyFromEnd);
                for (std::uint16_t* base : {&shader.upperSkyBase, &shader.lowerSkyBase}) {
                    *base = sky.Read<std::uint16_t>();
                    if (sky.Read<std::uint16_t>() != ColorBytes || sky.Read<std::uint16_t>() != 0) return std::nullopt;
                }
                if (sky.Failed() || !shader.ambientBase) return std::nullopt;
            }
            if (static constexpr std::size_t MacroFromEnd = 96; !shader.hasLightMap && record.end - reader.Position() >= MacroFromEnd) {
                Reader macro(bytes.first(record.end), record.end - MacroFromEnd);
                const auto scalesBase = macro.Read<std::uint16_t>(), scalesBytes = macro.Read<std::uint16_t>();
                macro.Skip(2); // buffer
                const auto placeBase = macro.Read<std::uint16_t>(), placeBytes = macro.Read<std::uint16_t>();
                if (scalesBytes == 16 && placeBytes == 12) {
                    shader.macroScalesBase = scalesBase;
                    shader.screenPlaceBase = placeBase;
                }
            }
            if (wanted.decal) {
                // Seen in all 671 decal shaders of the packages the game's decals name.
                static constexpr std::size_t PlanesFromEnd = 108, PlanesBytes = 8;
                if (record.end - reader.Position() < PlanesFromEnd) return std::nullopt;
                Reader planes(bytes.first(record.end), record.end - PlanesFromEnd);
                shader.decalPlanesBase = planes.Read<std::uint16_t>();
                if (planes.Read<std::uint16_t>() != PlanesBytes || planes.Read<std::uint16_t>() != 0) return std::nullopt;
            }
            return shader;
        }

        void ApplyMap(MaterialMaps& maps, const Permutation& permutation, MaterialMap&& map) {
            const auto [known, added] = maps.try_emplace(permutation, std::move(map));
            if (added) return;
            if (!known->second.table && map.table) {
                known->second.table = std::move(map.table);
                known->second.unknownExpression.clear();
            }
            for (std::size_t policy = 0; policy < LightPolicyCount; ++policy)
                if (!known->second.shaders[policy] && map.shaders[policy]) known->second.shaders[policy] = std::move(map.shaders[policy]);
            for (std::size_t factory = 0; factory < ParticleFactoryCount; ++factory)
                if (!known->second.particleShaders[factory] && map.particleShaders[factory]) known->second.particleShaders[factory] = std::move(map.particleShaders[factory]);
            if (!known->second.skinnedShader && map.skinnedShader) known->second.skinnedShader = std::move(map.skinnedShader);
            if (!known->second.skinnedSkyShader && map.skinnedSkyShader) known->second.skinnedSkyShader = std::move(map.skinnedSkyShader);
            if (!known->second.unlitSkinnedShader && map.unlitSkinnedShader) known->second.unlitSkinnedShader = std::move(map.unlitSkinnedShader);
            if (!known->second.decalShader && map.decalShader) known->second.decalShader = std::move(map.decalShader);
        }
    } // namespace

    CacheResult ReadCache(std::span<const std::uint8_t> exportData, const std::vector<std::string>& names, MaterialMaps& maps) {
        Reader reader(exportData);
        reader.Skip(4); // net index
        const Name terminator = ReadName(reader);
        if (reader.Failed() || terminator.index >= names.size() || names[terminator.index] != "none" || terminator.number != 0) return CacheResult::Unreadable;
        reader.Skip(4); // Differs between a map's persistent and streamed levels; nothing depends on it.
        const auto platform = reader.Read<std::uint32_t>();
        if (reader.Failed()) return CacheResult::Unreadable;
        if (platform != PlatformSm5) return CacheResult::OtherPlatform;
        reader.Skip(1);

        const NameFacts facts(names);
        std::unordered_map<Guid, RecordSpan, GuidHash> records;
        const std::size_t recordCount = reader.ReadSize();
        for (std::size_t i = 0; i < recordCount; ++i) {
            RecordSpan record;
            record.type = ReadName(reader);
            const Guid guid = ReadGuid(reader);
            reader.Skip(20);
            const std::int32_t skip = reader.Read<std::int32_t>();
            if (reader.Failed() || skip >= 0) return CacheResult::Unreadable;
            record.start = reader.Position();
            const std::size_t length = static_cast<std::size_t>(-static_cast<std::int64_t>(skip));
            if (length > exportData.size() - record.start) return CacheResult::Unreadable;
            record.end = record.start + length;
            if (facts.PolicyOf(record.type) >= 0 || facts.IsSkinnedShader(record.type) || facts.IsSkinnedSkyShader(record.type)) records.emplace(guid, record);
            reader.Seek(record.end);
        }

        const std::size_t mapCount = reader.ReadSize();
        for (std::size_t i = 0; i < mapCount; ++i) {
            const Permutation permutation = ReadPermutation(reader);
            if (reader.Read<std::uint32_t>() != PackageVersion) return CacheResult::Unreadable;
            reader.Skip(4); // licensee version
            const std::int32_t skip = reader.Read<std::int32_t>();
            if (reader.Failed() || skip >= 0) return CacheResult::Unreadable;
            const std::size_t start = reader.Position(), length = static_cast<std::size_t>(-static_cast<std::int64_t>(skip));
            if (length > exportData.size() - start) return CacheResult::Unreadable;

            // A map that can't be read costs that material its look, not the whole cache.
            Reader body(exportData.first(start + length), start);
            MaterialMap map;
            std::array<std::optional<Guid>, LightPolicyCount> wanted;
            std::array<std::optional<Guid>, ParticleFactoryCount> particleWanted;
            std::optional<Guid> skinnedWanted, skinnedSkyWanted, unlitSkinnedWanted, decalWanted;
            SkipEntries(body, 32, MaxTableNodes); // Shaders outside any vertex factory.
            const std::size_t factories = body.ReadSize();
            for (std::size_t f = 0; f < factories && !body.Failed(); ++f) {
                const std::size_t shaders = body.ReadSize();
                std::array<std::optional<Guid>, LightPolicyCount> found;
                std::optional<Guid> foundSkinned, foundSkinnedSky;
                for (std::size_t s = 0; s < shaders && !body.Failed(); ++s) {
                    const Name type = ReadName(body);
                    const Guid guid = ReadGuid(body);
                    body.Skip(8); // The type's name again.
                    if (const int policy = facts.PolicyOf(type); policy >= 0) found[static_cast<std::size_t>(policy)] = guid;
                    if (facts.IsSkinnedShader(type)) foundSkinned = guid;
                    if (facts.IsSkinnedSkyShader(type)) foundSkinnedSky = guid;
                }
                const Name factory = ReadName(body);
                if (facts.IsLocalFactory(factory)) wanted = found;
                if (const int particle = facts.ParticleFactoryOf(factory); particle >= 0) particleWanted[static_cast<std::size_t>(particle)] = found[static_cast<std::size_t>(LightPolicy::None)];
                if (facts.IsSkinnedFactory(factory)) {
                    skinnedWanted = foundSkinned;
                    skinnedSkyWanted = foundSkinnedSky;
                    unlitSkinnedWanted = found[static_cast<std::size_t>(LightPolicy::None)];
                }
                if (facts.IsDecalFactory(factory)) decalWanted = found[static_cast<std::size_t>(LightPolicy::None)];
            }
            body.Skip(16); // The material it was first compiled for.
            map.name = body.ReadString();
            body.Skip(16); // base material
            SkipStaticParameterLists(body);
            if (!body.Failed()) {
                UniformTable table;
                TableReader tables(body, facts, names, table, map.unknownExpression);
                tables.ReadRoots(table.vectors);
                tables.ReadRoots(table.scalars);
                tables.ReadRoots(table.textures);
                tables.ReadRoots(table.cubes);
                if (!body.Failed()) map.table = std::move(table);
                bool anyShader = false;
                for (std::size_t policy = 0; policy < LightPolicyCount; ++policy) {
                    if (!wanted[policy]) continue;
                    const auto record = records.find(*wanted[policy]);
                    if (record == records.end()) continue;
                    map.shaders[policy] = ReadPixelShader(exportData, record->second, *wanted[policy], facts, {static_cast<LightPolicy>(policy)});
                    anyShader = anyShader || map.shaders[policy].has_value();
                }
                for (std::size_t particle = 0; particle < ParticleFactoryCount; ++particle) {
                    if (!particleWanted[particle]) continue;
                    const auto record = records.find(*particleWanted[particle]);
                    if (record == records.end()) continue;
                    map.particleShaders[particle] = ReadPixelShader(exportData, record->second, *particleWanted[particle], facts, {LightPolicy::None, static_cast<int>(particle)});
                    anyShader = anyShader || map.particleShaders[particle].has_value();
                }
                if (skinnedWanted) {
                    if (const auto record = records.find(*skinnedWanted); record != records.end()) map.skinnedShader = ReadPixelShader(exportData, record->second, *skinnedWanted, facts, {LightPolicy::None, -1, true});
                    anyShader = anyShader || map.skinnedShader.has_value();
                }
                if (skinnedSkyWanted) {
                    if (const auto record = records.find(*skinnedSkyWanted); record != records.end()) map.skinnedSkyShader = ReadPixelShader(exportData, record->second, *skinnedSkyWanted, facts, {.skinned = true, .skyLight = true});
                    anyShader = anyShader || map.skinnedSkyShader.has_value();
                }
                if (unlitSkinnedWanted) {
                    if (const auto record = records.find(*unlitSkinnedWanted); record != records.end()) map.unlitSkinnedShader = ReadPixelShader(exportData, record->second, *unlitSkinnedWanted, facts, {LightPolicy::None, -1, false, true});
                    anyShader = anyShader || map.unlitSkinnedShader.has_value();
                }
                if (decalWanted) {
                    if (const auto record = records.find(*decalWanted); record != records.end()) map.decalShader = ReadPixelShader(exportData, record->second, *decalWanted, facts, {.decal = true});
                    anyShader = anyShader || map.decalShader.has_value();
                }
                if (anyShader) ApplyMap(maps, permutation, std::move(map));
            }
            reader.Seek(start + length);
        }
        return reader.Failed() ? CacheResult::Unreadable : CacheResult::Read;
    }

    std::array<float, 4> Evaluate(const UniformTable& table, int root, const ParameterValues& values) {
        using Value = std::array<float, 4>;
        if (root < 0 || static_cast<std::size_t>(root) >= table.nodes.size()) return {};
        const Expression& node = table.nodes[static_cast<std::size_t>(root)];
        // Children are always stored before their parents, so this ends.
        const auto child = [&](int index) { return index >= 0 && index < root ? Evaluate(table, index, values) : Value{}; };
        const auto each = [](const Value& input, auto&& function) {
            Value output{};
            for (std::size_t i = 0; i < 4; ++i)
                output[i] = function(input[i]);
            return output;
        };

        const auto pair = [](const Value& a, const Value& b, auto&& function) {
            Value output{};
            for (std::size_t i = 0; i < 4; ++i)
                output[i] = function(a[i], b[i]);
            return output;
        };

        switch (node.kind) {
            case Expression::Kind::Constant:
                return node.value;
            case Expression::Kind::VectorParameter:
                for (const ParameterValues* layer = &values; layer; layer = layer->under)
                    if (const auto known = layer->vectors.find(node.name); known != layer->vectors.end()) return known->second;
                return node.value;
            case Expression::Kind::ScalarParameter:
                for (const ParameterValues* layer = &values; layer; layer = layer->under)
                    if (const auto known = layer->scalars.find(node.name); known != layer->scalars.end()) return {known->second, known->second, known->second, known->second};
                return node.value;
            case Expression::Kind::Append: {
                const Value a = child(node.a), b = child(node.b);
                const int width = std::clamp(node.number, 0, 4);
                Value output{};
                for (int i = 0; i < 4; ++i)
                    output[static_cast<std::size_t>(i)] = i < width ? a[static_cast<std::size_t>(i)] : b[static_cast<std::size_t>(i - width)];
                return output;
            }
            case Expression::Kind::FoldedMath:
                switch (node.number) {
                    case 0:
                        return pair(child(node.a), child(node.b), [](float x, float y) { return x + y; });
                    case 1:
                        return pair(child(node.a), child(node.b), [](float x, float y) { return x - y; });
                    case 2:
                        return pair(child(node.a), child(node.b), [](float x, float y) { return x * y; });
                    case 3:
                        return pair(child(node.a), child(node.b), [](float x, float y) { return y != 0 ? x / y : 0.0f; });
                    case 4: {
                        const Value a = child(node.a), b = child(node.b);
                        const float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
                        return {dot, dot, dot, dot};
                    }
                    default:
                        return {};
                }
            case Expression::Kind::Periodic:
            case Expression::Kind::Frac:
                return each(child(node.a), [](float x) { return x - std::floor(x); });
            case Expression::Kind::Floor:
                return each(child(node.a), [](float x) { return std::floor(x); });
            case Expression::Kind::Ceil:
                return each(child(node.a), [](float x) { return std::ceil(x); });
            case Expression::Kind::Abs:
                return each(child(node.a), [](float x) { return std::fabs(x); });
            case Expression::Kind::SquareRoot:
                return each(child(node.a), [](float x) { return std::sqrt(std::fabs(x)); });
            case Expression::Kind::Length: {
                const Value a = child(node.a);
                const float length = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
                return {length, length, length, length};
            }
            case Expression::Kind::Sine:
                return each(child(node.a), [cosine = node.number != 0](float x) { return cosine ? std::cos(x) : std::sin(x); });
            case Expression::Kind::Clamp: {
                const Value x = child(node.a), low = child(node.b), high = child(node.c);
                Value output{};
                for (std::size_t i = 0; i < 4; ++i)
                    output[i] = (std::min)((std::max)(x[i], low[i]), high[i]);
                return output;
            }
            case Expression::Kind::Min:
                return pair(child(node.a), child(node.b), [](float x, float y) { return (std::min)(x, y); });
            case Expression::Kind::Max:
                return pair(child(node.a), child(node.b), [](float x, float y) { return (std::max)(x, y); });
            case Expression::Kind::Time:
                return {values.time, values.time, values.time, values.time};
            default:
                return {}; // Textures have no number.
        }
    }

    namespace {
        bool Reads(const UniformTable& table, int root, const auto& wanted) {
            if (root < 0 || static_cast<std::size_t>(root) >= table.nodes.size()) return false;
            const Expression& node = table.nodes[static_cast<std::size_t>(root)];
            if (wanted(node)) return true;
            // Children are stored before their parents.
            const int children[3] = {node.a, node.b, node.c};
            return std::any_of(std::begin(children), std::end(children), [&](int child) { return child >= 0 && child < root && Reads(table, child, wanted); });
        }
    } // namespace
    bool ReadsTime(const UniformTable& table, int root) {
        return Reads(table, root, [](const Expression& node) { return node.kind == Expression::Kind::Time; });
    }

    bool ReadsVector(const UniformTable& table, int root, const std::string& name) {
        return Reads(table, root, [&name](const Expression& node) { return node.kind == Expression::Kind::VectorParameter && node.name == name; });
    }

    bool ReadsScalar(const UniformTable& table, int root, const std::string& name) {
        return Reads(table, root, [&name](const Expression& node) { return node.kind == Expression::Kind::ScalarParameter && node.name == name; });
    }

    void Rewrite(const UniformTable& table, std::span<const PlacedRoot> roots, const ParameterValues& values, std::span<std::array<float, 4>> constants) {
        for (const PlacedRoot& placed : roots) {
            if (placed.reg >= constants.size()) continue;
            const auto value = Evaluate(table, placed.root, values);
            if (placed.lane < 0) {
                constants[placed.reg] = value;
            } else if (placed.lane < 4) {
                constants[placed.reg][static_cast<std::size_t>(placed.lane)] = value[0];
            }
        }
    }

    std::optional<ShaderDeclarations> ReadDeclarations(std::span<const std::uint8_t> container) {
        static constexpr std::uint32_t Container = 0x43425844, InputChunk = 0x4E475349, ProgramChunk = 0x58454853, OldProgramChunk = 0x52444853;
        static constexpr std::size_t MaxChunks = 64;
        static constexpr std::uint32_t CustomData = 53, DeclareResource = 88, DeclareConstantBuffer = 89, DeclareSampler = 90;
        static constexpr std::uint32_t Texture2d = 3, TextureCube = 6;
        Reader reader(container);
        if (reader.Read<std::uint32_t>() != Container) return std::nullopt;
        reader.Skip(16 + 4); // hash, version
        if (reader.Read<std::uint32_t>() != container.size()) return std::nullopt;
        const std::size_t chunks = reader.ReadSize();
        if (reader.Failed() || chunks > MaxChunks) return std::nullopt;
        ShaderDeclarations result;
        bool sawInputs = false, sawProgram = false;
        for (std::size_t i = 0; i < chunks; ++i) {
            const std::size_t offset = reader.ReadSize();
            Reader chunk(container, offset);
            const auto tag = chunk.Read<std::uint32_t>();
            const std::size_t size = chunk.ReadSize();
            if (reader.Failed() || chunk.Failed() || size > chunk.Remaining()) return std::nullopt;
            const auto body = container.subspan(chunk.Position(), size);
            if (tag == InputChunk) {
                Reader inputs(body);
                const std::size_t count = inputs.ReadSize();
                inputs.Skip(4);
                if (inputs.Failed() || count > 64) return std::nullopt;
                for (std::size_t element = 0; element < count; ++element) {
                    const std::size_t nameOffset = inputs.ReadSize();
                    ShaderInput input;
                    input.index = inputs.Read<std::uint32_t>();
                    const auto systemValue = inputs.Read<std::uint32_t>();
                    inputs.Skip(4); // component type
                    input.reg = inputs.Read<std::uint32_t>();
                    inputs.Skip(1); // declared components
                    input.used = inputs.Read<std::uint8_t>();
                    inputs.Skip(2);
                    if (inputs.Failed() || nameOffset >= body.size()) return std::nullopt;
                    const auto rest = body.subspan(nameOffset);
                    const auto end = std::find(rest.begin(), rest.end(), std::uint8_t{0});
                    if (end == rest.end()) return std::nullopt;
                    input.semantic.assign(rest.begin(), end);
                    if (systemValue == 0 && !input.semantic.starts_with("SV_")) result.inputs.push_back(std::move(input));
                }
                sawInputs = true;
            } else if (tag == ProgramChunk || tag == OldProgramChunk) {
                if (body.size() < 8 || body.size() % 4) return std::nullopt;
                std::vector<std::uint32_t> tokens(body.size() / 4);
                std::memcpy(tokens.data(), body.data(), tokens.size() * 4);
                if (tokens[1] > tokens.size() || tokens[1] < 2) return std::nullopt;
                tokens.resize(tokens[1]);
                for (std::size_t at = 2; at < tokens.size();) {
                    const std::uint32_t token = tokens[at], opcode = token & 0x7FF;
                    std::size_t length = (token >> 24) & 0x7F;
                    if (opcode == CustomData) {
                        if (at + 1 >= tokens.size()) return std::nullopt;
                        length = tokens[at + 1];
                    }
                    if (length == 0 || length > tokens.size() - at) return std::nullopt;
                    if (opcode == DeclareResource && length >= 3) {
                        const std::uint32_t slot = tokens[at + 2], dimension = (token >> 11) & 0x1F;
                        if (slot >= 32) return std::nullopt;
                        if (dimension == Texture2d) result.textures2d |= 1u << slot;
                        if (dimension == TextureCube) result.texturesCube |= 1u << slot;
                    } else if (opcode == DeclareSampler && length >= 3) {
                        if (tokens[at + 2] >= 32) return std::nullopt;
                        result.samplers |= 1u << tokens[at + 2];
                    } else if (opcode == DeclareConstantBuffer && length >= 4) {
                        if (tokens[at + 2] >= 32) return std::nullopt;
                        result.constantBuffers |= 1u << tokens[at + 2];
                        if (tokens[at + 2] == 0) result.buffer0Registers = tokens[at + 3];
                    }
                    at += length;
                }
                sawProgram = true;
            }
        }
        if (!sawInputs || !sawProgram || reader.Failed() || result.buffer0Registers > 4096) return std::nullopt;
        std::stable_sort(result.inputs.begin(), result.inputs.end(), [](const ShaderInput& a, const ShaderInput& b) { return a.reg < b.reg; });
        return result;
    }

    namespace {
        constexpr std::uint32_t StoreVersion = 2, StorePlatform = 4, StoreChunkBytes = 131072;
        constexpr std::size_t StoreEntryBytes = 28, StoreMaxCode = 1u << 24;

        struct StoreRequest {
            std::uint32_t chunk = 0, offset = 0, size = 0;
            Guid guid;
        };

        bool ReadRange(std::ifstream& file, std::uint64_t fileSize, std::uint64_t offset, std::size_t size, Bytes& out) {
            if (offset > fileSize || size > fileSize - offset) return false;
            out.resize(size);
            file.clear();
            file.seekg(static_cast<std::streamoff>(offset));
            return static_cast<bool>(file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size)));
        }

        // Where a store holds each shader's code.
        struct StoreTable {
            std::vector<StoreRequest> shaders; // By guid.
            Bytes chunks;                      // Each chunk's offset and stored size.
        };

        std::shared_ptr<const StoreTable> ReadTable(std::ifstream& file, std::uint64_t fileSize) {
            Bytes head;
            if (!ReadRange(file, fileSize, 0, 16, head)) return nullptr;
            Reader header(head);
            const auto version = header.Read<std::uint32_t>(), platform = header.Read<std::uint32_t>(), chunkBytes = header.Read<std::uint32_t>();
            const std::size_t entries = header.ReadSize();
            if (header.Failed() || version != StoreVersion || platform != StorePlatform || chunkBytes != StoreChunkBytes) return nullptr;
            if (entries > (fileSize - 16) / StoreEntryBytes) return nullptr;
            Bytes rows;
            if (!ReadRange(file, fileSize, 16, entries * StoreEntryBytes, rows)) return nullptr;

            Bytes countBytes;
            const std::uint64_t chunkTable = 16 + entries * StoreEntryBytes;
            if (!ReadRange(file, fileSize, chunkTable, 4, countBytes)) return nullptr;
            std::uint32_t chunkCount = 0;
            std::memcpy(&chunkCount, countBytes.data(), 4);
            if (chunkCount > (fileSize - chunkTable - 4) / 8) return nullptr;
            auto table = std::make_shared<StoreTable>();
            if (!ReadRange(file, fileSize, chunkTable + 4, std::size_t{chunkCount} * 8, table->chunks)) return nullptr;

            table->shaders.resize(entries);
            for (std::size_t i = 0; i < entries; ++i) {
                Reader row(rows, i * StoreEntryBytes);
                StoreRequest& shader = table->shaders[i];
                shader.guid = ReadGuid(row);
                shader.chunk = row.Read<std::uint32_t>();
                shader.offset = row.Read<std::uint32_t>();
                shader.size = row.Read<std::uint32_t>();
            }
            std::sort(table->shaders.begin(), table->shaders.end(), [](const StoreRequest& a, const StoreRequest& b) { return a.guid.bytes < b.guid.bytes; });
            return table;
        }

        // Read once and kept: a load asks the stores a few shaders at a time, hundreds of times over, and the tables are
        // 6 MB of the files.
        std::shared_ptr<const StoreTable> SharedTable(const std::filesystem::path& path, std::ifstream& file, std::uint64_t fileSize) {
            static std::mutex mutex;
            static auto& tables = *new std::map<std::filesystem::path, std::shared_ptr<const StoreTable>>;
            std::scoped_lock lock(mutex);
            auto& table = tables[path];
            if (!table) table = ReadTable(file, fileSize);
            return table;
        }

        bool ReadStore(const std::filesystem::path& path, std::unordered_set<Guid, GuidHash>& remaining, std::unordered_map<Guid, Bytes, GuidHash>& code) {
            std::ifstream file(path, std::ios::binary | std::ios::ate);
            if (!file) return false;
            const auto fileSize = static_cast<std::uint64_t>((std::max<std::streamoff>)(file.tellg(), 0));
            const auto table = SharedTable(path, file, fileSize);
            if (!table) return false;
            std::vector<StoreRequest> requests;
            for (auto wanted = remaining.begin(); wanted != remaining.end();) {
                const auto found = std::lower_bound(table->shaders.begin(), table->shaders.end(), *wanted, [](const StoreRequest& shader, const Guid& guid) { return shader.guid.bytes < guid.bytes; });
                if (found == table->shaders.end() || found->guid != *wanted) {
                    ++wanted;
                    continue;
                }
                requests.push_back(*found);
                wanted = remaining.erase(wanted);
            }
            const std::size_t chunkCount = table->chunks.size() / 8;

            // Code spans chunks in store order, and several shaders share one: asking in that order reads each once.
            std::sort(requests.begin(), requests.end(), [](const StoreRequest& a, const StoreRequest& b) { return a.chunk != b.chunk ? a.chunk < b.chunk : a.offset < b.offset; });
            std::uint32_t loaded = UINT32_MAX;
            Bytes chunk, compressed;
            const auto load = [&](std::uint32_t index) {
                if (index == loaded) return true;
                if (index >= chunkCount) return false;
                loaded = UINT32_MAX;
                Reader row(table->chunks, std::size_t{index} * 8);
                const auto offset = row.Read<std::uint32_t>(), size = row.Read<std::uint32_t>();
                chunk.clear();
                if (!ReadRange(file, fileSize, offset, size, compressed) || !GamePackage::DecompressChunk(compressed, 0, chunk)) return false;
                loaded = index;
                return true;
            };

            for (const StoreRequest& request : requests) {
                if (request.size == 0 || request.size > StoreMaxCode) continue;
                Bytes data;
                data.reserve(request.size);
                std::uint32_t index = request.chunk;
                std::size_t offset = request.offset;
                bool whole = true;
                while (data.size() < request.size) {
                    if (!load(index) || offset > chunk.size() || (offset == chunk.size() && index + 1 >= chunkCount)) {
                        whole = false;
                        break;
                    }
                    const std::size_t count = (std::min)(chunk.size() - offset, std::size_t{request.size} - data.size());
                    data.insert(data.end(), chunk.begin() + static_cast<std::ptrdiff_t>(offset), chunk.begin() + static_cast<std::ptrdiff_t>(offset + count));
                    ++index;
                    offset = 0;
                }
                if (!whole) continue;
                // A short head comes before the container.
                static constexpr std::size_t MaxHead = 64;
                static constexpr std::uint8_t Tag[4] = {'D', 'X', 'B', 'C'};
                const auto searchEnd = data.begin() + static_cast<std::ptrdiff_t>((std::min)(data.size(), MaxHead));
                const auto container = std::search(data.begin(), searchEnd, std::begin(Tag), std::end(Tag));
                if (container == searchEnd) continue;
                code.emplace(request.guid, Bytes(container, data.end()));
            }
            return true;
        }
    } // namespace

    Permutation ReadPermutation(Reader& reader) {
        Permutation permutation;
        const auto keep = [&permutation](std::span<const std::uint8_t> bytes) { permutation.append(reinterpret_cast<const char*>(bytes.data()), bytes.size()); };
        keep(reader.Take(16));
        // Switches, masks, normals and terrain layers: each a name, a value of this size, an override flag and the expression's id.
        for (const std::size_t valueBytes : {4, 16, 1, 4}) {
            const std::size_t count = reader.ReadSize();
            if (reader.Failed() || count > MaxStaticParameters) {
                reader.Fail();
                return {};
            }
            const auto counted = static_cast<std::uint32_t>(count);
            permutation.append(reinterpret_cast<const char*>(&counted), sizeof(counted));
            for (std::size_t i = 0; i < count; ++i) {
                reader.Skip(8);
                keep(reader.Take(valueBytes));
                reader.Skip(4);
                keep(reader.Take(16));
            }
        }
        return reader.Failed() ? Permutation{} : permutation;
    }

    Permutation PermutationOf(const Guid& material) {
        Permutation permutation(reinterpret_cast<const char*>(material.bytes.data()), material.bytes.size());
        permutation.append(4 * sizeof(std::uint32_t), '\0');
        return permutation;
    }

    std::string WithoutTrailingSpaces(std::string name) {
        name.erase(name.find_last_not_of(' ') + 1);
        return name;
    }

    bool ReadCode(const std::filesystem::path& folder, const std::vector<Guid>& wanted, std::unordered_map<Guid, Bytes, GuidHash>& code) {
        std::unordered_set<Guid, GuidHash> remaining(wanted.begin(), wanted.end());
        for (const wchar_t* file : {L"ShaderCodeStorage-PC-D3D-SM5-PATCH.bin", L"ShaderCodeStorage-PC-D3D-SM5.bin"})
            if (!ReadStore(folder / file, remaining, code)) return false;
        return true;
    }
} // namespace MatchLedger::GameShaders
