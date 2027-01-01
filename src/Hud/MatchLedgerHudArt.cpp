#include "Hud/MatchLedgerHudArt.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <concepts>
#include <cstring>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerBaked.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerD3D11Util.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerText.h"
#include "Support/MatchLedgerUpkQuery.h"
#include "src/Game/ChampionNames.h"
#include "src/Game/GamePackage.h"
#include "src/Game/LoadoutCatalogue.h"
#include "src/Game/MapPictures.h"
#ifdef _WIN32
#include "src/Overlay/OverlayTexture.h"
#else
#include "ext/imgui/web/imgui_impl_wgpu.h"
#endif
#include "src/Runtime/ProductExtension.h"

namespace MatchLedger::HudArt {
    namespace {

        using Json = nlohmann::json;
        using GameFiles::Call;
        using Microsoft::WRL::ComPtr;

        struct PieceSource {
            const char* texture;
            float width;
            float height;
            bool whitened = false;
        };

        // Texture names and 1920x1080 stage dimensions from hud.hud and worldoverlay.
        constexpr std::array<PieceSource, static_cast<std::size_t>(Piece::Count)> Pieces{{
            {"hud.hud_i410", 73, 73},
            {"hud.hud_i257", 87, 86},
            {"hud.hud_i3de", 114, 131},
            {"hud.hud_i3f0", 138, 159},
            {"hud.hud_i40d", 100, 100},
            {"hud.hud_i3da", 174, 192},
            {"hud.hud_i549", 119, 128},
            {"hud.hud_i532", 427, 40},
            {"hud.hud_i558", 29, 29},
            {"hud.hud_i551", 18, 29},
            {"hud.hud_ida", 26, 59},
            {"hud.hud_ief", 26, 59},
            {"hud.hud_iec", 26, 59},
            {"hud.hud_ie2", 26, 59},
            {"hud.hud_ie4", 26, 59},
            // The blood's loop.
            {"hud.hud_if3", 26, 59},
            {"hud.hud_if5", 26, 59},
            {"hud.hud_if7", 26, 59},
            {"hud.hud_if9", 26, 59},
            {"hud.hud_ifb", 26, 59},
            {"hud.hud_ifd", 26, 59},
            {"hud.hud_iff", 26, 59},
            {"hud.hud_i101", 26, 59},
            {"hud.hud_i103", 26, 59},
            {"hud.hud_i197", 108, 71},
            {"hud.hud_i183", 36, 13},
            {"hud.hud_i185", 36, 13},
            {"hud.hud_i6f7", 108, 9},
            {"hud.hud_i1cc", 4, 11},
            {"hud.hud_i1a9", 4, 11},
            {"hud.hud_i19f", 545, 90},
            {"hud.hud_i19c", 545, 90},
            {"hud.hud_i1d0", 31, 30},
            {"hud.hud_i1ae", 31, 30},
            {"hud.hud_i1d7", 33, 39},
            {"hud.hud_i1b8", 33, 39},
            {"hud.hud_i1b7", 31, 35},
            {"hud.hud_i1ba", 45, 47},
            {"hud.hud_i328", 385, 63},
            {"hud.hud_i325", 128, 32},
            {"hud.hud_i33b", 188, 38},
            {"hud.hud_i33e", 181, 34},
            {"hud.hud_i349", 181, 34},
            {"hud.hud_i32d", 50, 50},
            {"hud.hud_i32f", 50, 50},
            {"hud.hud_i331", 50, 50},
            {"hud.hud_i341", 29, 24},
            {"hud.hud_i34c", 29, 24},
            {"hud.hud_i343", 32, 32},
            {"hud.hud_i34e", 32, 32},
            {"hud.hud_i27d", 332, 19},
            {"hud.hud_i2a0", 332, 19},
            {"hud.hud_i280", 324, 13},
            {"hud.hud_i2a2", 324, 13},
            {"hud.hud_i282", 18, 21},
            {"hud.hud_i284", 20, 25},
            {"hud.hud_i2a4", 20, 25},
            {"hud.hud_i2e3", 140, 44},
            {"hud.hud_i2bf", 140, 44},
            {"hud.hud_i2e5", 138, 42},
            {"hud.hud_i2c3", 138, 42},
            {"hud.hud_i564", 314, 66},
            {"hud.hud_i566", 314, 66},
            {"hud.hud_i573", 60, 88},
            {"hud.hud_i579", 102, 102},
            {"hud.hud_i28", 118, 118},
            {"hud.hud_i2b", 53, 53},
            {"hud.hud_ibc", 171, 503},
            {"hud.hud_i33", 58, 256},
            {"hud.hud_i1be", 49, 55},
            {"hud.hud_i1c1", 49, 55},
            {"hud.hud_i526", 164, 169},
            {"worldoverlay.worldoverlay_i6", 32, 32},
            {"hud.hud_i6ff", 128, 128},
            {"hud.hud_i701", 128, 128},
            {"hud.hud_i703", 128, 128},
            {"hud.hud_i705", 128, 128},
            {"hud.hud_i707", 128, 128},
            {"hud.hud_i709", 128, 128},
            {"hud.hud_i70d", 128, 128},
            {"hud.hud_i711", 128, 128},
            {"hud.hud_i715", 128, 128},
            {"hud.hud_i717", 128, 128},
            {"hud.hud_i71b", 128, 128},
            {"hud.hud_i71d", 128, 128},
            {"hud.hud_i721", 128, 128},
            {"hud.hud_i723", 128, 128},
            {"hud.hud_i725", 128, 128},
            {"hud.hud_i727", 128, 128},
            {"hud.hud_i729", 128, 128},
            {"hud.hud_i16b", 1024, 128},
            {"hud.hud_i16e", 1024, 160},
            {"hud.hud_i75e", 35, 43.15f},
            {"hud.hud_i74d", 22, 23},
            {"hud.hud_i750", 22, 87},
            {"hud.hud_i753", 24.2f, 168},
            {"hud.hud_i756", 147.4f, 34},
            {"hud.hud_i759", 147.4f, 62},
            {"hud.hud_i334", 49, 49},
            {"hud.hud_i829", 49, 49},
            {"hud.hud_i8da", 49, 49},
            {"hud.hud_i2cb", 15, 61},
            {"hud.hud_i538", 28, 41},
            {"hud.hud_i53a", 28, 41},
            {"hud.hud_i53c", 28, 41},
            {"hud.hud_i55a", 297, 19},
            {"hud.hud_i55d", 295, 17},
            {"hud.hud_i55f", 21, 20, true},
            {"deathcards.deathcards_default_i1", 512, 252},
            {"hud.hud_i13d", 50, 24.25f},
        }};

        constexpr const char* HudPackage = "GameUI_SF.upk";
        constexpr const char* ItemMovie = "itemimagestack.itemimagestack";
        constexpr const char* ItemTextureGroup = "itemimagestack.";
        constexpr const char* ItemCardsSprite = "ItemCards";
        // Icons are 256px wide and drawn at <=80 stage px, so capping at 128px keeps 1440p sharpness at 1/4 memory.
        constexpr unsigned IconWidest = 128;
        // Loadout art shows up to about 120 menu px wide, so 256px stays sharp at the largest interface sizes.
        constexpr unsigned LoadoutArtWidest = 256;

        // A map's band lies dimmed behind a list row, where half its width is sharp enough. Its whole picture is only
        // shown small, in a list's row or a chart's bar.
        constexpr unsigned MapBandWidest = 640;
        constexpr unsigned MapWholeWidest = 320;

        struct Decoded {
            unsigned width = 0;
            unsigned height = 0;
            float shownWidth = 0;
            float shownHeight = 0;
            std::vector<std::vector<std::uint8_t>> levels;
        };

        template<typename Archive, typename Self>
            requires std::same_as<std::remove_const_t<Self>, Decoded>
        void BlobFields(Archive& archive, Self& decoded) {
            archive(decoded.width, decoded.height, decoded.shownWidth, decoded.shownHeight, decoded.levels);
        }

        std::vector<std::uint8_t> HalfOf(const std::vector<std::uint8_t>& pixels, unsigned width, unsigned height) {
            const unsigned halfWidth = (std::max)(1u, width / 2);
            const unsigned halfHeight = (std::max)(1u, height / 2);
            std::vector<std::uint8_t> half(static_cast<std::size_t>(halfWidth) * halfHeight * 4);

            for (unsigned y = 0; y < halfHeight; ++y) {
                for (unsigned x = 0; x < halfWidth; ++x) {
                    // Alpha-weighted RGB avoids halo fringes along transparent sprite edges.
                    std::array<unsigned, 4> sum{};
                    unsigned weight = 0;
                    for (unsigned dy = 0; dy < 2; ++dy) {
                        for (unsigned dx = 0; dx < 2; ++dx) {
                            const unsigned sx = (std::min)(x * 2 + dx, width - 1);
                            const unsigned sy = (std::min)(y * 2 + dy, height - 1);
                            const std::uint8_t* p = pixels.data() + (static_cast<std::size_t>(sy) * width + sx) * 4;
                            for (std::size_t c = 0; c < 3; ++c) {
                                sum[c] += p[c] * p[3];
                            }
                            sum[3] += p[3];
                            weight += p[3];
                        }
                    }
                    std::uint8_t* out = half.data() + (static_cast<std::size_t>(y) * halfWidth + x) * 4;
                    for (std::size_t c = 0; c < 3; ++c) {
                        out[c] = weight ? static_cast<std::uint8_t>(sum[c] / weight) : 0;
                    }
                    out[3] = static_cast<std::uint8_t>(sum[3] / 4);
                }
            }
            return half;
        }

        // Builds a full alpha-weighted mip chain; shownWidth/Height == 0 defaults to image dimensions. A texture is its art
        // stretched to whole DXT blocks (87 by 86 is stored 88 by 88), so all of it is drawn over the size shown.
        std::optional<Decoded> WithLevels(GamePackage::Image image, float shownWidth, float shownHeight, unsigned widest = 0) {
            if (!image.width || !image.height || image.pixels.size() != static_cast<std::size_t>(image.width) * image.height * 4) return std::nullopt;

            Decoded decoded;
            decoded.width = image.width;
            decoded.height = image.height;
            decoded.shownWidth = shownWidth > 0 ? shownWidth : static_cast<float>(image.width);
            decoded.shownHeight = shownHeight > 0 ? shownHeight : static_cast<float>(image.height);

            while (widest && decoded.width > widest && (decoded.width > 1 || decoded.height > 1)) {
                const unsigned nextWidth = (std::max)(1u, decoded.width / 2);
                const unsigned nextHeight = (std::max)(1u, decoded.height / 2);
                image.pixels = HalfOf(image.pixels, decoded.width, decoded.height);
                decoded.shownWidth *= static_cast<float>(nextWidth) / static_cast<float>(decoded.width);
                decoded.shownHeight *= static_cast<float>(nextHeight) / static_cast<float>(decoded.height);
                decoded.width = nextWidth;
                decoded.height = nextHeight;
            }

            decoded.levels.push_back(std::move(image.pixels));
            unsigned width = decoded.width;
            unsigned height = decoded.height;
            while (width > 1 || height > 1) {
                decoded.levels.push_back(HalfOf(decoded.levels.back(), width, height));
                width = (std::max)(1u, width / 2);
                height = (std::max)(1u, height / 2);
            }
            return decoded;
        }

        struct Entry {
            bool done = false;
            std::optional<Decoded> decoded;
        };

        enum class Kind : std::uint8_t {
            Piece,
            Device,
            Item,
            MoviePart,
            Loadout,
            MapBand,
            MapWhole,
            DeadPortrait,
            DeathCard,
            PawnIcon // By its place in PawnIcons.
        };

        struct PawnTexture {
            int champion;
            const char* texture;
        };

        // Their pictures are kept on disk by their place here (IconKept), so others go at the end.
        constexpr std::array<PawnTexture, 7> PawnIcons{{
            {2438, "abilityicon_strix.ability_strix_swaptosniperrifle"},
            {2493, "abilityicon_koga.abilityicon_koga_smgstance"},
            {2509, "abilityicon_imani.ability_imani_elementalshift-ice"},
            {2549, "abilityicon_seven.seven_ability_lmb_0"},
            {2549, "abilityicon_seven.seven_ability_lmb_1"},
            {2549, "abilityicon_seven.seven_ability_lmb_2"},
            {2529, "abilityicon_tiberius.tiberius_recall"},
        }};

        Kind MapKind(MapCut cut) {
            return cut == MapCut::Band ? Kind::MapBand : Kind::MapWhole;
        }

        using Key = std::pair<Kind, int>;
        constexpr int PartsPerArt = 1000;

        Key MovieKey(MovieArt::Art art, std::size_t part) {
            return {Kind::MoviePart, static_cast<int>(art) * PartsPerArt + static_cast<int>(part)};
        }

        struct Uploaded {
            ComPtr<ID3D11ShaderResourceView> view;
#ifdef _WIN32
            OverlayTexture plain; // In place of the view with D3D9.
#endif
            Picture picture;
        };

        constexpr std::size_t ArtCount = static_cast<std::size_t>(MovieArt::Art::Count);

        struct State {
            std::mutex mutex;
            std::map<Key, Entry> entries;
            std::map<int, ChampionDevices> champions;
            std::map<int, std::string> deathCardSayings;
            bool piecesAsked = false;
            std::array<bool, ArtCount> artAsked{};
            std::array<std::optional<std::vector<MovieLayer>>, ArtCount> art;

            // Presentation thread only.
            IUnknown* uploadedTo = nullptr;
            ID3D11Device* device = nullptr; // Null with D3D9.
            unsigned resets = 0;
            std::map<Key, Uploaded> uploaded;
            std::array<std::optional<std::vector<MovieLayer>>, ArtCount> uploadedArt;
            ComPtr<ID3D11BlendState> addBlend;
            ComPtr<ID3D11BlendState> blendBefore; // Set from AddBlend to EndAddBlend.
        };

        // Intentionally leaked: background worker jobs may outlive static destructors.
        State& Shared() {
            static State& state = *new State;
            return state;
        }

        void Finish(Key key, std::optional<Decoded> decoded) {
            State& state = Shared();
            std::scoped_lock lock(state.mutex);
            Entry& entry = state.entries[key];
            entry.done = true;
            entry.decoded = std::move(decoded);
        }

        // Unwraps the [rowIndex, fields] tuple from UpkQuery::RowWhere into the fields object.
        Json RowFields(const Call& call, const char* table, const char* key, int value, const char* doc = nullptr) {
            const Json row = UpkQuery::RowWhere(call, table, key, value, doc);
            if (row.is_array() && row.size() >= 2 && row[1].is_object()) return row[1];
            return row;
        }

        // Prefers a package whose filename contains prefer, falling back to any exact match.
        std::optional<UpkQuery::Found> FindPreferredObject(const Call& call, const std::string& name, const char* objectClass, std::string_view prefer) {
            const Json hits = UpkQuery::Ask(call, "workspace.search", {{"query", name}, {"class", objectClass}, {"exact", true}}).at("results");
            std::optional<UpkQuery::Found> found;
            for (const auto& hit : hits) {
                if (!Text::SameName(hit.at("object").get<std::string>(), name)) continue;
                const std::string package = hit.at("path").get<std::string>();
                const bool preferred = Text::Lower(GameFiles::Utf8(MovieArt::PathFromUtf8(package).filename())).find(prefer) != std::string::npos;
                if (!found || preferred) found = UpkQuery::Found{package, hit.at("index").get<int>()};
                if (preferred) break;
            }
            return found;
        }

        struct ItemCards {
            std::string package;
            std::vector<std::string> textures;
        };

        // Checks GameUI_SF directly before falling back to a workspace search.
        std::optional<UpkQuery::Found> FindItemMovie(const Call& call) {
            const std::filesystem::path path = Runtime::CookedFolder() / HudPackage;
            if (const auto package = GameFiles::OpenPackage(path)) {
                if (const auto index = MovieArt::FindExport(*package, ItemMovie)) {
                    return UpkQuery::Found{GameFiles::Utf8(path), static_cast<int>(*index)};
                }
            }
            return FindPreferredObject(call, ItemMovie, "SwfMovie", "gameui");
        }

        ItemCards ReadItemCards(const Call& call) {
            const auto movie = FindItemMovie(call);
            if (!movie) return {};

            const Json at{{"path", movie->package}, {"index", movie->index}};
            struct Closer {
                const Call& call;
                const std::string& package;
                ~Closer() {
                    call("package.close", {{"path", package}});
                }
            } closer{call, movie->package};

            const auto meta = MovieArt::ReadSwfMetadata(call, at, ItemCardsSprite, ItemTextureGroup);
            if (!meta || meta->namedSprite < 0) return {};

            ItemCards cards{movie->package, {}};
            const Json frames = UpkQuery::Ask(call, "swf.timeline", {{"path", movie->package}, {"index", movie->index}, {"sprite", meta->namedSprite}}).at("frames");
            for (const auto& frame : frames) {
                std::string texture;
                for (const auto& placed : frame) {
                    const auto character = meta->characters.find(placed.value("character", -1));
                    if (character == meta->characters.end()) continue;
                    for (const int used : character->second.deps) {
                        const auto image = meta->images.find(used);
                        if (image == meta->images.end() || image->second.texture.empty()) continue;
                        texture = image->second.texture;
                    }
                }
                cards.textures.push_back(std::move(texture));
            }
            return cards;
        }

        struct IconPlace {
            std::string package;
            std::string texture;
            std::optional<GamePackage::Image> image;
        };

        // Fast path: weapon icons live in DEVICE<id>_UI_ASSETS_SF.upk and ability icons in <CHAMPION>_UI_ASSETS_SF.upk.
        std::optional<GamePackage::Image> ReadFromLikelyPackage(int device, const std::string& texture) {
            constexpr const char* Suffix = "_UI_ASSETS_SF.upk";
            std::vector<std::string> likely{"DEVICE" + std::to_string(device) + Suffix};

            const std::string group = texture.substr(0, texture.find('.'));
            if (const std::size_t underscore = group.rfind('_'); underscore != std::string::npos) {
                std::string champion = group.substr(underscore + 1);
                std::transform(champion.begin(), champion.end(), champion.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                likely.push_back(champion + Suffix);
            }

            for (const std::string& file : likely) {
                auto images = GameFiles::ReadTextures(Runtime::CookedFolder() / file, {&texture, 1});
                if (const auto image = images.find(texture); image != images.end()) return std::move(image->second);
            }
            return std::nullopt;
        }

        std::optional<IconPlace> PlaceOf(const Call& call, const std::string& texture, int device) {
            const std::string lowered = Text::Lower(texture);
            if (auto image = ReadFromLikelyPackage(device, lowered)) return IconPlace{{}, lowered, std::move(image)};
            const auto found = FindPreferredObject(call, texture, "Texture2D", "_ui_");
            if (!found) return std::nullopt;
            return IconPlace{found->package, lowered, std::nullopt};
        }

        std::optional<IconPlace> IconOf(const Call& call, int device) {
            const Json row = RowFields(call, "DATA_SET_DEVICES", "DEVICE_ID", device);
            if (!row.is_object()) return std::nullopt;

            const Json icon = RowFields(call, "DATA_SET_ICONS", "ICON_ID", UpkQuery::IntOf(row, "ICON_ID"));
            if (!icon.is_object()) return std::nullopt;

            if (const int resource = UpkQuery::IntOf(icon, "TEXTURE_RES_ID")) {
                const Json named = RowFields(call, "DATA_SET_RESOURCES", "RES_ID", resource);
                if (!named.is_object() || !named.contains("NAME")) return std::nullopt;
                return PlaceOf(call, named.at("NAME").get<std::string>(), device);
            }

            const auto frame = static_cast<std::size_t>(UpkQuery::IntOf(icon, "ICON_INDEX") - 1);
            // Intentionally leaked: worker threads may outlive static destructors.
            static auto& itemCardsMutex = *new std::mutex;
            static auto& itemCards = *new std::optional<ItemCards>;
            std::scoped_lock lock(itemCardsMutex);
            if (!itemCards) itemCards = ReadItemCards(call);
            if (frame >= itemCards->textures.size() || itemCards->textures[frame].empty()) return std::nullopt;
            return IconPlace{itemCards->package, itemCards->textures[frame], std::nullopt};
        }

        ChampionDevices ReadChampion(const Call& call, int bot) {
            constexpr int Weapon = 221;
            constexpr int Ultimate = 198;
            constexpr int Q = 200;
            constexpr int F = 199;
            constexpr int AltFire = 996;
            constexpr int SecondWeapon = 998;
            constexpr int SecondAltFire = 500;

            ChampionDevices devices;
            const Json row = UpkQuery::RowOf(call, "DATA_SET_BOTS", "BOT_ID", bot);
            if (!row.is_object()) return devices;

            for (const auto& entry : row.value("DATA_SET_BOT_DEVICES", Json::array())) {
                if (!entry.is_object()) continue;
                const int device = UpkQuery::IntOf(entry, "DEVICE_ID");
                switch (UpkQuery::IntOf(entry, "SLOT_USED_VALUE_ID")) {
                    case Weapon:
                        devices.weapon = device;
                        break;
                    case Ultimate:
                        devices.ultimate = device;
                        break;
                    case Q:
                        devices.q = device;
                        break;
                    case F:
                        devices.f = device;
                        break;
                    case AltFire:
                        devices.altFire = device;
                        break;
                    case SecondWeapon:
                        devices.secondWeapon = device;
                        break;
                    case SecondAltFire:
                        devices.secondAltFire = device;
                        break;
                    default:
                        break;
                }
            }

            // Champions with a single stance keep there what their abilities set off: no weapon to hold, or nothing with an
            // icon. Tiberius holds none either in the second he has, his ultimate.
            constexpr int Tiberius = 2529;
            const auto fields = [&](int device) { return RowFields(call, "DATA_SET_DEVICES", "DEVICE_ID", device); };
            const bool stances = devices.secondWeapon && devices.secondAltFire && UpkQuery::TextOf(fields(devices.secondWeapon), "IN_HAND_DEVICE_FLAG") == "y" && UpkQuery::IntOf(fields(devices.secondAltFire), "ICON_ID");
            if (!stances && bot != Tiberius) devices.secondWeapon = devices.secondAltFire = 0;

            constexpr float RegainedPerSecond = 0.2f; // Of the regeneration (TgPawn.RegainManaPool).
            if (const float most = UpkQuery::FloatOf(row, "BASE_MANA"); most > 0) devices.manaPerSecond = RegainedPerSecond * UpkQuery::FloatOf(row, "BASE_MANA_REGEN") / most;
            return devices;
        }

        std::string IconKept(Key key) {
            return Baked::Key("hud icon", key.first, key.second);
        }

        void FinishIcon(Key key, const Baked::Steady& steady, std::optional<Decoded> decoded) {
            if (steady) Baked::KeepMaybe<Decoded>(IconKept(key), decoded ? std::make_shared<const Decoded>(*decoded) : nullptr);
            Finish(key, std::move(decoded));
        }

        void ReadIcons(const Call& call, const std::vector<Key>& keys) {
            std::map<std::string, std::vector<std::pair<Key, std::string>>> byPackage;
            const Baked::Steady steady;
            for (const Key& key : keys) {
                if (const auto known = Baked::Find<Baked::Maybe<Decoded>>(IconKept(key))) {
                    Finish(key, known->value ? std::optional<Decoded>(*known->value) : std::nullopt);
                    continue;
                }
                std::optional<IconPlace> place;
                try {
                    place = key.first == Kind::PawnIcon ? PlaceOf(call, PawnIcons[static_cast<std::size_t>(key.second)].texture, 0) : IconOf(call, key.second);
                } catch (const std::exception&) {
                }
                if (place && place->image) {
                    FinishIcon(key, steady, WithLevels(std::move(*place->image), 0, 0, IconWidest));
                } else if (place) {
                    byPackage[place->package].emplace_back(key, place->texture);
                } else {
                    FinishIcon(key, steady, std::nullopt);
                }
            }

            for (auto& [package, wanted] : byPackage) {
                std::vector<std::string> names;
                names.reserve(wanted.size());
                for (const auto& [key, texture] : wanted) {
                    names.push_back(texture);
                }
                auto images = GameFiles::ReadTextures(MovieArt::PathFromUtf8(package), names);
                // Devices can share an icon, so each takes a copy.
                for (const auto& [key, texture] : wanted) {
                    const auto image = images.find(texture);
                    FinishIcon(key, steady, image == images.end() ? std::nullopt : WithLevels(image->second, 0, 0, IconWidest));
                }
            }
        }

        // Calls ask(kind, id) for each icon of the champion's own devices.
        template<class Ask>
        void ForIconsOf(int champion, const ChampionDevices& devices, Ask&& ask) {
            for (const int device : {devices.weapon, devices.ultimate, devices.q, devices.f, devices.altFire, devices.secondWeapon, devices.secondAltFire})
                if (device > 0) ask(Kind::Device, device);
            for (std::size_t index = 0; index < PawnIcons.size(); ++index)
                if (PawnIcons[index].champion == champion) ask(Kind::PawnIcon, static_cast<int>(index));
        }

        void ReadChampionsAndIcons(const Call& call, const std::vector<int>& champions, std::vector<Key> icons) {
            UpkQuery::OpenTables(call);
            State& state = Shared();
            for (const int bot : champions) {
                const ChampionDevices devices = *Baked::Kept<ChampionDevices>(Baked::Key("hud champion", bot), [&](ChampionDevices& read) {
                    try {
                        read = ReadChampion(call, bot);
                    } catch (const std::exception&) {
                    }
                });
                std::scoped_lock lock(state.mutex);
                state.champions[bot] = devices;
                ForIconsOf(bot, devices, [&](Kind kind, int id) {
                    if (state.entries.try_emplace({kind, id}).second) icons.push_back({kind, id});
                });
            }
            ReadIcons(call, icons);
        }

        // A death card's item names a movie, "..\DeathCards\DeathCards_Ship.swf", whose one picture is the card.
        void ReadDeathCard(const Call& call, int item) {
            std::optional<Decoded> art;
            try {
                const Json row = RowFields(call, "DATA_SET_ITEMS", "ITEM_ID", item);
                const Json icon = RowFields(call, "DATA_SET_ICONS", "ICON_ID", UpkQuery::IntOf(row, "ICON_ID"));
                const Json movie = RowFields(call, "DATA_SET_RESOURCES", "RES_ID", UpkQuery::IntOf(icon, "TEXTURE_RES_ID"));
                const Json saying = RowFields(call, "DATA_SET", "MSG_ID", UpkQuery::IntOf(row, "SHORT_DESC_MSG_ID"), "INT");

                std::string name = Text::Lower(movie.at("NAME").get<std::string>());
                name = name.substr(name.rfind('\\') + 1);
                const std::string texture = "deathcards." + name.substr(0, name.find('.')) + "_i1";
                auto images = GameFiles::ReadTextures(Runtime::CookedFolder() / HudPackage, {&texture, 1});
                if (const auto image = images.find(texture); image != images.end()) art = WithLevels(std::move(image->second), 0, 0);

                State& state = Shared();
                std::scoped_lock lock(state.mutex);
                state.deathCardSayings[item] = saying.at("MESSAGE").get<std::string>();
            } catch (const std::exception&) {
            }
            Finish({Kind::DeathCard, item}, std::move(art));
        }

        // A few cards sit letterboxed in a taller texture, between rows of opaque black.
        GamePackage::Image WithoutLetterbox(GamePackage::Image image) {
            constexpr unsigned Darkest = 24;
            const auto letterboxRow = [&image](unsigned y) {
                for (unsigned x = 0; x < image.width; ++x) {
                    const std::uint8_t* pixel = image.pixels.data() + (static_cast<std::size_t>(y) * image.width + x) * 4;
                    if (pixel[3] != 255 || (299u * pixel[0] + 587u * pixel[1] + 114u * pixel[2]) / 1000 > Darkest) return false;
                }
                return true;
            };

            unsigned top = 0;
            unsigned bottom = image.height;
            while (top < bottom && letterboxRow(top))
                ++top;
            while (bottom > top && letterboxRow(bottom - 1))
                --bottom;
            if (top == bottom || (top == 0 && bottom == image.height)) return image;

            const std::size_t rowBytes = static_cast<std::size_t>(image.width) * 4;
            std::vector<std::uint8_t> kept(image.pixels.begin() + static_cast<std::ptrdiff_t>(top * rowBytes), image.pixels.begin() + static_cast<std::ptrdiff_t>(bottom * rowBytes));
            return {image.width, bottom - top, std::move(kept)};
        }

        void ReadLoadoutArt(const std::vector<Key>& keys) {
            std::map<std::string, std::vector<std::pair<Key, std::string>>> byPackage;
            for (const Key& key : keys) {
                const auto* entry = LoadoutCatalogue::Find(key.second);
                if (entry && *entry->artPackage && *entry->artTexture)
                    byPackage[entry->artPackage].emplace_back(key, entry->artTexture);
                else
                    Finish(key, std::nullopt);
            }

            for (const auto& [package, wanted] : byPackage) {
                std::vector<std::string> names;
                names.reserve(wanted.size());
                for (const auto& [key, texture] : wanted)
                    names.push_back(texture);
                auto images = GameFiles::ReadTextures(Runtime::CookedFolder() / (package + ".upk"), names);
                for (const auto& [key, texture] : wanted) {
                    const auto image = images.find(texture);
                    Finish(key, image == images.end() ? std::nullopt : WithLevels(WithoutLetterbox(image->second), 0, 0, LoadoutArtWidest));
                }
            }
        }

        // Part of a 16:9 loading screen's height, as shares of it from the top, without its sides, which fade into the
        // two teams' colours.
        GamePackage::Image CutLoadingScreen(const GamePackage::Image& image, float from, float to) {
            constexpr float Side = 0.2f;
            if (image.pixels.size() != static_cast<std::size_t>(image.width) * image.height * 4) return {};

            const auto left = static_cast<unsigned>(static_cast<float>(image.width) * Side);
            const auto top = static_cast<unsigned>(static_cast<float>(image.height) * from);
            const auto bottom = static_cast<unsigned>(static_cast<float>(image.height) * to);
            GamePackage::Image cut{image.width - left * 2, bottom - top, {}};
            const std::size_t rowBytes = static_cast<std::size_t>(cut.width) * 4;
            cut.pixels.resize(rowBytes * cut.height);
            for (unsigned y = top; y < bottom; ++y)
                std::memcpy(cut.pixels.data() + (y - top) * rowBytes, image.pixels.data() + (static_cast<std::size_t>(y) * image.width + left) * 4, rowBytes);
            return cut;
        }

        void ReadMapPicture(Key key) {
            const std::string name = MapPictures::Sources[static_cast<std::size_t>(key.second)].texture;
            const auto images = GameFiles::ReadTextures(Runtime::CookedFolder() / (std::string(MapPictures::Package) + ".upk"), {&name, 1});
            const auto image = images.find(name);
            if (image == images.end()) {
                Finish(key, std::nullopt);
            } else if (key.first == Kind::MapBand) {
                Finish(key, WithLevels(CutLoadingScreen(image->second, 0.38f, 0.62f), 0, 0, MapBandWidest));
            } else {
                Finish(key, WithLevels(CutLoadingScreen(image->second, 0, 1), 0, 0, MapWholeWidest));
            }
        }

        void ReadPieces() {
            std::vector<std::string> names;
            names.reserve(Pieces.size());
            for (const auto& piece : Pieces) {
                names.emplace_back(piece.texture);
            }
            auto images = GameFiles::ReadTextures(Runtime::CookedFolder() / HudPackage, names);
            for (std::size_t index = 0; index < Pieces.size(); ++index) {
                const auto image = images.find(Pieces[index].texture);
                if (Pieces[index].whitened && image != images.end())
                    for (std::size_t at = 0; at + 4 <= image->second.pixels.size(); at += 4)
                        std::fill_n(image->second.pixels.begin() + static_cast<std::ptrdiff_t>(at), 3, std::uint8_t{0xff});
                Finish({Kind::Piece, static_cast<int>(index)}, image == images.end() ? std::nullopt : WithLevels(std::move(image->second), Pieces[index].width, Pieces[index].height));
            }
        }

        Uploaded Upload(ID3D11Device* device, const Decoded& decoded) {
#ifdef _WIN32
            if (!device) {
                Uploaded uploaded;
                uploaded.plain = OverlayTexture::Create(decoded.levels.front().data(), decoded.width, decoded.height);
                if (uploaded.plain) uploaded.picture = {uploaded.plain.Id(), decoded.shownWidth, decoded.shownHeight};
                return uploaded;
            }
#endif

            std::vector<D3D11_SUBRESOURCE_DATA> levels;
            levels.reserve(decoded.levels.size());
            unsigned width = decoded.width;
            for (const auto& level : decoded.levels) {
                levels.push_back({level.data(), width * 4, 0});
                width = (std::max)(1u, width / 2);
            }

            D3D11_TEXTURE2D_DESC description{};
            description.Width = decoded.width;
            description.Height = decoded.height;
            description.MipLevels = static_cast<UINT>(levels.size());
            description.ArraySize = 1;
            description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_IMMUTABLE;
            description.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            Uploaded uploaded;
            ComPtr<ID3D11Texture2D> texture;
            if (FAILED(device->CreateTexture2D(&description, levels.data(), &texture)) || FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &uploaded.view))) {
                return {};
            }
            uploaded.picture = {D3D11Util::TextureIdOf(uploaded.view.Get()), decoded.shownWidth, decoded.shownHeight};
            return uploaded;
        }

        // Brings the state's device up to date; false before there is one. Presentation thread only. Avoids locking
        // except on initial setup or device reset.
        bool HasDevice() {
            static int askedFrame = -1;
            static ProductGraphicsDevice graphics;
            if (ImGui::GetFrameCount() != askedFrame) {
                askedFrame = ImGui::GetFrameCount();
                graphics = ProductExtension::GraphicsDevice();
            }
            if (!graphics.device) return false;

            State& state = Shared();
            if (state.uploadedTo != graphics.device) {
                std::scoped_lock lock(state.mutex);
                if (state.uploadedTo) {
                    state.uploaded.clear();
                    state.uploadedArt = {};
                    state.addBlend.Reset();
                    state.piecesAsked = false;
                    state.artAsked = {};
                    state.art = {};
                    std::erase_if(state.entries, [](const auto& entry) { return entry.second.done; });
                    ++state.resets;
                }
                state.uploadedTo = graphics.device;
                state.device = graphics.renderer == ProductRenderer::D3D11 ? static_cast<ID3D11Device*>(graphics.device) : nullptr;
            }
            return true;
        }

        // Presentation thread only. Steady-state hits read state.uploaded without taking state.mutex.
        Picture Find(Key key) {
            if (!HasDevice()) return {};

            State& state = Shared();
            if (const auto uploaded = state.uploaded.find(key); uploaded != state.uploaded.end()) {
                return uploaded->second.picture;
            }

            std::optional<Decoded> decoded;
            {
                std::scoped_lock lock(state.mutex);
                const auto entry = state.entries.find(key);
                if (entry == state.entries.end() || !entry->second.done) return {};
                decoded = std::move(entry->second.decoded);
                entry->second.decoded.reset();
            }

            Uploaded uploaded = decoded ? Upload(state.device, *decoded) : Uploaded{};
            return state.uploaded.emplace(key, std::move(uploaded)).first->second.picture;
        }

    } // namespace

    void Request(std::span<const int> champions, std::span<const int> devices, std::span<const int> items) {
        State& state = Shared();
        std::vector<int> bots;
        std::vector<Key> icons;
        bool readPieces = false;

        {
            std::scoped_lock lock(state.mutex);
            readPieces = !state.piecesAsked;
            state.piecesAsked = true;

            const auto ask = [&](Kind kind, int id) {
                if (id <= 0 || !state.entries.try_emplace({kind, id}).second) return;
                icons.push_back({kind, id});
            };

            for (const int bot : champions) {
                if (bot <= 0) continue;
                const auto [known, added] = state.champions.try_emplace(bot);
                if (added) {
                    bots.push_back(bot);
                    continue;
                }
                ForIconsOf(bot, known->second, ask);
            }
            for (const int device : devices) {
                ask(Kind::Device, device);
            }
            for (const int item : items) {
                ask(Kind::Item, item);
            }
        }

        if (readPieces) GameFiles::RunAside(ReadPieces);
        if (!bots.empty() || !icons.empty()) {
            GameFiles::Run([bots = std::move(bots), icons = std::move(icons)](const Call& call) { ReadChampionsAndIcons(call, bots, icons); }, GameFiles::Priority::FirstPerson, "Loading HUD icons");
        }
    }

    void RequestLoadoutArt(std::span<const int> devices) {
        State& state = Shared();
        std::vector<Key> wanted;
        {
            std::scoped_lock lock(state.mutex);
            for (const int device : devices)
                if (device > 0 && state.entries.try_emplace({Kind::Loadout, device}).second) wanted.push_back({Kind::Loadout, device});
        }
        // A page waits on these, and in a match the threads aside are few and busy readying the killcam.
        if (!wanted.empty()) GameFiles::RunAsideFirst([wanted = std::move(wanted)] { ReadLoadoutArt(wanted); });
    }

    int MapPictureOf(std::string_view level) {
        return MapPictures::Find(level);
    }

    void RequestMapPictures(std::span<const int> pictures, MapCut cut) {
        const Kind kind = MapKind(cut);
        State& state = Shared();
        std::vector<Key> wanted;
        {
            std::scoped_lock lock(state.mutex);
            for (const int picture : pictures)
                if (picture >= 0 && picture < MapPictures::Count && state.entries.try_emplace({kind, picture}).second) wanted.push_back({kind, picture});
        }
        // One job each, so what a page waits on can go between them.
        for (const Key& key : wanted)
            GameFiles::RunAside([key] { ReadMapPicture(key); });
    }

    unsigned Resets() {
        return Shared().resets;
    }

    ChampionDevices DevicesOf(int champion) {
        State& state = Shared();
        std::scoped_lock lock(state.mutex);
        const auto found = state.champions.find(champion);
        return found == state.champions.end() ? ChampionDevices{} : found->second;
    }

    Picture Get(Piece piece) {
        return Find({Kind::Piece, static_cast<int>(piece)});
    }

    Picture DeviceIcon(int device) {
        return device > 0 ? Find({Kind::Device, device}) : Picture{};
    }

    Picture PawnIcon(int champion, int which) {
        const auto first = std::find_if(PawnIcons.begin(), PawnIcons.end(), [champion](const PawnTexture& icon) { return icon.champion == champion; });
        return first == PawnIcons.end() ? Picture{} : Find({Kind::PawnIcon, static_cast<int>(first - PawnIcons.begin()) + which});
    }

    Picture ItemIcon(int item) {
        return item > 0 ? Find({Kind::Item, item}) : Picture{};
    }

    void RequestDeadPortraits(std::span<const std::pair<int, std::string>> champions) {
        State& state = Shared();
        std::vector<Key> wanted;
        std::vector<std::string> textures;
        {
            std::scoped_lock lock(state.mutex);
            for (const auto& [champion, name] : champions) {
                if (!state.entries.try_emplace({Kind::DeadPortrait, champion}).second) continue;
                wanted.push_back({Kind::DeadPortrait, champion});
                textures.push_back("championicons." + ChampionNames::PortraitTexture(name) + "_locked");
            }
        }

        if (wanted.empty()) return;
        GameFiles::RunAside([wanted = std::move(wanted), textures = std::move(textures)] {
            const auto images = GameFiles::ReadTextures(Runtime::CookedFolder() / HudPackage, textures);
            for (std::size_t each = 0; each < wanted.size(); ++each) {
                const auto image = images.find(textures[each]);
                Finish(wanted[each], image == images.end() ? std::nullopt : WithLevels(image->second, 0, 0, IconWidest));
            }
        });
    }

    Picture DeadPortrait(int champion) {
        return Find({Kind::DeadPortrait, champion});
    }

    void RequestDeathCards(std::span<const int> items) {
        State& state = Shared();
        std::vector<int> wanted;
        {
            std::scoped_lock lock(state.mutex);
            for (const int item : items)
                if (item > 0 && state.entries.try_emplace({Kind::DeathCard, item}).second) wanted.push_back(item);
        }

        if (wanted.empty()) return;
        GameFiles::Run(
            [wanted = std::move(wanted)](const Call& call) {
                UpkQuery::OpenTables(call);
                for (const int item : wanted)
                    ReadDeathCard(call, item);
            },
            GameFiles::Priority::FirstPerson, "Loading HUD icons");
    }

    DeathCard DeathCardOf(int item) {
        if (item > 0)
            if (const Picture art = Find({Kind::DeathCard, item})) {
                State& state = Shared();
                std::scoped_lock lock(state.mutex);
                return {art, state.deathCardSayings[item]};
            }
        return {Get(Piece::PlainDeathCard), "You Died"};
    }

    Picture LoadoutArt(int device) {
        return device > 0 ? Find({Kind::Loadout, device}) : Picture{};
    }

    Picture MapPicture(int picture, MapCut cut) {
        return picture >= 0 ? Find({MapKind(cut), picture}) : Picture{};
    }

    void AddBlend(const ImDrawList*, const ImDrawCmd*) {
#ifdef _WIN32
        // Not HasDevice: another module's renderer may run this, when ImGui has no context in this one. The pictures
        // drawn around it have already brought the device up to date.
        State& state = Shared();
        if (!state.device) return;
        if (!state.addBlend && !D3D11Util::CreateColorBlendState(state.device, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, state.addBlend)) return;
        ComPtr<ID3D11DeviceContext> context;
        state.device->GetImmediateContext(&context);
        context->OMGetBlendState(state.blendBefore.ReleaseAndGetAddressOf(), nullptr, nullptr);
        context->OMSetBlendState(state.addBlend.Get(), nullptr, 0xffffffff);
#else
        ImGui_ImplWGPU_SetAdditiveBlend(true);
#endif
    }

    void EndAddBlend(const ImDrawList*, const ImDrawCmd*) {
#ifdef _WIN32
        State& state = Shared();
        if (!state.blendBefore) return;
        ComPtr<ID3D11DeviceContext> context;
        state.device->GetImmediateContext(&context);
        context->OMSetBlendState(state.blendBefore.Get(), nullptr, 0xffffffff);
        state.blendBefore.Reset();
#else
        ImGui_ImplWGPU_SetAdditiveBlend(false);
#endif
    }

    void RequestMovieArt(MovieArt::Art art) {
        State& state = Shared();
        {
            std::scoped_lock lock(state.mutex);
            if (std::exchange(state.artAsked[static_cast<std::size_t>(art)], true)) return;
        }

        GameFiles::RunAside([art] {
            const std::string key = Baked::Key("movie art", art);
            auto source = Baked::Find<std::vector<MovieArt::Layer>>(key);
            if (!source) {
                source = std::make_shared<std::vector<MovieArt::Layer>>();
                const Baked::Steady steady;
                try {
                    *source = MovieArt::Read(GameFiles::CallFromAside(), Runtime::CookedFolder() / HudPackage, art);
                } catch (const std::exception&) {
                }
                if (steady) Baked::Keep<std::vector<MovieArt::Layer>>(key, std::make_shared<const std::vector<MovieArt::Layer>>(*source));
            }

            std::vector<MovieLayer> layers;
            std::vector<std::optional<Decoded>> decoded;
            layers.reserve(source->size());
            decoded.reserve(source->size());

            for (MovieArt::Layer& src : *source) {
                MovieLayer layer;
                layer.left = src.left;
                layer.top = src.top;
                layer.index = src.index;
                layer.part = src.part;
                layer.frame = src.frame;
                layer.clip = src.clip;

                if (!src.outlines.empty()) {
                    layer.outlines = std::make_shared<const std::vector<MovieArt::Outline>>(std::move(src.outlines));
                    decoded.emplace_back();
                    layers.push_back(std::move(layer));
                    continue;
                }

                decoded.push_back(WithLevels({src.pixelWidth, src.pixelHeight, std::move(src.rgba)}, src.width, src.height));
                layers.push_back(std::move(layer));
            }

            State& shared = Shared();
            std::scoped_lock lock(shared.mutex);
            for (std::size_t part = 0; part < decoded.size(); ++part) {
                shared.entries[MovieKey(art, part)] = {true, std::move(decoded[part])};
            }
            shared.art[static_cast<std::size_t>(art)] = std::move(layers);
        });
    }

    std::vector<MovieLayer> MovieLayers(MovieArt::Art art) {
        if (!HasDevice()) return {};

        State& state = Shared();
        const auto index = static_cast<std::size_t>(art);
        if (state.uploadedArt[index]) return *state.uploadedArt[index];

        std::vector<MovieLayer> layers;
        {
            std::scoped_lock lock(state.mutex);
            const auto& read = state.art[index];
            if (!read) return {};
            layers = *read;
        }

        for (std::size_t part = 0; part < layers.size(); ++part) {
            MovieLayer& layer = layers[part];
            if (layer.outlines) continue;
            layer.picture = Find(MovieKey(art, part));
            if (!layer.picture) {
                state.uploadedArt[index] = std::vector<MovieLayer>{};
                return {};
            }
        }

        state.uploadedArt[index] = layers;
        return layers;
    }

} // namespace MatchLedger::HudArt
