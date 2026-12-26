/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

#include "ChallengeModes.h"
#include "ChallengeModes_Fallen.h"
#include "AccountMgr.h"
#include "AchievementMgr.h"
#include "AuctionHouseMgr.h"
#include "CharacterCache.h"
#include "Corpse.h"
#include "DBCStores.h"
#include "GameTime.h"
#include "Group.h"
#include "Guild.h"
#include "GuildMgr.h"
#include "Mail.h"
#include "ObjectAccessor.h"
#include "MapMgr.h"
#include "ObjectMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "Random.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <unordered_map>

#if __has_include("RandomPlayerbotMgr.h")
#include "RandomPlayerbotMgr.h"
#define TOFU_HAS_PLAYERBOTS 1
#endif

#if __has_include("TofuSeek.h")
#include "TofuSeek.h"
#define TOFU_HAS_SEEK 1
#endif

#if __has_include("IndividualProgression.h")
#include "IndividualProgression.h"
#define TOFU_HAS_INDIVIDUAL_PROGRESSION 1
#endif

#if __has_include("IndividualProgressionAnnounce.h")
#include "IndividualProgressionAnnounce.h"
#define TOFU_HAS_STAGE_NAMES 1
#endif

namespace
{
    std::string const SETTING_SOURCE = "mod-challenge-modes";

    // The challenges a player can pick or hold, in the order the shrine and the login line list them. HARDCORE_DEAD and SETTING_COMPLETED are state flags, not challenges.
    std::array<ChallengeModeSettings, 11> const ALL_CHALLENGES =
    {
        SETTING_HARDCORE, SETTING_SELF_CRAFTED, SETTING_ITEM_QUALITY_LEVEL, SETTING_ONE_RATE, SETTING_QUEST_XP_ONLY, SETTING_EXILED, SETTING_PROGRESSION,
        SETTING_SEMI_HARDCORE, SETTING_SLOW_XP_GAIN, SETTING_VERY_SLOW_XP_GAIN, SETTING_IRON_MAN
    };

    // The six challenges that end at level 80, or, on a character with Progression, when the final raid is beaten.
    std::array<ChallengeModeSettings, 6> const FULL_RUN_CHALLENGES = { SETTING_HARDCORE, SETTING_SELF_CRAFTED, SETTING_ITEM_QUALITY_LEVEL, SETTING_ONE_RATE, SETTING_QUEST_XP_ONLY, SETTING_EXILED };

    constexpr uint32 GM_ISLAND = 876; // AreaTable.dbc: a zone of its own on map 1
    std::string const EXILE_SOURCE = "mod-tofu-challenge-exile"; // player setting 0: 1 while an Exiled character is on GM Island by a teleport that was let through

    constexpr uint32 SHRINE_TEXT = 900245; // npc_text: where to take challenges

    std::set<uint32> auctionBots; // AuctionHouseBot.GUIDs of mod-ah-bot-plus; written when the conf is read

    constexpr uint8 FULL_RUN_LEVEL = 80;
    constexpr uint32 PROGRESSION_QUEST_BASE = 66000; // the hidden quest of stage N is this + N
    constexpr uint32 FINAL_RAID_QUEST = 66018; // mod-individual-progression's hidden quest for its last stage (18, Halion)
    // mod-individual-progression sets index 0 of this source once it has really applied Progression (IndividualProgression.Tofu.InitSettingSource). Until then the character still holds the 18 stage quests of a character without Progression.
    std::string const PROGRESSION_INIT_SOURCE = "mod-tofu-progression";
    constexpr uint32 FULL_RUN_ACHIEVEMENT = 60299; // Making the Impossible Possible
    constexpr uint32 FULL_RUN_CRITERION_ASSET = 16000000 + 60656; // the made-up creature ID on its criterion 60656, which only this module advances

    // Values of SETTING_FULL_RUN_CREDIT.
    constexpr uint32 FULL_RUN_CREDIT_OWED = 1;
    constexpr uint32 FULL_RUN_CREDIT_GIVEN = 2;

    std::string NoGroupMessage()
    {
        std::string text = "Characters on a challenge (other than Progression) can only group with other challenge characters.";
        if (sChallengeModes->fullRunEnabled)
            text += " With Progression, from level 80, they can also group with characters that have finished a challenge.";
        return text + " You cannot fill your group with random bots while on a challenge: make alts on the same challenges, log them in, and party with them instead.";
    }

    void SendSys(Player* player, std::string const& text)
    {
        if (player && player->GetSession())
            ChatHandler(player->GetSession()).SendSysMessage(text);
    }

    bool IsChallengeIndex(uint8 index)
    {
        return index < CHALLENGE_MODE_COUNT && index != HARDCORE_DEAD && (index < SETTING_COMPLETED || index > SETTING_FULL_RUN_CREDIT);
    }

    // Player::m_isInstantFlightOn is private and has no getter. An explicit template instantiation may name a private member, which gives read access without a core patch (as mod-tofubots-adjustments does).
    template <bool Player::* Member>
    struct InstantFlightReader
    {
        friend bool ReadInstantFlight(Player const& player) { return player.*Member; }
    };
    template struct InstantFlightReader<&Player::m_isInstantFlightOn>;
    bool ReadInstantFlight(Player const& player);

    // reward_group keys of mod-tcg-vendors (REWARD_GROUPS and the vendor catalogs in src/mod_tcg_vendors.cpp at lightninjay/mod-tcg-vendors b24b511): the item name and the NPCs whose menu lists it, for the reward mail. An unlisted key is still issued (a newer mod-tcg-vendors may add keys) and its mail names any TCG vendor. In TCGVendors.Mode 2 every TCG vendor accepts every code; the named NPC is the one that sells the item in the browse menus.
    struct TcgRewardInfo
    {
        char const* itemName;
        char const* vendors;
    };

    std::unordered_map<std::string, TcgRewardInfo> const TCG_REWARD_INFO =
    {
        { "TCG_TABARD_OF_FLAME", { "Tabard of Flame", "Landro Longshot in Booty Bay" } },
        { "TCG_HIPPOGRYPH_HATCHLING", { "Hippogryph Hatchling", "Landro Longshot in Booty Bay" } },
        { "TCG_RIDING_TURTLE", { "Riding Turtle", "Landro Longshot in Booty Bay" } },
        { "TCG_PICNIC_BASKET", { "Picnic Basket", "Landro Longshot in Booty Bay" } },
        { "TCG_BANANA_CHARM", { "Banana Charm", "Landro Longshot in Booty Bay" } },
        { "TCG_IMP_IN_A_BALL", { "Imp in a Ball", "Landro Longshot in Booty Bay" } },
        { "TCG_GOBLIN_GUMBO_KETTLE", { "Goblin Gumbo Kettle", "Landro Longshot in Booty Bay" } },
        { "TCG_FISHING_CHAIR", { "Fishing Chair", "Landro Longshot in Booty Bay" } },
        { "TCG_SPECTRAL_TIGER", { "Reins of the Spectral Tiger", "Landro Longshot in Booty Bay" } },
        { "TCG_PAPER_FLYING_MACHINE", { "Paper Flying Machine Kit", "Landro Longshot in Booty Bay" } },
        { "TCG_ROCKET_CHICKEN", { "Rocket Chicken", "Landro Longshot in Booty Bay" } },
        { "TCG_DRAGON_KITE", { "Dragon Kite", "Landro Longshot in Booty Bay" } },
        { "TCG_X51_NETHER_ROCKET", { "X-51 Nether-Rocket", "Landro Longshot in Booty Bay" } },
        { "TCG_PET_BISCUIT", { "Papa Hummel's Old-Fashioned Pet Biscuit", "Landro Longshot in Booty Bay" } },
        { "TCG_GOBLIN_WEATHER_MACHINE", { "Goblin Weather Machine - Prototype 01-B", "Landro Longshot in Booty Bay" } },
        { "TCG_PATH_OF_ILLIDAN", { "Path of Illidan", "Landro Longshot in Booty Bay" } },
        { "TCG_DISCO", { "D.I.S.C.O.", "Landro Longshot in Booty Bay" } },
        { "TCG_SOUL_TRADER_BEACON", { "Soul-Trader Beacon", "Landro Longshot in Booty Bay" } },
        { "TCG_PARTY_GRENADE", { "Party G.R.E.N.A.D.E.", "Landro Longshot in Booty Bay" } },
        { "TCG_FLAG_OF_OWNERSHIP", { "The Flag of Ownership", "Landro Longshot in Booty Bay" } },
        { "TCG_BIG_BATTLE_BEAR", { "Big Battle Bear", "Landro Longshot in Booty Bay" } },
        { "TCG_SANDBOX_TIGER", { "Sandbox Tiger", "Landro Longshot in Booty Bay" } },
        { "TCG_EPIC_PURPLE_SHIRT", { "Epic Purple Shirt", "Landro Longshot in Booty Bay" } },
        { "TCG_FOAM_SWORD_RACK", { "Foam Sword Rack", "Landro Longshot in Booty Bay" } },
        { "TCG_PATH_OF_CENARIUS", { "Path of Cenarius", "Landro Longshot in Booty Bay" } },
        { "TCG_OGRE_PINATA", { "Ogre Pinata", "Landro Longshot in Booty Bay" } },
        { "TCG_MAGIC_ROOSTER_EGG", { "Magic Rooster Egg", "Landro Longshot in Booty Bay" } },
        { "TCG_SCOURGEWAR_MINIMOUNT", { "Scourgewar Mini-Mount", "Landro Longshot in Booty Bay" } },
        { "TCG_TUSKARR_KITE", { "Tuskarr Kite", "Landro Longshot in Booty Bay" } },
        { "TCG_SPECTRAL_TIGER_CUB", { "Spectral Tiger Cub", "Landro Longshot in Booty Bay" } },
        { "TCG_LANDROS_GIFT_BOX", { "Landro's Gift Box", "Landro Longshot in Booty Bay" } },
        { "TCG_INSTANT_STATUE_PEDESTAL", { "Instant Statue Pedestal", "Landro Longshot in Booty Bay" } },
        { "TCG_BLAZING_HIPPOGRYPH", { "Blazing Hippogryph", "Landro Longshot in Booty Bay" } },
        { "TCG_PAINT_BOMB", { "Paint Bomb", "Landro Longshot in Booty Bay" } },
        { "TCG_ETHEREAL_PORTAL", { "Ethereal Portal", "Landro Longshot in Booty Bay" } },
        { "TCG_WOOLY_WHITE_RHINO", { "Wooly White Rhino", "Landro Longshot in Booty Bay" } },
        { "TCG_TABARD_OF_FROST", { "Tabard of Frost", "Landro Longshot in Booty Bay" } },
        { "TCG_PERPETUAL_PURPLE_FIREWORK", { "Perpetual Purple Firework", "Landro Longshot in Booty Bay" } },
        { "TCG_CARVED_OGRE_IDOL", { "Carved Ogre Idol", "Landro Longshot in Booty Bay" } },
        { "TCG_TABARD_OF_THE_ARCANE", { "Tabard of the Arcane", "Landro Longshot in Booty Bay" } },
        { "TCG_TABARD_OF_BRILLIANCE", { "Tabard of Brilliance", "Landro Longshot in Booty Bay" } },
        { "TCG_TABARD_OF_THE_DEFENDER", { "Tabard of the Defender", "Landro Longshot in Booty Bay" } },
        { "TCG_TABARD_OF_FURY", { "Tabard of Fury", "Landro Longshot in Booty Bay" } },
        { "TCG_TABARD_OF_NATURE", { "Tabard of Nature", "Landro Longshot in Booty Bay" } },
        { "TCG_TABARD_OF_THE_VOID", { "Tabard of the Void", "Landro Longshot in Booty Bay" } },
        { "TCG_LANDROS_PET_BOX", { "Landro's Pet Box", "Landro Longshot in Booty Bay" } },
        { "BLIZZCON_MURKY", { "Murky (Blue Murloc Egg)", "Ransin Donner in Ironforge or Zas'Tysh in Orgrimmar" } },
        { "BLIZZCON_MURLOC_COSTUME", { "Murloc Costume", "Ransin Donner in Ironforge or Zas'Tysh in Orgrimmar" } },
        { "BLIZZCON_BIG_BLIZZARD_BEAR", { "Big Blizzard Bear", "Ransin Donner in Ironforge or Zas'Tysh in Orgrimmar" } },
        { "PROMO_GURKY", { "Gurky (Pink Murloc Egg)", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_ORANGE_MURLOC_EGG", { "Orange Murloc Egg", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_WHITE_MURLOC_EGG", { "White Murloc Egg", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_HEAVY_MURLOC_EGG", { "Heavy Murloc Egg", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_MURKIMUS_SPEAR", { "Murkimus' Little Spear", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_ZERGLING_LEASH", { "Zergling Leash", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_PANDA_COLLAR", { "Panda Collar", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_DIABLO_STONE", { "Diablo Stone", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_NETHERWHELP", { "Netherwhelp's Collar", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_FROSTYS_COLLAR", { "Frosty's Collar", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "WWI_TYRAELS_HILT", { "Tyrael's Hilt", "Ian Drake in Stormwind or Edward Cairn in the Undercity" } },
        { "PROMO_WARBOT_KEY", { "Warbot Ignition Key", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_ENCHANTED_ONYX", { "Enchanted Onyx", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_CORE_HOUND_PUP", { "Core Hound Pup", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_GRYPHON_HATCHLING", { "Gryphon Hatchling", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_WIND_RIDER_CUB", { "Wind Rider Cub", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_PANDAREN_MONK", { "Pandaren Monk", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_LIL_PHYLACTERY", { "Lil' Phylactery", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_LIL_XT", { "Lil' XT", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_MINI_THOR", { "Mini Thor", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
        { "PROMO_ONYXIAN_WHELPLING", { "Onyxian Whelpling", "Garel Redrock in Ironforge or Tharl Stonebleeder in Orgrimmar" } },
    };

    // Same alphabet and layout as mod-tcg-vendors' GenerateRandomCode: 16 characters without I, L, O, 0, and 1, shown as XXXX-XXXX-XXXX-XXXX.
    std::string GenerateTcgCode()
    {
        static char const alphabet[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
        std::string code;
        code.reserve(19);
        for (uint8 i = 0; i < 16; ++i)
        {
            if (i && i % 4 == 0)
                code += '-';
            code += alphabet[urand(0, sizeof(alphabet) - 2)];
        }
        return code;
    }

    // Upper-case letters, digits, and underscores only, so the key is safe inside the INSERT text.
    bool IsValidTcgGroupKey(std::string const& key)
    {
        if (key.empty() || key.size() > 64)
            return false;
        for (char c : key)
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
                return false;
        return true;
    }

    // Letters, digits, and underscores only, so the table name is safe inside the SQL text.
    bool IsValidTableName(std::string const& name)
    {
        if (name.empty() || name.size() > 64)
            return false;
        for (char c : name)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
                return false;
        return true;
    }

    void ReplaceAll(std::string& text, std::string const& from, std::string const& to)
    {
        if (from.empty())
            return;
        size_t pos = 0;
        while ((pos = text.find(from, pos)) != std::string::npos)
        {
            text.replace(pos, from.size(), to);
            pos += to.size();
        }
    }

    // Conf strings cannot hold a line break, so "\n" written in the conf becomes one.
    std::string ExpandLineBreaks(std::string text)
    {
        ReplaceAll(text, "\\n", "\n");
        return text;
    }

    // Player-made characters, altbots included. Random bots and addclass bots are not player-made.
    bool IsPlayerMadeCharacter(Player* player)
    {
#ifdef TOFU_HAS_PLAYERBOTS
        if (sRandomPlayerbotMgr.IsRandomBot(player) || sRandomPlayerbotMgr.IsAddclassBot(player))
            return false;
#endif
        return player != nullptr;
    }

    // Per-character flag that the master reward mail was sent, kept apart from the challenge indexes of SETTING_SOURCE.
    std::string const MASTER_SETTING_SOURCE = "mod-tofu-challenge-rewards";
    constexpr uint8 MASTER_SETTING_SENT = 0;

    // The code lines of a reward mail: for each code the item, the code, and where to redeem it. Empty when there are no codes.
    std::string BuildCodeText(std::vector<std::pair<std::string, std::string>> const& codes)
    {
        if (codes.empty())
            return "";

        std::string text = codes.size() == 1 ? "Your redemption code:" : "Your redemption codes:";
        for (auto const& [group, code] : codes)
        {
            auto info = TCG_REWARD_INFO.find(group);
            std::string const itemName = info != TCG_REWARD_INFO.end() ? info->second.itemName : group;
            std::string const vendors = info != TCG_REWARD_INFO.end() ? info->second.vendors : "any TCG vendor";
            text += "\n\n" + itemName + ": " + code + "\nRedeem it with " + vendors + ".";
        }
        text += "\n\nEach code works once.";
        return text;
    }
}

ChallengeModes* ChallengeModes::instance()
{
    static ChallengeModes instance;
    return &instance;
}

bool ChallengeModes::challengeEnabledForPlayer(ChallengeModeSettings setting, Player* player) const
{
    if (!player || !enabled() || !challengeEnabled(setting))
    {
        return false;
    }
    return player->GetPlayerSetting(SETTING_SOURCE, setting).value;
}

bool ChallengeModes::challengeEnabled(ChallengeModeSettings setting) const
{
    if (!IsChallengeIndex(setting))
        return false;
    return definitions[setting].enable;
}

uint32 ChallengeModes::getDisableLevel(ChallengeModeSettings setting) const
{
    if (!IsChallengeIndex(setting))
        return 0;
    return definitions[setting].disableLevel;
}

float ChallengeModes::getXpBonusForChallenge(ChallengeModeSettings setting) const
{
    if (!IsChallengeIndex(setting))
        return 1.0f;
    return definitions[setting].xpMultiplier;
}

ChallengeDefinition const* ChallengeModes::getDefinition(ChallengeModeSettings setting) const
{
    if (!IsChallengeIndex(setting))
        return nullptr;
    return &definitions[setting];
}

std::string const& ChallengeModes::getDisplayName(ChallengeModeSettings setting) const
{
    static std::string const unknown = "Unknown";
    if (!IsChallengeIndex(setting))
        return unknown;
    return definitions[setting].displayName;
}

bool ChallengeModes::hasRestrictingChallenge(Player* player) const
{
    if (!player || !enabled())
        return false;
    for (ChallengeModeSettings setting : ALL_CHALLENGES)
    {
        if (setting == SETTING_PROGRESSION)
            continue;
        if (challengeEnabledForPlayer(setting, player))
            return true;
    }
    return false;
}

// A character without Progression holds every stage quest too, so the stage counts only once mod-individual-progression has really applied the mode.
static bool ProgressionApplied(Player* player)
{
    return sChallengeModes->challengeEnabledForPlayer(SETTING_PROGRESSION, player) && player->GetPlayerSetting(PROGRESSION_INIT_SOURCE, 0).value;
}

bool ChallengeModes::isHeldByProgression(Player* player) const
{
    return player && enabled() && fullRunEnabled && hasRestrictingChallenge(player) && ProgressionApplied(player);
}

// Reads player settings only, so it needs no header of mod-individual-progression. Nothing in a level-up turns one of these settings on, and the first challenge to end turns one off, so every challenge gets the same answer in one level-up, whatever the hook order.
bool ChallengeModes::isFullRun(Player* player) const
{
    if (!player || !enabled() || !fullRunEnabled || !challengeEnabledForPlayer(SETTING_PROGRESSION, player))
        return false;
    if (!player->GetPlayerSetting(PROGRESSION_INIT_SOURCE, 0).value)
        return false;
    for (ChallengeModeSettings setting : FULL_RUN_CHALLENGES)
        if (!challengeEnabledForPlayer(setting, player) || isCompleted(player, setting))
            return false;
    return true;
}

bool ChallengeModes::canGroupTogether(Player* first, Player* second) const
{
    bool const firstRestricted = hasRestrictingChallenge(first);
    if (firstRestricted == hasRestrictingChallenge(second))
        return true;
    Player* restricted = firstRestricted ? first : second;
    Player* other = firstRestricted ? second : first;
    return restricted->GetLevel() >= FULL_RUN_LEVEL && isHeldByProgression(restricted) && other->GetPlayerSetting(SETTING_SOURCE, SETTING_COMPLETED).value != 0;
}

namespace
{
    // The module's settings of a character that may be offline.
    struct DealState
    {
        bool restricted = false;
        bool held = false; // by Progression, at level 80 or higher
        bool finishedOne = false;
        bool gm = false;
    };

    DealState ReadDealState(Player* player)
    {
        DealState state;
        state.restricted = sChallengeModes->hasRestrictingChallenge(player);
        state.held = state.restricted && player->GetLevel() >= FULL_RUN_LEVEL && sChallengeModes->isHeldByProgression(player);
        state.finishedOne = player->GetPlayerSetting(SETTING_SOURCE, SETTING_COMPLETED).value != 0;
        state.gm = player->GetSession() && player->GetSession()->GetSecurity() > SEC_PLAYER;
        return state;
    }

    DealState ReadDealState(ObjectGuid guid)
    {
        if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
            return ReadDealState(player);

        DealState state;
        std::map<std::string, PlayerSettingVector> settings;
        CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
        stmt->SetData(0, guid.GetCounter());
        if (PreparedQueryResult result = CharacterDatabase.Query(stmt))
        {
            do
            {
                Field* fields = result->Fetch();
                settings[fields[0].Get<std::string>()] = PlayerSettingsStore::ParseSettingsData(fields[1].Get<std::string>());
            } while (result->NextRow());
        }
        auto const value = [&settings](std::string const& source, std::size_t index) -> uint32
        {
            auto const it = settings.find(source);
            return it != settings.end() && index < it->second.size() ? it->second[index].value : 0;
        };

        for (ChallengeModeSettings setting : ALL_CHALLENGES)
            if (setting != SETTING_PROGRESSION && sChallengeModes->challengeEnabled(setting) && value(SETTING_SOURCE, setting))
                state.restricted = true;
        uint8 const level = sCharacterCache->GetCharacterLevelByGuid(guid);
        state.held = state.restricted && level >= FULL_RUN_LEVEL && sChallengeModes->fullRunEnabled && sChallengeModes->challengeEnabled(SETTING_PROGRESSION) && value(SETTING_SOURCE, SETTING_PROGRESSION) && value(PROGRESSION_INIT_SOURCE, 0);
        state.finishedOne = value(SETTING_SOURCE, SETTING_COMPLETED) != 0;
        uint32 const account = sCharacterCache->GetCharacterAccountIdByGuid(guid);
        state.gm = account && AccountMgr::GetSecurity(account) > SEC_PLAYER;
        return state;
    }
}

bool ChallengeModes::canDealWith(Player* player, ObjectGuid other) const
{
    if (!player || !enabled() || player->GetGUID() == other)
        return true;
    DealState const mine = ReadDealState(player);
    if (mine.gm)
        return true;
    DealState const theirs = ReadDealState(other);
    if (theirs.gm || mine.restricted == theirs.restricted)
        return true;
    // Exactly one of them is restricted.
    return mine.restricted ? mine.held && theirs.finishedOne : theirs.held && mine.finishedOne;
}

bool ChallengeModes::rewardsPaid(Player* player, ChallengeModeSettings setting) const
{
    return player && IsChallengeIndex(setting) && (player->GetPlayerSetting(SETTING_SOURCE, SETTING_REWARDS_PAID).value & (1u << setting)) != 0;
}

void ChallengeModes::setRewardsPaid(Player* player, ChallengeModeSettings setting, bool paid) const
{
    if (!player || !IsChallengeIndex(setting) || rewardsPaid(player, setting) == paid)
        return;
    uint32 const mask = player->GetPlayerSetting(SETTING_SOURCE, SETTING_REWARDS_PAID).value;
    player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_REWARDS_PAID, paid ? mask | (1u << setting) : mask & ~(1u << setting));
}

uint8 ChallengeModes::lastRewardLevel(ChallengeModeSettings setting) const
{
    ChallengeDefinition const* def = getDefinition(setting);
    if (!def)
        return 0;
    if (def->disableLevel)
        return uint8(std::min<uint32>(def->disableLevel, 255));
    uint8 last = 0;
    auto check = [&last](auto const& rewards)
    {
        if (!rewards.empty())
            last = std::max(last, rewards.rbegin()->first);
    };
    check(def->titleRewards);
    check(def->talentRewards);
    check(def->itemRewards);
    check(def->goldRewards);
    check(def->achievementRewards);
    check(def->tcgCodeRewards);
    return last;
}

void ChallengeModes::endChallenge(Player* player, ChallengeModeSettings setting) const
{
    player->UpdatePlayerSetting(SETTING_SOURCE, setting, 0);
    setRewardsPaid(player, setting, false);
    markCompleted(player, setting);
}

void ChallengeModes::settleFullRun(Player* player) const
{
    if (!player || !enabled())
        return;

    // Nothing ends or completes for a fallen Hardcore character.
    if (isFallen(player))
        return;

    bool const fullRun = isFullRun(player); // asked before anything ends: a full run needs every challenge still on
    bool const held = isHeldByProgression(player);
    bool const beaten = held && player->GetLevel() >= FULL_RUN_LEVEL && player->IsQuestRewarded(FINAL_RAID_QUEST);
    if (!held || beaten)
    {
        bool wasHeld = false;
        std::string ended;
        for (ChallengeModeSettings setting : FULL_RUN_CHALLENGES)
        {
            if (!challengeEnabledForPlayer(setting, player))
                continue;
            uint32 const disableLevel = getDisableLevel(setting);
            if (!beaten && (!disableLevel || disableLevel > player->GetLevel()))
                continue;
            // Only a level set while the character was offline gets here unpaid.
            if (rewardsPaid(player, setting))
                wasHeld = true;
            else if (uint8 const last = lastRewardLevel(setting); last && !isCompleted(player, setting))
                grantLevelRewards(player, setting, last);
            endChallenge(player, setting);
            ended += (ended.empty() ? "" : ", ") + getDisplayName(setting);
        }
        if (beaten && fullRun)
        {
            player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_FULL_RUN_CREDIT, FULL_RUN_CREDIT_OWED);
            LOG_INFO("module", "mod-challenge-modes: {} (guid {}) finished a full run.", player->GetName(), player->GetGUID().GetCounter());
            SendSys(player, "You have beaten the final raid with all six challenges and Progression on. Your full run is complete, and every challenge restriction is lifted.");
        }
        else if (!ended.empty())
            SendSys(player, (beaten ? "You have beaten the final raid. " : wasHeld ? "Progression no longer holds your challenges. " : "") + std::string("Challenges complete: ") + ended + ". Their restrictions are lifted.");
        if (!ended.empty() && !hasRestrictingChallenge(player))
            SendSys(player, "You have no challenges left that limit grouping. You can group with anyone.");
    }

    creditFullRun(player);
}

// The core ignores achievement progress in GM mode, so the credit stays owed until the achievement is really there; every login tries again.
void ChallengeModes::creditFullRun(Player* player) const
{
    if (player->GetPlayerSetting(SETTING_SOURCE, SETTING_FULL_RUN_CREDIT).value != FULL_RUN_CREDIT_OWED)
        return;
    if (!player->HasAchieved(FULL_RUN_ACHIEVEMENT))
        player->UpdateAchievementCriteria(ACHIEVEMENT_CRITERIA_TYPE_KILL_CREATURE, FULL_RUN_CRITERION_ASSET, 1);
    if (player->HasAchieved(FULL_RUN_ACHIEVEMENT))
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_FULL_RUN_CREDIT, FULL_RUN_CREDIT_GIVEN);
}

void ChallengeModes::scheduleFullRunCheck(Player* player, bool reachedLevel, Milliseconds delay) const
{
    if (!player)
        return;
    ObjectGuid const guid = player->GetGUID();
    player->m_Events.AddEventAtOffset([guid, reachedLevel]()
    {
        Player* target = ObjectAccessor::FindPlayer(guid);
        if (!target)
            return;
        sChallengeModes->settleFullRun(target);
        if (reachedLevel && target->GetLevel() >= FULL_RUN_LEVEL && sChallengeModes->isHeldByProgression(target))
            SendSys(target, "You are level 80. Your level 80 rewards are yours, but your challenges stay on until you finish Progression by beating the final raid (Halion)." + std::string(sChallengeModes->challengeEnabledForPlayer(SETTING_HARDCORE, target) ? " A Hardcore death still ends this character." : "") + " You can now also group with characters that have finished a challenge.");
    }, delay);
}

std::string ChallengeModes::activeChallengeList(Player* player) const
{
    std::string list;
    for (ChallengeModeSettings setting : ALL_CHALLENGES)
    {
        if (!challengeEnabledForPlayer(setting, player))
            continue;
        if (!list.empty())
            list += ", ";
        list += getDisplayName(setting);
    }
    return list;
}

// Level 1, or a death knight up to level 55: the characters the shrine shows itself to.
bool ChallengeModes::canTakeChallenges(Player const* player, std::string* reason) const
{
    if (!player || !enabled())
    {
        if (reason)
            *reason = "Challenges are off on this server.";
        return false;
    }
    if (player->GetLevel() > (player->getClass() == CLASS_DEATH_KNIGHT ? 55 : 1))
    {
        if (reason)
            *reason = "Challenges can only be taken at level 1, or up to level 55 on a death knight.";
        return false;
    }
    return true;
}

bool ChallengeModes::isOfferable(Player* player, ChallengeModeSettings setting) const
{
    auto held = [player](ChallengeModeSettings other) { return player->GetPlayerSetting(SETTING_SOURCE, other).value != 0; };
    if (!player || !IsChallengeIndex(setting) || !challengeEnabled(setting) || held(setting))
        return false;
    // Combinations the original module forbids
    static constexpr std::pair<ChallengeModeSettings, ChallengeModeSettings> EXCLUSIVE[] =
    {
        { SETTING_HARDCORE, SETTING_SEMI_HARDCORE }, { SETTING_SLOW_XP_GAIN, SETTING_VERY_SLOW_XP_GAIN }, { SETTING_SELF_CRAFTED, SETTING_IRON_MAN }
    };
    for (auto const& [first, second] : EXCLUSIVE)
        if ((setting == first && held(second)) || (setting == second && held(first)))
            return false;
    return true;
}

bool ChallengeModes::takeChallenge(Player* player, ChallengeModeSettings setting, std::string* reason, bool anyLevel) const
{
    auto refuse = [reason](std::string const& text)
    {
        if (reason)
            *reason = text;
        return false;
    };

    if (!(anyLevel && player && enabled()) && !canTakeChallenges(player, reason))
        return false;
    if (!isOfferable(player, setting))
        return refuse("This character cannot take that challenge.");
    if (isFallen(player))
        return refuse("An Oathfallen character cannot take a challenge.");

    // Taking a restricting challenge while grouped with unrestricted characters would break the grouping rule
    if (setting != SETTING_PROGRESSION && groupRestriction && !hasRestrictingChallenge(player))
        if (Group* group = player->GetGroup())
            if (!group->isBGGroup() && !group->isBFGroup() && group->GetMembersCount() > 1)
                return refuse("Leave your group before taking this challenge: challenge characters can only group with other challenge characters.");

    // Hard modes move the character into the challenge guild; check first, so a refusal leaves the character unchanged
    if (setting != SETTING_PROGRESSION && challengeGuildId && !canJoinChallengeGuild(player, reason))
        return false;

    if (setting == SETTING_PROGRESSION)
    {
#ifdef TOFU_HAS_INDIVIDUAL_PROGRESSION
        sIndividualProgression->SetProgressionMode(player, true);
#else
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_PROGRESSION, 1);
#endif
    }
    else
        player->UpdatePlayerSetting(SETTING_SOURCE, setting, 1);

    // A newly taken challenge is owed its rewards
    setRewardsPaid(player, setting, false);
    LOG_INFO("module", "mod-challenge-modes: {} (guid {}) took {}.", player->GetName(), player->GetGUID().GetCounter(), getDisplayName(setting));
    SendSys(player, "Challenge enabled: " + getDisplayName(setting) + ".");
    if (setting != SETTING_PROGRESSION)
        moveToChallengeGuild(player);
    // mod-individual-xp sets the rate itself at the next XP gain or login; this tells the player now
    std::string const until = fullRunEnabled ? "until level 80 (with Progression, until you beat the final raid)." : "until level 80.";
    if (setting == SETTING_ONE_RATE)
        SendSys(player, "Your XP rate is now locked at x1 by your " + getDisplayName(setting) + " challenge " + until);
    else if (setting == SETTING_QUEST_XP_ONLY)
    {
        SendSys(player, "From now on only quests and exploration give you XP, and flight masters fly you the ordinary way, " + until);
        turnOffInstantFlight(player);
    }
    if (!isFullRun(player) && isHeldByProgression(player))
        SendSys(player, "You are on Progression, so your challenges stay on past level 80, until you beat the final raid. Level 80 still pays their rewards.");
    if (isFullRun(player))
        SendSys(player, "All six challenges and Progression are on: this is a full run. Level 80 pays its rewards, but every rule stays until you beat the final raid.");
    if ((setting == SETTING_SELF_CRAFTED || setting == SETTING_ITEM_QUALITY_LEVEL) && enforceEquipmentEnabled)
        scheduleEquipmentCheck(player);
    updateStatusBuff(player);
    return true;
}

bool ChallengeModes::isProgressionRunning(Player* player) const
{
    return player && ProgressionApplied(player) && !player->IsQuestRewarded(FINAL_RAID_QUEST);
}

bool ChallengeModes::isProgressionFinished(Player* player) const
{
    return player && ProgressionApplied(player) && player->IsQuestRewarded(FINAL_RAID_QUEST);
}

// The master achievement, not the list of challenges, says that every challenge was finished: a challenge added later takes nothing from who finished before. It comes at level 80, so while Progression still holds the challenges they do not count as finished.
bool ChallengeModes::hasStatusBuff(Player* player, ChallengeStatusBuff buff) const
{
    if (!player || !enabled() || !statusBuffEnabled)
        return false;
    bool const every = masterAchievementId && player->HasAchieved(masterAchievementId) && !hasRestrictingChallenge(player);
    switch (buff)
    {
        case CHALLENGE_BUFF_ACTIVE:
            return hasRestrictingChallenge(player) || isProgressionRunning(player);
        case CHALLENGE_BUFF_CHALLENGES:
            return every;
        case CHALLENGE_BUFF_PROGRESSION:
            return isProgressionFinished(player);
        case CHALLENGE_BUFF_SOME:
            return !every && std::any_of(ALL_CHALLENGES.begin(), ALL_CHALLENGES.end(), [&](ChallengeModeSettings setting) { return setting != SETTING_PROGRESSION && isCompleted(player, setting); });
        default:
            return false;
    }
}

std::vector<std::string> ChallengeModes::statusLines(Player* player, ChallengeStatusBuff buff) const
{
    std::vector<std::string> lines;
    if ((buff != CHALLENGE_BUFF_ACTIVE && buff != CHALLENGE_BUFF_SOME) || !hasStatusBuff(player, buff))
        return lines;
    bool const running = buff == CHALLENGE_BUFF_ACTIVE;

    for (ChallengeModeSettings setting : ALL_CHALLENGES)
        if (setting != SETTING_PROGRESSION && (running ? challengeEnabledForPlayer(setting, player) : isCompleted(player, setting)))
            lines.push_back(getDisplayName(setting));

    if (running && isProgressionRunning(player))
    {
        uint32 stage = 0;
        for (uint32 i = 1; i <= FINAL_RAID_QUEST - PROGRESSION_QUEST_BASE; ++i)
            if (player->IsQuestRewarded(PROGRESSION_QUEST_BASE + i))
                stage = i;
        std::string goal;
#ifdef TOFU_HAS_STAGE_NAMES
        for (IPAnnounceStateName const& state : IPAnnounceStates)
            if (state.level <= stage)
                goal = state.nextGate;
#endif
        lines.push_back(getDisplayName(SETTING_PROGRESSION) + ": " + (goal.empty() ? "stage " + std::to_string(stage) : goal + " (stage " + std::to_string(stage) + ")"));
    }
    return lines;
}

void ChallengeModes::updateStatusBuff(Player* player) const
{
    if (!player || !player->IsInWorld() || player->IsBeingTeleported())
        return;
    for (ChallengeStatusBuff buff : CHALLENGE_STATUS_BUFFS)
    {
        bool const wanted = hasStatusBuff(player, buff);
        if (wanted == player->HasAura(buff))
            continue;
        if (!wanted)
            player->RemoveAurasDueToSpell(buff);
        else if (sSpellMgr->GetSpellInfo(buff))
            player->AddAura(buff, player);
    }
}

bool ChallengeModes::isSelfCraftedExempt(ItemTemplate const* proto) const
{
    if (!proto)
        return false;
    // Shirts and tabards
    if (proto->InventoryType == INVTYPE_BODY || proto->InventoryType == INVTYPE_TABARD)
        return true;
    // Bags and quivers are containers, not gear
    if (proto->Class == ITEM_CLASS_CONTAINER || proto->Class == ITEM_CLASS_QUIVER || proto->InventoryType == INVTYPE_BAG || proto->InventoryType == INVTYPE_QUIVER)
        return true;
    // Tools: fishing poles, and every item a profession spell requires as a tool (Mining Pick, Blacksmith Hammer, Arclight Spanner, and so on)
    if (proto->Class == ITEM_CLASS_WEAPON && proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE)
        return true;
    if (professionToolItems.count(proto->ItemId))
        return true;
    // Items that are themselves needed for a quest (worn to see or interact with something, handed in, or started from)
    if (proto->Class == ITEM_CLASS_QUEST || proto->Bonding == BIND_QUEST_ITEM || proto->StartQuest != 0 || questNeededItems.count(proto->ItemId))
        return true;
    // Starting weapons and gear
    if (startingGearItems.count(proto->ItemId))
        return true;
    return selfCraftedExtraExemptItems.count(proto->ItemId) != 0;
}

std::string ChallengeModes::exemptItemNames(ChallengeModeSettings setting) const
{
    std::unordered_set<uint32> const* ids = nullptr;
    if (setting == SETTING_SELF_CRAFTED)
        ids = &selfCraftedExtraExemptItems;
    else if (setting == SETTING_ITEM_QUALITY_LEVEL)
        ids = &itemQualityExtraExemptItems;
    if (!ids || ids->empty())
        return "";

    std::vector<uint32> sorted(ids->begin(), ids->end());
    std::sort(sorted.begin(), sorted.end());
    std::vector<std::string> names;
    for (uint32 id : sorted)
        if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(id))
            names.push_back(proto->Name1);

    std::string list;
    for (size_t i = 0; i < names.size(); ++i)
    {
        if (i > 0)
            list += names.size() == 2 ? " and " : (i + 1 == names.size() ? ", and " : ", ");
        list += names[i];
    }
    return list;
}

bool ChallengeModes::isEquipAllowed(Player* player, Item* item, std::string* reason) const
{
    if (!player || !item)
        return true;
    ItemTemplate const* proto = item->GetTemplate();
    if (!proto)
        return true;

    if (challengeEnabledForPlayer(SETTING_SELF_CRAFTED, player) && !isSelfCraftedExempt(proto) && item->GetGuidValue(ITEM_FIELD_CREATOR) != player->GetGUID())
    {
        if (reason)
            *reason = getDisplayName(SETTING_SELF_CRAFTED);
        return false;
    }

    if (challengeEnabledForPlayer(SETTING_ITEM_QUALITY_LEVEL, player) && !isRareGearAllowed(player, proto) && proto->Class != ITEM_CLASS_CONTAINER && proto->Class != ITEM_CLASS_QUIVER && proto->Quality > itemQualityMax && !itemQualityExtraExemptItems.count(proto->ItemId))
    {
        if (reason)
            *reason = getDisplayName(SETTING_ITEM_QUALITY_LEVEL);
        return false;
    }

    if (challengeEnabledForPlayer(SETTING_IRON_MAN, player) && proto->Quality > ITEM_QUALITY_NORMAL)
    {
        if (reason)
            *reason = getDisplayName(SETTING_IRON_MAN);
        return false;
    }

    return true;
}

// Every blue item belongs to an expansion by its item level; a required level past the old cap settles the few that the item level puts too early.
bool ChallengeModes::isRareGearAllowed(Player* player, ItemTemplate const* proto) const
{
    if (!player || !proto || proto->Quality != ITEM_QUALITY_RARE || !isHeldByProgression(player))
        return false;
    uint8 cap = 60;
    if (proto->ItemLevel >= northrendItemLevel || proto->RequiredLevel > 70)
        cap = 80;
    else if (proto->ItemLevel >= outlandItemLevel || proto->RequiredLevel > 60)
        cap = 70;
    return player->GetLevel() >= cap;
}

bool ChallengeModes::turnOffInstantFlight(Player* player) const
{
    if (!player || !challengeEnabledForPlayer(SETTING_QUEST_XP_ONLY, player) || !ReadInstantFlight(*player))
        return false;
    player->ToggleInstantFlight();
    return true;
}

bool ChallengeModes::isExiled(Player* player) const
{
    // A fallen character lives on GM Island.
    return player && challengeEnabledForPlayer(SETTING_EXILED, player) && !isFallen(player);
}

bool ChallengeModes::isOnGMIsland(uint32 mapId, float x, float y, float z)
{
    return mapId == 1 && sMapMgr->GetZoneId(PHASEMASK_NORMAL, mapId, x, y, z) == GM_ISLAND;
}

void ChallengeModes::enforceExile(Player* player) const
{
    if (!isExiled(player))
        return;
    // A hearthstone bound on the island goes back to where the race starts, because every way home (unstuck, a closed instance, a lost place at login) would lead there.
    if (isOnGMIsland(player->m_homebindMapId, player->m_homebindX, player->m_homebindY, player->m_homebindZ))
        if (PlayerInfo const* start = sObjectMgr->GetPlayerInfo(player->getRace(true), player->getClass()))
        {
            player->SetHomebind(WorldLocation(start->mapId, start->positionX, start->positionY, start->positionZ, start->orientation), start->areaId);
            WorldPacket data(SMSG_BINDPOINTUPDATE, 5 * 4);
            data << float(start->positionX) << float(start->positionY) << float(start->positionZ) << uint32(start->mapId) << uint32(start->areaId);
            player->SendDirectMessage(&data);
            SendSys(player, "You are Exiled: your hearthstone was moved from GM Island to where your people start.");
        }
    if (!player->IsInWorld() || player->IsBeingTeleported())
        return;
    bool const letThrough = player->GetPlayerSetting(EXILE_SOURCE, 0).value != 0;
    if (!isOnGMIsland(player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ()))
    {
        if (letThrough)
            player->UpdatePlayerSetting(EXILE_SOURCE, 0, 0);
        return;
    }
    if (letThrough)
        return;
    SendSys(player, "You are Exiled: GM Island is closed to you until your challenge is finished.");
    player->TeleportTo(player->m_homebindMapId, player->m_homebindX, player->m_homebindY, player->m_homebindZ, player->GetOrientation());
}

// Moves every equipped item the player's challenges forbid into the bags, or into the mailbox when the bags are full. Mirrors Player::AutoUnequipOffhandIfNeed.
bool ChallengeModes::canJoinChallengeGuild(Player* player, std::string* reason) const
{
    if (!challengeGuildId || !player || player->GetGuildId() == challengeGuildId)
        return true;
    if (!sGuildMgr->GetGuildById(challengeGuildId))
    {
        if (reason)
            *reason = "The challenge guild is missing, so no challenge can be taken right now. Tell a GM.";
        return false;
    }
    if (Guild* current = player->GetGuild())
    {
        if (current->GetLeaderGUID() == player->GetGUID() && current->GetMemberCount() > 1)
        {
            if (reason)
                *reason = "You lead <" + current->GetName() + ">. Challenge characters must join the challenge guild, so pass leadership on (/gleader <name>) before taking this challenge.";
            return false;
        }
    }
    return true;
}

void ChallengeModes::moveToChallengeGuild(Player* player) const
{
    if (!challengeGuildId || !player || !player->GetSession() || player->GetGuildId() == challengeGuildId)
        return;
    Guild* target = sGuildMgr->GetGuildById(challengeGuildId);
    if (!target)
    {
        LOG_ERROR("module", "mod-challenge-modes: ChallengeModes.Guild.Id {} is not a guild; {} was not moved.", challengeGuildId, player->GetName());
        return;
    }
    std::string reason;
    if (!canJoinChallengeGuild(player, &reason))
    {
        SendSys(player, reason);
        return;
    }
    if (Guild* current = player->GetGuild())
    {
        // The core's own /gquit path: guildmates see the leave message, and a guild of one is disbanded (current is deleted then, so it is not used again).
        current->HandleLeaveMember(player->GetSession());
        if (player->GetGuildId() != 0)
        {
            LOG_ERROR("module", "mod-challenge-modes: {} could not leave guild {}; not moved to guild {}.", player->GetName(), player->GetGuildId(), challengeGuildId);
            return;
        }
    }
    if (target->AddMember(player->GetGUID()))
    {
        LOG_INFO("module", "mod-challenge-modes: {} joined guild {} <{}> for a challenge.", player->GetName(), challengeGuildId, target->GetName());
        SendSys(player, "You have joined <" + target->GetName() + "> for your challenge. You stay in it until your challenges are complete.");
    }
    else
        LOG_ERROR("module", "mod-challenge-modes: adding {} to guild {} failed.", player->GetName(), challengeGuildId);
}

void ChallengeModes::enforceEquipment(Player* player) const
{
    if (!player || !player->IsInWorld())
        return;

    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!item)
            continue;

        std::string reason;
        if (isEquipAllowed(player, item, &reason))
            continue;

        std::string const itemName = item->GetTemplate()->Name1;
        ItemPosCountVec dest;
        InventoryResult msg = player->CanStoreItem(NULL_BAG, NULL_SLOT, dest, item, false);
        if (msg == EQUIP_ERR_OK)
        {
            player->RemoveItem(INVENTORY_SLOT_BAG_0, slot, true);
            player->StoreItem(dest, item, true);
            SendSys(player, "[" + itemName + "] was unequipped and moved to your bags: it breaks your " + reason + " challenge.");
        }
        else
        {
            player->MoveItemFromInventory(INVENTORY_SLOT_BAG_0, slot, true);
            CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
            item->DeleteFromInventoryDB(trans);
            item->SaveToDB(trans);
            MailDraft("Unequipped item", "This item breaks your " + reason + " challenge, and your bags were full, so it was mailed to you.").AddItem(item).SendMailTo(trans, player, MailSender(player, MAIL_STATIONERY_GM), MAIL_CHECK_MASK_COPIED);
            CharacterDatabase.CommitTransaction(trans);
            SendSys(player, "[" + itemName + "] was unequipped and mailed to you: it breaks your " + reason + " challenge.");
        }
    }
}

// Equipping can happen inside code that still holds the item (bot gear commands, item loading), so the check runs on the next player update instead of inside the equip call.
void ChallengeModes::scheduleEquipmentCheck(Player* player) const
{
    if (!player)
        return;
    ObjectGuid const guid = player->GetGUID();
    player->m_Events.AddEventAtOffset([guid]()
    {
        if (Player* target = ObjectAccessor::FindPlayer(guid))
            sChallengeModes->enforceEquipment(target);
    }, 100ms);
}

// " Also allowed: <items>." for the items in the mode's ExemptItems key, or nothing.
static std::string AlsoAllowed(ChallengeModeSettings setting)
{
    std::string names = sChallengeModes->exemptItemNames(setting);
    return names.empty() ? std::string() : " Also allowed: " + names + ".";
}

// How a challenge ends, for the five that end at level 80.
static std::string EndsText()
{
    return sChallengeModes->fullRunEnabled ? " Ends at level 80, or with Progression, when you beat the final raid." : " Ends at level 80.";
}

std::string ChallengeModes::describe(ChallengeModeSettings setting) const
{
    switch (setting)
    {
        case SETTING_HARDCORE:
            return "Hardcore: if you die, this character is Oathfallen for good. It can only walk and talk on GM Island." + EndsText();
        case SETTING_SELF_CRAFTED:
            return "Self-Made: you can only equip items you crafted yourself. Exempt: items needed for a quest, starting weapons and gear, tools such as fishing poles, shirts, tabards, and bags." + AlsoAllowed(setting) + EndsText();
        case SETTING_ITEM_QUALITY_LEVEL:
            return "Threadbare: you can only wear gear of green (Uncommon) quality or lower. With Progression, once you reach an expansion's level cap you can also wear blue (Rare) gear from that expansion. Bags and quivers are exempt." + AlsoAllowed(setting) + EndsText();
        case SETTING_ONE_RATE:
            return "The Long Road: your personal XP rate (.xp) is set to x1 and locked." + EndsText();
        case SETTING_QUEST_XP_ONLY:
            return "Wayfarer: only quests and exploration give you XP, and exploration gives three times the usual amount. Your pet still gets its kill XP. Flight masters fly you the ordinary way, never instantly. The Pocket Portal can take you only to the Guild Hub, and your bots can be summoned only from 10 yards away or less. Your personal XP rate (.xp) stays yours to pick." + EndsText();
        case SETTING_EXILED:
            return "Exiled: you are banished from GM Island. No portal, hearthstone, or summons will take you there." + EndsText();
        case SETTING_PROGRESSION:
            return std::string("Progression: the world opens up raid tier by raid tier, starting in Classic, and your level cap rises as you clear each tier. Rewards at level 80. Ends when you clear the final raid tier.") + (fullRunEnabled ? " Any challenge you take with it stays on past level 80 too, until you beat the final raid." : "");
        case SETTING_SEMI_HARDCORE:
            return "Semi-Hardcore: dying destroys your worn gear and gold.";
        case SETTING_SLOW_XP_GAIN:
            return "Slow XP: you receive reduced XP.";
        case SETTING_VERY_SLOW_XP_GAIN:
            return "Very Slow XP: you receive greatly reduced XP.";
        case SETTING_IRON_MAN:
            return "Iron Man: white gear only, no talents, professions, or grouping.";
        default:
            return "";
    }
}

std::string ChallengeModes::describeGroupRule(ChallengeModeSettings setting) const
{
    if (setting == SETTING_PROGRESSION)
        return "";
    std::string text = "While it is active you can only group ";
    text += tradeRestriction ? "and trade with other challenge characters." : "with other challenge characters.";
    if (mailRestriction)
        text += " Items and gold in your mail must come from them, a GM, or the server.";
    if (auctionRestriction)
        text += " At the auction house you can only buy from them and the auction bot, and only they can buy from you.";
    return text + (fullRunEnabled ? " With Progression, from level 80, characters that have finished a challenge count too." : "");
}

bool ChallengeModes::isCompleted(Player* player, ChallengeModeSettings setting) const
{
    if (!player || !IsChallengeIndex(setting))
        return false;
    return (player->GetPlayerSetting(SETTING_SOURCE, SETTING_COMPLETED).value & (1u << setting)) != 0;
}

void ChallengeModes::markCompleted(Player* player, ChallengeModeSettings setting) const
{
    if (!player || !IsChallengeIndex(setting))
        return;
    uint32 mask = player->GetPlayerSetting(SETTING_SOURCE, SETTING_COMPLETED).value;
    player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_COMPLETED, mask | (1u << setting));
}

void ChallengeModes::grantLevelRewards(Player* player, ChallengeModeSettings setting, uint8 level) const
{
    ChallengeDefinition const* def = getDefinition(setting);
    if (!player || !def)
        return;

    if (auto it = def->titleRewards.find(level); it != def->titleRewards.end())
    {
        for (uint32 titleId : it->second)
        {
            CharTitlesEntry const* titleInfo = sCharTitlesStore.LookupEntry(titleId);
            if (!titleInfo)
            {
                LOG_ERROR("module", "mod-challenge-modes: invalid title ID {} in {}.TitleRewards", titleId, def->confName);
                continue;
            }
            player->SetTitle(titleInfo);
        }
    }

    if (auto it = def->talentRewards.find(level); it != def->talentRewards.end() && it->second)
    {
        player->RewardExtraBonusTalentPoints(it->second);
        player->InitTalentForLevel();
        SendSys(player, def->displayName + " reward: " + std::to_string(it->second) + " bonus talent point(s).");
    }

    if (auto it = def->achievementRewards.find(level); it != def->achievementRewards.end())
    {
        for (uint32 achievementId : it->second)
        {
            AchievementEntry const* achievementInfo = sAchievementStore.LookupEntry(achievementId);
            if (!achievementInfo)
            {
                LOG_ERROR("module", "mod-challenge-modes: invalid achievement ID {} in {}.AchievementReward", achievementId, def->confName);
                continue;
            }
            player->CompletedAchievement(achievementInfo);
        }
    }

    std::vector<ChallengeItemReward> items;
    if (auto it = def->itemRewards.find(level); it != def->itemRewards.end())
        items = it->second;

    // Without a sender creature, items keep their own Postmaster mail as before.
    if (!rewardMailSender && !items.empty())
    {
        std::vector<std::pair<uint32, uint32>> mailItems;
        for (ChallengeItemReward const& reward : items)
            mailItems.emplace_back(reward.itemId, reward.count);
        player->SendItemRetrievalMail(mailItems);
        SendSys(player, def->displayName + " reward: item(s) sent to your mailbox.");
        items.clear();
    }

    uint32 gold = 0;
    if (auto it = def->goldRewards.find(level); it != def->goldRewards.end())
        gold = it->second;

    std::vector<std::string> groups;
    if (auto it = def->tcgCodeRewards.find(level); it != def->tcgCodeRewards.end())
        groups = it->second;

    std::string const levelText = std::to_string(level);
    std::string subject = def->rewardMailSubject;
    ReplaceAll(subject, "{MODE}", def->displayName);
    ReplaceAll(subject, "{LEVEL}", levelText);
    std::string body = def->rewardMailBody;
    ReplaceAll(body, "{MODE}", def->displayName);
    ReplaceAll(body, "{LEVEL}", levelText);

    sendRewardMail(player, subject, body, gold, items, groups, def->confName + " level " + levelText);
}

bool ChallengeModes::sendRewardMail(Player* player, std::string const& subject, std::string body, uint32 gold, std::vector<ChallengeItemReward> const& items, std::vector<std::string> const& tcgGroups, std::string const& context) const
{
    if (!player)
        return false;

    std::vector<std::pair<std::string, std::string>> codes; // reward_group, code
    if (!tcgGroups.empty())
    {
        if (!tcgCodesActive())
            LOG_ERROR("module", "mod-challenge-modes: {} has TCG code rewards, but TCG codes are off (ChallengeModes.TcgCodes.Enable = 0, or the table was not found at startup). No code was issued to {}.", context, player->GetName());
        else if (!IsPlayerMadeCharacter(player))
            LOG_INFO("module", "mod-challenge-modes: {} is a random or addclass bot, so no TCG code was issued for {}.", player->GetName(), context);
        else
            for (std::string const& group : tcgGroups)
                codes.emplace_back(group, GenerateTcgCode());
    }

    // Split every item reward into full stacks; a mail holds at most MAX_MAIL_ITEMS stacks.
    std::vector<std::pair<uint32, uint32>> stacks; // item entry, count
    for (ChallengeItemReward const& reward : items)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(reward.itemId);
        if (!proto)
        {
            LOG_ERROR("module", "mod-challenge-modes: {} rewards item {}, which does not exist. It was skipped for {}.", context, reward.itemId, player->GetName());
            continue;
        }
        uint32 const maxStack = std::max<uint32>(1, proto->GetMaxStackSize());
        uint32 left = reward.count ? reward.count : 1;
        while (left)
        {
            uint32 const count = std::min(left, maxStack);
            stacks.emplace_back(reward.itemId, count);
            left -= count;
        }
    }

    if (!gold && codes.empty() && stacks.empty())
        return false;

    std::string const codeText = BuildCodeText(codes);
    if (codeText.empty())
    {
        // No codes: drop the placeholder and the blank line written before it.
        ReplaceAll(body, "\n\n{CODES}", "");
        ReplaceAll(body, "{CODES}", "");
    }
    else if (body.find("{CODES}") != std::string::npos)
        ReplaceAll(body, "{CODES}", codeText);
    else
        body += "\n\n" + codeText; // a code is never dropped because the body lost its placeholder

    MailSender const sender = rewardMailSender ? MailSender(MAIL_CREATURE, rewardMailSender, MAIL_STATIONERY_DEFAULT) : MailSender(player, MAIL_STATIONERY_GM);

    // The codes, the items, and the mails are saved in one transaction: either the player gets every mail and every code in them exists, or nothing happens.
    CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
    for (auto const& [group, code] : codes)
        trans->Append("INSERT INTO `{}` (code, reward_group, redeemed, account_id, character_guid, redeemed_date) VALUES ('{}', '{}', 0, NULL, NULL, NULL)", tcgCodesTable, code, group);

    size_t next = 0;
    uint32 mails = 0;
    do
    {
        bool const first = mails == 0;
        MailDraft draft(first ? subject : subject + " (continued)", first ? body : std::string("The rest of your reward is enclosed."));
        if (first && gold)
            draft.AddMoney(gold);
        for (uint8 slot = 0; slot < MAX_MAIL_ITEMS && next < stacks.size(); ++slot, ++next)
        {
            if (Item* item = Item::CreateItem(stacks[next].first, stacks[next].second))
            {
                item->SaveToDB(trans);
                draft.AddItem(item);
            }
        }
        draft.SendMailTo(trans, MailReceiver(player), sender);
        ++mails;
    } while (next < stacks.size());
    CharacterDatabase.CommitTransaction(trans);

    for (auto const& [group, code] : codes)
        LOG_INFO("module", "mod-challenge-modes: issued TCG code {} ({}) to {} (guid {}, account {}) for {}.", code, group, player->GetName(), player->GetGUID().GetCounter(), player->GetSession() ? player->GetSession()->GetAccountId() : 0, context);

    std::vector<std::string> parts;
    if (gold)
        parts.push_back(std::to_string(gold / 10000) + " gold");
    if (!stacks.empty())
        parts.push_back("item(s)");
    if (!codes.empty())
        parts.push_back(std::to_string(codes.size()) + " redemption code(s)");
    std::string summary;
    for (size_t i = 0; i < parts.size(); ++i)
        summary += (i == 0 ? "" : (i + 1 == parts.size() ? " and " : ", ")) + parts[i];
    SendSys(player, "Reward: " + summary + " sent to your mailbox.");
    return true;
}

void ChallengeModes::grantMasterReward(Player* player) const
{
    if (!player || !masterAchievementId || (masterTcgCodeRewards.empty() && masterItemRewards.empty() && !masterGoldReward))
        return;

    if (!IsPlayerMadeCharacter(player))
        return;

    if (player->GetPlayerSetting(MASTER_SETTING_SOURCE, MASTER_SETTING_SENT).value)
    {
        LOG_INFO("module", "mod-challenge-modes: {} completed achievement {} again; the master reward mail was already sent once, so none was sent.", player->GetName(), masterAchievementId);
        return;
    }

    if (sendRewardMail(player, masterMailSubject, masterMailBody, masterGoldReward, masterItemRewards, masterTcgCodeRewards, "Master achievement " + std::to_string(masterAchievementId)))
        player->UpdatePlayerSetting(MASTER_SETTING_SOURCE, MASTER_SETTING_SENT, 1);
}

void ChallengeModes::validateRewardMail()
{
    if (rewardMailSender && !sObjectMgr->GetCreatureTemplate(rewardMailSender))
    {
        LOG_ERROR("module", "mod-challenge-modes: ChallengeModes.RewardMail.Sender {} is not a creature entry. Reward mails come from the player on GM stationery until it is fixed.", rewardMailSender);
        rewardMailSender = 0;
    }

    if (masterAchievementId && !sAchievementStore.LookupEntry(masterAchievementId))
        LOG_ERROR("module", "mod-challenge-modes: ChallengeModes.Master.AchievementId {} is not in Achievement.dbc or achievement_dbc. The master reward mail is never sent.", masterAchievementId);

    LOG_INFO("module", "mod-challenge-modes: reward mails from creature {}; master reward on achievement {} with {} copper, {} item(s), and {} code(s).", rewardMailSender, masterAchievementId, masterGoldReward, masterItemRewards.size(), masterTcgCodeRewards.size());
}

void ChallengeModes::checkTcgCodesTable()
{
    tcgCodesAvailable = false;
    if (!tcgCodesConfigured)
        return;

    if (!IsValidTableName(tcgCodesTable))
    {
        LOG_ERROR("module", "mod-challenge-modes: ChallengeModes.TcgCodes.Table \"{}\" is not a valid table name. TCG code rewards are off.", tcgCodesTable);
        return;
    }

    if (!CharacterDatabase.Query("SHOW TABLES LIKE '{}'", tcgCodesTable))
    {
        LOG_ERROR("module", "mod-challenge-modes: table {} was not found in the characters database (is mod-tcg-vendors installed?). TCG code rewards are off until the next start.", tcgCodesTable);
        return;
    }

    tcgCodesAvailable = true;
    LOG_INFO("module", "mod-challenge-modes: TCG code rewards are on (table {}).", tcgCodesTable);
}

void ChallengeModes::validateTcgCodeRewards() const
{
    for (std::string const& group : masterTcgCodeRewards)
        if (!TCG_REWARD_INFO.count(group))
            LOG_WARN("module", "mod-challenge-modes: ChallengeModes.Master.TcgCodeRewards uses reward_group {}, which mod-tcg-vendors b24b511 does not define. Codes are still issued, but the vendor rejects them unless the key exists.", group);
    for (ChallengeDefinition const& def : definitions)
        for (auto const& [level, groups] : def.tcgCodeRewards)
            for (std::string const& group : groups)
                if (!TCG_REWARD_INFO.count(group))
                    LOG_WARN("module", "mod-challenge-modes: {}.TcgCodeRewards level {} uses reward_group {}, which mod-tcg-vendors b24b511 does not define. Codes are still issued, but the vendor rejects them unless the key exists (check with: python tools/generate_codes.py --list-groups).", def.confName, level, group);
}

// Every item of the pre-3.3 starting kits: the 104 CharStartOutfit records (IDs 1 to 346) of mod-individual-progression's player_starting_gear.sql, as copied into wow-tofuworld-progression data/sql/world/base/ipp_player_starting_gear.sql.
// Characters made while those records were live started with these kits (for example the Acolyte's Dagger 20983 and the Neophyte's Mace), and the records are now deleted, so CharStartOutfit.dbc alone no longer lists them.
static constexpr uint32 PreWrathStartingKitItems[] = { 25, 35, 36, 37, 38, 39, 40, 43, 44, 45, 47, 48, 49, 51, 52, 53, 55, 56, 57, 59, 117, 120, 121, 127, 129, 139, 140, 147, 148, 153, 154, 159, 1395, 1396, 2070, 2092, 2101, 2102, 2105, 2361, 2362, 2504, 2508, 2512, 2516, 3661, 4536, 4540, 4604, 6096, 6097, 6098, 6117, 6118, 6119, 6120, 6121, 6122, 6123, 6124, 6125, 6126, 6127, 6129, 6134, 6135, 6136, 6137, 6138, 6139, 6140, 6144, 6948, 12282, 20857, 20891, 20892, 20893, 20894, 20895, 20896, 20897, 20898, 20899, 20900, 20901, 20980, 20981, 20982, 20983, 23322, 23344, 23345, 23346, 23347, 23348, 23473, 23474, 23475, 23476, 23477, 23478, 23479, 24143, 24145, 24146, 25861, 28979 };

void ChallengeModes::buildStartupData()
{
    questNeededItems.clear();
    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
    {
        if (!quest)
            continue;
        for (uint32 itemId : quest->RequiredItemId)
            if (itemId)
                questNeededItems.insert(itemId);
        for (uint32 itemId : quest->ItemDrop)
            if (itemId)
                questNeededItems.insert(itemId);
        if (quest->GetSrcItemId())
            questNeededItems.insert(quest->GetSrcItemId());
    }

    startingGearItems.clear();
    for (uint32 i = 0; i < sCharStartOutfitStore.GetNumRows(); ++i)
    {
        CharStartOutfitEntry const* outfit = sCharStartOutfitStore.LookupEntry(i);
        if (!outfit)
            continue;
        for (int32 itemId : outfit->ItemId)
            if (itemId > 0)
                startingGearItems.insert(uint32(itemId));
    }
    for (uint32 itemId : PreWrathStartingKitItems)
        startingGearItems.insert(itemId);
    for (uint32 race = 1; race < 32; ++race) // GetPlayerInfo returns null past the last race
    {
        for (uint32 cls = 1; cls < MAX_CLASSES; ++cls)
        {
            PlayerInfo const* info = sObjectMgr->GetPlayerInfo(race, cls);
            if (!info)
                continue;
            for (PlayerCreateInfoItem const& createItem : info->item)
                startingGearItems.insert(createItem.item_id);
        }
    }

    professionToolItems.clear();
    for (uint32 spellId = 1; spellId < sSpellMgr->GetSpellInfoStoreSize(); ++spellId)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            continue;
        for (uint32 toolId : spellInfo->Totem)
            if (toolId)
                professionToolItems.insert(toolId);
    }

    LOG_INFO("module", "mod-challenge-modes: Self-Made exemptions loaded: {} quest items, {} starting gear items, {} profession tools.", questNeededItems.size(), startingGearItems.size(), professionToolItems.size());
}

class ChallengeModes_WorldScript : public WorldScript
{
public:
    ChallengeModes_WorldScript()
        : WorldScript("ChallengeModes_WorldScript")
    {}

    void OnBeforeConfigLoad(bool reload) override
    {
        LoadConfig();
        // The table can only appear with a build and restart, so a reload keeps the startup result and only re-checks the keys.
        if (reload)
        {
            sChallengeModes->validateTcgCodeRewards();
            sChallengeModes->validateRewardMail();
        }
    }

    void OnStartup() override
    {
        sChallengeModes->buildStartupData();
        for (ChallengeStatusBuff buff : CHALLENGE_STATUS_BUFFS)
            if (sChallengeModes->statusBuffEnabled && !sSpellMgr->GetSpellInfo(buff))
                LOG_ERROR("module", "mod-challenge-modes: status buff spell {} is not in Spell.dbc or spell_dbc, so no character gets it.", uint32(buff));
        sChallengeModes->checkTcgCodesTable();
        sChallengeModes->validateTcgCodeRewards();
        sChallengeModes->validateRewardMail();
    }

private:
    static std::vector<std::vector<std::string>> SplitEntries(std::string const& configString)
    {
        std::vector<std::vector<std::string>> entries;
        std::string delimitedValue;
        std::stringstream configIdStream(configString);
        // Entries are separated by commas; the tokens inside an entry by spaces
        while (std::getline(configIdStream, delimitedValue, ','))
        {
            std::stringstream entryStream(delimitedValue);
            std::vector<std::string> tokens;
            std::string token;
            while (entryStream >> token)
                tokens.push_back(token);
            if (!tokens.empty())
                entries.push_back(tokens);
        }
        return entries;
    }

    static uint32 ToUInt(std::string const& text)
    {
        return uint32(std::strtoul(text.c_str(), nullptr, 10));
    }

    static void LoadLevelList(std::map<uint8, std::vector<uint32>>& target, std::string const& configString)
    {
        target.clear();
        for (auto const& tokens : SplitEntries(configString))
            if (tokens.size() >= 2)
                target[uint8(ToUInt(tokens[0]))].push_back(ToUInt(tokens[1]));
    }

    static void LoadLevelValue(std::map<uint8, uint32>& target, std::string const& configString)
    {
        target.clear();
        for (auto const& tokens : SplitEntries(configString))
            if (tokens.size() >= 2)
                target[uint8(ToUInt(tokens[0]))] += ToUInt(tokens[1]);
    }

    static void LoadItems(std::map<uint8, std::vector<ChallengeItemReward>>& target, std::string const& configString, uint32 defaultCount)
    {
        target.clear();
        for (auto const& tokens : SplitEntries(configString))
        {
            if (tokens.size() < 2)
                continue;
            uint32 count = tokens.size() >= 3 ? ToUInt(tokens[2]) : defaultCount;
            target[uint8(ToUInt(tokens[0]))].push_back({ ToUInt(tokens[1]), count ? count : 1 });
        }
    }

    static void LoadTcgCodes(std::map<uint8, std::vector<std::string>>& target, std::string const& configString, std::string const& confName)
    {
        target.clear();
        for (auto const& tokens : SplitEntries(configString))
        {
            if (tokens.size() < 2)
                continue;
            uint8 level = uint8(ToUInt(tokens[0]));
            if (!level || !IsValidTcgGroupKey(tokens[1]))
            {
                LOG_ERROR("module", "mod-challenge-modes: skipped {}.TcgCodeRewards entry \"{} {}\": the format is \"level REWARD_GROUP\" with a key of A-Z, 0-9, and _.", confName, tokens[0], tokens[1]);
                continue;
            }
            target[level].push_back(tokens[1]);
        }
    }

    static void LoadKeyList(std::vector<std::string>& target, std::string const& configString)
    {
        target.clear();
        std::string normalized = configString;
        for (char& c : normalized)
            if (c == ',')
                c = ' ';
        std::stringstream stream(normalized);
        std::string token;
        while (stream >> token)
        {
            if (!IsValidTcgGroupKey(token))
            {
                LOG_ERROR("module", "mod-challenge-modes: skipped ChallengeModes.Master.TcgCodeRewards entry \"{}\": a key is A-Z, 0-9, and _ only.", token);
                continue;
            }
            target.push_back(token);
        }
    }

    static void LoadIdSet(std::unordered_set<uint32>& target, std::string const& configString)
    {
        target.clear();
        std::string normalized = configString;
        for (char& c : normalized)
            if (c == ',')
                c = ' ';
        std::stringstream stream(normalized);
        std::string token;
        while (stream >> token)
            if (uint32 id = ToUInt(token))
                target.insert(id);
    }

    static void LoadDefinition(ChallengeModeSettings setting, std::string const& confName, std::string const& displayName, bool defaultEnable, uint32 defaultDisableLevel, float defaultXp)
    {
        ChallengeDefinition& def = sChallengeModes->definitions[setting];
        def.confName = confName;
        def.displayName = displayName;
        def.enable = sConfigMgr->GetOption<bool>(confName + ".Enable", defaultEnable);
        def.disableLevel = sConfigMgr->GetOption<uint32>(confName + ".DisableLevel", defaultDisableLevel);
        def.xpMultiplier = sConfigMgr->GetOption<float>(confName + ".XPMultiplier", defaultXp);
        def.itemRewardAmount = sConfigMgr->GetOption<uint32>(confName + ".ItemRewardAmount", 1);
        LoadLevelList(def.titleRewards, sConfigMgr->GetOption<std::string>(confName + ".TitleRewards", ""));
        LoadLevelValue(def.talentRewards, sConfigMgr->GetOption<std::string>(confName + ".TalentRewards", ""));
        LoadItems(def.itemRewards, sConfigMgr->GetOption<std::string>(confName + ".ItemRewards", ""), def.itemRewardAmount);
        LoadLevelValue(def.goldRewards, sConfigMgr->GetOption<std::string>(confName + ".GoldRewards", ""));
        LoadLevelList(def.achievementRewards, sConfigMgr->GetOption<std::string>(confName + ".AchievementReward", ""));
        LoadTcgCodes(def.tcgCodeRewards, sConfigMgr->GetOption<std::string>(confName + ".TcgCodeRewards", ""), confName);
        def.rewardMailSubject = ExpandLineBreaks(sConfigMgr->GetOption<std::string>(confName + ".RewardMail.Subject", "{MODE} reward"));
        def.rewardMailBody = ExpandLineBreaks(sConfigMgr->GetOption<std::string>(confName + ".RewardMail.Body", "Congratulations on reaching level {LEVEL} on the {MODE} challenge.\n\n{CODES}"));
    }

    // The characters mod-ah-bot-plus sells with: everyone may buy from them.
    static void LoadAuctionBots()
    {
        auctionBots.clear();
        std::stringstream list(sConfigMgr->GetOption<std::string>("AuctionHouseBot.GUIDs", "0", false));
        for (std::string token; std::getline(list, token, ',');)
            if (uint32 const guid = ToUInt(token))
                auctionBots.insert(guid);
    }

    static void LoadConfig()
    {
        sChallengeModes->challengesEnabled = sConfigMgr->GetOption<bool>("ChallengeModes.Enable", false);
        if (!sChallengeModes->enabled())
            return;

        sChallengeModes->groupRestriction = sConfigMgr->GetOption<bool>("ChallengeModes.GroupRestriction", true);
        sChallengeModes->tradeRestriction = sConfigMgr->GetOption<bool>("ChallengeModes.TradeRestriction", false);
        sChallengeModes->mailRestriction = sConfigMgr->GetOption<bool>("ChallengeModes.MailRestriction", false);
        LoadIdSet(sChallengeModes->mailExemptItems, sConfigMgr->GetOption<std::string>("ChallengeModes.MailRestriction.ExemptItems", "701001"));
        sChallengeModes->auctionRestriction = sConfigMgr->GetOption<bool>("ChallengeModes.AuctionRestriction", false);
        LoadAuctionBots();
        sChallengeModes->enforceEquipmentEnabled = sConfigMgr->GetOption<bool>("ChallengeModes.EnforceEquipment", true);
        sChallengeModes->fullRunEnabled = sConfigMgr->GetOption<bool>("ChallengeModes.FullRun.Enable", true);
        sChallengeModes->statusBuffEnabled = sConfigMgr->GetOption<bool>("ChallengeModes.StatusBuff.Enable", false);
        sChallengeModes->blockDeathKnightSkip = sConfigMgr->GetOption<bool>("ChallengeModes.BlockDeathKnightSkip", true);
        sChallengeModes->challengeGuildId = sConfigMgr->GetOption<uint32>("ChallengeModes.Guild.Id", 0);
        sChallengeModes->blockGuildLeave = sConfigMgr->GetOption<bool>("ChallengeModes.Guild.BlockLeave", false);
        sChallengeModes->itemQualityMax = sConfigMgr->GetOption<uint32>("ItemQualityLevel.MaxQuality", ITEM_QUALITY_UNCOMMON);
        sChallengeModes->outlandItemLevel = sConfigMgr->GetOption<uint32>("ItemQualityLevel.Rare.OutlandItemLevel", 85);
        sChallengeModes->northrendItemLevel = sConfigMgr->GetOption<uint32>("ItemQualityLevel.Rare.NorthrendItemLevel", 135);
        sChallengeModes->exploreXpMultiplier = std::max(0.0f, sConfigMgr->GetOption<float>("QuestXpOnly.ExploreXPMultiplier", 3.0f));
        sChallengeModes->tcgCodesConfigured = sConfigMgr->GetOption<bool>("ChallengeModes.TcgCodes.Enable", false);
        sChallengeModes->tcgCodesTable = sConfigMgr->GetOption<std::string>("ChallengeModes.TcgCodes.Table", "account_tcg_codes");
        sChallengeModes->rewardMailSender = sConfigMgr->GetOption<uint32>("ChallengeModes.RewardMail.Sender", 16128);
        sChallengeModes->masterAchievementId = sConfigMgr->GetOption<uint32>("ChallengeModes.Master.AchievementId", 0);
        LoadKeyList(sChallengeModes->masterTcgCodeRewards, sConfigMgr->GetOption<std::string>("ChallengeModes.Master.TcgCodeRewards", ""));
        std::string const masterItemText = sConfigMgr->GetOption<std::string>("ChallengeModes.Master.ItemRewards", ""); // "itemId [count]" entries, without a level
        sChallengeModes->masterItemRewards.clear();
        for (auto const& tokens : SplitEntries(masterItemText))
            sChallengeModes->masterItemRewards.push_back({ ToUInt(tokens[0]), tokens.size() >= 2 ? std::max<uint32>(1, ToUInt(tokens[1])) : 1 });
        sChallengeModes->masterGoldReward = sConfigMgr->GetOption<uint32>("ChallengeModes.Master.GoldReward", 0);
        sChallengeModes->masterMailSubject = ExpandLineBreaks(sConfigMgr->GetOption<std::string>("ChallengeModes.Master.RewardMail.Subject", "Master of Challenges"));
        sChallengeModes->masterMailBody = ExpandLineBreaks(sConfigMgr->GetOption<std::string>("ChallengeModes.Master.RewardMail.Body", "Congratulations on mastering every challenge.\n\n{CODES}"));

        LoadDefinition(SETTING_HARDCORE, "Hardcore", "Hardcore", true, 80, 1.0f);
        LoadDefinition(SETTING_SEMI_HARDCORE, "SemiHardcore", "Semi-Hardcore", false, 0, 1.0f);
        LoadDefinition(SETTING_SELF_CRAFTED, "SelfCrafted", "Self-Made", true, 80, 1.0f);
        LoadDefinition(SETTING_ITEM_QUALITY_LEVEL, "ItemQualityLevel", "Threadbare", true, 80, 1.0f);
        LoadDefinition(SETTING_SLOW_XP_GAIN, "SlowXpGain", "Slow XP", false, 0, 0.50f);
        LoadDefinition(SETTING_VERY_SLOW_XP_GAIN, "VerySlowXpGain", "Very Slow XP", false, 0, 0.25f);
        LoadDefinition(SETTING_QUEST_XP_ONLY, "QuestXpOnly", "Wayfarer", true, 80, 1.0f);
        LoadDefinition(SETTING_IRON_MAN, "IronMan", "Iron Man", false, 0, 1.0f);
        LoadDefinition(SETTING_ONE_RATE, "OneRate", "The Long Road", true, 80, 1.0f);
        LoadDefinition(SETTING_EXILED, "Exiled", "Exiled", true, 80, 1.0f);
        LoadDefinition(SETTING_PROGRESSION, "Progression", "Progression", true, 0, 1.0f);

        LoadIdSet(sChallengeModes->hardcoreBlockedSpells, sConfigMgr->GetOption<std::string>("Hardcore.BlockedSpells", "19752"));
        LoadIdSet(sChallengeModes->selfCraftedExtraExemptItems, sConfigMgr->GetOption<std::string>("SelfCrafted.ExemptItems", ""));
        LoadIdSet(sChallengeModes->itemQualityExtraExemptItems, sConfigMgr->GetOption<std::string>("ItemQualityLevel.ExemptItems", ""));
    }
};

class ChallengeMode : public PlayerScript
{
public:
    explicit ChallengeMode(const char *scriptName,
                           ChallengeModeSettings settingName)
            : PlayerScript(scriptName), settingName(settingName)
    { }

    void OnPlayerGiveXP(Player* player, uint32& amount, Unit* /*victim*/, uint8 /*xpSource*/) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(settingName, player))
        {
            return;
        }
        amount *= sChallengeModes->getXpBonusForChallenge(settingName);
    }

    // Rewards every level crossed (a Level-Up Token or a GM command can skip levels), then ends the challenge at its DisableLevel. With Progression it stays on until the final raid is beaten (settleFullRun).
    void OnPlayerLevelChanged(Player* player, uint8 oldlevel) override
    {
        // A GM can still level a fallen character. That pays nothing and ends nothing until it is pardoned.
        if (!sChallengeModes->challengeEnabledForPlayer(settingName, player) || sChallengeModes->isFallen(player))
        {
            return;
        }

        uint8 const level = player->GetLevel();
        // A challenge that stays on past its last reward level (one held by Progression, Progression itself) is paid once: a GM who lowers and raises the level does not pay it again.
        if (!sChallengeModes->rewardsPaid(player, settingName))
        {
            for (uint32 rewardLevel = uint32(oldlevel) + 1; rewardLevel <= level; ++rewardLevel)
                sChallengeModes->grantLevelRewards(player, settingName, uint8(rewardLevel));
            if (uint8 const last = sChallengeModes->lastRewardLevel(settingName); last && oldlevel < last && last <= level)
                sChallengeModes->setRewardsPaid(player, settingName, true);
        }

        uint32 const disableLevel = sChallengeModes->getDisableLevel(settingName);
        if (disableLevel && disableLevel <= level && !sChallengeModes->isHeldByProgression(player))
        {
            sChallengeModes->endChallenge(player, settingName);
            SendSys(player, "Challenge complete: " + sChallengeModes->getDisplayName(settingName) + ". Its restrictions are lifted.");
            if (!sChallengeModes->hasRestrictingChallenge(player))
                SendSys(player, "You have no challenges left that limit grouping. You can group with anyone.");
        }
    }

protected:
    ChallengeModeSettings settingName;
};

// A Hardcore death makes the character Oathfallen (ChallengeModes_Fallen.cpp). The two kill hooks run inside the kill, before the core's own death handling in the character's next update; the last one catches a revive of a character whose death none of them saw.
class ChallengeMode_Hardcore : public ChallengeMode
{
public:
    ChallengeMode_Hardcore() : ChallengeMode("ChallengeMode_Hardcore", SETTING_HARDCORE) {}

    static void Died(Player* player)
    {
        if (sChallengeModes->challengeEnabledForPlayer(SETTING_HARDCORE, player))
            TofuFallen::Fall(player);
    }

    void OnPlayerJustDied(Player* player) override { Died(player); }
    void OnPlayerPVPKill(Player* /*killer*/, Player* killed) override { Died(killed); }
    void OnPlayerKilledByCreature(Creature* /*killer*/, Player* killed) override { Died(killed); }

    void OnPlayerResurrect(Player* player, float /*restore_percent*/, bool& applySickness) override
    {
        // An offline pardon brings the character back to life while it loads.
        if (TofuFallen::PardonPending(player))
            return;
        Died(player);
        if (sChallengeModes->isFallen(player))
            applySickness = false;
    }
};

class ChallengeMode_SemiHardcore : public ChallengeMode
{
public:
    ChallengeMode_SemiHardcore() : ChallengeMode("ChallengeMode_SemiHardcore", SETTING_SEMI_HARDCORE) {}

    void OnPlayerKilledByCreature(Creature* /*killer*/, Player* player) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_SEMI_HARDCORE, player))
        {
            return;
        }
        for (uint8 i = 0; i < EQUIPMENT_SLOT_END; ++i)
        {
            if (Item* pItem = player->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
            {
                if (pItem->GetTemplate() && !pItem->IsEquipped())
                    continue;
                uint8 slot = pItem->GetSlot();
                SendSys(player, "You have lost your [" + pItem->GetTemplate()->Name1 + "].");
                player->DestroyItem(INVENTORY_SLOT_BAG_0, slot, true);
            }
        }
        player->SetMoney(0);
    }
};

// Self Crafted and Green Quality share one equip gate so both rules are checked once and in the same way.
class ChallengeMode_Equipment : public ChallengeMode
{
public:
    ChallengeMode_Equipment(const char* scriptName, ChallengeModeSettings setting) : ChallengeMode(scriptName, setting) {}

    bool OnPlayerCanEquipItem(Player* player, uint8 /*slot*/, uint16& /*dest*/, Item* pItem, bool /*swap*/, bool /*not_loading*/) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(settingName, player))
        {
            return true;
        }
        return sChallengeModes->isEquipAllowed(player, pItem);
    }

    // Safety net for code that equips without asking CanEquipItem first (playerbots autogear and bot factory gear).
    void OnPlayerEquip(Player* player, Item* item, uint8 /*bag*/, uint8 /*slot*/, bool /*update*/) override
    {
        if (!sChallengeModes->enforceEquipmentEnabled || !sChallengeModes->challengeEnabledForPlayer(settingName, player))
        {
            return;
        }
        if (!sChallengeModes->isEquipAllowed(player, item))
        {
            sChallengeModes->scheduleEquipmentCheck(player);
        }
    }
};

class ChallengeMode_SelfCrafted : public ChallengeMode_Equipment
{
public:
    ChallengeMode_SelfCrafted() : ChallengeMode_Equipment("ChallengeMode_SelfCrafted", SETTING_SELF_CRAFTED) {}
};

class ChallengeMode_ItemQualityLevel : public ChallengeMode_Equipment
{
public:
    ChallengeMode_ItemQualityLevel() : ChallengeMode_Equipment("ChallengeMode_ItemQualityLevel", SETTING_ITEM_QUALITY_LEVEL) {}
};

class ChallengeMode_SlowXpGain : public ChallengeMode
{
public:
    ChallengeMode_SlowXpGain() : ChallengeMode("ChallengeMode_SlowXpGain", SETTING_SLOW_XP_GAIN) {}
};

class ChallengeMode_VerySlowXpGain : public ChallengeMode
{
public:
    ChallengeMode_VerySlowXpGain() : ChallengeMode("ChallengeMode_VerySlowXpGain", SETTING_VERY_SLOW_XP_GAIN) {}
};

// One Rate: x1 XP. The rate itself needs no code here (the server rates are 1); mod-individual-xp reads this setting and locks .xp while it is active.
class ChallengeMode_Exiled : public ChallengeMode
{
public:
    ChallengeMode_Exiled() : ChallengeMode("ChallengeMode_Exiled", SETTING_EXILED) {} // the ban itself: ChallengeModes_ExiledGuard
};

class ChallengeMode_OneRate : public ChallengeMode
{
public:
    ChallengeMode_OneRate() : ChallengeMode("ChallengeMode_OneRate", SETTING_ONE_RATE) {}
};

// Progression: the setting is what mod-individual-progression reads. It never ends at a level (DisableLevel 0), but its level rewards still pay out.
class ChallengeMode_Progression : public ChallengeMode
{
public:
    ChallengeMode_Progression() : ChallengeMode("ChallengeMode_Progression", SETTING_PROGRESSION) {}
};

class ChallengeMode_QuestXpOnly : public ChallengeMode
{
public:
    ChallengeMode_QuestXpOnly() : ChallengeMode("ChallengeMode_QuestXpOnly", SETTING_QUEST_XP_ONLY) {}

    void OnPlayerGiveXP(Player* player, uint32& amount, Unit* /*victim*/, uint8 xpSource) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_QUEST_XP_ONLY, player))
        {
            return;
        }
        if (xpSource == XPSOURCE_EXPLORE)
        {
            amount = uint32(amount * sChallengeModes->exploreXpMultiplier);
            return;
        }
        if (xpSource != XPSOURCE_QUEST && xpSource != XPSOURCE_QUEST_DF)
        {
            // The pet keeps its kill XP. The core pays the pet from the same variable after this hook, so pay it here before zeroing (same 50% split in a group as the core).
            if (xpSource == XPSOURCE_KILL)
                if (Pet* pet = player->GetPet())
                    pet->GivePetXP(player->GetGroup() ? amount / 2 : amount);
            amount = 0;
            return;
        }
        // The player's own rate (mod-individual-xp) applies to quest XP as for anyone; QuestXpOnly.XPMultiplier is an extra factor (default 1).
        amount *= sChallengeModes->getXpBonusForChallenge(SETTING_QUEST_XP_ONLY);
    }
};

class ChallengeMode_IronMan : public ChallengeMode
{
public:
    ChallengeMode_IronMan() : ChallengeMode("ChallengeMode_IronMan", SETTING_IRON_MAN) {}

    void OnPlayerResurrect(Player* player, float /*restore_percent*/, bool& /*applySickness*/) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player))
        {
            return;
        }
        player->KillPlayer();
    }

    void OnPlayerLevelChanged(Player* player, uint8 oldlevel) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player))
        {
            return;
        }
        player->SetFreeTalentPoints(0); // Remove all talent points
        ChallengeMode::OnPlayerLevelChanged(player, oldlevel);
    }

    void OnPlayerTalentsReset(Player* player, bool /*noCost*/) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player))
        {
            return;
        }
        player->SetFreeTalentPoints(0); // Remove all talent points
    }

    bool OnPlayerCanEquipItem(Player* player, uint8 /*slot*/, uint16& /*dest*/, Item* pItem, bool /*swap*/, bool /*not_loading*/) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player))
        {
            return true;
        }
        return pItem->GetTemplate()->Quality <= ITEM_QUALITY_NORMAL;
    }

    bool OnPlayerCanApplyEnchantment(Player* player, Item* /*item*/, EnchantmentSlot /*slot*/, bool /*apply*/, bool /*apply_dur*/, bool /*ignore_condition*/) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player))
        {
            return true;
        }
        return false;
    }

    void OnPlayerLearnSpell(Player* player, uint32 spellID) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player))
        {
            return;
        }
        // These professions are class skills so they are always acceptable
        switch (spellID)
        {
            case RUNEFORGING:
            case POISONS:
            case BEAST_TRAINING:
                return;
            default:
                break;
        }
        // Do not allow learning any trade skills
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellID);
        if (!spellInfo)
            return;
        bool shouldForget = false;
        for (uint8 i = 0; i < 3; i++)
        {
            if (spellInfo->Effects[i].Effect == SPELL_EFFECT_TRADE_SKILL)
            {
                shouldForget = true;
            }
        }
        if (shouldForget)
        {
            player->removeSpell(spellID, SPEC_MASK_ALL, false);
        }
    }

    bool OnPlayerCanUseItem(Player* player, ItemTemplate const* proto, InventoryResult& /*result*/) override
    {
        if (!sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player))
        {
            return true;
        }
        // Do not allow using elixir, potion, or flask
        if (proto->Class == ITEM_CLASS_CONSUMABLE &&
                (proto->SubClass == ITEM_SUBCLASS_POTION ||
                proto->SubClass == ITEM_SUBCLASS_ELIXIR ||
                proto->SubClass == ITEM_SUBCLASS_FLASK))
        {
            return false;
        }
        // Do not allow food that gives food buffs
        if (proto->Class == ITEM_CLASS_CONSUMABLE && proto->SubClass == ITEM_SUBCLASS_FOOD)
        {
            for (const auto & Spell : proto->Spells)
            {
                SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(Spell.SpellId);
                if (!spellInfo)
                    continue;

                for (uint8 i = 0; i < 3; i++)
                {
                    if (spellInfo->Effects[i].ApplyAuraName == SPELL_AURA_PERIODIC_TRIGGER_SPELL)
                    {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    bool OnPlayerCanGroupInvite(Player* player, std::string& /*membername*/) override
    {
        return !sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player);
    }

    bool OnPlayerCanGroupAccept(Player* player, Group* /*group*/) override
    {
        return !sChallengeModes->challengeEnabledForPlayer(SETTING_IRON_MAN, player);
    }
};

// Login line, grouping rule, and dungeon finder rule (Tofu Worldview)
class ChallengeModes_PlayerRules : public PlayerScript
{
public:
    ChallengeModes_PlayerRules() : PlayerScript("ChallengeModes_PlayerRules") {}

    void OnPlayerAchievementComplete(Player* player, AchievementEntry const* achievement) override
    {
        if (!sChallengeModes->enabled() || !achievement || !sChallengeModes->masterAchievementId)
            return;
        if (achievement->ID == sChallengeModes->masterAchievementId)
            sChallengeModes->grantMasterReward(player);
    }

    void OnPlayerLevelChanged(Player* player, uint8 oldlevel) override
    {
        if (oldlevel < FULL_RUN_LEVEL && player->GetLevel() >= FULL_RUN_LEVEL && sChallengeModes->isHeldByProgression(player))
            sChallengeModes->scheduleFullRunCheck(player, true);
    }

    // The final stage can be rewarded inside a kill or in the middle of mod-individual-progression's own update, so the challenges are settled on the player's next update.
    void OnPlayerCompleteQuest(Player* player, Quest const* quest) override
    {
        if (sChallengeModes->enabled() && quest && quest->GetQuestId() == FINAL_RAID_QUEST && sChallengeModes->hasRestrictingChallenge(player))
            sChallengeModes->scheduleFullRunCheck(player);
    }

    void OnPlayerLogin(Player* player) override
    {
        if (!sChallengeModes->enabled())
            return;
        std::string const list = sChallengeModes->activeChallengeList(player);
        if (!list.empty())
            SendSys(player, "Active challenges: " + list + ".");
        // Runs after every login hook, so mod-individual-progression has applied the character's Progression by then, and after the client has loaded, so that it hears of the achievement.
        if (sChallengeModes->hasRestrictingChallenge(player) || player->GetPlayerSetting(SETTING_SOURCE, SETTING_FULL_RUN_CREDIT).value == FULL_RUN_CREDIT_OWED)
            sChallengeModes->scheduleFullRunCheck(player, false, 2s);
        // Challenge characters that took their challenge before the guild rule (or were removed from the guild) are moved at login. GM accounts are not, so a GM can leave for good.
        if (sChallengeModes->challengeGuildId && player->GetSession() && player->GetSession()->GetSecurity() == SEC_PLAYER && IsPlayerMadeCharacter(player) && sChallengeModes->hasRestrictingChallenge(player) && player->GetGuildId() != sChallengeModes->challengeGuildId)
            sChallengeModes->moveToChallengeGuild(player);
        if (sChallengeModes->enforceEquipmentEnabled && (sChallengeModes->challengeEnabledForPlayer(SETTING_SELF_CRAFTED, player) || sChallengeModes->challengeEnabledForPlayer(SETTING_ITEM_QUALITY_LEVEL, player)))
            sChallengeModes->scheduleEquipmentCheck(player);
    }

    bool OnPlayerCanGroupInvite(Player* player, std::string& membername) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->groupRestriction)
            return true;
        Player* invitee = ObjectAccessor::FindPlayerByName(membername, false);
        if (!invitee)
            return true; // the core reports the missing player itself
        if (sChallengeModes->canGroupTogether(player, invitee))
            return true;
        SendSys(player, NoGroupMessage());
        return false;
    }

    bool OnPlayerCanGroupAccept(Player* player, Group* group) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->groupRestriction || !group || group->isBGGroup() || group->isBFGroup())
            return true;
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        {
            Player* member = ref->GetSource();
            if (!member || member == player)
                continue;
            if (!sChallengeModes->canGroupTogether(player, member))
            {
                SendSys(player, NoGroupMessage());
                return false;
            }
        }
        return true;
    }

    bool OnPlayerCanJoinLfg(Player* player, uint8 /*roles*/, std::set<uint32>& /*dungeons*/, std::string const& /*comment*/) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->groupRestriction)
            return true;
        Group* group = player->GetGroup();
        // A group the dungeon finder already formed is continuing its run: it was checked when it formed
        if (group && group->isLFGGroup())
            return true;
        bool anyRestricted = sChallengeModes->hasRestrictingChallenge(player);
        if (group)
        {
            for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                if (Player* member = ref->GetSource())
                    anyRestricted = anyRestricted || sChallengeModes->hasRestrictingChallenge(member);
        }
        if (!anyRestricted)
            return true;
        if (group && group->GetMembersCount() >= MAXGROUPSIZE)
            return true; // a full party (the grouping rule already checked every member)
        SendSys(player, "Characters on a challenge (other than Progression) can only use the Dungeon Finder as a full party of five, because the Dungeon Finder fills empty slots with other players and bots.");
        return false;
    }
};

// Catches group joins that skip the invite handlers (playerbots commands, random bot invites, scripts) and removes the member who breaks the grouping rule.
class ChallengeModes_GroupScript : public GroupScript
{
public:
    ChallengeModes_GroupScript() : GroupScript("ChallengeModes_GroupScript") {}

    void OnAddMember(Group* group, ObjectGuid guid) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->groupRestriction || !group || group->isBGGroup() || group->isBFGroup())
            return;
        Player* added = ObjectAccessor::FindConnectedPlayer(guid);
        if (!added)
            return;
        bool mismatch = false;
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        {
            Player* member = ref->GetSource();
            if (!member || member == added)
                continue;
            if (!sChallengeModes->canGroupTogether(added, member))
            {
                mismatch = true;
                break;
            }
        }
        if (!mismatch)
            return;

        // Removing a member from inside AddMember is unsafe, so it happens on the next update of the added player.
        ObjectGuid const leaderGuid = group->GetLeaderGUID();
        added->m_Events.AddEventAtOffset([guid, leaderGuid]()
        {
            Player* target = ObjectAccessor::FindConnectedPlayer(guid);
            if (!target)
                return;
            Group* current = target->GetGroup();
            if (!current || current->isBGGroup() || current->isBFGroup())
                return;
            current->RemoveMember(guid, GROUP_REMOVEMETHOD_DEFAULT);
            SendSys(target, NoGroupMessage());
            if (leaderGuid != guid)
                if (Player* leader = ObjectAccessor::FindConnectedPlayer(leaderGuid))
                    SendSys(leader, target->GetName() + " was removed from your group. " + NoGroupMessage());
        }, 100ms);
    }
};

// Hardcore spell rules: nobody can resurrect a Hardcore character, and a Hardcore character cannot cast spells that kill the caster (Divine Intervention by default).
class ChallengeModes_SpellScript : public AllSpellScript
{
public:
    ChallengeModes_SpellScript() : AllSpellScript("ChallengeModes_SpellScript") {}

    static Player* ResurrectTarget(Spell* spell)
    {
        if (Unit* unit = spell->m_targets.GetUnitTarget())
            if (Player* player = unit->ToPlayer())
                return player;
        if (Corpse* corpse = spell->m_targets.GetCorpseTarget())
            return ObjectAccessor::FindPlayer(corpse->GetOwnerGUID());
        return nullptr;
    }

    void OnSpellCheckCast(Spell* spell, bool /*strict*/, SpellCastResult& res) override
    {
        if (res != SPELL_CAST_OK || !sChallengeModes->enabled() || !spell)
            return;
        SpellInfo const* info = spell->GetSpellInfo();
        if (!info)
            return;
        Player* caster = spell->GetCaster() ? spell->GetCaster()->ToPlayer() : nullptr;

        if (caster && sChallengeModes->challengeEnabledForPlayer(SETTING_HARDCORE, caster))
        {
            if (sChallengeModes->hardcoreBlockedSpells.count(info->Id))
            {
                SendSys(caster, "Hardcore characters cannot cast a spell that would kill themselves.");
                res = SPELL_FAILED_DONT_REPORT;
                return;
            }
            if (info->HasEffect(SPELL_EFFECT_SELF_RESURRECT))
            {
                res = SPELL_FAILED_DONT_REPORT;
                return;
            }
        }

        if (info->HasEffect(SPELL_EFFECT_RESURRECT) || info->HasEffect(SPELL_EFFECT_RESURRECT_NEW))
        {
            Player* target = ResurrectTarget(spell);
            if (target && sChallengeModes->challengeEnabledForPlayer(SETTING_HARDCORE, target))
            {
                if (caster)
                    SendSys(caster, target->GetName() + " is a Hardcore character and cannot be resurrected.");
                res = SPELL_FAILED_TARGET_CANNOT_BE_RESURRECTED;
            }
        }
    }
};

// Death Knight skip block: a character on a challenge (other than Progression) cannot use mod-skip-dk-starting-area's skip at the Lich King. GM accounts are exempt.
// The skip module's creature script is "npc_ac_skip_lich". Its first option is action 1; the Tofu fork (wow-tofuworld-skip-dk) follows it with cloak and weapon menus on actions 1100 to 1299, which are blocked too.
// CanCreatureGossipSelect runs before the creature's own script, and returning true stops the selection there. Quests from the Lich King are not gossip selections and are unaffected.
class ChallengeModes_DkSkipBlock : public AllCreatureScript
{
public:
    ChallengeModes_DkSkipBlock() : AllCreatureScript("ChallengeModes_DkSkipBlock") {}

    static bool IsSkipAction(uint32 action)
    {
        return action == 1 || (action >= GOSSIP_ACTION_INFO_DEF + 100 && action < GOSSIP_ACTION_INFO_DEF + 300);
    }

    bool CanCreatureGossipSelect(Player* player, Creature* creature, uint32 sender, uint32 action) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->blockDeathKnightSkip || !player || !creature)
            return false;
        if (sender != GOSSIP_SENDER_MAIN || !IsSkipAction(action))
            return false;
        if (creature->GetScriptName() != "npc_ac_skip_lich")
            return false;
        if (!player->GetSession() || player->GetSession()->GetSecurity() > SEC_PLAYER)
            return false;
        if (!sChallengeModes->hasRestrictingChallenge(player))
            return false;

        CloseGossipMenuFor(player);
        SendSys(player, "You are on a challenge and cannot skip the Death Knight starting zone.");
        return true;
    }
};

// The shrine only gives directions: challenges are taken in the Journal (mod-forever-journal, Accomplishments), through ChallengeModes::takeChallenge.
class gobject_challenge_modes : public GameObjectScript
{
public:
    gobject_challenge_modes() : GameObjectScript("gobject_challenge_modes") { }

    struct gobject_challenge_modesAI: GameObjectAI
    {
        explicit gobject_challenge_modesAI(GameObject* object) : GameObjectAI(object) { };

        bool CanBeSeen(Player const* player) override
        {
            return sChallengeModes->canTakeChallenges(player);
        }
    };

    bool OnGossipHello(Player* player, GameObject* go) override
    {
        ClearGossipMenuFor(player);
        SendGossipMenuFor(player, SHRINE_TEXT, go->GetGUID());
        return true;
    }

    GameObjectAI* GetAI(GameObject* object) const override
    {
        return new gobject_challenge_modesAI(object);
    }
};

// Keeps the status buffs, and Wayfarer's flights, true to the character, whatever changed it (a challenge taken or ended, a raid stage, a GM command). World::Update calls this after the maps are done, so no map thread touches the players.
class ChallengeModes_StatusBuff : public WorldScript
{
public:
    ChallengeModes_StatusBuff() : WorldScript("ChallengeModes_StatusBuff") {}

    void OnUpdate(uint32 diff) override
    {
        _elapsed += diff;
        if (_elapsed < STATUS_BUFF_INTERVAL)
            return;
        _elapsed = 0;
        if (!sChallengeModes->enabled())
            return;
        // Collected first: putting an aura on can look players up, which takes the same lock.
        std::vector<Player*> characters;
        {
            std::shared_lock<std::shared_mutex> lock(*HashMapHolder<Player>::GetLock());
            for (auto const& [guid, player] : ObjectAccessor::GetPlayers())
                if (player && IsPlayerMadeCharacter(player))
                    characters.push_back(player);
        }
        for (Player* player : characters)
        {
            sChallengeModes->updateStatusBuff(player);
            sChallengeModes->turnOffInstantFlight(player); // a flight master's menu can turn it on again
            sChallengeModes->enforceExile(player);
        }
    }

private:
    static constexpr uint32 STATUS_BUFF_INTERVAL = 5000;
    uint32 _elapsed = 0;
};

// Add all scripts in one
// /gquit (CMSG_GUILD_LEAVE) is dropped for non-GM challenge characters in the challenge guild. Runs in WorldSession::Update, the same thread as the handler.
class ChallengeModes_GuildLeaveBlock : public ServerScript
{
public:
    ChallengeModes_GuildLeaveBlock() : ServerScript("ChallengeModes_GuildLeaveBlock", { SERVERHOOK_CAN_PACKET_RECEIVE }) {}

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (packet.GetOpcode() != CMSG_GUILD_LEAVE)
            return true;
        if (!session || !sChallengeModes->enabled() || !sChallengeModes->blockGuildLeave || !sChallengeModes->challengeGuildId)
            return true;
        if (session->GetSecurity() > SEC_PLAYER)
            return true;
        Player* player = session->GetPlayer();
        if (!player || player->GetGuildId() != sChallengeModes->challengeGuildId || !sChallengeModes->hasRestrictingChallenge(player))
            return true;
        SendSys(player, "Challenge characters stay in this guild until their challenges are complete.");
        return false;
    }
};

// Wayfarer takes flight paths the ordinary way. This runs in WorldSession::Update just before the core's own handler, and before mod-tofubots-adjustments looks at the switch for its group flights (scripts run in the order of the module folders).
class ChallengeModes_NormalFlights : public ServerScript
{
public:
    ChallengeModes_NormalFlights() : ServerScript("ChallengeModes_NormalFlights", { SERVERHOOK_CAN_PACKET_RECEIVE }) {}

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (packet.GetOpcode() != CMSG_ACTIVATETAXI && packet.GetOpcode() != CMSG_ACTIVATETAXIEXPRESS)
            return true;
        if (session && sChallengeModes->enabled() && sChallengeModes->turnOffInstantFlight(session->GetPlayer()))
            SendSys(session->GetPlayer(), "Instant flight is off: a Wayfarer flies the ordinary way.");
        return true;
    }
};

// Accepting a summons: the core teleports right after this, and passes the summoner only when it is still online, so the time is kept to know that teleport by.
class ChallengeModes_SummonMark : public ServerScript
{
public:
    ChallengeModes_SummonMark() : ServerScript("ChallengeModes_SummonMark", { SERVERHOOK_CAN_PACKET_RECEIVE }) {}

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (packet.GetOpcode() == CMSG_SUMMON_RESPONSE && session && sChallengeModes->isExiled(session->GetPlayer()))
            session->GetPlayer()->CustomData.GetDefault<SummonAnswer>(KEY)->at = GameTime::GetGameTimeMS();
        return true;
    }

    // Whether the character answered a summons in this very update.
    static bool Answering(Player* player)
    {
        SummonAnswer const* answer = player->CustomData.Get<SummonAnswer>(KEY);
        return answer && answer->at == GameTime::GetGameTimeMS();
    }

private:
    struct SummonAnswer : public DataMap::Base { Milliseconds at = 0ms; };
    static inline std::string const KEY = "TofuExiledSummon";
};

// Exiled: the ways a player has onto GM Island. Hearthstones and other spells, and summons by anyone but a GM, are refused as they start. mod-pocket-portal, mod-tofu-innkeeper, and mod-tofubots-adjustments refuse their own. GM commands and the server's own teleports carry neither mark and go through. Whoever is there without a teleport that was let through (on foot, in the air, or since before the challenge) is sent home by enforceExile within 5 seconds.
class ChallengeModes_ExiledGuard : public PlayerScript
{
public:
    ChallengeModes_ExiledGuard() : PlayerScript("ChallengeModes_ExiledGuard", { PLAYERHOOK_ON_BEFORE_TELEPORT }) {}

    bool OnPlayerBeforeTeleport(Player* player, uint32 mapid, float x, float y, float z, float /*orientation*/, uint32 options, Unit* target) override
    {
        if (!sChallengeModes->isExiled(player) || !ChallengeModes::isOnGMIsland(mapid, x, y, z))
            return true;
        if (player->IsInWorld() && ChallengeModes::isOnGMIsland(player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ()))
            return true; // a step on the island itself, such as Blink
        Player* summoner = target ? target->ToPlayer() : nullptr;
        bool const byGm = summoner && summoner->GetSession() && summoner->GetSession()->GetSecurity() > SEC_PLAYER;
        bool const summoned = ChallengeModes_SummonMark::Answering(player) || (summoner && summoner != player);
        if ((options & TELE_TO_SPELL) || (summoned && !byGm))
        {
            SendSys(player, "You are Exiled: GM Island is closed to you until your challenge is finished.");
            return false;
        }
        player->UpdatePlayerSetting(EXILE_SOURCE, 0, 1);
        return true;
    }
};

// Trade, mail, and auctions (ChallengeModes.TradeRestriction, .MailRestriction, .AuctionRestriction): challenge characters deal only with each other. A letter is checked when it is sent and again when something is taken out of it, so one from before the challenge does not help either. Every packet and hook here runs on the world thread.
class ChallengeModes_Dealings : public PlayerScript
{
public:
    ChallengeModes_Dealings() : PlayerScript("ChallengeModes_Dealings", { PLAYERHOOK_CAN_INIT_TRADE, PLAYERHOOK_CAN_SEND_MAIL, PLAYERHOOK_CAN_PLACE_AUCTION_BID }) {}

    static inline ObjectGuid returningMail; // who is sending a letter back right now

    bool OnPlayerCanInitTrade(Player* player, Player* target) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->tradeRestriction || !target)
            return true;
#ifdef TOFU_HAS_SEEK
        // A bot on a visit counts as a challenge character.
        if (TofuSeek::IsSeeking(player) || TofuSeek::IsSeeking(target))
            return true;
#endif
        if (sChallengeModes->canDealWith(player, target->GetGUID()))
            return true;
        std::string const text = "Challenge characters can only trade with other challenge characters.";
        SendSys(player, text);
        return false;
    }

    // The items of ChallengeModes.MailRestriction.ExemptItems (the Level-Up Token) pass between the characters of one account.
    static bool MayShare(Player* player, ObjectGuid other, uint32 entry)
    {
        return sChallengeModes->mailExemptItems.contains(entry) && player->GetSession()->GetAccountId() == sCharacterCache->GetCharacterAccountIdByGuid(other);
    }

    // Only items, gold, and cash on delivery count: a plain letter always goes through. The core asks once per item.
    bool OnPlayerCanSendMail(Player* player, ObjectGuid receiver, ObjectGuid /*mailbox*/, std::string& /*subject*/, std::string& /*body*/, uint32 money, uint32 cod, Item* item) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->mailRestriction || (!money && !cod && !item))
            return true;
        if (returningMail == player->GetGUID() || sChallengeModes->canDealWith(player, receiver))
            return true;
        if (item && !money && !cod && MayShare(player, receiver, item->GetEntry()))
            return true;
        // A challenge character may give things away, but not sell them by mail.
        if (sChallengeModes->hasRestrictingChallenge(player) && !cod)
            return true;
        SendSys(player, sChallengeModes->hasRestrictingChallenge(player) ? "Challenge characters can send cash on delivery only to other challenge characters." : "That character is on a challenge and can only get items and gold from other challenge characters.");
        return false;
    }

    bool OnPlayerCanPlaceAuctionBid(Player* player, AuctionEntry* auction) override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->auctionRestriction || !auction || auctionBots.contains(auction->owner.GetCounter()))
            return true;
        if (sChallengeModes->canDealWith(player, auction->owner))
            return true;
        SendSys(player, sChallengeModes->hasRestrictingChallenge(player) ? "Challenge characters can only buy from other challenge characters and the auction bot." : "That auction belongs to a challenge character. Only challenge characters can buy it.");
        return false;
    }
};

class ChallengeModes_MailTake : public ServerScript
{
public:
    ChallengeModes_MailTake() : ServerScript("ChallengeModes_MailTake", { SERVERHOOK_CAN_PACKET_RECEIVE }) {}

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        uint32 const opcode = packet.GetOpcode();
        if (opcode != CMSG_MAIL_TAKE_ITEM && opcode != CMSG_MAIL_TAKE_MONEY && opcode != CMSG_MAIL_RETURN_TO_SENDER && opcode != CMSG_SEND_MAIL)
            return true;
        Player* player = session ? session->GetPlayer() : nullptr;
        // The core asks the same hook about a letter that is sent and one that goes back. Going back is always allowed.
        ChallengeModes_Dealings::returningMail = player && opcode == CMSG_MAIL_RETURN_TO_SENDER ? player->GetGUID() : ObjectGuid::Empty;
        if (!player || (opcode != CMSG_MAIL_TAKE_ITEM && opcode != CMSG_MAIL_TAKE_MONEY) || !sChallengeModes->enabled() || !sChallengeModes->mailRestriction || !sChallengeModes->hasRestrictingChallenge(player) || packet.size() < 12)
            return true;

        WorldPacket copy(packet);
        copy.rpos(0);
        ObjectGuid mailbox;
        uint32 mailId = 0;
        copy >> mailbox >> mailId;
        Mail const* mail = player->GetMail(mailId);
        if (!mail || MayTakeFrom(player, *mail))
            return true;
        if (opcode == CMSG_MAIL_TAKE_ITEM && !mail->COD && packet.size() >= 16)
        {
            uint32 itemGuid = 0;
            copy >> itemGuid;
            for (MailItemInfo const& info : mail->items)
                if (info.item_guid == itemGuid && ChallengeModes_Dealings::MayShare(player, ObjectGuid::Create<HighGuid::Player>(mail->sender), info.item_template))
                    return true;
        }
        SendSys(player, "This letter is not from a challenge character, so you cannot take anything out of it while your challenge runs. You can send it back.");
        player->SendMailResult(mailId, opcode == CMSG_MAIL_TAKE_ITEM ? MAIL_ITEM_TAKEN : MAIL_MONEY_TAKEN, MAIL_ERR_INTERNAL_ERROR);
        return false;
    }

private:
    static bool MayTakeFrom(Player* player, Mail const& mail)
    {
        // The auction house, creatures, objects, and the calendar are the server. A letter that came back holds the character's own things.
        if (mail.messageType != MAIL_NORMAL || mail.stationery == MAIL_STATIONERY_GM || (mail.checked & MAIL_CHECK_MASK_RETURNED))
            return true;
#ifdef TOFU_HAS_PLAYERBOTS
        // Random bots send gold only for a visit (the death roll); what they sell comes cash on delivery.
        if (!mail.COD && sPlayerbotAIConfig.IsInRandomAccountList(sCharacterCache->GetCharacterAccountIdByGuid(ObjectGuid::Create<HighGuid::Player>(mail.sender))))
            return true;
#endif
        return sChallengeModes->canDealWith(player, ObjectGuid::Create<HighGuid::Player>(mail.sender));
    }
};

void AddSC_mod_challenge_modes()
{
    new ChallengeModes_WorldScript();
    new gobject_challenge_modes();
    new ChallengeModes_StatusBuff();
    new ChallengeMode_Hardcore();
    new ChallengeMode_SemiHardcore();
    new ChallengeMode_SelfCrafted();
    new ChallengeMode_ItemQualityLevel();
    new ChallengeMode_SlowXpGain();
    new ChallengeMode_VerySlowXpGain();
    new ChallengeMode_QuestXpOnly();
    new ChallengeMode_IronMan();
    new ChallengeMode_OneRate();
    new ChallengeMode_Exiled();
    new ChallengeMode_Progression();
    new ChallengeModes_PlayerRules();
    new ChallengeModes_GroupScript();
    new ChallengeModes_SpellScript();
    new ChallengeModes_DkSkipBlock();
    new ChallengeModes_GuildLeaveBlock();
    new ChallengeModes_NormalFlights();
    new ChallengeModes_SummonMark();
    new ChallengeModes_ExiledGuard();
    new ChallengeModes_Dealings();
    new ChallengeModes_MailTake();
}
