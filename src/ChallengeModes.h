#ifndef AZEROTHCORE_CHALLENGEMODES_H
#define AZEROTHCORE_CHALLENGEMODES_H

#include "ScriptMgr.h"
#include "Player.h"
#include "Config.h"
#include "Chat.h"
#include "ScriptedCreature.h"
#include "ScriptedGossip.h"
#include "SpellMgr.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "GameObjectAI.h"
#include "Pet.h"
#include <array>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

// Player setting indexes under the "mod-challenge-modes" source. Never renumber: the values are stored per character in character_settings.
enum ChallengeModeSettings
{
    SETTING_HARDCORE           = 0,
    SETTING_SEMI_HARDCORE      = 1, // retired on Tofu Worldview (SemiHardcore.Enable = 0)
    SETTING_SELF_CRAFTED       = 2, // shown in game as "Self-Made"
    SETTING_ITEM_QUALITY_LEVEL = 3, // shown in game as "Threadbare"
    SETTING_SLOW_XP_GAIN       = 4, // retired on Tofu Worldview
    SETTING_VERY_SLOW_XP_GAIN  = 5, // retired on Tofu Worldview
    SETTING_QUEST_XP_ONLY      = 6, // shown in game as "Wayfarer"
    SETTING_IRON_MAN           = 7, // retired on Tofu Worldview
    HARDCORE_DEAD              = 8, // state flag, not a challenge: died on Hardcore (ChallengeModes::isFallen)
    SETTING_ONE_RATE           = 9, // Tofu Worldview: shown in game as "The Long Road"
    SETTING_PROGRESSION        = 10, // Tofu Worldview: read by mod-individual-progression (IndividualProgression.Tofu.ModeSettingIndex)
    SETTING_COMPLETED          = 11, // state flag: bitmask (1 << challenge index) of challenges finished at their DisableLevel, or, with Progression, when the final raid was beaten
    SETTING_REWARDS_PAID       = 12, // state flag: bitmask (1 << challenge index) of challenges that are still on after paying their last level's rewards (one held past level 80 by Progression, Progression itself)
    SETTING_FULL_RUN_CREDIT    = 13, // state flag: 0 none, 1 the achievement for a finished full run is owed (GM mode blocked it, retried at login), 2 given
    SETTING_EXILED             = 14  // Tofu Worldview: no way onto GM Island
};

// The status buffs: permanent auras that say what a character is on and what it finished. They are independent, so a character can have several. Rows in spell_dbc and the client's Spell.dbc; mod-forever-journal's addon writes the list into the tooltips of CHALLENGE_BUFF_ACTIVE and CHALLENGE_BUFF_SOME, the others say everything in their own text.
enum ChallengeStatusBuff : uint32
{
    CHALLENGE_BUFF_NONE        = 0,
    CHALLENGE_BUFF_ACTIVE      = 900080, // Oathbound: at least one challenge, or Progression, is running
    CHALLENGE_BUFF_CHALLENGES  = 900081, // Exalted Oathkeeper: finished every challenge (has the master achievement, and none still runs)
    CHALLENGE_BUFF_PROGRESSION = 900082, // Witness of the Ages: finished Progression, taken at the start and played through the final raid
    CHALLENGE_BUFF_SOME        = 900084  // Oathkeeper: finished at least one challenge, not every one
};

constexpr std::array<ChallengeStatusBuff, 4> CHALLENGE_STATUS_BUFFS = { CHALLENGE_BUFF_ACTIVE, CHALLENGE_BUFF_CHALLENGES, CHALLENGE_BUFF_PROGRESSION, CHALLENGE_BUFF_SOME };

constexpr uint8 CHALLENGE_MODE_COUNT = 15; // indexes 0 to 14; the state flags (8 and 11 to 13) are skipped wherever modes are iterated (IsChallengeIndex); their definitions stay empty and disabled

enum AllowedProfessions
{
    RUNEFORGING    = 53428,
    POISONS        = 2842,
    BEAST_TRAINING = 5149
};

struct ChallengeItemReward
{
    uint32 itemId;
    uint32 count;
};

// Everything the conf file says about one challenge. Keys are "<ConfName>.<Option>", for example "Hardcore.TitleRewards".
struct ChallengeDefinition
{
    std::string confName;
    std::string displayName;
    bool enable = false;
    uint32 disableLevel = 0;
    float xpMultiplier = 1.0f;
    uint32 itemRewardAmount = 1;
    std::map<uint8, std::vector<uint32>> titleRewards;
    std::map<uint8, uint32> talentRewards;
    std::map<uint8, std::vector<ChallengeItemReward>> itemRewards;
    std::map<uint8, uint32> goldRewards;
    std::map<uint8, std::vector<uint32>> achievementRewards;
    std::map<uint8, std::vector<std::string>> tcgCodeRewards; // mod-tcg-vendors reward_group keys, one code each
    std::string rewardMailSubject; // placeholders {MODE} and {LEVEL}
    std::string rewardMailBody; // placeholders {MODE}, {LEVEL}, and {CODES}
};

class ChallengeModes
{
public:
    static ChallengeModes* instance();

    bool challengesEnabled = false;
    bool groupRestriction = true;
    bool tradeRestriction = false; // ChallengeModes.TradeRestriction
    bool mailRestriction = false; // ChallengeModes.MailRestriction
    std::unordered_set<uint32> mailExemptItems; // ChallengeModes.MailRestriction.ExemptItems: sent and taken freely between characters of one account
    bool auctionRestriction = false; // ChallengeModes.AuctionRestriction
    bool enforceEquipmentEnabled = true;
    bool fullRunEnabled = true; // ChallengeModes.FullRun.Enable: challenges on a character with Progression stay on past level 80 until the final raid is beaten
    bool blockDeathKnightSkip = true; // ChallengeModes.BlockDeathKnightSkip: challenge characters cannot use mod-skip-dk-starting-area's skip at the Lich King
    bool statusBuffEnabled = false; // ChallengeModes.StatusBuff.Enable
    uint32 challengeGuildId = 0; // ChallengeModes.Guild.Id: guild that challenge characters are moved into (0 = off)
    bool blockGuildLeave = false; // ChallengeModes.Guild.BlockLeave: non-GM challenge characters cannot /gquit that guild
    uint32 itemQualityMax = ITEM_QUALITY_UNCOMMON;
    uint32 outlandItemLevel = 85; // ItemQualityLevel.Rare.OutlandItemLevel: blue gear from this item level on is Outland's
    uint32 northrendItemLevel = 135; // ItemQualityLevel.Rare.NorthrendItemLevel: blue gear from this item level on is Northrend's
    float exploreXpMultiplier = 3.0f; // QuestXpOnly.ExploreXPMultiplier: Wayfarer's experience from exploration
    bool tcgCodesConfigured = false; // ChallengeModes.TcgCodes.Enable
    bool tcgCodesAvailable = false; // the codes table was found at startup
    std::string tcgCodesTable = "account_tcg_codes";
    uint32 rewardMailSender = 16128; // ChallengeModes.RewardMail.Sender: creature entry the reward mails come from (16128 Rhonin); 0 = the player, on GM stationery
    uint32 masterAchievementId = 0; // ChallengeModes.Master.AchievementId: completing it sends the master reward mail (0 = off)
    std::vector<std::string> masterTcgCodeRewards; // ChallengeModes.Master.TcgCodeRewards: reward_group keys, one code each
    std::vector<ChallengeItemReward> masterItemRewards; // ChallengeModes.Master.ItemRewards
    uint32 masterGoldReward = 0; // ChallengeModes.Master.GoldReward: copper in the master reward mail
    std::string masterMailSubject;
    std::string masterMailBody; // placeholder {CODES}
    std::array<ChallengeDefinition, CHALLENGE_MODE_COUNT> definitions;
    std::unordered_set<uint32> hardcoreBlockedSpells;
    std::unordered_set<uint32> selfCraftedExtraExemptItems; // SelfCrafted.ExemptItems
    std::unordered_set<uint32> itemQualityExtraExemptItems; // ItemQualityLevel.ExemptItems
    std::unordered_set<uint32> questNeededItems; // filled at startup from quest_template
    std::unordered_set<uint32> startingGearItems; // filled at startup from CharStartOutfit.dbc, playercreateinfo_item, and the pre-3.3 starting kits
    std::unordered_set<uint32> professionToolItems; // filled at startup from the Totem fields of every spell

    [[nodiscard]] bool enabled() const { return challengesEnabled; }
    [[nodiscard]] bool challengeEnabled(ChallengeModeSettings setting) const;
    [[nodiscard]] uint32 getDisableLevel(ChallengeModeSettings setting) const;
    [[nodiscard]] float getXpBonusForChallenge(ChallengeModeSettings setting) const;
    bool challengeEnabledForPlayer(ChallengeModeSettings setting, Player* player) const;
    [[nodiscard]] ChallengeDefinition const* getDefinition(ChallengeModeSettings setting) const;
    [[nodiscard]] std::string const& getDisplayName(ChallengeModeSettings setting) const;

    // Tofu Worldview rules shared by several scripts
    bool hasRestrictingChallenge(Player* player) const; // any active challenge other than Progression
    // Any challenge together with Progression (really applied): it does not end at its DisableLevel but when Progression is finished, with the final raid.
    bool isHeldByProgression(Player* player) const;
    // A full run: all six challenges and Progression (really applied) on, at any level, and none of the six finished before. Only this earns Making the Impossible Possible.
    bool isFullRun(Player* player) const;
    // Fallen (Oathfallen, ChallengeModes_Fallen.cpp): on Hardcore, and it has died. Only a GM pardon ends it.
    bool isFallen(Player* player) const;
    // Two characters may share a group when both or neither are restricted, or when Progression holds one at level 80 and the other has finished a challenge.
    bool canGroupTogether(Player* first, Player* second) const;
    // The same rule for goods, when the other character may be offline: whether `player` may take from, or sell to, that character. GMs are free on both sides.
    bool canDealWith(Player* player, ObjectGuid other) const;
    // Ends the challenges when a character with Progression beat the final raid, or when Progression does not hold a character past their DisableLevel (any more), then gives the full run's achievement if it is owed. Call it through scheduleFullRunCheck.
    void settleFullRun(Player* player) const;
    void creditFullRun(Player* player) const;
    void scheduleFullRunCheck(Player* player, bool reachedLevel = false, Milliseconds delay = 100ms) const; // settleFullRun on the player's next update; reachedLevel also tells a held character what level 80 means for it
    void endChallenge(Player* player, ChallengeModeSettings setting) const; // clears the setting and records it as completed
    bool rewardsPaid(Player* player, ChallengeModeSettings setting) const;
    void setRewardsPaid(Player* player, ChallengeModeSettings setting, bool paid) const;
    [[nodiscard]] uint8 lastRewardLevel(ChallengeModeSettings setting) const; // the DisableLevel, or the highest level with a reward for a challenge without one
    std::string activeChallengeList(Player* player) const;
    // Taking challenges, for the Journal's pages (the shrine only gives directions). A refusal comes with its reason, a sentence for the player.
    bool canTakeChallenges(Player const* player, std::string* reason = nullptr) const; // challenges are on, and the character is level 1, or a death knight up to level 55
    bool isOfferable(Player* player, ChallengeModeSettings setting) const; // the mode is on, not held, and does not exclude one that is held
    bool takeChallenge(Player* player, ChallengeModeSettings setting, std::string* reason = nullptr, bool anyLevel = false) const; // checks everything, then turns the challenge on for good; anyLevel (GM command .challenge add) leaves out the level rule
    // The status buffs. statusLines is what a buff's tooltip lists under its own text. CHALLENGE_BUFF_ACTIVE: each active challenge, then "Progression: <next goal> (stage N)". CHALLENGE_BUFF_SOME: each finished challenge. Empty for the others, and for a buff the character does not have.
    bool isProgressionRunning(Player* player) const; // taken, applied, and the final raid not beaten
    bool isProgressionFinished(Player* player) const; // taken, applied, and the final raid beaten; false for a character that never took it
    bool hasStatusBuff(Player* player, ChallengeStatusBuff buff) const; // whether the character should have it
    std::vector<std::string> statusLines(Player* player, ChallengeStatusBuff buff) const;
    void updateStatusBuff(Player* player) const; // puts on the buffs the character should have and takes the others off
    bool isSelfCraftedExempt(ItemTemplate const* proto) const;
    // The shrine's rules text ("Hardcore: if you die, ..."), and its grouping sentence (empty for Progression). mod-forever-journal shows the same text.
    std::string describe(ChallengeModeSettings setting) const;
    std::string describeGroupRule(ChallengeModeSettings setting) const;
    std::string exemptItemNames(ChallengeModeSettings setting) const; // names of the items in <Mode>.ExemptItems (Self-Made, Threadbare) as an Oxford-comma list; empty when none
    bool isEquipAllowed(Player* player, Item* item, std::string* reason = nullptr) const;
    // Threadbare: whether a blue (Rare) item may be worn, because the character is on Progression and has reached the level cap of the item's expansion.
    bool isRareGearAllowed(Player* player, ItemTemplate const* proto) const;
    // Wayfarer flies the ordinary way: turns the core's instant flight off for the character. True when it was on.
    bool turnOffInstantFlight(Player* player) const;
    // Exiled: whether the character is kept off GM Island, and whether a place is on it.
    bool isExiled(Player* player) const;
    static bool isOnGMIsland(uint32 mapId, float x, float y, float z);
    void enforceExile(Player* player) const; // every 5 seconds: moves a hearthstone bound on the island, and sends home whoever is there without leave
    void enforceEquipment(Player* player) const;
    // Challenge guild (ChallengeModes.Guild.Id). canJoinChallengeGuild is false, with the reason, when the guild is missing or the character leads a guild that has other members.
    bool canJoinChallengeGuild(Player* player, std::string* reason = nullptr) const;
    void moveToChallengeGuild(Player* player) const; // leaves the current guild (as /gquit does) and joins the challenge guild at its lowest rank
    void scheduleEquipmentCheck(Player* player) const;
    bool isCompleted(Player* player, ChallengeModeSettings setting) const;
    void markCompleted(Player* player, ChallengeModeSettings setting) const;
    void grantLevelRewards(Player* player, ChallengeModeSettings setting, uint8 level) const;
    void grantMasterReward(Player* player) const; // once per character, when masterAchievementId completes
    // One reward mail (more only when the items need more than 12 slots): gold, items, and fresh TCG codes in the body. Returns true when a mail was sent.
    bool sendRewardMail(Player* player, std::string const& subject, std::string body, uint32 gold, std::vector<ChallengeItemReward> const& items, std::vector<std::string> const& tcgGroups, std::string const& context) const;
    void validateRewardMail(); // startup and config reload: checks the sender creature and the master achievement
    void buildStartupData();
    [[nodiscard]] bool tcgCodesActive() const { return tcgCodesConfigured && tcgCodesAvailable; }
    void checkTcgCodesTable(); // startup only: looks for the codes table in the characters database
    void validateTcgCodeRewards() const; // startup and config reload: logs malformed or unknown reward_group keys
};

#define sChallengeModes ChallengeModes::instance()

#endif //AZEROTHCORE_CHALLENGEMODES_H
