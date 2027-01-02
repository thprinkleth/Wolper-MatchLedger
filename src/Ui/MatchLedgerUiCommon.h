#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Ui/MatchLedgerUiState.h"
#include "ext/imgui/imgui_internal.h"
#include "src/Overlay/OverlayMenuTheme.h"
#include "src/Overlay/UiColor.h"
#include "src/Overlay/UiWidgets.h"
#include "src/State/StreamerMode.h"

namespace MatchLedger::PlayOfTheGame {
    struct Play;
}

namespace MatchLedger::Ui::Detail {

    using namespace OverlayMenuTheme;

    // Named UI color tokens
    inline constexpr ImU32 AllyColor = IM_COL32(59, 139, 224, 255);
    inline constexpr ImU32 EnemyColor = IM_COL32(222, 106, 48, 255);
    inline constexpr ImU32 PotgGold = IM_COL32(0xe6, 0xc4, 0x6a, 0xff);
    inline constexpr ImU32 GameAllyColor = IM_COL32(0x50, 0xdb, 0xef, 255);
    inline constexpr ImU32 GameEnemyColor = IM_COL32(0xff, 0x4a, 0x4a, 255);
    // What a share of damage or healing came from: a hue for each, clear of the team colours. The weapon's two fires
    // share one, as they are the largest parts of most rings.
    inline constexpr ImU32 WeaponColor = Palette::Hue::Teal;
    inline constexpr ImU32 AltFireColor = IM_COL32(0x9c, 0xde, 0xd4, 255);
    inline constexpr ImU32 AbilityQColor = IM_COL32(0x6a, 0xa9, 0xd8, 255);
    inline constexpr ImU32 AbilityFColor = IM_COL32(0xa6, 0x8b, 0xd8, 255);
    inline constexpr ImU32 AbilityUltColor = IM_COL32(0xe0, 0xb8, 0x5a, 255);
    inline constexpr ImU32 PassiveColor = IM_COL32(0x7c, 0xc4, 0x9a, 255);
    inline constexpr ImU32 ItemsColor = IM_COL32(0xd0, 0x8b, 0x6a, 255);
    inline constexpr ImU32 OtherSourceColor = IM_COL32(0x55, 0x55, 0x5c, 255);

    struct SourceSlot {
        const char* name;
        int slot;
        ImU32 color;
    };

    inline constexpr std::array<SourceSlot, 5> DamageSourceSlots{{
        {"Weapon", 1, WeaponColor},
        {"Alt fire", 16, AltFireColor},
        {"Q", 3, AbilityQColor},
        {"F", 4, AbilityFColor},
        {"Ultimate", 2, AbilityUltColor},
    }};

    inline constexpr std::array<SourceSlot, 7> HealingSourceSlots{{
        {"Weapon", 1, WeaponColor},
        {"Alt fire", 16, AltFireColor},
        {"Q", 3, AbilityQColor},
        {"F", 4, AbilityFColor},
        {"Ultimate", 2, AbilityUltColor},
        {"Passive", HealSources::PassiveSlot, PassiveColor},
        {"Items", HealSources::ItemSlot, ItemsColor},
    }};

    inline constexpr ImGuiWindowFlags HudPanel = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    // Every HUD popup shows for at most 10 seconds while not hovered, and the report may still appear up to 60 seconds
    // after a match ends (e.g. after Play of the game).
    inline constexpr double HudPopupSeconds = 10.0;
    inline constexpr std::int64_t ReportStartWindowSeconds = 60;

    inline constexpr float IconGap = 8;

    struct Stat {
        const char* label;
        std::string value;
        std::string detail; // A smaller line under the value.
        ImU32 color = Palette::Text;
        const char* help = nullptr; // Shown while the stat is hovered.
    };

    struct Column {
        float x = 0, width = 0;
    };

    struct Category {
        const char* title;
        const char* note;
        const char* group;
        double (*value)(const Player&);
        bool (*eligible)(const Player&) = nullptr;
        bool count = false;
        std::string (*format)(const Player&) = nullptr; // Overrides the number format.
        bool lowerIsBetter = false;
        bool sums = false; // A team's value is its players' added up.
    };

    struct RankingCategory {
        const Category& stat;
        ImU32 color;
    };

    // Weapon, ultimate, Q, F and alternate fire: the equip slots whose devices a loadout record keeps, in its order.
    inline constexpr std::array<int, 5> LoadoutDeviceSlots{1, 2, 3, 4, 16};
    using LoadoutDevices = std::array<int, LoadoutDeviceSlots.size()>;

    // An item as a player ended the match with it, and when it reached each of its levels for the last time: a level
    // sold back and bought again counts from the second purchase.
    struct ItemBought {
        int item = 0;
        int level = 0;
        std::array<double, 3> reached{-1, -1, -1};
    };

    // A player's cards, talent and items as they last had them.
    struct PlayerLoadout {
        bool recorded = false;
        int talent = 0;
        std::array<int, 5> cards{};
        std::array<int, 5> cardLevels{};
        // The devices in LoadoutDeviceSlots as last seen, else the champion's own from the game's tables; 0 if unknown.
        LoadoutDevices devices{};
        std::vector<ItemBought> items; // In shop-slot order, at most four.
    };

    enum class Role {
        Damage,
        Flank,
        Frontline,
        Support
    };

    struct Matchup {
        const Player* opponent = nullptr;
        Pair dealt, taken; // To and from the opponent.
        std::int64_t KillBalance() const {
            return static_cast<std::int64_t>(dealt.kills) - static_cast<std::int64_t>(taken.kills);
        }
    };

    struct Recipient {
        const Player* player = nullptr;
        double healing = 0;
    };

    struct Fight {
        double start = 0, end = 0;
        std::array<int, 2> kills{}; // By side: the first team, then the other.
        std::array<int, 2> ultimates{};
        int firstKiller = 0, firstVictim = 0;
        bool whole = false;
        // The killcam's, while the player is dead and sees everyone until they respawn, and the play of the game's,
        // shown only once its round or match is over. Nothing else's.
        bool showsEveryone = false;
        // A play of the game chosen on Replay: its window is its stretch exactly.
        bool play = false;
        // How far behind the live match this window is, or 0 when the match is over or this is a fight from it.
        // The clock can't pass the end, which moves on with the match, and only what has played is listed.
        double liveDelay = 0;
        int Winner() const {
            return kills[0] == kills[1] ? -1 : kills[0] > kills[1] ? 0 : 1;
        }
    };

    inline constexpr double UltimatesLeadIn = 3;

    std::span<const Category> Categories();
    std::span<const RankingCategory> RankingCategories();
    // Defined in MatchLedgerUiFightScene.cpp (declared here so History does not include 3D headers)
    void StopWatching();
    // Defined in MatchLedgerUiReplay.cpp (declared here so Main does not need Replay internals)
    void ReplayPage(const Snapshot& s);
    // Opens Replay a moment before `at`, playing.
    void WatchFrom(const Snapshot& s, double at);
    // Opens Replay through this player's eyes, fullscreen.
    void WatchAs(const Snapshot& s, int id);
    // Opens Replay on the death at `at` through the killer's eyes, from a moment before it; the page it was opened from
    // shows again once it has played or its view is closed.
    void WatchDeath(const Snapshot& s, double at, int killer);
    // Opens Replay with the clip menu on the stretch WatchDeath shows, through the killer's eyes.
    void ExportDeath(const Snapshot& s, double at, int killer);
    // Opens Replay on a play, with the play of the game's opening, and goes back as WatchDeath does.
    void WatchPlay(const Snapshot& s, const PlayOfTheGame::Play& play, const std::string& title, bool ofMatch);
#ifndef _WIN32
    void PlayerPage(const Snapshot& s, int watch);
    bool PlayerLoaded();
#endif

    std::string Number(double value);
    std::string Counted(std::uint64_t count, const char* singular, const char* plural);
    std::string Compact(double value);
    std::string Rate(std::uint64_t numerator, std::uint64_t denominator, bool available = true);
    const char* DetectionLabel(Detection detection);
    ImU32 DetectionColor(Detection detection);
    const char* CheatKindLabel(const CombatStats& combat, bool shortForm = false);
    // The Players view, showing everything about this player.
    void OpenPlayer(int playerId);
    std::string Distance(double units);
    std::string Duration(double seconds);
    std::string Date(std::int64_t unix);
    // False where the time is unknown.
    bool LocalDay(std::int64_t unix, std::tm& day);
    // The day as a row has room for it, or empty where it is unknown.
    std::string ShortDay(std::int64_t unix);
    // What the line under the match pages' headline says: live, last or saved, when it was played and its length.
    std::vector<UiWidgets::Fact> MatchDetail(const Snapshot& s);
    std::string Units(double units);
    std::string Speed(double units);
    std::string Kda(const Player& p);
    std::string PlayerName(const Snapshot& s, const Player& p);
    // For what shows over the game, where the viewers of a stream see it too: the player's name and the one viewers read.
    StreamerMode::Names PlayerNames(const Snapshot& s, const Player& p);
    std::string DisplayMapName(std::string internal);
    std::string MapName(const Snapshot& s);
    const Player* LocalPlayer(const Snapshot& s);
    int LocalTeam(const Snapshot& s);
    std::pair<std::uint64_t, std::uint64_t> HitCounts(const Player& p);
    // Enough hits that a lucky few cannot top it, from a weapon that can hit a head.
    bool ShowsHeadshotRate(const Player& p);
    bool Flagged(const Player& p);
    bool Healer(const Player& p);
    // A support, or anyone else who healed an ally (Skye's Smoke and Dagger).
    bool HealsAllies(const Snapshot& s, const Player& p);
    bool Opponents(const Player& a, const Player& b);
    Pair Relationship(const Snapshot& s, int from, int to);
    float TextWidth(const std::string& text, bool strong = false, float scale = 1.0f);
    // Ends at `right`; a width of 0 fits the label. Returns the width, or 0 for no button: a bot, yourself, or a match
    // that can't be reported.
    float ReportButton(const Player& p, float right, float y, float height, float width = 0);
    // Wide enough for every label the button can have, for rows that keep its room.
    float ReportButtonWidth();
    bool ReportOffered(const Player& p);
    // Draws the sheet a report by hand opens, after the page.
    void ReportSheet();
    void TextAt(ImVec2 position, float width, const std::string& text, ImU32 color = Palette::Text, bool strong = false, float scale = 1.0f);
    void RightText(float right, float y, const std::string& text, ImU32 color, bool strong = false, float scale = 1.0f);
    void CenterText(float left, float width, float y, const std::string& text, ImU32 color, bool strong = false, float scale = 1.0f);
    void Hairline(ImVec2 at, float width);
    void HoverTooltip(ImVec2 at, ImVec2 size, const std::string& text);
    // For what saves a clip. `cut` is the colour it stands on.
    void FilmIcon(ImDrawList* draw, ImVec2 center, float radius, ImU32 ink, ImU32 cut);
    float PillHeight(float scale = 0.82f);
    float PillWidth(const std::string& label, bool strong = false, float scale = 0.82f, bool withDot = false);
    float DrawPill(ImVec2 at, const std::string& label, ImU32 textColor, ImU32 tintColor, float tintStrength = 0.16f, bool strong = false, float scale = 0.82f, std::optional<ImU32> dot = std::nullopt, float dotAlpha = 1.0f);
    float PortraitRounding(float size);
    void Portrait(const std::string& champion, ImVec2 position, float size, ImDrawFlags corners = ImDrawFlags_RoundCornersAll);
    void PortraitFrame(ImVec2 at, float size, ImU32 color, ImDrawFlags corners = ImDrawFlags_RoundCornersAll);
    ImU32 TeamColor(const Snapshot& s, const Player& p);
    ImU32 ViewTeamColor(const Snapshot& s, const Player& p, int viewersTeam = -1);
    void TeamPortrait(const Snapshot& s, const Player& p, ImVec2 at, float size, bool inView = false, ImDrawFlags corners = ImDrawFlags_RoundCornersAll);
    std::string ChampionName(const Player& p);
    ImU32 NameColor(const Player& p);
    float LineIcon();
    float BlockIcon();
    float BlockRowHeight();
    void PlayerCell(const Snapshot& s, const Player& p, ImVec2 at, float width, float rowHeight);
    // The match pages' sizes, as pixels at a 13.5 px font.
    float Px(float pixels);
    // The name with "you" after it, centred in `height`. The portrait beside it names the champion.
    void WhoCell(const Snapshot& s, const Player& p, ImVec2 at, float width, float height, float scale = 1.0f);
    // Kills strong, deaths and assists after them, ending at `right`.
    void KdaText(const Player& p, float right, float y);
    // The match pages' panels: a card's ground and light rim (UiWidgets::BeginCard) under content laid out by hand.
    // Without `rim` where rows are tinted out to the box's edge; PanelRim then goes over them.
    void PanelBox(ImVec2 at, ImVec2 size, bool rim = true);
    void PanelRim(ImVec2 at, ImVec2 size);
    // A panel's heading, in the box's top-left corner.
    void PanelLabel(ImVec2 at, const std::string& text, ImU32 color = Palette::TextMuted);
    float PanelPadding();

    // A panel's heading and its body at `at`, as tall as the body, so the page scrolls rather than the panel. Returns
    // its height; the caller draws the box under it with PanelBox on an earlier draw channel, once every panel beside
    // it is measured. `body` gets the width inside the padding.
    template<typename Body>
    float PanelContent(ImVec2 at, float width, const char* title, const char* help, Body&& body) {
        const float pad = PanelPadding();
        ImGui::SetCursorScreenPos({at.x + pad, at.y + pad});
        ImGui::BeginGroup();
        const ImVec2 titleAt = ImGui::GetCursorScreenPos();
        PanelLabel(titleAt, title);
        if (help) HoverTooltip(titleAt, {TextWidth(title, true, 0.89f), ImGui::GetTextLineHeight()}, help);
        ImGui::Dummy({0, ImGui::GetTextLineHeight() + Px(6)});
        body(width - pad * 2);
        ImGui::EndGroup();
        return ImGui::GetItemRectMax().y + pad - at.y;
    }
    void ChampionCell(const std::string& champion, const std::string& name, ImVec2 at, float width, float rowHeight, ImU32 color = Palette::Text);
    void PlayerTooltip(const Snapshot& s, const Player& p, bool inView = false);
    void TextWithPlayer(const Snapshot& s, ImVec2 at, float width, const std::string& before, const Player& p, const std::string& after, ImU32 color, float scale = 1.0f);
    const char* SideName(const Snapshot& s, bool first);
    void Bar(ImVec2 at, float width, double value, double maximum, ImU32 color, float height = 4, bool fromRight = false);
    void CardTitle(const std::string& title, const char* note = nullptr);
    // How far open something that opens in place is, from 0 to 1, on its way toward open or shut.
    float OpenProgress(ImGuiID id, bool open);
    void Stats(const std::vector<Stat>& values, int preferredColumns, float width = 0);
    float TitleWithControl(const std::string& title, float controlWidth);
    void SelectPlayer(const Player& p);
    float ScrollGutter();
    // The width inside a scrolling child, less the bar's gutter while it overflows.
    float ScrollInner();
    float PageHeight();
    // A page that scrolls as a whole: it runs on under the dock like the menu's own pages and fades out just above it,
    // and scrolls only once its content is taller than PageHeight().
    bool BeginPageScroll(const char* id);
    void EndPageScroll();
    // For a page of cards that run on under the dock: the height down to the window's foot. EndPageToFoot then counts
    // the page only as tall as PageHeight(), so the menu itself doesn't scroll for the part under the dock.
    float BeginPageToFoot();
    // As BeginPageToFoot, for framed cards: they stop as far above the menu's foot as the page sits in from its side.
    float BeginCardsToFoot();
    void EndPageToFoot();
    // A column title that sorts the table by its column when clicked, with an arrow while it does. Returns true when
    // clicked. `namesTable` when it is the table's title as well, larger and never muted.
    inline constexpr float SortTitleScale = 1.12f;
    bool SortHeader(const char* id, ImVec2 at, ImVec2 size, const std::string& title, bool sorted, bool ascending, bool alignRight, const char* help = nullptr, bool namesTable = false);
    float ColumnGap();
    std::vector<Column> Columns(float x, float width, std::initializer_list<float> shares);
    bool BeginScrollCard(const char* id, ImVec2 size);
    void EndScrollCard();
    bool BeginScrollList(const char* id);
    // `underDock` when the list runs on under the dock, so its last rows can scroll clear of it.
    void EndScrollList(bool underDock = false);
    float HeightLeft(float top, float pageHeight);
    std::pair<int, int> Sides(const Snapshot& s);
    std::vector<const Player*> PlayersByTeam(const Snapshot& s);
    // Each side's players, yours first, with you at its head.
    std::array<std::vector<const Player*>, 2> TeamRows(const Snapshot& s);

    struct RosterHit {
        const Player* hovered = nullptr;
        bool clicked = false;
    };

    // Everyone in the match as small portraits in a bar `height` tall, a line between the teams and a ring round the
    // one `focused`, as far as fit before `right`: the way a page picks a player. The caller says what a click does.
    RosterHit Roster(const Snapshot& s, ImVec2 at, float height, float right, int focused);
    std::string Percent(double value);
    const Category& CategoryNamed(std::string_view title);
    std::vector<const Player*> Ranked(const Snapshot& s, const Category& c, std::size_t limit, bool includeZero);
    std::string CategoryText(const Category& c, const Player& p, bool exact);
    double OverallScore(const Snapshot& s, const Player& p);
    void MirrorRow(float width, const std::string& label, const std::string& left, const std::string& right, double leftValue, double rightValue, double maximum, ImU32 leftColor, ImU32 rightColor, bool leftStrong, bool rightStrong, float rankWidth = 0, const std::string& leftRank = {}, const std::string& rightRank = {}, float valueFonts = 6.5f, float rowHeight = 0);
    const Archive::MetPlayer* KnownPlayer(const Player& p);
    std::string FlaggedBefore(const Archive::MetPlayer& person);
    std::string KnownPlayerText(const Archive::MetPlayer& person);
    std::string VersusAverage(const Snapshot& s, const Player& p);
    Role ChampionRole(std::string_view champion);
    std::vector<Matchup> Matchups(const Snapshot& s, const Player& focus);
    std::vector<Recipient> Recipients(const Snapshot& s, const Player& support);
    std::vector<const Player*> Supports(const Snapshot& s, int firstTeam);

    // Loadouts (MatchLedgerUiLoadout.cpp): read from the recording, so empty until a saved match's recording is read.
    const PlayerLoadout& LoadoutOf(const Snapshot& s, const Player& p);
    // Asks for the art of every card, talent and item in the match, once each loadout changes.
    void RequestLoadoutArt(const Snapshot& s);
    // The art filling the box, cropped to its shape; a faint box until it is read or where there is none.
    void LoadoutArt(int device, ImVec2 at, ImVec2 size, float rounding);
    // The art with its level in a small badge in its bottom right corner, as the game marks a card's level.
    void LoadoutTile(int device, int level, ImVec2 at, ImVec2 size, float rounding);
    std::string LoadoutName(int device);
    // The talent's, card's or item's art, name, level and text at that level while the box is hovered, and with
    // `bought` the time the item reached each level.
    void LoadoutHover(int device, int level, ImVec2 at, ImVec2 size, const ItemBought* bought = nullptr);
    // A champion's own devices from the game's tables, in LoadoutDeviceSlots' order; all 0 until HudArt has read them.
    LoadoutDevices ChampionDevices(int profile);
    // The device held in an equip slot, 0 for a slot a loadout doesn't keep.
    int SlotDevice(const LoadoutDevices& devices, int slot);
    // The game's name for the device, or the slot's where it isn't known.
    std::string SourceName(const SourceSlot& slot, int device);
    // The ability's HUD icon, cut to the window the HUD shows it through, in a rim of its colour that ties it to its
    // part of a bar or ring. Without an icon, the colour alone.
    void AbilityIcon(int device, ImU32 color, ImVec2 at, float size);

    struct AbilityPart {
        int device = 0;
        ImU32 color = OtherSourceColor;
        double damage = 0;
    };

    using AbilityParts = std::array<AbilityPart, DamageSourceSlots.size() + 1>;

    // Damage by the ability that dealt it, with the device in each slot: in DamageSourceSlots' order, the rest last.
    AbilityParts PartsOf(const std::array<double, EquipSlots>& damage, const LoadoutDevices& devices);
    double TotalOf(const AbilityParts& parts);
    bool ShowsWholeMatch(const Snapshot& s);
    double GameNow(const Snapshot& s);
    Fight WholeMatch(const Snapshot& s);
    bool FightStillRunning(const Snapshot& s, const Fight& fight);
    bool HiddenWhileFightRuns(const Snapshot& s, const Fight& fight, const Player& p);
    std::vector<Fight> ReadFights(const Snapshot& s);
    bool Wipe(const Fight& fight);
    std::pair<double, double> FightWindow(const Fight& fight);
    std::string Score(const Snapshot& s);
    const char* ResultLabel(Result result);
    ImU32 ResultColor(Result result);
    std::string ResultSummary(const Snapshot& s, ImU32* color);
    const Player* PlayerById(const Snapshot& s, int id);
    // For an id the page already holds. In a followed or opened match that id can be a stranger's, in no summary, and
    // a throw on the render thread ends the game: someone on no team stands in.
    const Player& KnownPlayer(const Snapshot& s, int id);
    void SelectDefault(const Snapshot& s);
    void CalibrationBody(const Snapshot& s, const Player& local, float width);
    void ScoreboardPage(const Snapshot& s);
    void PlayersPage(const Snapshot& s);
    void StatsPage(const Snapshot& s);
    void PlaysPage(const Snapshot& s);
    void CheatCheckPage(const Snapshot& s);
    void ShowLive(const std::shared_ptr<const Snapshot>& live);
    void TakeOpenedMatch();
    void HistoryPage();
    // Your champions, the players you keep meeting and your maps, each list sortable by any of its columns.
    void RecordPage();
    // The saved match `step` older (positive) or newer than the one shown, where there is one; the newest for the
    // live match.
    const Archive::MatchRow* NeighbourMatch(int step);
    void OpenNeighbourMatch(int step);
    // How much the match cards, killcam and plays show, asked the first time the menu opens on Match Ledger.
    void SetupSheetPanel();
    std::vector<std::pair<const Player*, const Archive::MetPlayer*>> KnownPlayers(const Snapshot& s);
    // The cards over the game: each shows by itself at its moment of the match, and all of them while their key is
    // held. Whether one is due now.
    bool CardsWanted(const Snapshot& s);
    // deathCardFoot is where the death card ends, 0 for its usual place, or negative while the game's own death screen
    // has that room.
    void RenderCards(const Snapshot& s, float deathCardFoot);
    bool RoundStartsWithin(const Snapshot& s, float seconds);
    void OptionsPage(bool* recording);
#ifdef _WIN32
    void StreamingPage(bool recording);
    // What the product keeps on disk, each kind with a way to delete it.
    void SavedDataSection();
#endif

} // namespace MatchLedger::Ui::Detail
