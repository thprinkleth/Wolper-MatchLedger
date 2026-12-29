#include "Assets/MatchLedgerChampionAssetsInternal.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "Anticheat/DeviceCatalogue.h"
#include "Anticheat/FireModeMetadata.h"

namespace MatchLedger::ChampionAssets::Detail {

    bool OfClass(const ClassValues& values, std::string_view name) {
        const auto chain = values.find(ClassChainKey);
        return chain != values.end() && std::any_of(chain->second.begin(), chain->second.end(), [name](const Json& each) { return each.is_string() && each.get<std::string>() == name; });
    }

    const ClassValues& ProjectileClass(const Call& call, int classResource, ClassCache& classes) {
        if (const auto known = classes.find(classResource); known != classes.end()) return known->second;
        ClassValues values;
        std::vector<std::string> chain;
        try {
            values = ReadClassDefaults(call, classResource,
                                       {"physics",
                                        "bbounce",
                                        "m_busegravityzoverride",
                                        "m_fgravityzoverride",
                                        "m_fbouncegravityzmultiplier",
                                        "m_bneedsfrictionoverride",
                                        "m_ffrictionoverride",
                                        "m_ftossz",
                                        "m_bexplodeontouch",
                                        "m_bexplodeongeometry",
                                        "m_bexplodeonfloor",
                                        "m_bsticktowalls",
                                        "m_fexplodedelay",
                                        "m_nbouncestoexplode",
                                        "m_fbouncedamping",
                                        "m_fpostlandduration",
                                        "m_bexplodeatmaxrange",
                                        "m_beventloadpropsfromfiremode",
                                        "m_busebilinearinterpolationforbouncedamping",
                                        "m_fbouncedampingvertmin",
                                        "m_fbouncedampingvertmax",
                                        "m_fbouncedampinghorizmin",
                                        "m_fbouncedampinghorizmax",
                                        "m_fmaxundampenedzbounce",
                                        "m_collisionsettings",
                                        "m_bchecklosforhit",
                                        "m_fmaxstepupangle",
                                        "m_fscaleincreaseperfoot",
                                        "m_fprojectileelementfanangle",
                                        "m_fspeedtoactivatebouncefx",
                                        "m_bcanspawnonclientfirst",
                                        "m_trackingsettings",
                                        "m_nshadowfxid",
                                        "m_fmaxdecalheight",
                                        "m_eoverlayicon",
                                        "m_fscalemultiplier",
                                        "speed",
                                        "bcollideworld"},
                                       &chain);
            // Viktor's grenade takes its bounce from him (TgProj_FragGrenade.SetCookedInfo).
            if (std::find(chain.begin(), chain.end(), "tgproj_fraggrenade") != chain.end())
                for (auto& [name, value] : ReadDefaultsOfClass(call, "TgPawn_Viktor", {"m_fbouncedampingvertmin", "m_fbouncedampingvertmax", "m_fbouncedampinghorizmin", "m_fbouncedampinghorizmax"}))
                    values.insert_or_assign(name, value);
        } catch (const std::exception&) {
            // A class that can't be read flies straight.
        }

        values.emplace(ClassChainKey, Json(chain));
        return classes.emplace(classResource, std::move(values)).first->second;
    }

    float NumberIn(const ClassValues& values, const char* name, float otherwise) {
        const auto found = values.find(name);
        return found != values.end() && found->second.is_number() ? found->second.get<float>() : otherwise;
    }

    bool FlagIn(const ClassValues& values, const char* name, bool otherwise) {
        const auto found = values.find(name);
        return found != values.end() && found->second.is_boolean() ? found->second.get<bool>() : otherwise;
    }

    // A bool member of a struct default, which the tool gives as the struct's own list of properties.
    bool StructFlagIn(const ClassValues& values, const char* name, std::string_view member) {
        const auto found = values.find(name);
        if (found == values.end() || !found->second.is_array()) return false;
        for (const auto& each : found->second) {
            if (!each.is_object() || Lower(each.value("name", std::string())) != member) continue;
            const Json value = each.value("value", Json());
            return value.is_object() && value.contains("v") && value.at("v").is_boolean() && value.at("v").get<bool>();
        }
        return false;
    }

    // The engine moves a falling projectile by the speed each step ends with, then changes that speed by as much again
    // (AActor::physFalling): it falls, and the air slows it, at twice the rate its class or mode gives.
    constexpr float FallsTwice = 2;
    // WorldInfo.DefaultGravityZ, which the maps leave as it is.
    constexpr float WorldGravity = -750;

    // A falling projectile's upward acceleration, from its class's own GetGravityZ. A class's m_fGravityScale never counts:
    // the player's record of projectile overrides, all at 1, is written over it at each spawn (GetSimProjOverrides).
    float GravityOf(const ClassValues& values, const std::map<int, float>& properties) {
        constexpr int GravityOverride = 1983, FireSpitGravityScale = 1049;
        const auto property = [&properties](int id) {
            const auto found = properties.find(id);
            return found == properties.end() ? std::nullopt : std::optional(found->second);
        };

        if (OfClass(values, "tgproj_atlasrmb")) return property(GravityOverride).value_or(0) * FallsTwice;
        if (OfClass(values, "tgproj_loogie")) return WorldGravity * property(FireSpitGravityScale).value_or(1) * FallsTwice;
        if (!OfClass(values, "tgproj_freegrenade")) return WorldGravity * FallsTwice;
        const bool overrides = FlagIn(values, "m_busegravityzoverride", false) || OfClass(values, "tgproj_churchillward");
        return property(GravityOverride).value_or(overrides ? NumberIn(values, "m_fgravityzoverride", 0) : WorldGravity) * FallsTwice;
    }

    // A mode's LifeSpan, in seconds.
    constexpr int LifeProperty = 7;

    // TgProj_SpeedOverTime sets its speed by its mode's curve each tick, and Strix's flare its gravity and drag.
    std::shared_ptr<const ShotFlight::Changes> ChangesOf(const Call& call, const Json& mode, const ClassValues& values, const std::map<int, float>& properties) {
        const bool paced = OfClass(values, "tgproj_speedovertime"), flare = OfClass(values, "tgproj_flare");
        if (!paced && !flare) return nullptr;
        const auto curve = [&](std::string_view set) { return ReadCurveSet(call, IntOf(mode, "GAMEPLAY_CURVE_RES_ID"), set).value_or(Pellets::Curve{}); };
        ShotFlight::Changes changes;
        if (paced) {
            const auto life = properties.find(LifeProperty);
            if (life == properties.end() || !(life->second > 0)) return nullptr;
            changes.speed = curve("tggameplaycurvesset_projectilespeedovertime");
            changes.lifeSeconds = life->second;
        } else {
            changes.gravity = curve("tggameplaycurvesset_projgravityovertime");
            changes.drag = curve("tggameplaycurvesset_projfrictionovertime");
            for (float& drag : changes.drag.table)
                drag *= FallsTwice;
        }
        return std::make_shared<const ShotFlight::Changes>(std::move(changes));
    }

    // A projectile's flight as its class plays it out on the client. Properties are the mode's, by ID, in the table's units.
    ShotFlight::Ballistics BallisticsOf(const Json& projectile, const ClassValues& values, const std::map<int, float>& properties, float speed) {
        constexpr float UnitsPerTableUnit = 16, FreeGrenadeDamping = 0.25f;
        constexpr int RangeProperty = 5, RadiusProperty = 6, CustomValue5 = 1596;
        const auto property = [&properties](int id) {
            const auto found = properties.find(id);
            return found == properties.end() ? 0.0f : found->second;
        };

        ShotFlight::Ballistics flight;
        flight.speed = speed;
        flight.range = property(RangeProperty) * UnitsPerTableUnit;
        // Below one table unit, a radius is no explosion.
        if (property(RadiusProperty) > 1) flight.radius = property(RadiusProperty) * UnitsPerTableUnit;
        // Hit-and-pass-through projectiles, as Evie's storm, Corvus's daggers and Saati's ultimate, go on through players.
        flight.stopsAtPlayers = FlagIn(values, "m_bexplodeontouch", true) && !StructFlagIn(values, "m_collisionsettings", "bhitandpassthrough");
        flight.explodesAtRange = FlagIn(values, "m_bexplodeatmaxrange", false);
        // Declared by TgProj_IceStorm alone, whose ExplodeOnTarget stops the storm at a wall for the rest of its range's time.
        flight.staysAtWalls = FlagIn(values, "m_bchecklosforhit", false);
        flight.hitsWorld = FlagIn(values, "bcollideworld", true);
        // As TgDevice.CanSpawnOnClientFirst, which lets every grenade whatever its class's flag says.
        flight.serverFirst = !OfClass(values, "tgproj_freegrenade") && (!FlagIn(values, "m_bcanspawnonclientfirst", true) || StructFlagIn(values, "m_trackingsettings", "busestracking"));
        flight.hugsGround = NumberIn(values, "m_fmaxstepupangle", 0) > 0;
        flight.growth = NumberIn(values, "m_fscaleincreaseperfoot", 0) / UnitsPerTableUnit;
        if (flight.hugsGround) {
            constexpr int ShotsPerFire = 287, MostElements = 9;
            flight.elements = std::clamp(static_cast<int>(std::lround(property(ShotsPerFire))), 1, MostElements);
            flight.fanDegrees = NumberIn(values, "m_fprojectileelementfanangle", 0);
        }
        // The poppy bomb that a talent throws (Jolt) turns into nothing and goes off as it lands.
        if (const int deployable = IntOf(projectile, "SPAWN_DEPLOYABLE_ID")) {
            flight.setOffBySlot = OfClass(values, "tgproj_bombkingstickybomb") ? StickyBombSetOffBySlot : OfClass(values, "tgproj_poppybomb") ? PoppyBombSetOffBySlot : std::uint8_t{0};
            if (flight.setOffBySlot) flight.becomes = deployable;
        }
        // Set in TgProj_YagoNeedler.ExplodeOnTarget itself; TgProj_ShadowStickyBomb has it as a default.
        constexpr float QuillSticksFor = 0.7f;
        flight.sticksFor = OfClass(values, "tgproj_yagoneedler") ? QuillSticksFor : NumberIn(values, "m_fexplodedelay", 0);

        const auto physics = values.find("physics");
        const bool falling = physics != values.end() && physics->second.is_string() && Lower(physics->second.get<std::string>()).find("falling") != std::string::npos;
        if (!falling) return flight;
        flight.gravity = GravityOf(values, properties);
        if (OfClass(values, "tgproj_churchillward")) flight.bouncedGravity = WorldGravity * FallsTwice;
        if (FlagIn(values, "m_bneedsfrictionoverride", false)) flight.drag = NumberIn(values, "m_ffrictionoverride", 0) * FallsTwice;
        // Sha Lin's bow gives its arrow a speed and a share of gravity between two of the mode's custom values each, by how far
        // it is drawn (TgDevice_LongbowInhand).
        if (OfClass(values, "tgproj_greatbow")) {
            constexpr int LeastDrawnGravity = 1050, DrawnGravity = 1594, LeastDrawnSpeed = 1595;
            flight.gravity = WorldGravity * property(DrawnGravity) * FallsTwice;
            flight.leastSpeed = property(LeastDrawnSpeed) * UnitsPerTableUnit;
            flight.leastSpeedGravity = WorldGravity * property(LeastDrawnGravity) * FallsTwice;
        }
        const int tableToss = IntOf(projectile, "TOSS_Z");
        flight.tossZ = tableToss ? static_cast<float>(tableToss) : NumberIn(values, "m_ftossz", 0);
        const bool sticks = FlagIn(values, "m_bsticktowalls", false) || TextOf(projectile, "STICK_TO_WALL_FLAG") == "y";
        // Dredge's and Betty's shells take these from the mode, as their classes' LoadFiremodeProp does.
        const bool fromMode = FlagIn(values, "m_beventloadpropsfromfiremode", false);
        const auto setting = [&](int id, const char* name, float otherwise) { return fromMode && properties.contains(id) ? property(id) : NumberIn(values, name, otherwise); };
        if (FlagIn(values, "bbounce", false) && !FlagIn(values, "m_bexplodeongeometry", false) && !sticks) {
            constexpr int WallLeast = 1049, WallMost = 1050, FloorLeast = 1594, FloorMost = 1595, UpLimit = 1057, LandedGravity = 1058;
            const int tableBounces = IntOf(projectile, "MAX_NBR_OF_BOUNCES"), classBounces = static_cast<int>(NumberIn(values, "m_nbouncestoexplode", 0));
            flight.bounces = tableBounces > 0 ? tableBounces : classBounces > 0 ? classBounces : -1;
            // It adds its mode's to its own (PostProjectileInitialize).
            if (OfClass(values, "tgproj_tigronchakram")) flight.bounces += static_cast<int>(std::lround(property(CustomValue5)));
            flight.stopsOnFloors = FlagIn(values, "m_bexplodeonfloor", false);
            flight.landedGravity = setting(LandedGravity, "m_fbouncegravityzmultiplier", 1);
            flight.bounceDamping = NumberIn(values, "m_fbouncedamping", FreeGrenadeDamping);
            // Grenades that set their own damping by angle do it in ApplyBounce, whatever the default flag says.
            flight.wallDamping = {setting(WallLeast, "m_fbouncedampingvertmin", 0), setting(WallMost, "m_fbouncedampingvertmax", 0)};
            flight.floorDamping = {setting(FloorLeast, "m_fbouncedampinghorizmin", 0), setting(FloorMost, "m_fbouncedampinghorizmax", 0)};
            flight.bounceUpLimit = setting(UpLimit, "m_fmaxundampenedzbounce", 0);
        }

        flight.restSeconds = setting(CustomValue5, "m_fpostlandduration", 0);
        // Willo's seedling and Betty's cluster bomb ask their mode instead (GetPostLandDuration).
        constexpr int CustomValue1 = 1049;
        if ((OfClass(values, "tgproj_seedling") || OfClass(values, "tgproj_clustergrenade")) && property(CustomValue1) > 0) flight.restSeconds = property(CustomValue1);
        // Viktor's grenade times itself from its spawn (TgProj_FragGrenade.SetCookedInfo): custom value 2 for a throw
        // that wasn't cooked, shorter toward custom value 3 the longer it was, which isn't recorded.
        constexpr int CustomValue2 = 1050;
        if (OfClass(values, "tgproj_fraggrenade")) flight.fuseSeconds = property(CustomValue2);
        // Betty's own shots live as long as their mode says and go off as that is over.
        if (OfClass(values, "tgproj_bombqueeninhand")) flight.fuseSeconds = property(LifeProperty);
        // Strix's flare shuts down once its mode's persist time is over, from its spawn (TgProj_Flare.StartPulse).
        constexpr int PersistTime = 150;
        if (OfClass(values, "tgproj_flare")) flight.fuseSeconds = property(PersistTime);
        return flight;
    }

    // The display groups whose decals a shot can leave on the map.
    constexpr std::string_view WallGroup = "projectileexplosionhitwall";
    constexpr std::string_view PlainWallGroup = "projectileexplosionhitwall_b";
    constexpr std::string_view FireSpitGroup = "loogie_impact";
    constexpr std::string_view PyromaniaGroup = "imanipyromaniaexplosion";
    constexpr std::string_view ChargedHammerGroup = "azaanprojimpactcharged";
    constexpr std::string_view GenericGroup = "generic1";

    constexpr std::string_view FireLoopGroup = "fireloop";

    // The particle systems an assembly shows, by role, from its effect rows' display groups. Of several rows for one
    // role, the first with a system, as the game's FxGet takes one for a tracer or an impact. The groups it turns on
    // whole (FxActivateGroup: Fire, FireLoop, WhileFiring, AlwaysOn) show every row of the fire mode at once.
    // scriptTracer names a group the device's form script draws itself for each shot, whatever slot its rows name: it is
    // the tracer then. loopGroup is the one its weapon actor loops, FireLoop but for Moji's.

    AssemblyEffects EffectsOfAssembly(const Call& call, int assembly, float scale, std::map<int, std::string>& groupNames, const std::map<int, int>& swaps, int slotValue, std::string_view scriptTracer, std::string_view loopGroup) {
        static const std::map<std::string, Effects::Role, std::less<>> Roles = {{"alwayson", Effects::Role::Flight},
                                                                                {"projectileexplosionhitwall", Effects::Role::Impact},
                                                                                {"projectileexplosionhittarget", Effects::Role::Hit},
                                                                                {"projectilefizzle", Effects::Role::Fizzle},
                                                                                {"projectileexplosioninair", Effects::Role::InAir},
                                                                                // TgProj_HammerSlam's slam where it goes off at its range: Azaan's Reckoning.
                                                                                {"azaan_rmb_rectangle", Effects::Role::InAir},
                                                                                {"projectilebounce", Effects::Role::Bounce},
                                                                                {"projectilelandexplodetimer", Effects::Role::Fuse},
                                                                                {"grumpybombland", Effects::Role::Fuse},
                                                                                {"proponactivate", Effects::Role::Fuse},
                                                                                {"loogie_impact", Effects::Role::Extra},
                                                                                {"loogie_explosion", Effects::Role::Detonated},
                                                                                {"imanipyromaniaexplosion", Effects::Role::TalentBurst},
                                                                                {"azaanprojimpactcharged", Effects::Role::TalentBurst},
                                                                                {"azaanprojectilecharged", Effects::Role::Charged},
                                                                                {"tracerbeam", Effects::Role::Tracer},
                                                                                {"tracer", Effects::Role::Tracer},
                                                                                {"fire", Effects::Role::Muzzle},
                                                                                {"fireloop", Effects::Role::Loop},
                                                                                {"whilefiring", Effects::Role::Loop}};
        static const std::map<std::string, Effects::Role, std::less<>> PlainImpactRoles = {{"projectileexplosionhitwall_b", Effects::Role::Impact}, {"projectileexplosionhittarget_b", Effects::Role::Hit}};
        constexpr std::string_view Lettered = "tracerbeam", Numbered = "firemode";
        constexpr std::array MarkGroups = {WallGroup, PlainWallGroup, FireSpitGroup, PyromaniaGroup, ChargedHammerGroup, GenericGroup};
        AssemblyEffects found;
        const Json row = AssemblyWithEffects(call, assembly);
        if (!row.is_object()) return found;
        const auto nameOf = [&](int resource) -> const std::string& {
            auto known = groupNames.find(resource);
            if (known == groupNames.end()) {
                const Json named = resource ? RowOf(call, "DATA_SET_RESOURCES", "RES_ID", resource) : Json();
                known = groupNames.emplace(resource, named.is_object() ? Lower(TextOf(named, "NAME")) : std::string()).first;
            }
            return known->second;
        };

        const Json listed = row.value("DATA_SET_ASM_MESH_FXS", Json::array());
        std::vector<Json> rows(listed.begin(), listed.end());
        // An ability's own rows come before the ones of no slot, as Presence's impact before the rifle's.
        if (slotValue != WeaponSlotValue) std::stable_partition(rows.begin(), rows.end(), [slotValue](const Json& effect) { return IntOf(effect, "SLOT_VALUE_ID") == slotValue; });
        for (const auto& effect : rows) {
            const std::string& name = nameOf(IntOf(effect, "DISPLAY_GROUP_RES_ID"));
            const bool scripted = !scriptTracer.empty() && name == scriptTracer;
            const bool ultimateFire = name == "fireult";
            if (name == FireLoopGroup && loopGroup != FireLoopGroup) continue;
            const auto role = Roles.find(scripted ? "tracer" : ultimateFire ? "fire" : name == loopGroup ? FireLoopGroup : std::string_view(name));
            const auto plainRole = PlainImpactRoles.find(name);
            const char side = name == "muzzleflash" ? 'c' : name == "muzzleflashleft" ? 'l' : name == "muzzleflashright" ? 'r' : 0;
            const bool lettered = role == Roles.end() && name.size() == Lettered.size() + 1 && name.starts_with(Lettered) && std::isalpha(static_cast<unsigned char>(name.back()));
            const auto numberedAt = [&](std::string_view text) { return text.size() > Numbered.size() + 1 && text.substr(0, text.size() - 1).ends_with(Numbered) && std::isdigit(static_cast<unsigned char>(text.back())); };
            const bool numbered = role == Roles.end() && numberedAt(name);
            const bool ultimateNumbered = role == Roles.end() && name.ends_with("_b") && numberedAt(std::string_view(name).substr(0, name.size() - 2));
            const char number = ultimateNumbered ? name[name.size() - 3] : name.back();
            if (const int slot = IntOf(effect, "SLOT_VALUE_ID"); slot && slot != slotValue) continue;
            const bool generic = name == "generic1";
            const bool known = role != Roles.end() || lettered || numbered || ultimateNumbered || plainRole != PlainImpactRoles.end() || side || generic;
            const bool whole = role != Roles.end() && (role->second == Effects::Role::Muzzle || role->second == Effects::Role::Loop || role->second == Effects::Role::Flight);
            const bool taken = (role != Roles.end() && !whole && found.roles.contains(role->second)) || (plainRole != PlainImpactRoles.end() && found.plainImpacts.contains(plainRole->second)) || (side && found.formFlashes.contains(side)) || (lettered && found.modeTracers.contains(name.back())) || (numbered && found.modeFlashes.contains(number)) ||
                               (ultimateNumbered && found.ultimateFlashes.contains(number)) || (generic && found.generic1);
            if (!known || taken || !IntOf(effect, "FX_ID")) continue;
            const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
            const bool slotted = scripted || IntOf(effect, "SLOT_VALUE_ID") == slotValue;
            if (std::ranges::find(MarkGroups, name) != MarkGroups.end() && !found.marks.contains(name)) found.marks[name] = {DecalRowsOf(call, special), slotted};
            AssemblyEffects::Row read;
            const bool loops = role != Roles.end() && role->second == Effects::Role::Loop;
            // A projectile's scale sizes what hangs on it. What it leaves where it hits or ends is placed on its own
            // (UTgSpecialFx::SpawnEmitter).
            const bool hangs = role != Roles.end() && (role->second == Effects::Role::Flight || role->second == Effects::Role::Bounce || role->second == Effects::Role::Fuse || role->second == Effects::Role::Charged);
            for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                const Json resource = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(system, "PSC_TEMPLATE_RES_ID"));
                const std::string systemName = resource.is_object() ? TextOf(resource, "NAME") : std::string();
                if (systemName.empty() || Lower(systemName) == "none") continue;
                const bool camera = Lower(nameOf(IntOf(system, "FX_DISPLAY_GROUP_RES_ID"))).find("camera") != std::string::npos || Lower(systemName).find("_cam") != std::string::npos;
                (loops && camera ? read.screen : read.systems).push_back({Effects::Intern(systemName), FloatOf(system, "SCALE", 1) * (hangs ? scale : 1)});
            }
            if (read.systems.empty() && read.screen.empty()) continue;
            read.socket = nameOf(IntOf(effect, "SOCKET_RES_ID"));
            if (const auto mode = effect.find("DISPLAY_MODE"); mode != effect.end() && mode->is_number()) read.mode = mode->get<int>();
            read.slotted = slotted;
            read.flies = !scripted && name == "tracer";
            if (ultimateFire)
                found.ultimateFire.push_back(std::move(read));
            else if (whole) {
                found.whole[role->second].push_back(read);
                found.roles.try_emplace(role->second, std::move(read));
            } else if (lettered)
                found.modeTracers.emplace(name.back(), std::move(read));
            else if (numbered)
                found.modeFlashes.emplace(number, std::move(read));
            else if (ultimateNumbered)
                found.ultimateFlashes.emplace(number, std::move(read));
            else if (plainRole != PlainImpactRoles.end())
                found.plainImpacts.emplace(plainRole->second, std::move(read));
            else if (side)
                found.formFlashes.emplace(side, std::move(read));
            else if (generic)
                found.generic1 = std::move(read);
            else
                found.roles.emplace(role->second, std::move(read));
        }

        // Where an ability names rows of its own, the borrowed weapon's rows of no slot stay the weapon's.
        if (slotValue != WeaponSlotValue)
            for (auto& [role, rows] : found.whole)
                if (std::any_of(rows.begin(), rows.end(), [](const AssemblyEffects::Row& row) { return row.slotted; })) std::erase_if(rows, [](const AssemblyEffects::Row& row) { return !row.slotted; });
        return found;
    }

    // What a mode shows: a projectile's own effects around it and where it stops, and the weapon's at its muzzle, or for an
    // instant mode the weapon's tracer, muzzle and impacts. Without a plain tracer, the mode at this index in the device's
    // order takes the tracer of that letter (the first mode A), else the first lettered one, as Kinessa's script picks them.
    // Her script also names the first-person model's muzzle flash by the mode's number, and leaves the third-person
    // one's as the plain group, so numbered flashes count for the first-person model alone.
    struct ModeLook {
        std::shared_ptr<const Effects::ShotEffects> effects;
        ShotSockets sockets;
        std::vector<SocketRow> moreRows;
        bool tracerFlies = false; // Its tracer is the Tracer group's (AssemblyEffects::Row::flies).
    };

    // What a projectile's class changes about the rows it shows: its _B hit and wall rows in place of the others, and
    // Generic1 as it flies. A class with extra colliders lays Generic1's decal beside its wall row's
    // (TgProj_ExtraColliders.PlayHitWallExplosionFX). A bomb its owner sets off (Ballistics::setOffBySlot) shows nothing where
    // it lands, and Generic1, or without one its wall row, as it goes off. One that sticks (Ballistics::sticksFor) shows its
    // burst on a player wherever it goes off, at its range too (TgProj_ShadowStickyBomb's and TgProj_YagoNeedler's
    // PlayHitTargetFX), and Vatu's leaves a prop of this assembly where it sticks. Tiberius's blade called back shows no wall
    // row where he catches it (TgProj_TigronHeavyBlade.PlayHitWallExplosionFX).
    struct ProjectileRows {
        bool plainImpacts = false, genericFlies = false;
        bool genericMarks = false;
        bool setOff = false;
        bool sticks = false;
        bool calledBack = false;
        int stuckAssembly = 0;
        // Of its explosion, in table units, 0 for none.
        float radius = 0;
        std::vector<Effects::Placed> shadow; // ATgProj_Simulated::SpawnShadowDecal's.
    };

    // How a shot's decal is laid (Effects::ShotMark).
    struct Laying {
        float turnedBy = 180;
        float sizedAt = 0;
    };

    // What a weapon's form or its actor picks in place of the usual groups.
    struct Regrouped {
        char tracer = 0;           // The tracer group of this letter, 0 for the usual one.
        bool flashes = true;       // Its Fire group for then has no flash.
        bool ownFlashes = true;    // The same for the first-person model alone.
        bool ultimateFire = false; // FireUlt for Fire.
        // Kinessa's in her ultimate (TgDeviceForm_KinessaInhand): the tracer two letters on (C, D), the numbered flash's _B and
        // the _B impacts.
        bool headhunter = false;
    };

    ModeLook LookOfMode(const AssemblyEffects& weapon, const AssemblyEffects& projectile, bool flies, std::size_t modeIndex, bool firstPerson, ProjectileRows classRows, Laying weaponMarks, Regrouped by) {
        ModeLook look;
        auto effects = std::make_shared<Effects::ShotEffects>();
        // A projectile hands the radius of its explosion to what it shows where it hits, and to a bomb's burst, but not to its
        // burst in the air (TgProjectile.PlayHitTargetFX, PlayHitWallExplosionFX and GetExplosionFXParams).
        const auto sized = [&classRows](std::vector<Effects::Placed> systems) {
            if (!(classRows.radius > 0)) return systems;
            const auto area = AreaParameters(classRows.radius);
            for (Effects::Placed& placed : systems)
                placed.system = Effects::WithParameters(placed.system, area);
            return systems;
        };
        const auto take = [&](const AssemblyEffects& from, Effects::Role role) -> const AssemblyEffects::Row* {
            const bool impact = role == Effects::Role::Impact || role == Effects::Role::Hit;
            const bool plain = impact && ((classRows.plainImpacts && &from == &projectile) || (by.headhunter && &from == &weapon && from.plainImpacts.contains(role)));
            const auto& rows = plain ? from.plainImpacts : from.roles;
            const auto found = rows.find(role);
            if (found == rows.end()) return nullptr;
            // Terminus's axe throws sparks off a wall on its second swing alone (TgWeaponMeshActor_LazarusInhand).
            if (impact && &from == &weapon && found->second.mode >= 0 && found->second.mode != static_cast<int>(modeIndex)) return nullptr;
            effects->roles[static_cast<std::size_t>(role)] = impact || role == Effects::Role::TalentBurst ? sized(found->second.systems) : found->second.systems;
            return &found->second;
        };

        // Every row the game turns on with the role's group for the mode: the first gives the role its socket, the rest
        // play there too, or on their own sockets of the held model. A projectile shows its own with mode 0.
        const auto takeWhole = [&](const AssemblyEffects& from, Effects::Role role, int mode) -> const AssemblyEffects::Row* {
            const auto found = from.whole.find(role);
            if (found == from.whole.end()) return nullptr;
            const AssemblyEffects::Row* first = nullptr;
            auto& systems = effects->roles[static_cast<std::size_t>(role)];
            auto& screen = effects->roles[static_cast<std::size_t>(Effects::Role::Screen)];
            const bool ofUltimate = role == Effects::Role::Muzzle && by.ultimateFire && !from.ultimateFire.empty();
            for (const auto& row : ofUltimate ? from.ultimateFire : found->second) {
                if (row.mode >= 0 && row.mode != mode) continue;
                if (!first) first = &row;
                screen.insert(screen.end(), row.screen.begin(), row.screen.end());
                if (row.socket == first->socket || role == Effects::Role::Flight)
                    systems.insert(systems.end(), row.systems.begin(), row.systems.end());
                else if (!row.systems.empty())
                    look.moreRows.push_back({role, row.systems, row.socket});
            }
            return first;
        };

        const int mode = static_cast<int>(modeIndex);
        const AssemblyEffects::Row* muzzle = by.flashes && (by.ownFlashes || !firstPerson) ? takeWhole(weapon, Effects::Role::Muzzle, mode) : nullptr;
        const auto place = static_cast<char>((std::min)(modeIndex, std::size_t{8}));
        const auto& numberedFlashes = by.headhunter ? weapon.ultimateFlashes : weapon.modeFlashes;
        if (const auto numbered = numberedFlashes.find(static_cast<char>('1' + place)); !muzzle && firstPerson && numbered != numberedFlashes.end()) {
            muzzle = &numbered->second;
            effects->roles[static_cast<std::size_t>(Effects::Role::Muzzle)] = muzzle->systems;
        }

        // A form that flashes its own group on every shot; two guns flash a side a shot, as their sockets take turns.
        if (!muzzle && !weapon.formFlashes.empty()) {
            muzzle = &weapon.formFlashes.begin()->second;
            effects->roles[static_cast<std::size_t>(Effects::Role::Muzzle)] = muzzle->systems;
        }

        const AssemblyEffects::Row* tracer = nullptr;
        for (const auto role : {Effects::Role::Flight, Effects::Role::Impact, Effects::Role::Hit, Effects::Role::Fizzle, Effects::Role::InAir, Effects::Role::Bounce, Effects::Role::Fuse, Effects::Role::Extra, Effects::Role::Detonated, Effects::Role::TalentBurst, Effects::Role::Charged, Effects::Role::Tracer}) {
            const bool projectileOnly = role != Effects::Role::Impact && role != Effects::Role::Hit && role != Effects::Role::Fizzle && role != Effects::Role::Tracer;
            if (projectileOnly && !flies) continue;
            if (role == Effects::Role::Tracer && flies) continue;
            const auto* taken = role == Effects::Role::Flight ? takeWhole(projectile, role, 0) : take(flies ? projectile : weapon, role);
            if (role == Effects::Role::Tracer) tracer = taken;
            if (role == Effects::Role::Flight && !taken && classRows.genericFlies && projectile.generic1) effects->roles[static_cast<std::size_t>(role)] = projectile.generic1->systems;
        }
        if (classRows.setOff) {
            auto& landing = effects->roles[static_cast<std::size_t>(Effects::Role::Impact)];
            effects->roles[static_cast<std::size_t>(Effects::Role::Detonated)] = projectile.generic1 ? sized(projectile.generic1->systems) : landing;
            effects->roles[static_cast<std::size_t>(Effects::Role::Hit)].clear();
            landing.clear();
        } else if (flies && !classRows.genericFlies && projectile.generic1) {
            effects->roles[static_cast<std::size_t>(Effects::Role::Blast)] = projectile.generic1->systems;
        }
        if (classRows.sticks) {
            const auto& burst = effects->roles[static_cast<std::size_t>(Effects::Role::Hit)];
            auto& atRange = effects->roles[static_cast<std::size_t>(Effects::Role::InAir)];
            effects->roles[static_cast<std::size_t>(Effects::Role::Impact)] = burst;
            atRange.insert(atRange.end(), burst.begin(), burst.end());
        }
        if (!flies && (!tracer || by.tracer) && !weapon.modeTracers.empty()) {
            const auto letter = weapon.modeTracers.find(by.tracer ? by.tracer : static_cast<char>((by.headhunter ? 'c' : 'a') + (std::min)(modeIndex, std::size_t{23})));
            tracer = letter != weapon.modeTracers.end() ? &letter->second : &weapon.modeTracers.begin()->second;
            effects->roles[static_cast<std::size_t>(Effects::Role::Tracer)] = tracer->systems;
        }
        if (const AssemblyEffects::Row* loop = takeWhole(weapon, Effects::Role::Loop, mode)) look.sockets.loop = loop->socket;
        if (muzzle) look.sockets.muzzle = muzzle->socket;
        if (tracer) look.sockets.tracer = tracer->socket;
        look.tracerFlies = tracer && tracer->flies;
        // A weapon with only one of the two rows starts both at that one's socket.
        if (look.sockets.tracer.empty()) look.sockets.tracer = look.sockets.muzzle;
        if (look.sockets.muzzle.empty()) look.sockets.muzzle = look.sockets.tracer;

        const auto takeMarks = [&](const AssemblyEffects& from, std::string_view group, Effects::Role role, Laying laid) {
            const auto row = from.marks.find(group);
            if (row == from.marks.end()) return;
            for (const Effects::Decal& decal : row->second.decals)
                if (decal.lifetime > 0) effects->marks.push_back({role, {Effects::InternDecal(decal), 1}, decal.lifetime, laid.turnedBy, laid.sizedAt});
        };
        if (flies) {
            constexpr Laying AnyWay{};
            constexpr Laying AlongTheWay{5};
            takeMarks(projectile, classRows.plainImpacts ? PlainWallGroup : WallGroup, classRows.setOff ? Effects::Role::Detonated : Effects::Role::Impact, AnyWay);
            takeMarks(projectile, FireSpitGroup, Effects::Role::Extra, AnyWay);
            for (const auto group : {PyromaniaGroup, ChargedHammerGroup})
                takeMarks(projectile, group, Effects::Role::TalentBurst, AnyWay);
            if (classRows.genericMarks) takeMarks(projectile, GenericGroup, Effects::Role::Impact, AlongTheWay);
            if (classRows.setOff) takeMarks(projectile, GenericGroup, Effects::Role::Detonated, AnyWay);
            effects->roles[static_cast<std::size_t>(Effects::Role::Shadow)] = std::move(classRows.shadow);
            if (classRows.calledBack) {
                effects->roles[static_cast<std::size_t>(Effects::Role::Impact)].clear();
                effects->marks.clear();
            }
        } else {
            takeMarks(weapon, by.headhunter ? PlainWallGroup : WallGroup, Effects::Role::Impact, weaponMarks);
        }

        const bool shows = !effects->marks.empty() || std::ranges::any_of(effects->roles, [](const auto& systems) { return !systems.empty(); });
        if (shows) look.effects = std::move(effects);
        return look;
    }

    // What a device form class's defaults say of its shots, kept with the projectile classes' values: the chain it
    // stretches and the socket that runs from, and the sockets a two-handed weapon fires from in turn.
    const ClassValues& FormValues(const Call& call, int formClass, ClassCache& classes) {
        auto known = classes.find(formClass);
        if (known == classes.end()) {
            ClassValues values;
            try {
                if (formClass) values = ReadClassDefaults(call, formClass, {"m_nchainmeshid", "m_chainsocket", "c_nmsocketleft", "c_nmsocketright"});
            } catch (const std::exception&) {
                // Drawn without a chain, from the weapon's one socket.
            }
            known = classes.emplace(formClass, std::move(values)).first;
        }
        return known->second;
    }

    std::string NameIn(const ClassValues& values, const char* name) {
        const auto found = values.find(name);
        const std::string text = found != values.end() && found->second.is_string() ? Lower(found->second.get<std::string>()) : std::string();
        return text == "none" ? std::string() : text;
    }

    // A vector default, which the tool gives as its members by name.
    std::optional<std::array<float, 3>> VectorIn(const ClassValues& values, const char* name) {
        const auto found = values.find(name);
        if (found == values.end() || !found->second.is_array()) return std::nullopt;
        std::array<float, 3> vector{};
        int read = 0;
        for (const auto& member : found->second) {
            if (!member.is_object()) continue;
            const std::string axis = Lower(member.value("name", std::string()));
            const Json elements = member.value("elems", Json::array());
            const Json* value = !elements.empty() && elements[0].is_object() && elements[0].contains("v") ? &elements[0].at("v") : nullptr;
            if (axis.size() != 1 || axis[0] < 'x' || axis[0] > 'z' || !value || !value->is_number()) continue;
            vector[static_cast<std::size_t>(axis[0] - 'x')] = value->get<float>();
            ++read;
        }
        return read == 3 ? std::optional(vector) : std::nullopt;
    }

    float ProjectileScale(const Json& projectile, const ClassValues& projectileClass) {
        return FloatOf(projectile, "DRAW_SCALE", 1) * NumberIn(projectileClass, "m_fscalemultiplier", 1);
    }

    // What a device's own class says of where its shots start: TgDevice.m_vProjectileSpawnOffset, the second hand's
    // for a class that fires each in turn (TgDevice_DualWield.FireAmmunition), and whether its weapon actor draws a
    // tracer from every socket at once (m_nNumTracersPerShot, Koga's two guns) and keeps its loop's beam on whoever was hit.
    // And how that actor lays the decal of an instant shot: the gashes of Terminus's axe lie the way it swung, and Ash's
    // burst scars a wall that way too, the wider the further off it is (their weapon actors' PlayInstantHitImpactEffects).
    struct DeviceStart {
        std::optional<std::array<float, 3>> launch, otherLaunch;
        bool bothAtOnce = false;
        bool loopStaysOnHit = false;
        // Moji's (TgWeaponMeshActor_RiderInhand) loops FireLoopB for her own eyes and FireAimedAlt for everyone else's, turned
        // to where she looks. FireLoop and FireAimed are for the Moji from before her rework.
        bool spraysAimed = false;
        Laying marks;
    };

    DeviceStart ReadDeviceStart(const Call& call, int deviceClass) {
        DeviceStart start;
        std::vector<std::string> chain;
        const ClassValues values = ReadClassDefaults(call, deviceClass, {"m_vprojectilespawnoffset", "m_vprojectilespawnoffset2", "m_weaponmeshactorclass"}, &chain);
        start.launch = VectorIn(values, "m_vprojectilespawnoffset");
        // TgDevice sets none, so a class whose chain sets none fires from the eyes.
        if (!start.launch && std::find(chain.begin(), chain.end(), "tgdevice") != chain.end()) start.launch = std::array<float, 3>{};
        if (std::find(chain.begin(), chain.end(), "tgdevice_dualwield") != chain.end()) start.otherLaunch = VectorIn(values, "m_vprojectilespawnoffset2");
        const auto actor = values.find("m_weaponmeshactorclass");
        const std::string path = actor != values.end() && actor->second.is_object() ? actor->second.value("path", std::string()) : std::string();
        if (path.empty() || Lower(path) == "none") return start;
        const std::string actorClass = path.substr(path.rfind('.') + 1);
        start.loopStaysOnHit = Lower(actorClass) == "tgweaponmeshactor_orb" || Lower(actorClass) == "tgweaponmeshactor_yinginhand";
        start.spraysAimed = Lower(actorClass) == "tgweaponmeshactor_riderinhand";
        try {
            std::vector<std::string> actorChain;
            const ClassValues ofActor = ReadDefaultsOfClass(call, actorClass, {"m_nnumtracerspershot"}, &actorChain);
            start.bothAtOnce = NumberIn(ofActor, "m_nnumtracerspershot", 1) > 1;
            const auto actorIs = [&actorChain](std::string_view name) { return std::ranges::find(actorChain, name) != actorChain.end(); };
            constexpr float BurstReach = 40 * 16;
            if (actorIs("tgweaponmeshactor_flakinhand")) start.marks = {0, BurstReach};
            if (actorIs("tgweaponmeshactor_lazarusinhand")) start.marks = {0};
        } catch (const std::exception&) {
            // One tracer a shot, as every other weapon.
        }
        return start;
    }

    // A device whose burst one flash of its fire stands for: its burst modifier's shot count, where that plays the fire on the
    // first shot only, fanned about the vertical by TgDevice_Kunai's m_fBurstSpreadHalfAngleDeg. One projectile otherwise.
    ShotFlight::Burst ReadBurst(const Call& call, int deviceClass) {
        constexpr int MostInBurst = 16;
        const ClassValues device = ReadClassDefaults(call, deviceClass, {"m_fburstspreadhalfangledeg", "m_burstmod"});
        if (!device.contains("m_burstmod")) return {};
        const ClassValues burst = ReadSubobjectDefaults(call, deviceClass, "m_burstmod", {"m_nbursttotalshots", "m_bplayfireonfirstshotonly"});
        if (!FlagIn(burst, "m_bplayfireonfirstshotonly", false)) return {};
        return {std::clamp(static_cast<int>(NumberIn(burst, "m_nbursttotalshots", 1)), 1, MostInBurst), NumberIn(device, "m_fburstspreadhalfangledeg", 0)};
    }

    // The talents that take all of its radius, in table units, off a weapon's explosion.
    std::vector<int> BlastlessTalents(const Call& call, int deviceId, float radius) {
        constexpr int RadiusProperty = 6, Subtract = 70;
        std::vector<int> talents;
        for (const Json& device : RowsWith(call, "DATA_SET_DEVICES", "REF_DEVICE_ID", deviceId))
            for (const auto& mode : device.value("DATA_SET_DEVICE_MODES", Json::array()))
                for (const auto& link : mode.value("DATA_SET_DEVICE_MODE_EFFECT_GROUPS", Json::array())) {
                    const Json group = RowOf(call, "DATA_SET_EFFECT_GROUPS", "EFFECT_GROUP_ID", IntOf(link, "EFFECT_GROUP_ID"));
                    for (const auto& effect : group.is_object() ? group.value("DATA_SET_EFFECTS", Json::array()) : Json::array())
                        if (IntOf(effect, "PROP_ID") == RadiusProperty && IntOf(effect, "CALC_METHOD_VALUE_ID") == Subtract && FloatOf(effect, "BASE_VALUE") >= radius) talents.push_back(IntOf(device, "DEVICE_ID"));
                }
        return talents;
    }

    // A champion's held weapon, and the slot value its list gives a device of theirs.

    bool AssemblyNamesSlot(const Call& call, int assembly, int slotValue) {
        const Json row = AssemblyWithEffects(call, assembly);
        if (!row.is_object()) return false;
        const Json rows = row.value("DATA_SET_ASM_MESH_FXS", Json::array());
        return std::any_of(rows.begin(), rows.end(), [slotValue](const Json& effect) { return IntOf(effect, "SLOT_VALUE_ID") == slotValue; });
    }

    namespace {
        // In the order fire events count them.
        Json FireModesOf(const Json& device) {
            Json modes = device.value("DATA_SET_DEVICE_MODES", Json::array());
            std::stable_sort(modes.begin(), modes.end(), [](const Json& a, const Json& b) { return IntOf(a, "FIRE_MODE_SEQUENCE") < IntOf(b, "FIRE_MODE_SEQUENCE"); });
            return modes;
        }
    } // namespace

    FireMode FindFireMode(const Call& call, int id) {
        OpenTables(call);
        const auto rows = RowsWith(call, "DATA_SET_DEVICE_MODES", "DEVICE_MODE_ID", id);
        const Json device = rows.empty() ? Json() : RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(rows.front(), "DEVICE_ID"));
        if (!device.is_object()) return {};
        const Json modes = FireModesOf(device);
        const auto mode = std::find_if(modes.begin(), modes.end(), [id](const Json& each) { return IntOf(each, "DEVICE_MODE_ID") == id; });
        FireMode found{true, IntOf(device, "DEVICE_ID"), static_cast<int>(mode - modes.begin())};
        const Json projectile = RowOf(call, "DATA_SET_PROJECTILES", "DEVICE_PROJECTILE_ID", IntOf(rows.front(), "DEVICE_PROJECTILE_ID"));
        const bool sendsSpeed = projectile.is_object() && Lower(ResourceName(call, IntOf(projectile, "CLASS_RES_ID"))).ends_with("tgproj_greatbow");
        constexpr int RadiusProperty = 6;
        constexpr float UnitsPerTableUnit = 16;
        if (!sendsSpeed) found.radius = ModeValue(*mode, RadiusProperty) * UnitsPerTableUnit;
        return found;
    }

    // One style for each of a weapon's fire modes, in the order fire events count them. Nothing
    // here knows a champion, so that a weapon nobody has looked at works the same. The shooter's skins swap effects and
    // the models of projectiles.
    std::vector<ShotStyle> ReadFireModes(const Call& call, int deviceId, ClassCache& classes, const Look& skins, const std::function<Owner()>& ownerOf, int projectileOverride, float radiusOverride) {
        constexpr int RangeProperty = 5, AccuracyProperty = 10, SpeedProperty = 46, FullDamageRangeProperty = 153, ShotsPerFire = 287, ClipProperty = 426, ProjectileType = 1;
        // Custom Value 1, which Vatu's Kunai row notes is the time between the shots of its burst.
        constexpr int BurstShotsApart = 1049;
        constexpr int OnHit = 264, OnSelf = 214, OnFriend = 884, OnSelfOrFriend = 10184;
        constexpr float UnitsPerTableUnit = 16;
        // In the table's units. Every melee mode reaches this far at most, and the shortest ranged one, Grohk's, 120.
        constexpr float LongestMelee = 100;
        OpenTables(call);
        const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", deviceId);
        if (!device.is_object()) return {};
        const Json modes = FireModesOf(device);
        // A device with no model of its own shows on its owner's weapon: by the rows named for its slot, or for a
        // support device the weapon names none for, by the weapon's own, as the game draws Lian's Grace shot.
        const Owner owner = !IntOf(device, ThirdPersonModel) && !IntOf(device, FirstPersonModel) && ownerOf ? ownerOf() : Owner{};
        const bool borrows = owner.weapon.is_object();
        const Json& shownOn = borrows ? owner.weapon : device;
        const int shownModel = WornAssembly(call, IntOf(shownOn, ThirdPersonModel), skins);
        const int ownModel = WornAssembly(call, IntOf(shownOn, FirstPersonModel), skins);
        int slotValue = WeaponSlotValue;
        if (borrows) {
            const bool ability = std::find(AbilitySlotValues.begin(), AbilitySlotValues.end(), owner.slotValue) != AbilitySlotValues.end();
            const bool named = AssemblyNamesSlot(call, shownModel, owner.slotValue) || AssemblyNamesSlot(call, ownModel, owner.slotValue);
            if (ability || named) slotValue = owner.slotValue;
        }

        // TgDeviceForm.Fire draws an instant shot's tracer and impacts for the weapon's slot alone, unless the form asks for them
        // (m_bUseImpactFXOverride), and then only from rows named for the shot's slot: an ability's shot shows none of the weapon's.
        bool slottedHitsOnly = slotValue != WeaponSlotValue;
        try {
            if (slottedHitsOnly) slottedHitsOnly = !FlagIn(ReadClassDefaults(call, IntOf(device, "DEVICE_FORM_CLASS_RES_ID"), {"m_buseimpactfxoverride"}), "m_buseimpactfxoverride", false);
        } catch (const std::exception&) {
            slottedHitsOnly = false;
        }
        const auto withSlottedHits = [](AssemblyEffects effects) {
            for (const auto role : {Effects::Role::Tracer, Effects::Role::Impact, Effects::Role::Hit, Effects::Role::Fizzle})
                if (const auto row = effects.roles.find(role); row != effects.roles.end() && !row->second.slotted) effects.roles.erase(row);
            std::erase_if(effects.modeTracers, [](const auto& each) { return !each.second.slotted; });
            std::erase_if(effects.plainImpacts, [](const auto& each) { return !each.second.slotted; });
            std::erase_if(effects.marks, [](const auto& each) { return !each.second.slotted; });
            return effects;
        };

        std::map<int, std::string> groupNames;
        std::map<int, AssemblyEffects> projectileEffects;
        std::optional<AssemblyEffects> weaponEffects, ownWeaponEffects;
        const auto swaps = SkinEffectSwaps(call, skins);
        const auto wornProjectile = [&](const Json& projectile) { return WornAssembly(call, IntOf(projectile, "ASM_ID"), skins); };
        const Json formRow = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(device, "DEVICE_FORM_CLASS_RES_ID"));
        const std::string formName = formRow.is_object() ? Lower(TextOf(formRow, "NAME")) : std::string();
        // What is swapped while an ability runs, by its place in ChampionMoves::AbilityChains.
        std::vector<std::pair<std::size_t, Regrouped>> swapped;
        constexpr std::size_t AlternateFire = 0, FirstAbility = 1, Ultimate = 3;
        // TgDeviceForm_TyraUlt.StartFire.
        if (formName.ends_with("tgdeviceform_tyrainhand")) swapped = {{Ultimate, {.ultimateFire = true}}};
        // TgWeaponMeshActor_ADS: FireADS, where Octavia's rifle has a sound alone and every other weapon its usual flash.
        if (formName.ends_with("tgdeviceform_commanderinhand")) swapped = {{AlternateFire, {.ownFlashes = false}}};
        if (formName.ends_with("tgdeviceform_kinessainhand")) swapped = {{Ultimate, {.headhunter = true}}};
        // TgDeviceForm_DemonStim: Talus's Overcharge.
        if (formName.ends_with("tgdeviceform_demoninhand")) swapped = {{FirstAbility, {.tracer = 'b', .flashes = false}}};
        // TgWeaponMeshActor_LongbowInhand.PlayFireEffects: Sha Lin planted, and in his ultimate.
        if (formName.ends_with("tgdeviceform_longbowinhand")) swapped = {{Ultimate, {.flashes = false}}, {FirstAbility, {.flashes = false}}};
        const bool charges = formName.ends_with("tgdeviceform_atlasinhand");
        // Io's healing arrows: TgDeviceForm_DruidRMB.Fire draws this group of her bow's from the ally a shot heals back to
        // the bow's firing socket, until the heal lands.
        const bool healingArrows = formName.ends_with("tgdeviceform_druidrmb");
        const std::string_view scriptTracer = healingArrows ? "druid healing arrows" : "";
        const bool restoreSoul = formName.ends_with("tgdeviceform_restoresoul");
        const bool holdsTarget = restoreSoul || formName.ends_with("tgdeviceform_silencebeam") || formName.ends_with("tgdeviceform_recharge");
        const bool lightningStaff = formName.ends_with("tgdeviceform_grohkinhand");
        // The speed of the projectile a flying tracer rides (TgProj_Tracer's own), read the first time one is met.
        std::optional<float> tracerProjectileSpeed;
        const auto tracerSpeed = [&] {
            if (tracerProjectileSpeed) return *tracerProjectileSpeed;
            tracerProjectileSpeed = 0.0f;
            try {
                tracerProjectileSpeed = NumberIn(ReadDefaultsOfClass(call, "TgProj_Tracer", {"speed"}), "speed", 0);
            } catch (const std::exception&) {
                // Drawn at once, as a beam is.
            }
            return *tracerProjectileSpeed;
        };

        DeviceStart start;
        try {
            start = ReadDeviceStart(call, IntOf(device, "FORM_CLASS_RES_ID"));
        } catch (const std::exception&) {
            // Its projectiles start where a weapon is about held.
        }

        const auto shownBy = [&](int model) {
            const std::string_view loop = !start.spraysAimed ? FireLoopGroup : model == ownModel ? "fireloopb" : "fireaimedalt";
            AssemblyEffects effects = EffectsOfAssembly(call, model, 1, groupNames, swaps, slotValue, scriptTracer, loop);
            // The weapon's own form plays these, for its own shots alone: Ruckus's missiles leave his guns dark.
            if (borrows) effects.formFlashes.clear();
            return effects;
        };

        const auto lookOf = [&](ShotStyle& style, bool flies, const Json& projectile, std::size_t modeIndex, ProjectileRows classRows, Laying weaponMarks) {
            try {
                if (!weaponEffects) weaponEffects = shownBy(shownModel);
                if (!ownWeaponEffects) ownWeaponEffects = shownBy(ownModel);
                const int assembly = flies && projectile.is_object() ? wornProjectile(projectile) : 0;
                if (assembly && !projectileEffects.contains(assembly)) {
                    projectileEffects[assembly] = EffectsOfAssembly(call, assembly, ProjectileScale(projectile, ProjectileClass(call, IntOf(projectile, "CLASS_RES_ID"), classes)), groupNames, swaps);
                    // No skin's swaps: the prop is an actor of its own.
                    if (classRows.stuckAssembly) projectileEffects[assembly].roles.merge(EffectsOfAssembly(call, classRows.stuckAssembly, 1, groupNames).roles);
                }
                const AssemblyEffects& ofProjectile = assembly ? projectileEffects[assembly] : AssemblyEffects{};
                const bool slotted = slottedHitsOnly && !flies;
                const AssemblyEffects weaponShown = slotted ? withSlottedHits(*weaponEffects) : *weaponEffects;
                // TgDeviceForm_AtlasInhand.Fire: a full charge draws a tracer of its own.
                constexpr std::size_t FullCharge = 3;
                const Regrouped usual{.tracer = charges && modeIndex == FullCharge ? 'b' : '\0'};
                ModeLook look = LookOfMode(weaponShown, ofProjectile, flies, modeIndex, false, classRows, weaponMarks, usual);
                style.effects = std::move(look.effects);
                style.sockets = std::move(look.sockets);
                style.moreRows = std::move(look.moreRows);
                style.tracerSpeed = look.tracerFlies ? tracerSpeed() : 0;
                // What the first-person model lacks, the shooter sees as everyone does, but for the marks: the game asks that
                // model alone for them (TgWeaponMeshActor.GetMeshFx).
                AssemblyEffects own = slotted ? withSlottedHits(*ownWeaponEffects) : *ownWeaponEffects;
                const bool hasOwn = !own.roles.empty() || !own.modeTracers.empty() || !own.modeFlashes.empty();
                for (const auto& [role, row] : weaponShown.roles)
                    if ((role != Effects::Role::Tracer || own.modeTracers.empty()) && (role != Effects::Role::Muzzle || own.modeFlashes.empty()) && own.roles.try_emplace(role, row).second)
                        if (const auto rows = weaponShown.whole.find(role); rows != weaponShown.whole.end()) own.whole[role] = rows->second;
                if (!own.roles.contains(Effects::Role::Tracer))
                    for (const auto& [letter, row] : weaponShown.modeTracers)
                        own.modeTracers.try_emplace(letter, row);
                look = LookOfMode(own, ofProjectile, flies, modeIndex, true, classRows, weaponMarks, usual);
                if (hasOwn) style.ownEffects = std::move(look.effects);
                style.ownTracerSpeed = look.tracerFlies ? tracerSpeed() : 0;
                style.ownSockets = std::move(look.sockets);
                style.ownMoreRows = std::move(look.moreRows);
                for (const auto& [ability, by] : swapped) {
                    ModeLook others = LookOfMode(weaponShown, ofProjectile, flies, modeIndex, false, classRows, weaponMarks, by);
                    look = LookOfMode(own, ofProjectile, flies, modeIndex, true, classRows, weaponMarks, by);
                    style.swapped.push_back({ability, std::move(others.effects), hasOwn ? std::move(look.effects) : nullptr, std::move(others.moreRows), std::move(look.moreRows)});
                }
                if (!style.blastlessTalents.empty()) {
                    classRows.plainImpacts = true;
                    classRows.radius = 0;
                    style.blastlessEffects = LookOfMode(weaponShown, ofProjectile, flies, modeIndex, false, classRows, weaponMarks, usual).effects;
                }
                if (healingArrows && !flies) {
                    style.tracerFromHealed = true;
                    style.sockets.tracer = style.ownSockets.tracer = FiringSocket;
                }
                style.loopFadesWithDistance = style.loopHealsOn = restoreSoul;
                style.loopHoldsTarget = holdsTarget;
                style.loopTellsHits = lightningStaff;
                style.loopFollowsAim = start.spraysAimed;
            } catch (const std::exception&) {
                // The mode shows no effects.
            }
        };

        ShotFlight::Burst burst;
        try {
            burst = ReadBurst(call, IntOf(device, "FORM_CLASS_RES_ID"));
        } catch (const std::exception&) {
            // One projectile a shot.
        }

        const int formClass = IntOf(device, "DEVICE_FORM_CLASS_RES_ID");
        const ClassValues& form = FormValues(call, formClass, classes);
        std::vector<std::string> turnSockets;
        for (const char* hand : {"c_nmsocketright", "c_nmsocketleft"})
            if (const std::string socket = NameIn(form, hand); !socket.empty()) turnSockets.push_back(socket);
        if (turnSockets.size() < 2) turnSockets.clear();
        std::vector<ShotStyle> styles;
        for (const auto& mode : modes) {
            std::map<int, float> properties;
            for (const auto& property : mode.value("DATA_SET_DEVICE_MODE_PROPERTIES", Json::array())) {
                const auto value = property.find("BASE_VALUE");
                if (value != property.end() && value->is_number()) properties[IntOf(property, "PROP_ID")] = value->get<float>();
            }
            const float range = properties.contains(RangeProperty) ? properties[RangeProperty] : 0, speed = properties.contains(SpeedProperty) ? properties[SpeedProperty] * UnitsPerTableUnit : 0;
            const auto fire = LocalAnticheat::Capture::DecodeClientFireMode(IntOf(mode, "ATTACK_TYPE_VALUE_ID"), false, 0, 0);
            ShotStyle style{ShotKind::None};
            int projectileId = IntOf(mode, "DEVICE_PROJECTILE_ID");
            // Willo's seedling goes off into seedlings of a mode that fires none by its attack type.
            const bool throws = (fire.valid && fire.type == ProjectileType) || (projectileId && projectileId == projectileOverride);
            if (!throws) projectileId = 0;
            Json projectile = projectileId ? RowOf(call, "DATA_SET_PROJECTILES", "DEVICE_PROJECTILE_ID", projectileId) : Json();
            if (projectileId && projectileOverride && projectileOverride != projectileId)
                if (Json overriding = RowOf(call, "DATA_SET_PROJECTILES", "DEVICE_PROJECTILE_ID", projectileOverride); overriding.is_object()) {
                    projectileId = projectileOverride;
                    projectile = std::move(overriding);
                }
            const int classResource = projectile.is_object() ? IntOf(projectile, "CLASS_RES_ID") : 0;
            const ClassValues unread;
            const ClassValues& projectileClass = classResource ? ProjectileClass(call, classResource, classes) : unread;
            // A mode without a speed of its own flies at its class's (Projectile.Speed, 2000 unless the class sets one): Azaan's
            // Reckoning, recorded at 2000 a second.
            constexpr float ProjectileSpeed = 2000;
            const float classSpeed = classResource && !properties.contains(SpeedProperty) ? NumberIn(projectileClass, "speed", ProjectileSpeed) : speed;
            ShotFlight::Ballistics ballistics = BallisticsOf(projectile.is_object() ? projectile : Json::object(), projectileClass, properties, speed);
            if (!ballistics.hugsGround) ballistics.speed = classSpeed;
            if (radiusOverride > 0) ballistics.radius = radiusOverride;
            ballistics.mode = IntOf(mode, "DEVICE_MODE_ID");
            ballistics.changes = ChangesOf(call, mode, projectileClass, properties);
            // ATgProjectile::Initialize gives it its assembly's.
            if (const Json assembly = projectile.is_object() ? RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", IntOf(projectile, "ASM_ID")) : Json(); assembly.is_object()) {
                ballistics.halfWidth = FloatOf(assembly, "COLLISION_RADIUS", 0);
                ballistics.halfHeight = FloatOf(assembly, "COLLISION_HEIGHT", 0);
            }
            if (throws && (ballistics.speed > 0 || ballistics.hugsGround)) {
                style.kind = ShotKind::Flying;
                style.projectile = projectileId;
                if (const int worn = wornProjectile(projectile); worn != IntOf(projectile, "ASM_ID")) style.projectileAssembly = worn;
                style.ballistics = ballistics;
                // The game sets a ground runner's speed natively; this is Raum's stomp's, measured from where and when it hit.
                constexpr float GroundRunnerSpeed = 2300;
                if (!(style.ballistics.speed > 0)) style.ballistics.speed = GroundRunnerSpeed;
                // Ash's and Willo's shots without a damage radius take their _B impacts and don't go off at their range.
                ProjectileRows classRows;
                const bool plainWithoutBlast = OfClass(projectileClass, "tgproj_flakrocket") || OfClass(projectileClass, "tgproj_willoinhand");
                classRows.plainImpacts = plainWithoutBlast && !(style.ballistics.radius > 0);
                if (classRows.plainImpacts) style.ballistics.explodesAtRange = false;
                if (plainWithoutBlast && !classRows.plainImpacts) style.blastlessTalents = BlastlessTalents(call, deviceId, style.ballistics.radius / UnitsPerTableUnit);
                classRows.genericFlies = OfClass(projectileClass, "tgproj_furiaq");
                classRows.genericMarks = OfClass(projectileClass, "tgproj_extracolliders");
                classRows.setOff = style.ballistics.becomes != 0;
                classRows.radius = style.ballistics.radius / UnitsPerTableUnit;
                // Their own GetExplosionFXParams takes the table's radius for one in engine units.
                if (OfClass(projectileClass, "tgproj_healingpotion") || OfClass(projectileClass, "tgproj_blastshot")) classRows.radius /= UnitsPerTableUnit;
                // Pyre Strike starts on the ground where the shot is recorded and runs level the way Furia faces
                // (TgDevice_FuriaQ's native targeting aim); flown from her eyes it went straight down and lay flat.
                if (classRows.genericFlies) style.ballistics.hugsGround = true;
                style.grenade = OfClass(projectileClass, "tgproj_freegrenade");
                style.grumpyBomb = OfClass(projectileClass, "tgproj_grumpybomb");
                style.outlined = style.grumpyBomb || OfClass(projectileClass, "tgproj_seedling");
                style.bounceEffectSpeed = NumberIn(projectileClass, "m_fspeedtoactivatebouncefx", style.bounceEffectSpeed);
                const bool leavesProp = OfClass(projectileClass, "tgproj_shadowstickybomb");
                constexpr int VatuStuckBomb = 11687; // TgPawn_Shadow.GetStickyBombAsmId, which is native.
                constexpr std::size_t RecallMode = 1;
                classRows.calledBack = OfClass(projectileClass, "tgproj_tigronheavyblade") && styles.size() == RecallMode;
                classRows.sticks = style.ballistics.sticksFor > 0;
                classRows.stuckAssembly = leavesProp ? VatuStuckBomb : 0;
                if (const int shadow = static_cast<int>(NumberIn(projectileClass, "m_nshadowfxid", 0))) classRows.shadow = DecalsOf(call, RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", shadow));
                style.shadowReach = NumberIn(projectileClass, "m_fmaxdecalheight", 0);
                if (OfClass(projectileClass, "tgproj_azaanhammer")) {
                    const ClassValues azaan = ReadDefaultsOfClass(call, "TgPawn_Azaan", {"m_fmaxire", "m_firethreshold"});
                    style.chargedFrom = NumberIn(azaan, "m_fmaxire", 0) * NumberIn(azaan, "m_firethreshold", 0);
                }
                constexpr int ReachProperty = 8, ChargedReach = 1595;
                if (OfClass(projectileClass, "tgproj_pyreball") && properties[ReachProperty] > 0 && properties[ChargedReach] > 0) {
                    style.growsTo = properties[ChargedReach] / properties[ReachProperty];
                    style.chargeSeconds = ChargeSecondsOf(device);
                }
                style.flightEndsOnLanding = OfClass(projectileClass, "tgproj_dredgermb") || classRows.setOff || leavesProp;
                style.warningIcon = OverlayIcon(NameIn(projectileClass, "m_eoverlayicon"));
                style.ballistics.burstAlongFlight = OfClass(projectileClass, "tgproj_hammerslam");
                lookOf(style, true, projectile, styles.size(), classRows, {});
                style.chain = static_cast<int>(NumberIn(form, "m_nchainmeshid", 0));
                if (style.chain) style.chainSocket = NameIn(form, "m_chainsocket");
                style.burst = burst;
                style.burst.projectile = projectileId;
                if (const auto apart = properties.find(BurstShotsApart); burst.count > 1 && apart != properties.end()) style.burst.secondsApart = (std::max)(apart->second, 0.0f);
            } else if (fire.valid && !throws) {
                // An ability's blow is the body's, and shows none of the weapon it borrows, as Koga's claws none of his guns.
                if (range > LongestMelee || !borrows) style.kind = ShotKind::Line;
                style.ballistics.range = range * UnitsPerTableUnit;
                style.ballistics.speed = speed;
                lookOf(style, false, Json(), styles.size(), {}, start.marks);
                if (const auto shots = properties.find(ShotsPerFire); shots != properties.end() && shots->second > 1) {
                    style.pellets = std::clamp(static_cast<int>(std::lround(shots->second)), 1, static_cast<int>(MostPellets));
                    if (const auto accuracy = properties.find(AccuracyProperty); accuracy != properties.end()) style.spread.accuracy = accuracy->second;
                    style.spread.tendency = ReadCurveSet(call, IntOf(mode, "GAMEPLAY_CURVE_RES_ID"), "tggameplaycurvesset_spreadtendency");
                }
            }
            if (style.kind != ShotKind::None) {
                style.launch = start.launch;
                style.otherLaunch = start.otherLaunch;
                style.turnSockets = turnSockets;
                style.bothAtOnce = start.bothAtOnce && !turnSockets.empty();
                style.loopStaysOnHit = start.loopStaysOnHit;
            }
            if (const auto clip = properties.find(ClipProperty); clip != properties.end()) style.clip = static_cast<int>(std::lround(clip->second));
            for (const auto& entry : mode.value("DATA_SET_DEVICE_MODE_EFFECT_GROUPS", Json::array())) {
                if (IntOf(entry, "EFFECT_GROUP_TYPE_VALUE_ID") != OnHit) continue;
                const int id = IntOf(entry, "EFFECT_GROUP_ID");
                const Json group = RowOf(call, "DATA_SET_EFFECT_GROUPS", "EFFECT_GROUP_ID", id);
                if (!group.is_object() || !IntOf(group, "TARGET_FX_ID") || FloatOf(group, "LIFETIME_SEC", 0) > 0) continue;
                const int target = IntOf(group, "TARGET_TYPE_VALUE_ID");
                if (target != OnSelf && target != OnFriend && target != OnSelfOrFriend) style.hitGroups.push_back(id);
            }
            style.reach = range * UnitsPerTableUnit;
            if (const auto full = properties.find(FullDamageRangeProperty); full != properties.end()) style.fullDamageWithin = full->second * UnitsPerTableUnit;
            styles.push_back(style);
        }
        return styles;
    }

    // Of an effect's particle systems, the first emitter that draws a mesh in a solid material: the projectile's
    // body. Generic shapes come last, as they are mostly glows around the body, but Betty's bomb is one.

} // namespace MatchLedger::ChampionAssets::Detail
