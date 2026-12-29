#include "Assets/MatchLedgerChampionAssetsInternal.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerGlb.h"

namespace MatchLedger::ChampionAssets::Detail {

    std::optional<Found> FindMesh(const Call& call, int assembly) {
        const Json row = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", assembly);
        return row.is_null() ? std::nullopt : FindDressedMesh(call, row);
    }

    // The assembly a skin swaps one for, or the same one.
    int WornAssembly(const Call& call, int assembly, int skin) {
        int worn = assembly;
        if (skin > 0) {
            const Json row = RowOf(call, "DATA_SET_SKINS", "SKIN_ID", skin);
            for (const auto& swap : row.is_object() ? row.value("DATA_SET_SKIN_MESH_XREF", Json::array()) : Json::array())
                if (IntOf(swap, "FROM_ASM_ID") == assembly) worn = IntOf(swap, "TO_ASM_ID");
        }
        return worn;
    }

    // As above for all a player wears: the game asks the weapon's skin before the body's.
    int WornAssembly(const Call& call, int assembly, const Look& look) {
        const int worn = WornAssembly(call, assembly, look.weaponSkin);
        return worn == assembly ? WornAssembly(call, assembly, look.skin) : worn;
    }

    // An assembly's row with every effect it shows: its own, then each parent's but for those listed already with the same
    // display group, slot and order.
    Json AssemblyWithEffects(const Call& call, int assembly) {
        constexpr int MostParents = 8;
        Json row = assembly ? RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", assembly) : Json();
        if (!row.is_object()) return row;
        const auto sameEffect = [](const Json& a, const Json& b) { return IntOf(a, "DISPLAY_GROUP_RES_ID") == IntOf(b, "DISPLAY_GROUP_RES_ID") && IntOf(a, "SLOT_VALUE_ID") == IntOf(b, "SLOT_VALUE_ID") && IntOf(a, "DISPLAY_ORDER") == IntOf(b, "DISPLAY_ORDER"); };
        Json effects = row.value("DATA_SET_ASM_MESH_FXS", Json::array());
        int parent = IntOf(row, "PARENT_ASM_ID");
        for (int depth = 0; parent && depth < MostParents; ++depth) {
            const Json above = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", parent);
            if (!above.is_object()) break;
            const Json listed = effects;
            for (const auto& effect : above.value("DATA_SET_ASM_MESH_FXS", Json::array()))
                if (std::none_of(listed.begin(), listed.end(), [&](const Json& other) { return sameEffect(other, effect); })) effects.push_back(effect);
            parent = IntOf(above, "PARENT_ASM_ID");
        }
        row["DATA_SET_ASM_MESH_FXS"] = std::move(effects);
        return row;
    }

    // The effects a look's skins swap (DATA_SET_SKIN_FX_XREF), by the FX they replace: Bewitching Evie's green flame for
    // her staff's ice.
    std::map<int, int> SkinEffectSwaps(const Call& call, const Look& look) {
        std::map<int, int> swaps;
        for (const int skin : {look.weaponSkin, look.skin}) {
            const Json row = skin > 0 ? RowOf(call, "DATA_SET_SKINS", "SKIN_ID", skin) : Json();
            for (const auto& swap : row.is_object() ? row.value("DATA_SET_SKIN_FX_XREF", Json::array()) : Json::array())
                swaps.try_emplace(IntOf(swap, "FROM_FX_ID"), IntOf(swap, "TO_FX_ID"));
        }
        return swaps;
    }

    // A held model's display group the game turns on by itself, by its lowercase name and the champion's pawn class's, with
    // the groups its weapon actor's script turns on for good (ReadSetupGroups).
    std::optional<HeldWhen> HeldWhenOf(std::string_view group, std::string_view pawnClass, const std::set<std::string, std::less<>>& setUp) {
        // TgDeviceForm_LongbowInhand's native tick shows the bow's Generic1 while Crippling Arrow is loaded.
        if (pawnClass == "tgpawn_longbow" && group == "generic1") return HeldWhen::AlternateLoaded;
        if (group == "alwayson" || setUp.contains(group)) return HeldWhen::Always;
        if (group == "ultimateready") return HeldWhen::UltimateReady;
        if (group == "ultimatenotready") return HeldWhen::UltimateNotReady;
        if (group == "ultimateactive") return HeldWhen::UltimateActive;
        if (group == "transitioninfull") return HeldWhen::WeaponToggled;
        return std::nullopt;
    }

    // The share of ammo above which a first-person weapon's ammo group shows, as Zhin's swords
    // (TgDeviceForm_DarklordInhand.UpdateAmmoCountFx).
    std::optional<float> AmmoShareOf(std::string_view group) {
        if (group == "ammogroup1") return 0.0f;
        if (group == "ammogroup2") return 0.34f;
        if (group == "ammogroup3") return 0.67f;
        return std::nullopt;
    }

    int SwappedEffect(const std::map<int, int>& swaps, int fx) {
        const auto found = swaps.find(fx);
        return found == swaps.end() ? fx : found->second;
    }

    std::optional<Found> FindWornMesh(const Call& call, int assembly, int skin) {
        auto mesh = FindMesh(call, WornAssembly(call, assembly, skin));
        // A few skins are listed before their files ship.
        return mesh ? mesh : FindMesh(call, assembly);
    }

    // Of a champion's devices, the one held with a model for this viewpoint. Null when there is
    // none, as when the weapon is part of the body in third person.
    Json HeldDevice(const Call& call, const Json& bot, const char* modelField) {
        for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array())) {
            Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID"));
            if (!device.is_object()) continue;
            const auto held = device.find("IN_HAND_DEVICE_FLAG");
            if (held != device.end() && *held == "y" && IntOf(device, modelField)) return device;
        }
        return nullptr;
    }

    // The held weapon device's row for a bot.
    // The support device the bot equips at EQP_SUPPORT (table slot 998), null for none.
    Json SupportDeviceOf(const Call& call, const Json& bot) {
        constexpr int SupportSlotValue = 998;
        for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array()))
            if (IntOf(entry, "SLOT_USED_VALUE_ID") == SupportSlotValue) return RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID"));
        return nullptr;
    }

    // The support slot where the bot's support device is Androxus's Accursed Arm gun: TgDeviceForm_AccursedArmGun fires its
    // own equip slot, which TgWeaponMeshActor_AndroxusInhand.PlayFireEffects plays as the in-hand weapon's. 0 otherwise.
    std::uint8_t AbilityGunEquipOf(const Call& call, const Json& bot) {
        return Lower(FormClassOf(call, SupportDeviceOf(call, bot))) == "tgdeviceform_accursedarmgun" ? ChampionMoves::SupportEquipSlot : 0;
    }

    // The weapon scripts of these champions, as TgWeaponMeshActor_YingInhand.PlayFireAnimation, leave out a burst's further shots.
    bool PlaysBurstsOnceOf(const Call& call, const Json& bot) {
        constexpr std::string_view Classes[] = {"tgpawn_ying", "tgpawn_barriertank", "tgpawn_atlas"};
        const std::string pawnClass = Lower(ResourceName(call, IntOf(bot, "PAWN_CLASS_RES_ID")));
        return std::ranges::any_of(Classes, [&](std::string_view name) { return pawnClass.ends_with(name); });
    }

    // The equip slots, as bits, of the devices whose dash moves as in flight and ends with all of its speed gone
    // (TgDevice_Charge's m_bUsePhysFlying and m_fPostChargeVelocityMult).
    std::uint32_t HaltingDashesOf(const Call& call, const Json& bot) {
        std::uint32_t equips = 0;
        for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array())) {
            const int slot = IntOf(entry, "SLOT_USED_VALUE_ID");
            const auto ability = std::find(AbilitySlotValues.begin(), AbilitySlotValues.end(), slot);
            const auto support = std::find_if(SupportSlots.begin(), SupportSlots.end(), [slot](const auto& each) { return each.first == slot; });
            if (ability == AbilitySlotValues.end() && support == SupportSlots.end()) continue;
            const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID"));
            if (!device.is_object()) continue;
            const auto values = ReadClassDefaults(call, IntOf(device, "FORM_CLASS_RES_ID"), {"m_busephysflying", "m_fpostchargevelocitymult"});
            const auto flies = values.find("m_busephysflying"), keeps = values.find("m_fpostchargevelocitymult");
            if (flies == values.end() || !flies->second.is_boolean() || !flies->second.get<bool>()) continue;
            if (keeps == values.end() || !keeps->second.is_number() || keeps->second.get<float>() > 0) continue;
            equips |= 1u << (support != SupportSlots.end() ? support->second : ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability - AbilitySlotValues.begin())]);
        }
        return equips;
    }

    // The first-person held model's slot that Accursed Arm draws in its effect's material while it is in use: StartFire sets
    // slot 2 to what CacheAccursedArmMaterial loads, the material (MIC_RES_ID) of the effect TgPawn_Androxus names in
    // m_nAccursedArmActiveFX, as the skin swaps it. None for a champion without that effect, and no material for a skin
    // whose effect has none, so that every skin of the model keeps the same sections and joints.
    std::optional<ChampionModel::ShownOnDemand> AccursedArmSlotOf(const Call& call, const Json& bot, const Look& look) {
        constexpr int ArmSlot = 2;
        const auto defaults = ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"m_naccursedarmactivefx"});
        const auto fx = defaults.find("m_naccursedarmactivefx");
        if (fx == defaults.end() || !fx->second.is_number()) return std::nullopt;
        const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(SkinEffectSwaps(call, look), fx->second.get<int>()));
        const int material = special.is_object() ? IntOf(special, "MIC_RES_ID") : 0;
        const Json named = material ? RowOf(call, "DATA_SET_RESOURCES", "RES_ID", material) : Json();
        ChampionModel::ShownOnDemand onDemand;
        onDemand.drawnIn.emplace(ArmSlot, named.is_object() ? Lower(TextOf(named, "NAME")) : std::string());
        return onDemand;
    }

    namespace {
        // Whether a material instance, along its parents, has the scalar parameter "form".
        bool TakesForm(const Call& call, const Found& material) {
            constexpr int LongestChain = 8;
            int index = material.index;
            for (int step = 0; step < LongestChain && index >= 0; ++step) {
                const Json object = ObjectAt(call, material.package, index);
                if (const auto parent = Property(object, "parent")) {
                    // The tool's references are one above the export index; an import ends the chain.
                    index = parent->value("v", Json::object()).value("ref", 0) - 1;
                    continue;
                }
                const auto expressions = Property(object, "expressions");
                for (const auto& expression : expressions ? expressions->value("v", Json::array()) : Json::array()) {
                    const Json reference = expression.value("v", Json::object());
                    if (reference.value("class", std::string()) != "materialexpressionscalarparameter" || reference.value("ref", 0) <= 0) continue;
                    const auto name = Property(ObjectAt(call, material.package, reference.value("ref", 0) - 1), "parametername");
                    if (name && Lower(name->value("v", std::string())) == "form") return true;
                }
                return false;
            }
            return false;
        }
    } // namespace

    // TgDeviceForm_AccursedArm's tick ramps "form" on every material instance of the first-person weapon, not only slot 2's:
    // a skin whose model holds its own dragon in another slot, as Shattermaw's slot 1, forms that one in its own material.
    void AddFormedSlots(const Call& call, ChampionModel::ShownOnDemand& onDemand, const Found& held, std::span<const std::string> heldMaterials) {
        for (std::size_t slot = 0; slot < heldMaterials.size(); ++slot) {
            const int index = static_cast<int>(slot);
            if (onDemand.drawnIn.contains(index)) continue;
            const auto material = UpkQuery::FindObjectSoft(call, heldMaterials[slot], "MaterialInstanceConstant");
            if (!material) continue;
            if (TakesForm(call, *material)) onDemand.drawnIn.emplace(index, heldMaterials[slot]);
            if (material->package != held.package) call("package.close", {{"path", material->package}});
        }
    }

    // The class of a device's form by name, as "TgDeviceForm_Booster". Empty for no device or one without a form.
    std::string FormClassOf(const Call& call, const Json& device) {
        const int resource = device.is_object() ? IntOf(device, "DEVICE_FORM_CLASS_RES_ID") : 0;
        const Json form = resource ? RowOf(call, "DATA_SET_RESOURCES", "RES_ID", resource) : Json();
        const std::string name = form.is_object() ? TextOf(form, "NAME") : std::string();
        return name.substr(name.rfind('.') + 1);
    }

    namespace {
        // The name of the spinner controls a device's form spins while it fires (TgDeviceForm_SpinnerWhileFiring with
        // m_bShouldSpinOnFire, which finds them by m_SpinnerName): Vivian's gun spins its crystal. Empty for any other form.
        std::string FiringSpinnerOf(const Call& call, const Json& device) {
            const int form = device.is_object() ? IntOf(device, "DEVICE_FORM_CLASS_RES_ID") : 0;
            if (!form) return {};
            std::vector<std::string> chain;
            const auto values = ReadClassDefaults(call, form, {"m_spinnername", "m_bshouldspinonfire"}, &chain);
            if (std::find(chain.begin(), chain.end(), "tgdeviceform_spinnerwhilefiring") == chain.end() || !FlagIn(values, "m_bshouldspinonfire", true)) return {};
            return NameIn(values, "m_spinnername");
        }
    } // namespace

    void SpinWithDevices(const Call& call, const Json& bot, const Json& held, std::vector<ChampionMoves::SpinnerNames>& spinners) {
        const auto waits = [](const ChampionMoves::SpinnerNames& spinner) { return !spinner.spinning && !spinner.firingEquips; };
        if (std::ranges::none_of(spinners, waits)) return;
        constexpr unsigned WeaponSlot = 1;
        const auto spinWith = [&](const Json& device, unsigned equip) {
            const std::string name = FiringSpinnerOf(call, device);
            for (auto& spinner : spinners)
                if (!name.empty() && !spinner.spinning && spinner.name == name) spinner.firingEquips |= 1u << equip;
        };
        spinWith(held, WeaponSlot);
        for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array())) {
            const auto ability = std::find(AbilitySlotValues.begin(), AbilitySlotValues.end(), IntOf(entry, "SLOT_USED_VALUE_ID"));
            if (ability != AbilitySlotValues.end()) spinWith(RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID")), ChampionMoves::AbilityEquipSlotOf[static_cast<std::size_t>(ability - AbilitySlotValues.begin())]);
        }
    }

    void AssignPawnEvents(const Call& call, const Json& bot, std::vector<ChampionMoves::DeviceSlotNames>& slots) {
        if (slots.empty()) return;
        // Each pawn script's PawnGeneric1Flashed and PawnGeneric2Flashed that play such a child, and Raum's gun, whose form
        // plays one as it stops (m_fSustainedFireBeforeCustomPostFire).
        struct Rule {
            std::string_view pawnClass;
            EventCode event;
            int child;
            float afterFire = 0;
        };
        constexpr Rule Rules[] = {{"tgpawn_dredge", EventCode::PawnGeneric1, 11}, {"tgpawn_dredge", EventCode::PawnGeneric2, 12}, {"tgpawn_druid", EventCode::PawnGeneric1, 11}, {"tgpawn_rider", EventCode::PawnGeneric1, 11}, {"tgpawn_tiberius", EventCode::PawnGeneric1, 12}, {"tgpawn_raum", EventCode{}, 11, 1.25f}};
        const std::string pawnClass = Lower(ResourceName(call, IntOf(bot, "PAWN_CLASS_RES_ID")));
        for (const Rule& rule : Rules) {
            if (!pawnClass.ends_with(rule.pawnClass)) continue;
            const auto slot = std::ranges::find(slots, rule.child, &ChampionMoves::DeviceSlotNames::child);
            if (slot == slots.end()) continue;
            slot->pawnEvent = static_cast<std::uint8_t>(rule.event);
            slot->afterFire = rule.afterFire;
        }
    }

    // The seconds a full charge of a weapon charged by holding takes (TgDevice.GetFireHoldTime over GetFireHoldRate): its
    // first mode's properties 1757 and 1758, which match Atlas's recorded charge levels.
    float ChargeSecondsOf(const Json& device) {
        constexpr int ChargeTime = 1757, ChargeRate = 1758;
        const Json modes = device.is_object() ? device.value("DATA_SET_DEVICE_MODES", Json::array()) : Json::array();
        const auto first = std::min_element(modes.begin(), modes.end(), [](const Json& a, const Json& b) { return IntOf(a, "FIRE_MODE_SEQUENCE") < IntOf(b, "FIRE_MODE_SEQUENCE"); });
        if (first == modes.end()) return 0;
        float time = 0, rate = 1;
        for (const auto& property : first->value("DATA_SET_DEVICE_MODE_PROPERTIES", Json::array())) {
            if (IntOf(property, "PROP_ID") == ChargeTime) time = FloatOf(property, "BASE_VALUE", 0);
            if (IntOf(property, "PROP_ID") == ChargeRate) rate = FloatOf(property, "BASE_VALUE", 1);
        }
        return rate > 0 ? time / rate : 0;
    }

    Json ObjectAt(const Call& call, const std::string& package, int index) {
        return Ask(call, "object.get", {{"path", package}, {"index", index}});
    }

    std::optional<Json> Property(const Json& object, std::string_view name) {
        for (const auto& property : object.value("properties", Json::array()))
            if (Lower(property.value("name", std::string())) == name) return property.value("value", Json{});
        return std::nullopt;
    }

    namespace {
        // Each wanted value from the nearest object that sets it along an archetype chain, from an export of the package on.
        std::map<std::string, Json> ReadAlongArchetypes(const Call& call, const std::string& package, int index, std::initializer_list<std::string_view> names, std::vector<std::string>* chain) {
            constexpr int LongestChain = 12;
            constexpr std::string_view DefaultsPrefix = "default__";
            std::map<std::string, Json> found;
            for (int step = 0; step < LongestChain && index >= 0 && (chain || found.size() < names.size()); ++step) {
                const Json object = ObjectAt(call, package, index);
                if (const std::string own = Lower(object.at("row").value("name", std::string())); chain && own.starts_with(DefaultsPrefix)) chain->push_back(own.substr(DefaultsPrefix.size()));
                for (const auto wanted : names)
                    if (const auto value = Property(object, wanted); value && value->contains("v") && !found.contains(std::string(wanted))) found.emplace(wanted, value->at("v"));
                // The tool's references are one above the export index.
                index = object.at("row").value("archetype", 0) - 1;
            }
            return found;
        }

    } // namespace

    // Values of a class's defaults by lowercase name, each from the nearest class that sets it: defaults only
    // hold what differs from the class above. Names nothing in the chain sets are left out. With chain, the whole
    // chain's lowercase class names, the class's own first.
    std::map<std::string, Json> ReadDefaultsOfClass(const Call& call, const std::string& className, std::initializer_list<std::string_view> names, std::vector<std::string>* chain) {
        const auto defaults = FindObject(call, "Default__" + className, className.c_str());
        if (!defaults) return {};
        auto found = ReadAlongArchetypes(call, defaults->package, defaults->index, names, chain);
        call("package.close", {{"path", defaults->package}});
        return found;
    }

    // Values of the object a class's defaults hold in a property, as TgDevice's m_BurstMod, by lowercase name.
    std::map<std::string, Json> ReadSubobjectDefaults(const Call& call, int classResource, std::string_view subobject, std::initializer_list<std::string_view> names) {
        const Json row = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", classResource);
        if (row.is_null()) return {};
        const std::string name = row.at("NAME").get<std::string>();
        const std::string className = name.substr(name.rfind('.') + 1);
        const auto defaults = FindObject(call, "Default__" + className, className.c_str());
        if (!defaults) return {};
        std::map<std::string, Json> found;
        const auto held = ReadAlongArchetypes(call, defaults->package, defaults->index, {subobject}, nullptr);
        const auto value = held.find(std::string(subobject));
        if (value != held.end() && value->second.is_object()) found = ReadAlongArchetypes(call, defaults->package, value->second.value("ref", 0) - 1, names, nullptr);
        call("package.close", {{"path", defaults->package}});
        // One with no archetype of its own takes the rest from its class's defaults.
        if (value != held.end() && value->second.is_object() && found.size() < names.size())
            for (auto& [wanted, each] : ReadDefaultsOfClass(call, value->second.value("class", std::string()), names))
                found.emplace(wanted, std::move(each));
        return found;
    }

    std::map<std::string, Json> ReadClassDefaults(const Call& call, int classResource, std::initializer_list<std::string_view> names, std::vector<std::string>* chain) {
        const Json row = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", classResource);
        if (row.is_null()) return {};
        const std::string name = row.at("NAME").get<std::string>();
        return ReadDefaultsOfClass(call, name.substr(name.rfind('.') + 1), names, chain);
    }

    // The class's c_vMountCameraOffset[kind] in the game's DefaultGame.ini: its own section's entry, else TgPawn's, as a
    // config class takes what its section doesn't set from its parent.
    std::optional<std::array<float, 3>> ReadMountCameraOffset(const Call& call, int pawnClass, MountKind kind) {
        const Json row = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", pawnClass);
        if (row.is_null()) return std::nullopt;
        const std::string name = row.at("NAME").get<std::string>();
        const auto lower = [](std::string text) {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        };

        const std::string own = "[tggame." + lower(name.substr(name.rfind('.') + 1)) + "]";
        const std::string key = "c_vmountcameraoffset[" + std::to_string(static_cast<int>(kind)) + "]=";
        std::ifstream ini(Runtime::CookedFolder().parent_path() / L"Config" / L"DefaultGame.ini");
        std::optional<std::array<float, 3>> base, mine;
        std::string section, line;
        while (std::getline(ini, line)) {
            line = lower(line);
            std::erase_if(line, [](char c) { return c == ' ' || c == '\t' || c == '\r'; });
            if (line.starts_with('[')) section = line;
            if (!line.starts_with(key) || (section != own && section != "[tggame.tgpawn]")) continue;
            std::array<float, 3> offset{};
            bool whole = true;
            for (std::size_t axis = 0; axis < offset.size(); ++axis) {
                const std::string field = std::string(1, static_cast<char>('x' + axis)) + "=";
                const auto at = line.find(field, key.size());
                whole = whole && at != std::string::npos;
                if (at != std::string::npos) offset[axis] = std::strtof(line.c_str() + at + field.size(), nullptr);
            }
            if (whole) (section == own ? mine : base) = offset;
        }
        return mine ? mine : base;
    }

    float ReadMeshFieldOfView(const Call& call, int deviceClass) {
        constexpr float EveryDevicesDefault = 65;
        const auto values = ReadClassDefaults(call, deviceClass, {"m_fmeshfov"});
        const auto found = values.find("m_fmeshfov");
        return found != values.end() && found->second.is_number() ? found->second.get<float>() : EveryDevicesDefault;
    }

    // TgGame.upk's tables, enough to find a class's functions and read their script.

    std::optional<ScriptIndex> ReadScriptIndex(const Call& call, const std::string& package) {
        const auto opened = call("package.open", {{"path", package}});
        const auto names = call("package.names", {{"path", package}});
        if (!opened.error.empty() || !names.error.empty() || !names.result.is_array()) return std::nullopt;
        const Json& exports = opened.result.value("exports", Json::object());
        const Json& imports = opened.result.value("imports", Json::array());
        const Json& exportNames = exports.value("names", Json::array());
        const Json& classes = exports.value("classes", Json::array());
        const Json& outers = exports.value("outers", Json::array());
        if (classes.size() != exportNames.size() || outers.size() != exportNames.size()) return std::nullopt;
        ScriptIndex index;
        for (const auto& name : names.result) {
            index.names.push_back(Lower(name.is_string() ? name.get<std::string>() : std::string()));
            const std::string& lower = index.names.back();
            if (lower.starts_with("fxactivategroup")) index.activates.insert(static_cast<std::int32_t>(index.names.size() - 1));
            if (lower.starts_with("fxreactivategroup")) index.reactivates.insert(static_cast<std::int32_t>(index.names.size() - 1));
            if (lower.starts_with("fxdeactivategroup")) index.deactivates.insert(static_cast<std::int32_t>(index.names.size() - 1));
            if (lower == "activatefxgroup") index.formActivates = static_cast<std::int32_t>(index.names.size() - 1);
        }

        const auto classOf = [&](std::size_t entry) -> std::string {
            const int reference = classes[entry].get<int>();
            if (reference < 0 && static_cast<std::size_t>(-reference - 1) < imports.size()) return Lower(imports[static_cast<std::size_t>(-reference - 1)].value("name", std::string()));
            if (reference > 0 && static_cast<std::size_t>(reference - 1) < exportNames.size()) return Lower(exportNames[static_cast<std::size_t>(reference - 1)].get<std::string>());
            return reference == 0 ? "class" : std::string();
        };

        for (std::size_t entry = 0; entry < exportNames.size(); ++entry) {
            std::string name = Lower(exportNames[entry].get<std::string>());
            index.firstPerson.push_back(name.ends_with("1p"));
            index.thirdPerson.push_back(name.ends_with("3p"));
            const std::string type = classOf(entry);
            if (type == "class" && (name.starts_with("tgdeviceform") || name.starts_with("tgweaponmeshactor")))
                index.classes.emplace(std::move(name), static_cast<int>(entry + 1));
            else if (type == "function")
                index.functions.emplace(outers[entry].get<int>(), ScriptIndex::Function{entry, std::move(name)});
        }

        call("package.close", {{"path", package}});
        return index;
    }

    // The tool hands an export's bytes over only through a file, one per thread as reads run on two tools.
    std::optional<std::vector<std::uint8_t>> ExtractExport(const Call& call, const std::string& package, std::size_t index) {
#ifdef _WIN32
        const std::filesystem::path file = std::filesystem::temp_directory_path() / (L"wolper-script-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetCurrentThreadId()) + L".bin");
#else
        const std::filesystem::path file = std::filesystem::temp_directory_path() / ("wolper-script-" + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + ".bin");
#endif
        if (!call("object.extract", {{"path", package}, {"index", index}, {"out", GameFiles::Utf8(file)}}).error.empty()) return std::nullopt;
        std::ifstream in(file, std::ios::binary);
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::error_code ignored;
        std::filesystem::remove(file, ignored);
        return bytes;
    }

    namespace {
        // The mesh a group call names: the champion's and with it its third-person weapon's, the third-person weapon's
        // alone, the first-person one's.
        enum GroupView : std::uint8_t {
            Worn,
            Weapon,
            Held
        };

        struct GroupCall {
            std::string group; // Lowercase.
            GroupView view;
            bool on, off, again;
        };

        // The functions of a chain of classes (lowercase, the class first), an override hiding what it overrides. The
        // shared TgDeviceForm's and TgWeaponMeshActor's own aren't read.
        std::vector<const ScriptIndex::Function*> FunctionsOf(const ScriptIndex& index, std::span<const std::string> chain) {
            std::set<std::string> overridden;
            std::vector<const ScriptIndex::Function*> functions;
            for (const auto& each : chain) {
                const auto owner = index.classes.find(each);
                if (each == "tgdeviceform" || each == "tgweaponmeshactor" || owner == index.classes.end()) continue;
                const auto [first, last] = index.functions.equal_range(owner->second);
                for (auto function = first; function != last; ++function)
                    if (overridden.insert(function->second.name).second) functions.push_back(&function->second);
            }
            return functions;
        }

        std::int32_t Int32At(std::span<const std::uint8_t> data, std::size_t at) {
            std::int32_t value;
            std::memcpy(&value, data.data() + at, sizeof(value));
            return value;
        }

        // A call of the FxActivateGroup family at this byte that names its group as a constant: EX_VirtualFunction with the
        // function's name, then its first argument, the group, as EX_NameConst. Names are an index into the package's
        // names and a number.
        std::optional<GroupCall> GroupCallAt(const ScriptIndex& index, std::span<const std::uint8_t> data, std::size_t at) {
            constexpr std::uint8_t VirtualFunction = 0x1B, NameConst = 0x21, InstanceVariable = 0x01, ContextVariable = 0x48;
            constexpr std::size_t ContextReach = 40;
            if (at + 18 > data.size() || data[at] != VirtualFunction || Int32At(data, at + 5) != 0 || data[at + 9] != NameConst) return std::nullopt;
            const std::int32_t called = Int32At(data, at + 1), group = Int32At(data, at + 10);
            const bool on = index.activates.contains(called), off = index.deactivates.contains(called), again = index.reactivates.contains(called);
            if ((!on && !off && !again) || group < 0 || static_cast<std::size_t>(group) >= index.names.size()) return std::nullopt;
            // The nearest member read before the call names the mesh: m_WeaponMesh1P is the owner's own screen, as is a call
            // of TgPawn's FxActivateGroupWeapon1P family, and m_WeaponMesh3P the third-person weapon alone.
            GroupView view = index.names[static_cast<std::size_t>(called)].ends_with("1p") ? Held : Worn;
            for (std::size_t back = at - 5; view == Worn && back + ContextReach >= at && back < at; --back) {
                if (data[back] != InstanceVariable && data[back] != ContextVariable) continue;
                // Imports, as the pawn's Mesh, are below zero.
                const std::int32_t reference = Int32At(data, back + 1);
                if (reference < 0) break;
                if (reference == 0 || static_cast<std::size_t>(reference) > index.firstPerson.size()) continue;
                if (index.firstPerson[static_cast<std::size_t>(reference - 1)]) view = Held;
                if (index.thirdPerson[static_cast<std::size_t>(reference - 1)]) view = Weapon;
                break;
            }
            return GroupCall{index.names[static_cast<std::size_t>(group)], view, on, off, again};
        }

        // A group the form turns on itself at this byte (TgDeviceForm.ActivateFxGroup), written as above, and which case of a
        // switch begins with it, 0 for none: EX_Case, the offset of the next one in two bytes, and its number.
        std::optional<std::pair<std::string, std::uint8_t>> FormGroupAt(const ScriptIndex& index, std::span<const std::uint8_t> data, std::size_t at) {
            constexpr std::uint8_t VirtualFunction = 0x1B, NameConst = 0x21, Case = 0x0A, IntOne = 0x26, IntConstByte = 0x2C;
            if (at < 5 || at + 18 > data.size() || data[at] != VirtualFunction || Int32At(data, at + 1) != index.formActivates || Int32At(data, at + 5) != 0 || data[at + 9] != NameConst) return std::nullopt;
            const std::int32_t group = Int32At(data, at + 10);
            if (group < 0 || static_cast<std::size_t>(group) >= index.names.size()) return std::nullopt;
            std::uint8_t inCase = 0;
            if (data[at - 4] == Case && data[at - 1] == IntOne) inCase = 1;
            if (data[at - 5] == Case && data[at - 2] == IntConstByte) inCase = data[at - 1];
            return std::pair(index.names[static_cast<std::size_t>(group)], inCase);
        }
    } // namespace

    // The effect groups a device form's script turns on or off by name on the champion's meshes, as Evie's Ice Block does
    // (TgDeviceForm_Stasis: IceBlock_Intro on StartFire, IceBlock_Outro and the end of IceBlock_Loop on StopFire), and when
    // each shows: turned on as the ability starts and never off is once at the start; turned on as it stops is once at the
    // end; anything the script turns off, which the game's own code may have turned on, shows while the ability is in use,
    // or until it fires when turned on as it starts and off as it fires, or from its first fire when turned on only as it
    // fires; restarted as it starts or fires (FxReactivateGroup, Ying's Dimensional Link) is once at the start; turned on
    // only as it fires and never off is once at each fire.
    // Calls on the first-person weapon are kept apart, as only the owner's own screen shows them, and so are calls on the
    // third-person weapon alone: Imani's fire charge turns on Generic3 there, which on her body is her glide's board. The
    // script is the form's and what it inherits from the forms in its chain (lowercase, the form first), as VII's latch is
    // the shared one's.
    // A function of the form's own that TgDeviceForm doesn't have is a helper its events call, and what it turns on or off
    // is theirs: Imani's flame cannon goes on in SetFireloopState from Fire, and off from StopFire and DoInterrupt, which
    // pass it false. A caller passing false only turns off, one passing true only turns on; a helper passed any other
    // constant, a state the reader can't follow (TgDeviceForm_NyxClaw.UpdateChannelFire), stays an event of its own.

    ScriptedGroupSets ReadScriptedGroups(const Call& call, const std::string& package, const ScriptIndex& index, std::span<const std::string> chain) {
        using When = AbilityEffect::When;
        constexpr std::uint8_t VirtualFunction = 0x1B, FinalFunction = 0x1C;
        constexpr std::uint8_t ExTrue = 0x27, ExFalse = 0x28, FirstConstant = 0x1D, LastConstant = 0x26, IntConstByte = 0x2C;
        struct Calls {
            std::map<std::string, std::set<std::string>> activatedIn, deactivatedIn;
            std::set<std::string> restarted;
        };

        enum class Passes {
            Anything,
            LiteralTrue,
            LiteralFalse,
            Constant
        };

        struct HelperCall {
            std::string caller;
            Passes passes;
        };

        const auto functions = FunctionsOf(index, chain);
        std::set<std::string> baseEvents;
        if (const auto base = index.classes.find("tgdeviceform"); base != index.classes.end()) {
            const auto [first, last] = index.functions.equal_range(base->second);
            for (auto function = first; function != last; ++function)
                baseEvents.insert(function->second.name);
        }
        std::map<std::size_t, const std::string*> helperAt;
        for (const auto* function : functions)
            if (!baseEvents.contains(function->name)) helperAt.emplace(function->entry, &function->name);
        const auto isHelper = [&](const std::string& name) { return std::any_of(helperAt.begin(), helperAt.end(), [&name](const auto& entry) { return *entry.second == name; }); };

        std::map<std::string, std::vector<GroupCall>> groupCalls;
        std::map<std::string, std::uint8_t> formFires;
        std::map<std::string, std::vector<HelperCall>> callers;
        for (const auto* function : functions) {
            const auto bytes = ExtractExport(call, package, function->entry);
            if (!bytes) continue;
            const std::string& own = function->name;
            const auto& data = *bytes;
            const auto int32At = [&data](std::size_t at) { return Int32At(data, at); };
            const auto passed = [&data](std::size_t at) {
                if (at >= data.size()) return Passes::Anything;
                if (data[at] == ExTrue) return Passes::LiteralTrue;
                if (data[at] == ExFalse) return Passes::LiteralFalse;
                return (data[at] >= FirstConstant && data[at] <= LastConstant) || data[at] == IntConstByte ? Passes::Constant : Passes::Anything;
            };

            for (std::size_t at = 0; at + 5 < data.size(); ++at) {
                // A helper called by name (EX_VirtualFunction: the name, an index into the package's names and a number) or
                // as a final function (EX_FinalFunction: the export), then its first argument.
                if (data[at] == VirtualFunction && at + 9 < data.size() && int32At(at + 5) == 0) {
                    const std::int32_t called = int32At(at + 1);
                    if (called >= 0 && static_cast<std::size_t>(called) < index.names.size() && index.names[static_cast<std::size_t>(called)] != own && isHelper(index.names[static_cast<std::size_t>(called)])) callers[index.names[static_cast<std::size_t>(called)]].push_back({own, passed(at + 9)});
                }
                if (data[at] == FinalFunction) {
                    const std::int32_t reference = int32At(at + 1);
                    const auto helper = reference > 0 ? helperAt.find(static_cast<std::size_t>(reference - 1)) : helperAt.end();
                    if (helper != helperAt.end() && *helper->second != own) callers[*helper->second].push_back({own, passed(at + 5)});
                }

                if (auto found = GroupCallAt(index, data, at)) groupCalls[own].push_back(std::move(*found));
                if (own == "fire")
                    if (auto found = FormGroupAt(index, data, at)) formFires.insert(std::move(*found));
            }
        }

        std::array<Calls, 3> views;
        for (const auto& [own, calls] : groupCalls) {
            std::vector<HelperCall> from;
            // RecoverDeviceState only puts back what the events did, for a client that missed them.
            if (const auto found = callers.find(own); found != callers.end()) std::copy_if(found->second.begin(), found->second.end(), std::back_inserter(from), [](const HelperCall& each) { return each.caller != "recoverdevicestate"; });
            if (from.empty() || std::any_of(from.begin(), from.end(), [](const HelperCall& each) { return each.passes == Passes::Constant; })) from = {{own, Passes::Anything}};
            for (const auto& groupCall : calls) {
                auto& view = views[groupCall.view];
                for (const auto& [event, passes] : from) {
                    if (groupCall.on && passes != Passes::LiteralFalse) view.activatedIn[groupCall.group].insert(event);
                    if (groupCall.off && passes != Passes::LiteralTrue) view.deactivatedIn[groupCall.group].insert(event);
                    if (groupCall.again && passes != Passes::LiteralFalse && (event == "fire" || event == "startfire")) view.restarted.insert(groupCall.group);
                }
            }
        }

        const auto sort = [](const Calls& view) {
            std::map<std::string, When> groups;
            for (const auto& name : view.restarted)
                groups[name] = When::Start;
            const std::set<std::string> firing = {"fire"};
            for (const auto& [name, events] : view.activatedIn) {
                const auto off = view.deactivatedIn.find(name);
                if (events.contains("stopfire") || events.contains("dointerrupt")) {
                    groups[name] = When::Stop;
                } else if (off != view.deactivatedIn.end()) {
                    groups[name] = events.contains("startfire") && off->second == firing ? When::Charge : events == firing ? When::Firing : When::While;
                } else if (events.contains("startfire")) {
                    groups[name] = When::Start;
                } else if (events == firing) {
                    groups[name] = When::Fire;
                }
            }
            for (const auto& [name, events] : view.deactivatedIn)
                groups.try_emplace(name, When::While);
            return groups;
        };

        return {sort(views[Worn]), sort(views[Weapon]), sort(views[Held]), std::move(formFires)};
    }

    // The groups a weapon actor's script turns on as it sets its meshes up or the view changes, and turns off only as it
    // hides the mesh or the view changes, which show from then on: Ying's mirror face
    // (TgWeaponMeshActor_YingInhand.InitializeForWeapon, MirrorActive) and Yagorath's first-person mouth. Jenos's stars in
    // his hand (TgWeaponMeshActor_AstroInhand's Generic4) are left out, as some of his abilities' fire turns them off.
    // The chain is the actor class's (lowercase, the class first).
    SetupGroups ReadSetupGroups(const Call& call, const std::string& package, const ScriptIndex& index, std::span<const std::string> chain) {
        static const std::set<std::string, std::less<>> SetUp = {"initializeforweapon", "initialize1p", "initialize3p", "unhide3pweaponmesh", "onbehindviewupdated"};
        SetupGroups groups, turnedOff;
        for (const auto* function : FunctionsOf(index, chain)) {
            const auto bytes = ExtractExport(call, package, function->entry);
            if (!bytes) continue;
            for (std::size_t at = 0; at < bytes->size(); ++at) {
                const auto found = GroupCallAt(index, *bytes, at);
                if (!found || found->view == Worn) continue;
                if (found->on && SetUp.contains(function->name)) (found->view == Weapon ? groups.weapon : groups.held).insert(found->group);
                if (found->off && !SetUp.contains(function->name) && function->name != "hide3pweaponmesh") (found->view == Weapon ? turnedOff.weapon : turnedOff.held).insert(found->group);
            }
        }
        for (const auto& group : turnedOff.weapon)
            groups.weapon.erase(group);
        for (const auto& group : turnedOff.held)
            groups.held.erase(group);
        return groups;
    }

    // The angle a device form's own script passes to SetFOV, as TgDeviceForm_Scope.EnableZoom does for Strix's scope:
    // EX_VirtualFunction naming SetFOV, then its argument as EX_FloatConst.
    std::optional<float> ReadScriptedFieldOfView(const Call& call, const std::string& package, const ScriptIndex& index, const std::string& formClass) {
        constexpr std::uint8_t VirtualFunction = 0x1B, FloatConst = 0x1E;
        constexpr float Widest = 180;
        const auto owner = index.classes.find(Lower(formClass));
        if (owner == index.classes.end()) return std::nullopt;
        const auto [first, last] = index.functions.equal_range(owner->second);
        for (auto function = first; function != last; ++function) {
            const auto bytes = ExtractExport(call, package, function->second.entry);
            if (!bytes) continue;
            const auto& data = *bytes;
            for (std::size_t at = 0; at + 14 <= data.size(); ++at) {
                if (data[at] != VirtualFunction || data[at + 9] != FloatConst) continue;
                std::int32_t called = 0, number = 0;
                float angle = 0;
                std::memcpy(&called, data.data() + at + 1, sizeof(called));
                std::memcpy(&number, data.data() + at + 5, sizeof(number));
                std::memcpy(&angle, data.data() + at + 10, sizeof(angle));
                if (number != 0 || called < 0 || static_cast<std::size_t>(called) >= index.names.size() || index.names[static_cast<std::size_t>(called)] != "setfov") continue;
                if (angle > 0 && angle < Widest) return angle;
            }
        }
        return std::nullopt;
    }

    // One curve set of a fire mode's curves, found as the device form's GetCurvesSetByType does: the curves' own sets in
    // order, then the curves they inherit. References are one above the export.
    std::optional<Pellets::Curve> CurveSetIn(const Call& call, const std::string& package, int index, std::string_view setClass, int depth) {
        constexpr int DeepestInheritance = 4;
        const Json curves = ObjectAt(call, package, index);
        const auto referenced = [&curves](std::string_view list) {
            std::vector<std::pair<int, std::string>> found;
            const auto value = Property(curves, list);
            if (!value || !value->contains("v") || !value->at("v").is_array()) return found;
            for (const auto& each : value->at("v"))
                if (const Json object = each.value("v", Json()); object.is_object() && object.value("ref", 0) > 0) found.emplace_back(object.value("ref", 0), Lower(object.value("class", std::string())));
            return found;
        };

        for (const auto& [ref, objectClass] : referenced("curvesets")) {
            if (objectClass != setClass) continue;
            const auto primary = Property(ObjectAt(call, package, ref - 1), "primarycurve");
            if (!primary || !primary->contains("v") || !primary->at("v").is_array()) continue;
            Pellets::Curve curve;
            for (const auto& member : primary->at("v")) {
                const std::string name = Lower(member.value("name", std::string()));
                const Json value = member.value("value", Json());
                const Json inner = value.is_object() ? value.value("v", Json()) : Json();
                if (name == "lookuptable" && inner.is_array()) {
                    for (const auto& entry : inner)
                        if (entry.is_object() && entry.contains("v") && entry.at("v").is_number()) curve.table.push_back(entry.at("v").get<float>());
                } else if (name == "lookuptabletimescale" && inner.is_number()) {
                    curve.scale = inner.get<float>();
                } else if (name == "lookuptablestarttime" && inner.is_number()) {
                    curve.start = inner.get<float>();
                }
            }
            return curve;
        }
        if (depth < DeepestInheritance)
            for (const auto& [ref, objectClass] : referenced("inheritedcurves"))
                if (auto inherited = CurveSetIn(call, package, ref - 1, setClass, depth + 1)) return inherited;
        return std::nullopt;
    }

    std::optional<Pellets::Curve> ReadCurveSet(const Call& call, int curvesResource, std::string_view setClass) {
        if (!curvesResource) return std::nullopt;
        try {
            const auto found = FindResource(call, curvesResource, "TgGameplayCurves");
            if (!found) return std::nullopt;
            auto curve = CurveSetIn(call, found->package, found->index, setClass, 0);
            call("package.close", {{"path", found->package}});
            return curve;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }

    namespace {
        // The angle a camera animation holds the view at over its own base angle: its FOV track's last key. 0 for one
        // with no such track.
        float HeldFieldOfViewOf(const Call& call, int resource) {
            constexpr float DefaultBase = 90; // CameraAnim.BaseFOV
            const auto found = resource ? FindResource(call, resource, "CameraAnim") : std::nullopt;
            if (!found) return 0;
            const auto inner = [](const std::optional<Json>& value) { return value && value->is_object() ? value->value("v", Json()) : Json(); };
            const auto memberOf = [](const Json& members, std::string_view name) {
                if (members.is_array())
                    for (const auto& member : members)
                        if (member.is_object() && Lower(member.value("name", std::string())) == name) return member.value("value", Json()).value("v", Json());
                return Json();
            };
            const Json anim = ObjectAt(call, found->package, found->index);
            const Json base = inner(Property(anim, "basefov"));
            const float baseAngle = base.is_number() ? base.get<float>() : DefaultBase;
            const Json group = inner(Property(anim, "camerainterpgroup"));
            const Json tracks = group.is_object() && group.value("ref", 0) > 0 ? inner(Property(ObjectAt(call, found->package, group.value("ref", 0) - 1), "interptracks")) : Json();
            float angle = 0;
            for (const auto& each : tracks.is_array() ? tracks : Json::array()) {
                const Json ref = each.value("v", Json());
                if (!ref.is_object() || ref.value("ref", 0) <= 0) continue;
                const Json track = ObjectAt(call, found->package, ref.value("ref", 0) - 1);
                const Json name = inner(Property(track, "propertyname"));
                if (!name.is_string() || Lower(name.get<std::string>()) != "fovangle") continue;
                const Json points = memberOf(inner(Property(track, "floattrack")), "points");
                if (!points.is_array() || points.empty()) continue;
                const Json last = memberOf(points.back().value("v", Json()), "outval");
                if (last.is_number()) angle = last.get<float>() - baseAngle;
                break;
            }
            call("package.close", {{"path", found->package}});
            return angle;
        }

        struct ClassLock {
            std::string_view deviceClass; // Without its "tgdevice_".
            DeviceView::LockRule rule;
        };

        // The classes that don't lock the other devices the way TgDevice does, from their native ShouldLockFiring. Left out
        // are the ones that differ only in what they do about mounts and emotes, which have no square.
        std::vector<DeviceView::LockRule> LockRulesOf(std::span<const std::string> chain) {
            using Until = DeviceView::LockRule::Until;
            constexpr int Weapon = DeviceView::WeaponKind, Movement = DeviceView::Movement;
            constexpr int RuckusEmitter = 11434, RuckusRepulsor = 15170, FernandoShield = 11059, TorvaldProtection = 15793, TorvaldRecharge = 15794, MakoaShield = 14844, MakoaSpin = 14191, DrogozThrust = 13328, ShaLinPlanted = 14988, LillithSwarm = 30612, IoHeal = 24293, VoraAbilityQ = 25532, SevenAbilityQ = 27787, TiberiusPounce = 25151, TiberiusSlam = 25148;
            static constexpr auto Rules = std::to_array<ClassLock>({
                {"healingtotem", {0, 0, Until::Never}},
                {"midnight", {0, 0, Until::Never}},
                {"nyxq", {0, 0, Until::Never}},
                {"nyxmovement", {0, 0, Until::Never}},
                {"passiveaura", {0, 0, Until::Never}},
                {"stim", {0, 0, Until::Never}},
                {"vampiremovement", {0, 0, Until::Never}},
                {"yagoaciddeploy", {0, 0, Until::Never}},
                {"yagotravel", {0, 0, Until::Never}},
                {"heroicleap", {0, 0, Until::Never}},
                {"scout", {0, 0, Until::Never}},
                {"repulsorfield", {0, 0, Until::Never}},
                {"emitter", {0, 0, Until::Never}},
                {"caspianult", {0, 0, Until::Never}},
                {"druidleap", {0, 0, Until::Never}},
                {"ninjainhand", {0, 0, Until::Never}},
                {"ninjaf", {0, 0, Until::Never}},
                {"rideralt", {0, 0, Until::Never}},
                {"commanderleap", {0, 0, Until::Never}},
                {"bunnydefense", {0, 0, Until::Never}},
                {"owlstealth", {0, 0, Until::Never}},
                {"owlinhand", {0, 0, Until::Never}},
                {"snipermode", {0, 0, Until::Never}},
                {"scope", {0, 0, Until::Never}},
                {"toggleads", {0, 0, Until::Never}},
                {"minigunspinup", {0, 0, Until::Never}},
                {"raumsuck", {0, 0, Until::Never}},
                {"tiberiusleap", {0, 0, Until::Never}},
                {"toggleinhandfiremode", {0, Weapon, Until::Stopped}},
                {"toggleinhandfiremode", {0, 0, Until::Never}},
                {"weightless", {0, Weapon, Until::Stopped}},
                {"weightless", {0, 0, Until::Never}},
                {"lightspeed", {0, Weapon, Until::Stopped}},
                {"lightspeed", {0, 0, Until::Never}},
                {"hustle", {0, Weapon, Until::Stopped}},
                {"hustle", {0, 0, Until::Never}},
                {"vampireult", {0, Weapon, Until::Stopped}},
                {"vampireult", {0, 0, Until::Never}},
                {"togglewithlockout", {0, Weapon, Until::Fired}},
                {"togglewithlockout", {0, 0, Until::Never}},
                {"caspianaltfire", {0, Weapon, Until::Fired}},
                {"caspianaltfire", {0, 0, Until::Never}},
                {"presence", {0, 0, Until::Stopped}},
                {"princessrmb", {0, 0, Until::Stopped}},
                {"princessinhand", {0, 0, Until::Never}},
                {"druidinhand", {IoHeal, 0, Until::Stopped}},
                {"longbowplanted", {0, Weapon, Until::Fired}},
                {"thrust", {0, Weapon, Until::Never}},
                {"firespit", {DrogozThrust, 0, Until::Fired}},
                {"salvo", {0, Movement, Until::Never}},
                {"salvo", {0, 0, Until::Fired}},
                {"recovery", {0, Movement, Until::Never}},
                {"protection", {0, Weapon, Until::Never}},
                {"protection", {TorvaldRecharge, 0, Until::Never}},
                {"recharge", {TorvaldProtection, 0, Until::Never}},
                {"druidrmb", {0, Weapon, Until::Never}},
                {"druidrmb", {0, Movement, Until::Never}},
                {"vampireq", {LillithSwarm, 0, Until::Never}},
                {"omenq", {0, Movement, Until::Never}},
                {"chargefernando", {FernandoShield, 0, Until::Never}},
                {"shieldfernando", {0, Movement, Until::Never}},
                {"shieldfernando", {0, 0, Until::Fired, 0.5f}},
                {"advance", {0, Weapon, Until::Never}},
                {"advance", {RuckusEmitter, 0, Until::Never}},
                {"latch", {0, Weapon, Until::Never}},
                {"latch", {VoraAbilityQ, 0, Until::Never}},
                {"latch", {SevenAbilityQ, 0, Until::Never}},
                {"hexafire", {RuckusEmitter, 0, Until::Fired}},
                {"hexafire", {RuckusRepulsor, 0, Until::Fired}},
                {"shellshield", {MakoaSpin, 0, Until::Fired}},
                {"turtlepower", {MakoaShield, 0, Until::Stopped}},
                {"turtlepower", {0, 0, Until::Fired}},
                {"heathaze", {ShaLinPlanted, 0, Until::Stopped}},
                {"heathaze", {0, 0, Until::Fired}},
                {"vanguardshield", {0, Weapon, Until::Stopped}},
                {"vanguardshield", {0, 0, Until::Fired}},
                {"commanderult", {0, 0, Until::Fired}},
                {"earthenguard", {0, 0, Until::Fired}},
                {"buckwild", {0, 0, Until::Fired}},
                {"faeflight", {0, 0, Until::Fired}},
                {"tyrault", {0, 0, Until::Fired}},
                {"fernandoimmortal", {0, 0, Until::Fired}},
                {"healingpotion", {0, 0, Until::Fired}},
                {"corvusdagger", {0, 0, Until::Fired}},
                {"kineticburst", {0, 0, Until::Fired}},
                {"bunnyheal", {0, 0, Until::Fired}},
                {"ninjaaltinhand", {0, 0, Until::Fired}},
                {"ninjaswap", {0, 0, Until::Fired}},
                {"imaniswap", {0, 0, Until::Fired}},
                {"imanirmb1", {0, 0, Until::ShotGone}},
                {"tigronult", {TiberiusPounce, 0, Until::Fired}},
                {"tigronult", {TiberiusSlam, 0, Until::Fired}},
                {"tiberiuspounce", {0, 0, Until::Stopped, 0.55f}},
                {"tiberiusultslam", {0, 0, Until::Stopped, 0.4f}},
                {"weaponswap", {0, 0, Until::Fired}},
                {"demonteleport", {0, 0, Until::Fired}},
                {"wardersfield", {0, 0, Until::Fired, 0.3f}},
                {"stealth", {0, 0, Until::Fired, 0.5f}},
                {"illusoryrift", {0, 0, Until::Fired, 1.6f}},
                {"imanif", {0, 0, Until::Fired, 0.5f}},
                {"ridermovement", {0, 0, Until::Fired, 0.5f}},
                {"geometrybarriertank", {0, 0, Until::Fired, 0.7f}},
            });
            constexpr std::string_view Prefix = "tgdevice_";
            std::vector<DeviceView::LockRule> rules;
            for (const std::string& each : chain) {
                if (!each.starts_with(Prefix)) continue;
                for (const ClassLock& lock : Rules)
                    if (lock.deviceClass == std::string_view(each).substr(Prefix.size())) rules.push_back(lock.rule);
                if (!rules.empty()) break;
            }
            return rules;
        }

        // TgDevice.ShouldInterruptReloadOnFire: an ability's start does, but not a toggle's or that of the classes that say
        // otherwise.
        bool CutsReload(std::span<const std::string> chain, const DeviceView& view) {
            constexpr int Ability = 11041, Ultimate = 15052;
            constexpr std::string_view Does[] = {"tgdevice_buckwild", "tgdevice_demonstim", "tgdevice_silencebeam"};
            constexpr std::string_view DoesNot[] = {"tgdevice_advance",   "tgdevice_assertdominance", "tgdevice_booster",    "tgdevice_combatslide", "tgdevice_commanderleap", "tgdevice_commanderult", "tgdevice_commanderultfire",     "tgdevice_corrupterspin", "tgdevice_dredgereload",  "tgdevice_druidleap",      "tgdevice_emitter",      "tgdevice_explosivejumps",
                                                    "tgdevice_ghostwalk", "tgdevice_healingtotem",    "tgdevice_heroicleap", "tgdevice_manarift",    "tgdevice_ninjaf",        "tgdevice_owlstealth",   "tgdevice_protection",           "tgdevice_raumsuck",      "tgdevice_repulsorfield", "tgdevice_rocketlauncher", "tgdevice_shadowtravel", "tgdevice_shatterfall",
                                                    "tgdevice_snaketoss", "tgdevice_stealth",         "tgdevice_stim",       "tgdevice_tempest",     "tgdevice_thrust",        "tgdevice_toggle",       "tgdevice_toggleinhandfiremode", "tgdevice_weightless"};
            for (const std::string& each : chain) {
                if (std::ranges::find(Does, each) != std::end(Does)) return true;
                if (std::ranges::find(DoesNot, each) != std::end(DoesNot)) return false;
            }
            return view.inHand || view.kind == Ability || view.kind == Ultimate || view.kind == DeviceView::Movement;
        }

        // The classes whose scripts or pawn (TgPawn.GetCameraZoomOverride) move the camera in another time or to another
        // distance than the usual one, or whose ShouldForce3P goes on after they stop: Vora's spin, Talus's teleport.
        DeviceView::CameraWay CameraWayOf(std::span<const std::string> chain) {
            static constexpr auto Ways = std::to_array<std::pair<std::string_view, DeviceView::CameraWay>>({
                {"tgdevice_corrupterspin", {.past = 0.5f}},
                {"tgdevice_demonteleport", {.out = 0.01f, .past = 0.5f}},
                {"tgdevice_dragonslam", {.back = 0.01f}},
                {"tgdevice_kingbomb", {.back = 0.1f}},
                {"tgdevice_shellspin", {.back = 0.1f, .distance = 1.5f}},
                {"tgdevice_shellshield", {.distance = 1.5f}},
                {"tgdevice_gaebolg", {.out = 0.1f, .back = 0.1f, .distance = 0.5f}},
                {"tgdevice_whirl", {.out = 0.05f}},
                {"tgdevice_shoulderbash", {.out = 0.05f, .back = 0.05f}},
                {"tgdevice_shatterfall", {.out = 0.15f, .distance = 2.2f}},
                {"tgdevice_selfresurrection", {.distance = 1.5f}},
                {"tgdevice_lightspeed", {.distance = 1.5f}},
                {"tgdevice_cyclonestrike", {.distance = 2.2f}},
                {"tgdevice_tempest", {.distance = 2}},
                {"tgdevice_whirlwind2", {.distance = 2}},
            });
            for (const std::string& each : chain)
                if (const auto way = std::ranges::find(Ways, each, [](const auto& known) { return known.first; }); way != Ways.end()) return way->second;
            return {};
        }
    } // namespace

    // TgDevice.m_bForce3PViewWhileFiring and m_bForce3PViewInBuildup, or property 1654 "Force 3P View (0/1)" in an
    // effect group the device puts on its user while in use, as Evie's Ice Block does; m_bForce1PViewWhileFiring wins over
    // both, as in Omen's dash. Eight classes decide in native code (ShouldForce3P). Omen's ultimate is out for 0.5 s from
    // its start, which is all it lasts, and Yagorath's and Zhin's for the whole of it. Drogoz's pawn class keeps the view
    // outside while his ultimate flies and hasn't hit (m_bDragonSlamIsBlocking, m_bDragonSlamHasHit).
    // Scopes follow the scripts that set them: TgDevice_SniperMode zooms Kinessa, whose pawn class then shows the
    // sniper overlay; TgDeviceForm_Scope's EnableZoom narrows Strix's view and shows the owl overlay; a
    // TgDevice_ToggleADS form narrows the view to its m_fDesiredScopeWorld1pFOV with no overlay. Three ultimates put
    // overlays up without a zoom: VII's TgDevice_SevenMaskedFear, Viktor's TgDeviceForm_Barrage and Atlas's own.
    DeviceView ReadViewOfDevice(const Call& call, int deviceId, const std::function<std::optional<float>(const std::string& formClass)>& scriptedFieldOfView) {
        constexpr int FiredPerShot = 10030, PostHitGroup = 10456;
        constexpr std::array<int, 2> HitGroups{264, 10681};
        // The properties named Knockback, Knock Up, Knock Straight Up, Knockback + High Gravity and Knock Straight.
        constexpr std::array<int, 7> Throws{60, 1019, 1435, 1507, 1761, 1961, 2036};
        constexpr int MostMana = 1001, ManaRefill = 1003;
        OpenTables(call);
        DeviceView view;
        view.known = true;
        const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", deviceId);
        if (!device.is_object()) return view;
        std::vector<std::string> chain;
        const auto values = ReadClassDefaults(call, IntOf(device, "FORM_CLASS_RES_ID"), {"m_bforce3pviewwhilefiring", "m_bforce3pviewinbuildup", "m_bforce1pviewwhilefiring", "m_devicetimerbartype", "m_devicetimerbarcountsup", "m_neyeheightadjustmentwhilesliding", "m_busesoutrolockout", "m_foutrolockouttime", "m_bnoautofireposthitdelay", "m_faegisshielddestroyedlockouttime", "m_bconsumepowerpoolonstartfire", "m_balwaysstartcooldown", "m_bcanreloadearly"}, &chain);
        const auto flag = [&values](const char* name) {
            const auto found = values.find(name);
            return found != values.end() && found->second.is_boolean() && found->second.get<bool>();
        };

        view.kind = IntOf(device, "SLOT_USED_VALUE_ID");
        view.inHand = device.value("IN_HAND_DEVICE_FLAG", std::string()) == "y";
        view.lockRules = LockRulesOf(chain);
        view.cutsReload = CutsReload(chain, view);
        const auto early = values.find("m_bcanreloadearly");
        view.reloadsThrough = early != values.end() && !flag("m_bcanreloadearly");
        if (const auto outro = values.find("m_foutrolockouttime"); flag("m_busesoutrolockout") && outro != values.end() && outro->second.is_number()) view.lockPast = outro->second.get<float>();
        view.thirdPerson = flag("m_bforce3pviewwhilefiring") && !flag("m_bforce1pviewwhilefiring");
        view.thirdPersonWhileAiming = flag("m_bforce3pviewinbuildup");
        if (const auto bar = values.find("m_devicetimerbartype"); bar != values.end()) {
            // EDeviceTimerBarType in its declared order.
            constexpr std::string_view Names[] = {"dtbt_none", "dtbt_prehit", "dtbt_posthit", "dtbt_persisttime", "dtbt_refiretime", "dtbt_firehold", "dtbt_custom"};
            std::size_t kind = bar->second.is_number() ? bar->second.get<std::size_t>() : std::size(Names);
            if (bar->second.is_string()) kind = static_cast<std::size_t>(std::find(std::begin(Names), std::end(Names), Lower(bar->second.get<std::string>())) - std::begin(Names));
            if (kind < std::size(Names)) view.timerBar = static_cast<DeviceView::TimerBar>(kind);
            // Scopes and other toggles never start the timer this bar would follow.
            if (view.timerBar == DeviceView::TimerBar::PostHit && flag("m_bnoautofireposthitdelay")) view.timerBar = DeviceView::TimerBar::None;
        }

        const auto inChain = [&chain](std::string_view name) { return std::find(chain.begin(), chain.end(), name) != chain.end(); };
        // Makoa's sets it only as the shield comes up. The others' own code picks the timer (GetTimerBarInfo); Corvus's, which
        // is his dagger's as it lies there, is left out.
        constexpr std::pair<std::string_view, DeviceView::TimerBar> OwnBars[] = {
            {"tgdevice_shellshield", DeviceView::TimerBar::PostHit},
            {"tgdevice_stealth", DeviceView::TimerBar::PostHit},
            {"tgdevice_ninjaf", DeviceView::TimerBar::PostHit},
            {"tgdevice_fraggrenade", DeviceView::TimerBar::PreHit},
            {"tgdevice_hyperbeam", DeviceView::TimerBar::Persist},
            {"tgdevice_recharge", DeviceView::TimerBar::Persist},
            {"tgdevice_midnight", DeviceView::TimerBar::Period},
            {"tgdevice_dimensionallink", DeviceView::TimerBar::Period},
        };
        for (const auto& [name, bar] : OwnBars)
            if (inChain(name)) view.timerBar = bar;
        view.timerBarFills = flag("m_devicetimerbarcountsup");
        constexpr int SetupTime = 2, Cooldown = 4, PreHitDelay = 1016, PostHitDelay = 1017, PersistTime = 150, RefireTime = 53, CustomValue1 = 1049, Range = 5, ClipSize = 426, AmmoPerShot = 1853, AmmoPerSecond = 1854, PreReloadTime = 435, PostReloadTime = 425, ManaCost = 1012;
        // In feet. Terminus's axe is 18; the next shortest weapon reaches 41, and flames such as Fernando's (50) keep to their cone.
        constexpr float LongestReach = 30;
        Json modes = device.value("DATA_SET_DEVICE_MODES", Json::array());
        std::stable_sort(modes.begin(), modes.end(), [](const Json& a, const Json& b) { return IntOf(a, "FIRE_MODE_SEQUENCE") < IntOf(b, "FIRE_MODE_SEQUENCE"); });
        // The abilities whose DeviceCanUsePowerPool lets them ask for mana, which only Imani's weapons do beside them.
        const bool needsMana = inChain("tgdevice_saaticoin") || inChain("tgdevice_saatidecoy") || inChain("tgdevice_blastback");
        int curvesResource = 0, cameraAnim = 0;
        float customValue1 = 0;
        float lastCustomValue1 = 0;
        for (const auto& mode : modes) {
            DeviceView::ModeTimes times;
            float held = 0, cooldown = 0;
            float preReload = 0, postReload = 0;
            DeviceView::ModeAmmo& ammo = view.modeAmmo.emplace_back();
            for (const auto& property : mode.value("DATA_SET_DEVICE_MODE_PROPERTIES", Json::array())) {
                const int id = IntOf(property, "PROP_ID");
                if (float* value = id == ClipSize ? &held : id == Cooldown ? &cooldown : id == AmmoPerShot ? &ammo.perShot : id == PreReloadTime ? &preReload : id == PostReloadTime ? &postReload : nullptr) *value = FloatOf(property, "BASE_VALUE", 0);
                if (id == SetupTime && view.setupTime <= 0) view.setupTime = (std::max)(FloatOf(property, "BASE_VALUE", 0), 0.0f);
                if (id == CustomValue1) lastCustomValue1 = FloatOf(property, "BASE_VALUE", 0);
                if (float* time = id == PreHitDelay ? &times.preHit : id == PersistTime ? &times.persist : id == RefireTime ? &times.refire : nullptr) *time = FloatOf(property, "BASE_VALUE", 0);
            }
            if (preReload + postReload > 0) ammo.reloadFills = preReload / (preReload + postReload);
            if (&mode == &modes.front()) {
                view.sightIn = (std::max)(times.preHit, 0.0f);
                view.deployable = IntOf(mode, "DEPLOYABLE_ID");
                curvesResource = IntOf(mode, "GAMEPLAY_CURVE_RES_ID");
                cameraAnim = IntOf(mode, "CAMERA_ANIM_RES_ID");
                for (const auto& property : mode.value("DATA_SET_DEVICE_MODE_PROPERTIES", Json::array())) {
                    const int id = IntOf(property, "PROP_ID");
                    const float value = FloatOf(property, "BASE_VALUE", 0);
                    if (id == PostHitDelay) view.sightOut = (std::max)(value, 0.0f);
                    if (id == CustomValue1) customValue1 = value;
                    if (id == Range) view.swings = value > 0 && value <= LongestReach;
                    if (id == ClipSize) view.clip = (std::max)(value, 0.0f);
                    if (id == AmmoPerSecond) view.ammoPerSecond = (std::max)(value, 0.0f);
                    if (id == ManaCost && needsMana) view.manaCost = value;
                }
            }
            // Viktor's grenade is held for that long at most, and Ying's period begins with the use and not with its fire.
            if (inChain("tgdevice_fraggrenade")) times.preHit = lastCustomValue1;
            if (inChain("tgdevice_dimensionallink")) times.preHit = 0;
            if (view.timerBar != DeviceView::TimerBar::None) view.modeTimes.push_back(times);
            if (!view.charges && (held > 0 || &mode == &modes.front())) {
                view.charges = view.inHand ? 0 : static_cast<int>(held);
                view.chargeSeconds = cooldown;
            }
            const std::string damage = Lower(ResourceName(call, IntOf(mode, "DAMAGE_CLASS_RES_ID")));
            if (damage.ends_with("tgdamagetype_paladinsexecute")) view.executes = true;
            if (damage.find("tgdamagetype_paladinsexplosive") != std::string::npos || damage.ends_with("tgdamagetype_paladinsice")) view.explodes = true;
        }

        view.eats = inChain("tgdevice_riderult") || inChain("tgdevice_yagorathult");
        view.thirdPersonUntilHit = inChain("tgdevice_dragonslam");
        view.thirdPersonOnceHit = inChain("tgdevice_vanguardult");
        view.eyesForThrow = inChain("tgdevice_azaanult");
        // Terminus's pawn class keeps the view outside as he gets up again.
        if (inChain("tgdevice_omenult") || inChain("tgdevice_selfresurrection")) view.thirdPerson = true;
        view.cameraWay = CameraWayOf(chain);
        // TgPawn.GetCameraZoomOverride takes the camera to a distance of the device's own at once, as in Makoa's shell, whose
        // effect is only the server's.
        if (view.cameraWay.distance != 1) view.thirdPerson = true;
        view.moonlight = inChain("tgdevice_druidrmb");
        view.setsOffShots = inChain("tgdevice_bombkingdetonator");
        view.neverLocked = inChain("tgdevice_imaniswap");
        view.locksItself = inChain("tgdevice_tiberiuspounce") || inChain("tgdevice_tiberiusultslam");
        view.spentAtStart = flag("m_bconsumepowerpoolonstartfire") || flag("m_balwaysstartcooldown");
        view.onlyForward = inChain("tgdevice_hustle");
        // By the classes' own CanDeviceFireNow.
        if (inChain("tgdevice_ironsights") || inChain("tgdevice_churchillads")) view.mostReloadLeft = 0.25f;
        if (inChain("tgdevice_commanderscope")) view.mostReloadLeft = 0.35f;
        if (inChain("tgdevice_snipermode")) view.mostReloadLeft = 0;
        // Their own GetLockoutExtensionTime.
        if (inChain("tgdevice_barrage") || inChain("tgdevice_atlasbarrage")) view.lockPast = customValue1;
        if (inChain("tgdevice_dreadserpent")) view.lockPast += customValue1;
        if (inChain("tgdevice_kinessainhand")) view.scopeChargeSeconds = lastCustomValue1;
        // Vatu's Ambush, Evie's Blink, Ying's Dimensional Link, Talus's teleport punch and the rest that set their user's place.
        constexpr std::string_view Teleports[] = {"tgdevice_shadowteleport", "tgdevice_blink", "tgdevice_dimensionallink", "tgdevice_telepunch", "tgdevice_demonteleport", "tgdevice_markandrecall", "tgdevice_kasumimovement", "tgdevice_kasumiq"};
        view.teleports = std::any_of(std::begin(Teleports), std::end(Teleports), inChain);
        const int formResource = IntOf(device, "DEVICE_FORM_CLASS_RES_ID");
        const std::string formClass = FormClassOf(call, device);
        const auto number = [](const std::map<std::string, Json>& found, const char* name, float otherwise) {
            const auto value = found.find(name);
            return value != found.end() && value->second.is_number() ? value->second.get<float>() : otherwise;
        };
        if (inChain("tgdevice_vanguardshield")) view.manaShield = DeviceView::ManaShield::Khan;
        if (inChain("tgdevice_shieldfernando")) {
            constexpr int CustomValue4 = 1595, CustomValue5 = 1596;
            view.manaShield = DeviceView::ManaShield::Fernando;
            view.brokenSeconds = number(values, "m_faegisshielddestroyedlockouttime", 0);
            for (const auto& mode : modes)
                view.modeMana.push_back({ModeValue(mode, CustomValue5), ModeValue(mode, CustomValue4)});
        }
        if (inChain("tgdevice_shadowult")) view.holdSeconds = customValue1;
        auto& firing = view.whileFiring;
        if (inChain("tgdevice_combatslide") || inChain("tgdevice_princessf")) {
            const float adjustment = number(values, "m_neyeheightadjustmentwhilesliding", 0);
            firing.eyeShift = adjustment != 0 ? adjustment : customValue1;
        }
        // Only these forms switch toggles from their StartFire and StopFire, or loop their camera animation; none has subclasses.
        const std::string ownForm = Lower(formClass);
        if (ownForm == "tgdeviceform_combatslide" || ownForm == "tgdeviceform_demonstim" || ownForm == "tgdeviceform_hustle") {
            const auto formValues = ReadClassDefaults(call, formResource, {"m_bloopwhilefiringcameraanim", "m_ftransitiontime"});
            if (ownForm != "tgdeviceform_hustle") {
                firing.toggles = true;
                firing.toggleSeconds = number(formValues, "m_ftransitiontime", 0);
            }
            const auto loops = formValues.find("m_bloopwhilefiringcameraanim");
            if (loops != formValues.end() && loops->second.is_boolean() && loops->second.get<bool>()) firing.fieldOfView = HeldFieldOfViewOf(call, cameraAnim);
        }
        if (inChain("tgdevice_snipermode")) {
            view.overlay = MovieArt::Art::SniperScope;
        } else if (inChain("tgdevice_scope")) {
            view.overlay = MovieArt::Art::OwlScope;
            if (!formClass.empty()) view.scopeFieldOfView = scriptedFieldOfView(formClass).value_or(0.0f);
        } else if (inChain("tgdevice_toggleads")) {
            const auto ads = ReadClassDefaults(call, formResource, {"m_fdesiredscopeworld1pfov"});
            if (const auto found = ads.find("m_fdesiredscopeworld1pfov"); found != ads.end() && found->second.is_number()) view.scopeFieldOfView = found->second.get<float>();
            view.sightLens = ReadCurveSet(call, curvesResource, "tggameplaycurvesset_scopeweaponfov");
        } else if (inChain("tgdevice_sevenmaskedfear")) {
            // Its DeviceFiring state sets HO_SevenUlt.
            view.overlay = MovieArt::Art::SevenUlt;
        } else if (Lower(formClass) == "tgdeviceform_barrage") {
            // Its Fire sets HO_Binoculars and its StopFire takes it down.
            view.overlay = MovieArt::Art::Binoculars;
        } else if (Lower(formClass) == "tgdeviceform_atlasbarrage") {
            // Likewise HO_AtlasUlt.
            view.overlay = MovieArt::Art::AtlasUlt;
        }
        for (const auto& mode : modes) {
            auto& firedGroups = view.firedGroups.emplace_back();
            for (const auto& entry : mode.value("DATA_SET_DEVICE_MODE_EFFECT_GROUPS", Json::array())) {
                const int type = IntOf(entry, "EFFECT_GROUP_TYPE_VALUE_ID");
                const bool fired = type == FiredPerShot, hits = std::ranges::find(HitGroups, type) != HitGroups.end();
                if (!fired && !hits && type != PostHitGroup && std::ranges::find(UsersGroups, type) == UsersGroups.end()) continue;
                const Json group = RowOf(call, "DATA_SET_EFFECT_GROUPS", "EFFECT_GROUP_ID", IntOf(entry, "EFFECT_GROUP_ID"));
                if (!group.is_object()) continue;
                if ((type == FiringGroup || type == PreHitGroup || type == PostHitGroup) && FloatOf(group, "LIFETIME_SEC", 0) <= 0) view.groupsWhileFiring.push_back({IntOf(group, "EFFECT_GROUP_ID"), type == PostHitGroup, type == PreHitGroup});
                if (type == PostHitGroup) continue;
                if (fired) {
                    if (IntOf(group, "TARGET_FX_ID") && FloatOf(group, "LIFETIME_SEC", 0) <= 0) firedGroups.push_back(IntOf(group, "EFFECT_GROUP_ID"));
                    continue;
                }
                for (const auto& effect : group.value("DATA_SET_EFFECTS", Json::array())) {
                    const int property = IntOf(effect, "PROP_ID");
                    if (hits)
                        view.throws |= std::ranges::find(Throws, property) != Throws.end();
                    else if (property == ForceThirdPerson && FloatOf(effect, "BASE_VALUE", 0) > 0)
                        (type == BuildupGroup ? view.thirdPersonWhileAiming : type == FiringGroup ? view.thirdPersonByEffect : view.thirdPerson) = true;
                    else if (property == ManaRefill || property == MostMana)
                        (property == ManaRefill ? view.manaRefill : view.mostMana) += FloatOf(effect, "BASE_VALUE", 0);
                    else if (property == ManaCost) {
                        view.manaCost = FloatOf(effect, "BASE_VALUE", 0);
                        view.setsCostOf = IntOf(device, "REF_DEVICE_ID");
                    }
                }
            }
        }
        return view;
    }

    // The assembly of the mount device a champion carries in EQP_MOUNT. Every playable champion carries the same horse,
    // whose skins swap it for the rest.
    int MountAssemblyOf(const Call& call, const Json& bot) {
        constexpr int MountSlotValue = 11077, PlainHorse = 11512;
        for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array())) {
            const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID"));
            if (device.is_object() && IntOf(device, "SLOT_USED_VALUE_ID") == MountSlotValue && IntOf(device, ThirdPersonModel)) return IntOf(device, ThirdPersonModel);
        }

        const Json horse = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", PlainHorse);
        return horse.is_object() ? IntOf(horse, ThirdPersonModel) : 0;
    }

    // A field of a struct property as the tool lists it: {"v": [{"name": "X", "elems": [{"v": 1.0}]}, ...]}. 0 when absent.
    float StructField(const std::optional<Json>& value, std::string_view field) {
        if (!value || !value->is_object()) return 0;
        for (const auto& item : value->value("v", Json::array())) {
            if (!item.is_object() || Lower(item.value("name", std::string())) != field) continue;
            const auto& elements = item.value("elems", Json::array());
            if (!elements.empty() && elements[0].is_object() && elements[0].contains("v") && elements[0].at("v").is_number()) return elements[0].at("v").get<float>();
        }
        return 0;
    }

    MeshSockets ReadSockets(const Call& call, const Found& mesh) {
        constexpr float RadiansPerTurnUnit = 6.2831853f / 65536;
        MeshSockets found;
        const Json object = ObjectAt(call, mesh.package, mesh.index);
        const auto sockets = Property(object, "sockets");
        if (!sockets || !sockets->is_object()) return found;
        for (const auto& item : sockets->value("v", Json::array())) {
            const Json* reference = item.is_object() && item.contains("v") && item.at("v").is_object() ? &item.at("v") : nullptr;
            // The tool's references are one above the export index.
            const int index = reference ? reference->value("ref", 0) - 1 : -1;
            if (index < 0) continue;
            const Json entry = ObjectAt(call, mesh.package, index);
            const auto text = [&entry](std::string_view name) {
                const auto value = Property(entry, name);
                return value && value->contains("v") && value->at("v").is_string() ? value->at("v").get<std::string>() : std::string();
            };

            MeshSocket socket{text("bonename")};
            const auto location = Property(entry, "relativelocation"), rotation = Property(entry, "relativerotation");
            socket.offset = {StructField(location, "x"), StructField(location, "y"), StructField(location, "z")};
            // A rotator's X and Z axes, as FRotationMatrix makes them.
            const float pitch = StructField(rotation, "pitch") * RadiansPerTurnUnit, yaw = StructField(rotation, "yaw") * RadiansPerTurnUnit, roll = StructField(rotation, "roll") * RadiansPerTurnUnit;
            const float cp = std::cos(pitch), sp = std::sin(pitch), cy = std::cos(yaw), sy = std::sin(yaw), cr = std::cos(roll), sr = std::sin(roll);
            socket.facing = {cp * cy, cp * sy, sp};
            socket.up = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
            found.emplace(Lower(text("socketname")), std::move(socket));
        }
        return found;
    }

    // The joint a mesh's socket of this name hangs from, empty when it has no such socket.
    std::string SocketJoint(const Call& call, const Found& mesh, const std::string& socket) {
        const auto sockets = ReadSockets(call, mesh);
        const auto found = sockets.find(Lower(socket));
        return found == sockets.end() ? std::string() : found->second.joint;
    }

    // The champion's riding clips for a kind of mount, which sit beside its own clip set and drop its skin from the
    // name: AS_PC_Viktor_Skin00A rides with AS_PC_Viktor_Mount_Horse.
    std::optional<Found> FindRiderSet(const Call& call, const Json& bot, MountKind kind) {
        const Json skeleton = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", IntOf(bot, "CORE_ASM_ID"));
        const Json sets = skeleton.is_object() ? skeleton.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array()) : Json::array();
        const Json own = sets.empty() ? Json() : RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(sets[0], "ANIM_SET_RES_ID"));
        if (!own.is_object()) return std::nullopt;
        const std::string name = TextOf(own, "NAME");
        const std::size_t dot = name.rfind('.');
        std::string set = name.substr(dot + 1);
        if (Lower(set).ends_with("_3p")) set.resize(set.size() - 3);
        if (const std::size_t skin = Lower(set).find("_skin"); skin != std::string::npos) set.resize(skin);
        const char* kindName = kind == MountKind::Horse ? "Horse" : kind == MountKind::Cat ? "Cat" : "Vehicle";
        return FindObject(call, name.substr(0, dot + 1) + set + "_Mount_" + kindName, "AnimSet");
    }

    // The game tells a horse from a cat by the skeleton the mount moves with.
    MountKind KindOfSkeleton(std::string_view root) {
        return Lower(std::string(root)).ends_with("_cat") ? MountKind::Cat : MountKind::Horse;
    }

    std::string RootJointName(const ChampionModel::Body& body) {
        for (const auto& [name, joint] : body.joints)
            if (joint == 0) return name;
        return {};
    }

    std::string RootJointName(const std::vector<std::uint8_t>& file) {
        const Glb::File glb = Glb::Open(file);
        const int node = glb.root.at("skins").at(0).at("joints").at(0).get<int>();
        return glb.root.at("nodes").at(node).value("name", std::string());
    }

    // What a projectile class's defaults say of its flight, by lowercase name. Several modes share a class.

    const Json* MemberOf(const Json& value, std::string_view name) {
        if (!value.is_object() || !value.contains("v") || !value.at("v").is_array()) return nullptr;
        for (const auto& member : value.at("v"))
            if (member.is_object() && member.contains("value") && Lower(member.value("name", std::string())) == name) return &member.at("value");
        return nullptr;
    }

    float NumberOfValue(const Json* value, float otherwise) {
        return value && value->contains("v") && value->at("v").is_number() ? value->at("v").get<float>() : otherwise;
    }

    // A shake's oscillation, with what it leaves out at CameraShake's defaults. Turns come in the engine's units.
    CameraShake ShakeOf(const Json& object) {
        constexpr float DegreesPerUnit = 360.0f / 65536;
        const auto oscillator = [](const Json* value, float unit) {
            Oscillator oscillator;
            if (!value) return oscillator;
            oscillator.amplitude = NumberOfValue(MemberOf(*value, "amplitude"), 0) * unit;
            oscillator.frequency = NumberOfValue(MemberOf(*value, "frequency"), 0);
            const Json* start = MemberOf(*value, "initialoffset");
            oscillator.randomStart = !(start && start->contains("v") && start->at("v").is_string() && Lower(start->at("v").get<std::string>()) == "eoo_offsetzero");
            return oscillator;
        };

        const auto number = [&object](std::string_view name, float otherwise) {
            const auto value = Property(object, name);
            return NumberOfValue(value ? &*value : nullptr, otherwise);
        };

        CameraShake shake;
        shake.duration = number("oscillationduration", 0);
        shake.blendIn = number("oscillationblendintime", shake.blendIn);
        shake.blendOut = number("oscillationblendouttime", shake.blendOut);
        if (const auto rotation = Property(object, "rotoscillation")) {
            shake.pitch = oscillator(MemberOf(*rotation, "pitch"), DegreesPerUnit);
            shake.yaw = oscillator(MemberOf(*rotation, "yaw"), DegreesPerUnit);
            shake.roll = oscillator(MemberOf(*rotation, "roll"), DegreesPerUnit);
        }
        if (const auto view = Property(object, "fovoscillation")) shake.fieldOfView = oscillator(&*view, 1);
        const auto flag = [&object](std::string_view name) {
            const auto value = Property(object, name);
            return value && value->contains("v") && value->at("v").is_boolean() && value->at("v").get<bool>();
        };

        if (const auto hud = flag("bdohudshake") ? Property(object, "hudoscillation") : std::nullopt) {
            shake.hudRight = oscillator(MemberOf(*hud, "x"), 1);
            shake.hudDown = oscillator(MemberOf(*hud, "y"), 1);
        }
        shake.radial = flag("m_bradialshake");
        shake.innerRadius = number("m_fradialshake_innerradius", 0);
        shake.outerRadius = number("m_fradialshake_outerradius", 0);
        shake.falloff = number("m_fradialshake_falloff", 1);
        return shake;
    }

    // TgDamageType's hit shakes, which no damage type changes, TgPawn's of a jump and a landing and TgPawn_Lazarus's, all in
    // TgGame.upk.
    CameraShakes ReadCameraShakesOf(const Call& call) {
        static constexpr const char* Hits[] = {"PC_CommonAssets.CameraShake.CamShake_HitRight", "PC_CommonAssets.CameraShake.CamShake_HitForwardRight", "PC_CommonAssets.CameraShake.CamShake_HitForward",  "PC_CommonAssets.CameraShake.CamShake_HitForwardLeft",
                                               "PC_CommonAssets.CameraShake.CamShake_HitLeft",  "PC_CommonAssets.CameraShake.CamShake_HitBackwardLeft", "PC_CommonAssets.CameraShake.CamShake_HitBackward", "PC_CommonAssets.CameraShake.CamShake_HitBackwardRight"};
        static_assert(std::size(Hits) == std::tuple_size_v<decltype(CameraShakes::hits)>);
        std::set<std::string> opened;
        const auto read = [&](const char* name) {
            const auto found = FindObject(call, name, "TgCameraShake");
            if (!found) return CameraShake{};
            opened.insert(found->package);
            return ShakeOf(ObjectAt(call, found->package, found->index));
        };

        CameraShakes shakes;
        for (std::size_t side = 0; side < shakes.hits.size(); ++side)
            shakes.hits[side] = read(Hits[side]);
        shakes.jump = read("FX_Gen_Camera.CamShake_Jump");
        shakes.land = read("FX_Gen_Camera.CamShake_Land");
        shakes.axeFirstHit = read("GP_Lazarus.InhandShake0");
        shakes.axeHit = read("GP_Lazarus.InhandShake1");
        shakes.shatterfall = read("GP_Lazarus.ShatterShake");
        shakes.ownShatterfall = read("GP_Lazarus.ShatterShakeOwner");
        shakes.revive = read("GP_Lazarus.UltimateShake");
        for (const auto& package : opened)
            call("package.close", {{"path", package}});
        return shakes;
    }

    Axes Normalized(Axes axes) {
        for (auto& axis : axes) {
            const float length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
            if (length > 0)
                for (float& each : axis)
                    each /= length;
        }
        return axes;
    }

    // The engine's bind pose of a skeletal mesh's joints, from its reference skeleton (USkeletalMesh::RefSkeleton after
    // its properties, bounds, materials and origin: 52-byte FMeshBones, parents first), in the export's space, where the
    // engine's (x, y, z) is (x, z, y). Empty when the mesh can't be read that way.
    JointAxes EngineJointAxes(const Found& mesh) {
        constexpr std::size_t BoneBytes = 52, MostBones = 1024;
        JointAxes found;
        try {
            PackageFile file(mesh.package);
            const auto* object = file.At(mesh.index);
            if (!object) return found;
            const auto& package = file.Package();
            GamePackage::Reader reader(object->data);
            reader.Skip(4); // net index
            if (!PackageObjects::ReadProperties(package, reader, [](const PackageObjects::Property&) {})) return found;
            reader.Skip(28);                    // bounds
            reader.Skip(reader.ReadSize() * 4); // materials
            reader.Skip(12 + 12);               // origin, rotation origin
            const std::size_t count = reader.ReadSize();
            if (reader.Failed() || count > MostBones) return found;
            std::vector<Axes> rows(count);
            const std::size_t start = reader.Position();
            for (std::size_t bone = 0; bone < count; ++bone) {
                GamePackage::Reader entry(object->data, start + bone * BoneBytes);
                const std::string name = package.ReadName(entry);
                entry.Skip(4); // flags
                float x = entry.Read<float>(), y = entry.Read<float>(), z = entry.Read<float>(), w = entry.Read<float>();
                entry.Skip(12 + 4); // position, children
                const auto parent = entry.Read<std::int32_t>();
                if (entry.Failed() || name.empty() || parent < 0 || (bone > 0 && static_cast<std::size_t>(parent) >= bone)) return {};
                // FQuatRotationTranslationMatrix's rows: the turned X, Y and Z axes.
                Axes local{{{1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)}, {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)}, {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)}}};
                Axes& global = rows[bone];
                global = local;
                if (bone > 0) {
                    const Axes& above = rows[static_cast<std::size_t>(parent)];
                    for (int axis = 0; axis < 3; ++axis)
                        for (int c = 0; c < 3; ++c)
                            global[axis][c] = local[axis][0] * above[0][c] + local[axis][1] * above[1][c] + local[axis][2] * above[2][c];
                }
                Axes exported{};
                for (int axis = 0; axis < 3; ++axis)
                    exported[axis] = {global[axis][0], global[axis][2], global[axis][1]};
                found[Lower(name)] = Normalized(exported);
            }
        } catch (const std::exception&) {
            return {};
        }
        return found;
    }

    // The exported mesh's bind pose of its joints, from its inverse bind matrices: the columns of a joint's bind matrix,
    // which are the rows of its inverse's turn. Clips exported against this mesh turn each joint the same way.
    JointAxes ExportedJointAxes(const Call& call, const Found& mesh) {
        JointAxes found;
        try {
            auto reply = call("mesh.preview", {{"path", mesh.package}, {"index", mesh.index}, {"lod", 0}, {"textures", false}, {"skin", true}});
            if (!reply.error.empty() || reply.payloads.empty()) return found;
            const Glb::File glb = Glb::Open(std::move(reply.payloads[0]));
            const auto& root = glb.root;
            if (!root.contains("skins") || root.at("skins").empty()) return found;
            const auto& skin = root.at("skins").at(0);
            const auto& joints = skin.at("joints");
            const auto inverse = glb.Accessor(skin.at("inverseBindMatrices").get<int>(), 64);
            for (std::size_t joint = 0; joint < joints.size() && joint < inverse.count; ++joint) {
                float m[16];
                std::memcpy(m, inverse.data + joint * inverse.stride, sizeof(m));
                // Column-major: row r of column c is m[c * 4 + r].
                Axes axes{{{m[0], m[4], m[8]}, {m[1], m[5], m[9]}, {m[2], m[6], m[10]}}};
                found[Lower(root.at("nodes").at(joints[joint].get<std::size_t>()).value("name", std::string()))] = Normalized(axes);
            }
        } catch (const std::exception&) {
            return {};
        }
        return found;
    }

    // A socket's offset and facing are given along its joint's engine axes, which the exporter turns its own way for each
    // joint: Lian's barrel pivot takes the engine's X along its second column, Evie's staff tip the engine's Z. Each is
    // put in terms of the exported joint, as AlongJoint reads a vector: its X along the second column, Y the third, Z
    // against the first. A socket whose joint either side lacks keeps the usual reading.
    void AlignSockets(MeshSockets& sockets, const JointAxes& engine, const JointAxes& exported) {
        const auto align = [](const Axes& from, const Axes& to, const std::array<float, 3>& v) {
            std::array<float, 3> along{};
            for (int c = 0; c < 3; ++c)
                for (int axis = 0; axis < 3; ++axis)
                    along[c] += v[axis] * (from[axis][0] * to[c][0] + from[axis][1] * to[c][1] + from[axis][2] * to[c][2]);
            return std::array<float, 3>{along[1], along[2], -along[0]};
        };

        for (auto& [name, socket] : sockets) {
            const auto from = engine.find(Lower(socket.joint)), to = exported.find(Lower(socket.joint));
            if (from == engine.end() || to == exported.end()) continue;
            socket.offset = align(from->second, to->second, socket.offset);
            socket.facing = align(from->second, to->second, socket.facing);
            socket.up = align(from->second, to->second, socket.up);
        }
    }

    // The view kicks a first-person tree's TgAnimNodeTriggerCameraAnim nodes play as their branch starts, as Omen's reload,
    // by the name of the clip each one's branch plays. A camera animation in another package is left out.

} // namespace MatchLedger::ChampionAssets::Detail
