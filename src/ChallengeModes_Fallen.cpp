/*
 * Tofu Worldview: the fallen state of a dead Hardcore character (debuff 900083 Oathfallen).
 *
 * A Hardcore death sets HARDCORE_DEAD. The character then stays playable, but only as a prisoner of GM Island: 1 health, no power, no way to fight, cast, deal with players, or use anything, and no way off the island. It can walk around and talk. Only a GM ends it, with .hardcore pardon.
 *
 * How it is held:
 *   - Online fallen characters are in a small set (Tracked), so every hook that runs for everybody costs one atomic read while nobody online is fallen.
 *   - The jailer (WorldScript::OnUpdate, after the maps are done, so no map thread touches the players) brings a released ghost back to life, moves it to the island, binds its hearthstone there, keeps the debuff on, takes it out of groups and battlegrounds, and logs out a fallen bot.
 *   - The hooks refuse everything else: packets, casts, teleports, trades, groups, queues, damage, and experience.
 *   - A GM's command may move it anywhere. It then stays where it was put until it is on the island again.
 *   - It logs out with the ghost flag, so the character screen shows it dead. The core drops the flag again while it loads the character, because no ghost aura goes with it.
 */

#include "ChallengeModes_Fallen.h"
#include "Battleground.h"
#include "BattlegroundMgr.h"
#include "ChallengeModes.h"
#include "Chat.h"
#include "ChatCommand.h"
#include "CharacterCache.h"
#include "CommandScript.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Group.h"
#include "LFGMgr.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Player.h"
#include "PlayerSettings.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <atomic>
#include <bit>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

#if __has_include("Playerbots.h")
#include "PlayerbotAI.h"
#include "PlayerbotMgr.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#define TOFU_FALLEN_HAS_PLAYERBOTS 1
#endif

using namespace Acore::ChatCommands;

namespace
{
    std::string const CHALLENGE_SOURCE = "mod-challenge-modes";

    // Player settings of this file. The home is the hearthstone the character had when it fell.
    std::string const FALLEN_SOURCE = "mod-tofu-challenge-fallen";
    enum FallenSetting : uint8
    {
        FALLEN_HOME_MAP = 0, // map + 1; 0 when no home is kept
        FALLEN_HOME_X   = 1, // the floats are stored as their bits
        FALLEN_HOME_Y   = 2,
        FALLEN_HOME_Z   = 3,
        FALLEN_HOME_AREA = 4,
        FALLEN_LET_OUT  = 5, // 1 while a GM has it off the island
        FALLEN_PARDONED = 6, // 1 from an offline pardon until the next login
        FALLEN_PARDONS  = 7  // how often it was pardoned
    };

    // The Guild Hub: the same spot as the Pocket Portal's button.
    constexpr uint32 ISLAND_MAP = 1;
    constexpr uint32 ISLAND_AREA = 876;
    constexpr float ISLAND_X = 16228.407f;
    constexpr float ISLAND_Y = 16306.691f;
    constexpr float ISLAND_Z = 29.263594f;
    constexpr float ISLAND_O = 6.263572f;

    constexpr uint32 JAILER_INTERVAL = 500;
    constexpr Milliseconds NOTICE_INTERVAL = 2s;

    std::shared_mutex trackedLock;
    std::unordered_set<uint32> tracked; // low GUIDs of the fallen characters online
    std::unordered_set<uint32> unsaved; // those that fell and were not saved yet
    std::atomic<uint32> trackedCount{ 0 };
    std::atomic<int64> gmCommandAt{ -1 }; // game time of the world update in which a GM ran a command

    bool Tracked(Player const* player)
    {
        if (!player || !trackedCount.load(std::memory_order_relaxed))
            return false;
        std::shared_lock<std::shared_mutex> guard(trackedLock);
        return tracked.count(player->GetGUID().GetCounter()) != 0;
    }

    void Track(Player* player, bool save)
    {
        std::unique_lock<std::shared_mutex> guard(trackedLock);
        tracked.insert(player->GetGUID().GetCounter());
        if (save)
            unsaved.insert(player->GetGUID().GetCounter());
        trackedCount = uint32(tracked.size());
    }

    void Untrack(uint32 guid)
    {
        std::unique_lock<std::shared_mutex> guard(trackedLock);
        tracked.erase(guid);
        unsaved.erase(guid);
        trackedCount = uint32(tracked.size());
    }

    void SendSys(Player* player, std::string const& text)
    {
        if (player && player->GetSession())
            ChatHandler(player->GetSession()).SendSysMessage(text);
    }

    struct LastNotice : public DataMap::Base
    {
        Milliseconds at = 0ms;
    };

    // One line per 2 seconds at most: some windows send several packets for one click.
    void Refuse(Player* player, char const* text = "You are Oathfallen. You can walk and talk here, and nothing else.")
    {
        LastNotice* last = player->CustomData.GetDefault<LastNotice>("TofuFallenNotice");
        Milliseconds const now = GameTime::GetGameTimeMS();
        if (last->at != 0ms && now - last->at < NOTICE_INTERVAL)
            return;
        last->at = now;
        SendSys(player, text);
    }

    uint32 Get(Player* player, FallenSetting index)
    {
        return player->GetPlayerSetting(FALLEN_SOURCE, index).value;
    }

    void Set(Player* player, FallenSetting index, uint32 value)
    {
        if (Get(player, index) != value)
            player->UpdatePlayerSetting(FALLEN_SOURCE, index, value);
    }

    constexpr float ISLAND_RANGE = 300.0f;

    // The zone, or near enough to the arrival spot: a building there may report an area of its own, and a refused or repeated teleport would hang on it.
    bool IsIsland(uint32 map, float x, float y, float z)
    {
        if (map != ISLAND_MAP)
            return false;
        float const dx = x - ISLAND_X;
        float const dy = y - ISLAND_Y;
        return dx * dx + dy * dy < ISLAND_RANGE * ISLAND_RANGE || ChallengeModes::isOnGMIsland(map, x, y, z);
    }

    bool OnIsland(Player* player)
    {
        return IsIsland(player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ());
    }

    void SetHome(Player* player, WorldLocation const& place, uint32 area)
    {
        player->SetHomebind(place, area);
        WorldPacket data(SMSG_BINDPOINTUPDATE, 5 * 4);
        data << float(place.GetPositionX()) << float(place.GetPositionY()) << float(place.GetPositionZ()) << uint32(place.GetMapId()) << uint32(area);
        player->SendDirectMessage(&data);
    }

    // Any home elsewhere is kept for the pardon, also one a faction change at the character screen set later.
    void BindToIsland(Player* player)
    {
        if (IsIsland(player->m_homebindMapId, player->m_homebindX, player->m_homebindY, player->m_homebindZ))
            return;
        Set(player, FALLEN_HOME_MAP, player->m_homebindMapId + 1);
        Set(player, FALLEN_HOME_X, std::bit_cast<uint32>(player->m_homebindX));
        Set(player, FALLEN_HOME_Y, std::bit_cast<uint32>(player->m_homebindY));
        Set(player, FALLEN_HOME_Z, std::bit_cast<uint32>(player->m_homebindZ));
        Set(player, FALLEN_HOME_AREA, player->m_homebindAreaId);
        SetHome(player, WorldLocation(ISLAND_MAP, ISLAND_X, ISLAND_Y, ISLAND_Z, ISLAND_O), ISLAND_AREA);
    }

    void RestoreHome(Player* player)
    {
        if (uint32 const map = Get(player, FALLEN_HOME_MAP))
            SetHome(player, WorldLocation(map - 1, std::bit_cast<float>(Get(player, FALLEN_HOME_X)), std::bit_cast<float>(Get(player, FALLEN_HOME_Y)), std::bit_cast<float>(Get(player, FALLEN_HOME_Z)), 0.0f), Get(player, FALLEN_HOME_AREA));
        Set(player, FALLEN_HOME_MAP, 0);
    }

    void DrainPowers(Player* player)
    {
        for (Powers power : { POWER_MANA, POWER_RAGE, POWER_ENERGY, POWER_RUNIC_POWER })
            if (player->GetPower(power))
                player->SetPower(power, 0);
    }

    // Gives a character that is no longer fallen its life back. The caller has cleared HARDCORE_DEAD.
    void GiveBack(Player* player)
    {
        player->RemoveAurasDueToSpell(TofuFallen::SPELL_OATHFALLEN);
        player->SetFullHealth();
        player->SetPower(POWER_MANA, player->GetMaxPower(POWER_MANA));
        player->SetPower(POWER_ENERGY, player->GetMaxPower(POWER_ENERGY));
        RestoreHome(player);
        Set(player, FALLEN_LET_OUT, 0);
        Set(player, FALLEN_PARDONED, 0);
        SendSys(player, "A Game Master has restored you. You are no longer Oathfallen, and your challenges go on. This is your second chance: the next death takes you again.");
        player->SaveToDB(false, false); // before the teleport, which would put the save off
        player->TeleportTo(player->m_homebindMapId, player->m_homebindX, player->m_homebindY, player->m_homebindZ, player->GetOrientation());
    }

    void LogOutBot([[maybe_unused]] Player* bot)
    {
#ifdef TOFU_FALLEN_HAS_PLAYERBOTS
        PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot);
        Player* master = botAI ? botAI->GetMaster() : nullptr;
        ObjectGuid const guid = bot->GetGUID();
        PlayerbotMgr* manager = master && master != bot ? GET_PLAYERBOT_MGR(master) : nullptr;
        if (manager && manager->GetPlayerBot(guid))
        {
            SendSys(master, bot->GetName() + " is Oathfallen, so it cannot join you or be your bot.");
            manager->LogoutPlayerBot(guid);
        }
        else if (sRandomPlayerbotMgr.GetPlayerBot(guid))
            sRandomPlayerbotMgr.LogoutPlayerBot(guid);
#endif
    }

    void Guard(Player* player)
    {
        // A body waits for its release. The core forces it after 6 minutes, but never in an instance.
        bool revived = false;
        if (!player->IsAlive())
        {
            if (!player->HasPlayerFlag(PLAYER_FLAGS_GHOST))
                return;
            player->ResurrectPlayer(0.0f);
            if (!player->IsAlive())
                return;
            player->SetHealth(1);
            player->SpawnCorpseBones();
            revived = true;
        }

        BindToIsland(player);
        // Leaving a battleground takes it to where it joined. It is fetched from there on a later round.
        if (player->GetBattleground())
        {
            player->LeaveBattleground();
            if (player->IsBeingTeleported())
                return;
        }
        for (uint8 slot = 0; slot < PLAYER_MAX_BATTLEGROUND_QUEUES; ++slot)
            if (BattlegroundQueueTypeId const queue = player->GetBattlegroundQueueTypeId(slot))
            {
                player->RemoveBattlegroundQueueId(queue);
                sBattlegroundMgr->GetBattlegroundQueue(queue).RemovePlayer(player->GetGUID(), true);
            }
        if (player->GetGroup())
            player->RemoveFromGroup();
        if (sLFGMgr->GetState(player->GetGUID()) != lfg::LFG_STATE_NONE)
            sLFGMgr->LeaveLfg(player->GetGUID());

        if (!player->HasAura(TofuFallen::SPELL_OATHFALLEN) && sSpellMgr->GetSpellInfo(TofuFallen::SPELL_OATHFALLEN))
        {
            player->CombatStop(true);
            player->RemovePet(nullptr, PET_SAVE_NOT_IN_SLOT);
            player->UnsummonAllTotems();
            player->RemoveAurasByType(SPELL_AURA_MOUNTED);
            player->AddAura(TofuFallen::SPELL_OATHFALLEN, player);
        }

#ifdef TOFU_FALLEN_HAS_PLAYERBOTS
        // A self bot asks the core directly, past the packet rule, so it is switched off (as .playerbots bot self does).
        if (PlayerbotAI* selfBot = GET_PLAYERBOT_AI(player))
        {
            delete selfBot;
            player->SetTaxiCheater(false);
            SendSys(player, "SelfBot is now deactivated: you are Oathfallen.");
        }
#endif

        // One that woke on the island, or fell under it, goes to the arrival spot too: where its body lay may be what killed it.
        bool const safe = !revived && player->GetPositionZ() >= player->GetMap()->GetMinHeight(player->GetPositionX(), player->GetPositionY());
        if (OnIsland(player))
        {
            Set(player, FALLEN_LET_OUT, 0);
            if (!safe)
                player->TeleportTo(ISLAND_MAP, ISLAND_X, ISLAND_Y, ISLAND_Z, ISLAND_O);
        }
        else if (!Get(player, FALLEN_LET_OUT))
            player->TeleportTo(ISLAND_MAP, ISLAND_X, ISLAND_Y, ISLAND_Z, ISLAND_O);
    }

    // What a fallen character's client may not ask for. Walking, talking, friends, the guild roster, its own bags, and logging out stay.
    bool Refused(uint32 opcode)
    {
        switch (opcode)
        {
            // NPCs and quests
            case CMSG_GOSSIP_HELLO:
            case CMSG_GOSSIP_SELECT_OPTION:
            case CMSG_QUESTGIVER_HELLO:
            case CMSG_QUESTGIVER_QUERY_QUEST:
            case CMSG_QUESTGIVER_ACCEPT_QUEST:
            case CMSG_QUESTGIVER_COMPLETE_QUEST:
            case CMSG_QUESTGIVER_REQUEST_REWARD:
            case CMSG_QUESTGIVER_CHOOSE_REWARD:
            case CMSG_QUEST_CONFIRM_ACCEPT:
            case CMSG_PUSHQUESTTOPARTY:
            case CMSG_LIST_INVENTORY:
            case CMSG_SELL_ITEM:
            case CMSG_BUY_ITEM:
            case CMSG_BUY_ITEM_IN_SLOT:
            case CMSG_BUYBACK_ITEM:
            case CMSG_REPAIR_ITEM:
            case CMSG_ITEM_REFUND:
            case CMSG_TRAINER_LIST:
            case CMSG_TRAINER_BUY_SPELL:
            case CMSG_BINDER_ACTIVATE:
            case CMSG_BANKER_ACTIVATE:
            case CMSG_BUY_BANK_SLOT:
            case CMSG_AUTOBANK_ITEM:
            case CMSG_AUTOSTORE_BANK_ITEM:
            case CMSG_TAXIQUERYAVAILABLENODES:
            case CMSG_ENABLETAXI:
            case CMSG_ACTIVATETAXI:
            case CMSG_ACTIVATETAXIEXPRESS:
            case MSG_LIST_STABLED_PETS:
            case CMSG_STABLE_PET:
            case CMSG_UNSTABLE_PET:
            case CMSG_BUY_STABLE_SLOT:
            case CMSG_STABLE_REVIVE_PET:
            case CMSG_STABLE_SWAP_PET:
            case MSG_TABARDVENDOR_ACTIVATE:
            case MSG_SAVE_GUILD_EMBLEM:
            case CMSG_PETITION_SHOWLIST:
            case CMSG_PETITION_BUY:
            case CMSG_TURN_IN_PETITION:
            case CMSG_OFFER_PETITION:
            case CMSG_SPELLCLICK:
            case CMSG_PLAYER_VEHICLE_ENTER:
            // objects and items: mailboxes, vaults, portals, chests, and what is in the bags
            case CMSG_GAMEOBJ_USE:
            case CMSG_GAMEOBJ_REPORT_USE:
            case CMSG_LOOT:
            case CMSG_USE_ITEM:
            case CMSG_OPEN_ITEM:
            case CMSG_WRAP_ITEM:
            case CMSG_SOCKET_GEMS:
            // mail
            case CMSG_SEND_MAIL:
            case CMSG_GET_MAIL_LIST:
            case CMSG_MAIL_TAKE_MONEY:
            case CMSG_MAIL_TAKE_ITEM:
            case CMSG_MAIL_RETURN_TO_SENDER:
            case CMSG_MAIL_DELETE:
            case CMSG_MAIL_CREATE_TEXT_ITEM:
            // auction house
            case MSG_AUCTION_HELLO:
            case CMSG_AUCTION_SELL_ITEM:
            case CMSG_AUCTION_LIST_ITEMS:
            case CMSG_AUCTION_LIST_OWNER_ITEMS:
            case CMSG_AUCTION_LIST_BIDDER_ITEMS:
            case CMSG_AUCTION_PLACE_BID:
            case CMSG_AUCTION_REMOVE_ITEM:
            // guild bank
            case CMSG_GUILD_BANKER_ACTIVATE:
            case CMSG_GUILD_BANK_QUERY_TAB:
            case CMSG_GUILD_BANK_SWAP_ITEMS:
            case CMSG_GUILD_BANK_BUY_TAB:
            case CMSG_GUILD_BANK_UPDATE_TAB:
            case CMSG_GUILD_BANK_DEPOSIT_MONEY:
            case CMSG_GUILD_BANK_WITHDRAW_MONEY:
            case CMSG_SET_GUILD_BANK_TEXT:
            // other players
            case CMSG_INITIATE_TRADE:
            case CMSG_BEGIN_TRADE:
            case CMSG_ACCEPT_TRADE:
            case CMSG_SET_TRADE_ITEM:
            case CMSG_SET_TRADE_GOLD:
            case CMSG_DUEL_ACCEPTED:
            case CMSG_ATTACKSWING:
            case CMSG_GROUP_INVITE:
            case CMSG_GROUP_ACCEPT:
            case CMSG_SUMMON_RESPONSE:
            case CMSG_GRANT_LEVEL:
            case CMSG_ACCEPT_LEVEL_GRANT:
            // queues
            case CMSG_BATTLEMASTER_HELLO:
            case CMSG_BATTLEMASTER_JOIN:
            case CMSG_BATTLEMASTER_JOIN_ARENA:
            case CMSG_LFG_JOIN:
            case CMSG_LFG_TELEPORT:
            case CMSG_BATTLEFIELD_MGR_ENTRY_INVITE_RESPONSE:
            case CMSG_BATTLEFIELD_MGR_QUEUE_INVITE_RESPONSE:
                return true;
            default:
                return false;
        }
    }
}

void TofuFallen::Fall(Player* player)
{
    if (!player)
        return;
    if (!player->GetPlayerSetting(CHALLENGE_SOURCE, HARDCORE_DEAD).value)
    {
        player->UpdatePlayerSetting(CHALLENGE_SOURCE, HARDCORE_DEAD, 1);
        LOG_INFO("module", "mod-challenge-modes: {} (guid {}) died on Hardcore at level {} and is Oathfallen.", player->GetName(), player->GetGUID().GetCounter(), player->GetLevel());
        SendSys(player, "Your Hardcore character has fallen. Release your spirit, and it wakes on GM Island as one of the Oathfallen: it can walk and talk there, and nothing else. Only a Game Master can give it a second chance.");
    }
    // A logout saves by itself, and nothing would take the character out of the set again.
    if (!player->GetSession() || !player->GetSession()->PlayerLogout())
        Track(player, true);
}

bool TofuFallen::PardonPending(Player* player)
{
    // Hardcore first: reading a setting creates its row, which no other character needs.
    return player && sChallengeModes->challengeEnabledForPlayer(SETTING_HARDCORE, player) && Get(player, FALLEN_PARDONED) != 0;
}

bool ChallengeModes::isFallen(Player* player) const
{
    return player && challengeEnabledForPlayer(SETTING_HARDCORE, player) && player->GetPlayerSetting(CHALLENGE_SOURCE, HARDCORE_DEAD).value != 0;
}

class ChallengeModes_FallenPlayer : public PlayerScript
{
public:
    ChallengeModes_FallenPlayer() : PlayerScript("ChallengeModes_FallenPlayer", { PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_BEFORE_LOGOUT, PLAYERHOOK_ON_LOGOUT, PLAYERHOOK_ON_AFTER_UPDATE, PLAYERHOOK_ON_GIVE_EXP, PLAYERHOOK_ON_BEFORE_TELEPORT, PLAYERHOOK_CAN_INIT_TRADE, PLAYERHOOK_CAN_GROUP_INVITE, PLAYERHOOK_CAN_GROUP_ACCEPT, PLAYERHOOK_CAN_JOIN_LFG, PLAYERHOOK_CAN_JOIN_IN_BATTLEGROUND_QUEUE, PLAYERHOOK_CAN_JOIN_IN_ARENA_QUEUE, PLAYERHOOK_ON_PLAYER_IS_CLASS }) {}

    // The core keeps a death knight on Ebon Hold's map until it has Death Gate (Player::TeleportTo). A fallen one has to leave.
    Optional<bool> OnPlayerIsClass(Player const* player, Classes unitClass, ClassContext context) override
    {
        if (context == CLASS_CONTEXT_TELEPORT && unitClass == CLASS_DEATH_KNIGHT && Tracked(player))
            return false;
        return std::nullopt;
    }

    void OnPlayerLogin(Player* player) override
    {
        if (TofuFallen::PardonPending(player))
            GiveBack(player);
        else if (sChallengeModes->isFallen(player))
        {
            Track(player, false);
            SendSys(player, "This character is Oathfallen. It can walk and talk on GM Island, and nothing else, until a Game Master restores it.");
        }
    }

    // The character list shows a character as a ghost by this flag of its saved row. The logout save comes right after this hook.
    void OnPlayerBeforeLogout(Player* player) override
    {
        if (Tracked(player) && sChallengeModes->isFallen(player) && player->IsAlive())
            player->SetPlayerFlag(PLAYER_FLAGS_GHOST);
    }

    void OnPlayerLogout(Player* player) override
    {
        Untrack(player->GetGUID().GetCounter());
    }

    // After the core's own regeneration in the same update, so no client ever sees more.
    void OnPlayerAfterUpdate(Player* player, uint32 /*diff*/) override
    {
        if (!Tracked(player) || !player->IsAlive() || !player->IsInWorld())
            return;
        if (player->GetHealth() != 1) // 0 after a crash that lost the release
            player->SetHealth(1);
        DrainPowers(player);
    }

    void OnPlayerGiveXP(Player* player, uint32& amount, Unit* /*victim*/, uint8 /*xpSource*/) override
    {
        if (Tracked(player))
            amount = 0;
    }

    bool OnPlayerBeforeTeleport(Player* player, uint32 mapid, float x, float y, float z, float /*orientation*/, uint32 /*options*/, Unit* /*target*/) override
    {
        if (!Tracked(player) || IsIsland(mapid, x, y, z))
            return true;
        // The core's own: placing a character whose instance is gone at login, a logout, and leaving a battleground. The jailer fetches it right after, or at the next login.
        if (!player->IsInWorld() || player->GetSession()->PlayerLogout() || player->InBattleground())
            return true;
        if (gmCommandAt == GameTime::GetGameTimeMS().count())
        {
            Set(player, FALLEN_LET_OUT, 1);
            return true;
        }
        if (player->IsAlive())
            Refuse(player, "You are Oathfallen. Nothing but a Game Master takes you off GM Island.");
        return false;
    }

    bool OnPlayerCanInitTrade(Player* player, Player* target) override
    {
        if (Tracked(player))
        {
            Refuse(player);
            return false;
        }
        if (!Tracked(target))
            return true;
        SendSys(player, target->GetName() + " is Oathfallen and cannot trade.");
        return false;
    }

    bool OnPlayerCanGroupInvite(Player* player, std::string& membername) override
    {
        if (Tracked(player))
        {
            Refuse(player);
            return false;
        }
        Player* invitee = trackedCount ? ObjectAccessor::FindPlayerByName(membername, false) : nullptr;
        if (!Tracked(invitee))
            return true;
        SendSys(player, invitee->GetName() + " is Oathfallen and cannot join a group.");
        return false;
    }

    bool OnPlayerCanGroupAccept(Player* player, Group* /*group*/) override
    {
        return !Tracked(player);
    }

    bool OnPlayerCanJoinLfg(Player* player, uint8 /*roles*/, std::set<uint32>& /*dungeons*/, std::string const& /*comment*/) override
    {
        return !Tracked(player);
    }

    bool OnPlayerCanJoinInBattlegroundQueue(Player* player, ObjectGuid /*battlemaster*/, BattlegroundTypeId /*type*/, uint8 /*joinAsGroup*/, GroupJoinBattlegroundResult& /*err*/) override
    {
        return !Tracked(player);
    }

    bool OnPlayerCanJoinInArenaQueue(Player* player, ObjectGuid /*battlemaster*/, uint8 /*slot*/, BattlegroundTypeId /*type*/, uint8 /*joinAsGroup*/, uint8 /*rated*/, GroupJoinBattlegroundResult& /*err*/) override
    {
        return !Tracked(player);
    }
};

class ChallengeModes_FallenPackets : public ServerScript
{
public:
    ChallengeModes_FallenPackets() : ServerScript("ChallengeModes_FallenPackets", { SERVERHOOK_CAN_PACKET_RECEIVE }) {}

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (!trackedCount.load(std::memory_order_relaxed) || !session || !Refused(packet.GetOpcode()))
            return true;
        Player* player = session->GetPlayer();
        if (!Tracked(player))
            return true;
        // The client waits for an answer to these two.
        if (packet.GetOpcode() == CMSG_USE_ITEM)
            player->SendEquipError(EQUIP_ERR_CANT_DO_RIGHT_NOW, nullptr, nullptr);
        else if (packet.GetOpcode() == CMSG_ATTACKSWING)
            player->SendAttackSwingCancelAttack();
        Refuse(player);
        return false;
    }
};

class ChallengeModes_FallenSpells : public AllSpellScript
{
public:
    ChallengeModes_FallenSpells() : AllSpellScript("ChallengeModes_FallenSpells", { ALLSPELLHOOK_ON_SPELL_CHECK_CAST }) {}

    void OnSpellCheckCast(Spell* spell, bool /*strict*/, SpellCastResult& res) override
    {
        if (res != SPELL_CAST_OK || !trackedCount.load(std::memory_order_relaxed) || !spell || spell->IsTriggered())
            return;
        Player* caster = spell->GetCaster() ? spell->GetCaster()->ToPlayer() : nullptr;
        if (caster && Tracked(caster))
        {
            res = SPELL_FAILED_CANT_DO_THAT_RIGHT_NOW;
            return;
        }
        if (caster && spell->GetSpellInfo()->HasEffect(SPELL_EFFECT_DUEL))
            if (Unit* target = spell->m_targets.GetUnitTarget())
                if (target->IsPlayer() && Tracked(target->ToPlayer()))
                {
                    SendSys(caster, target->GetName() + " is Oathfallen and cannot duel.");
                    res = SPELL_FAILED_DONT_REPORT;
                }
    }
};

class ChallengeModes_FallenDamage : public UnitScript
{
public:
    ChallengeModes_FallenDamage() : UnitScript("ChallengeModes_FallenDamage", true, { UNITHOOK_ON_DAMAGE }) {}

    void OnDamage(Unit* /*attacker*/, Unit* victim, uint32& damage) override
    {
        if (damage && trackedCount.load(std::memory_order_relaxed) && victim && victim->IsPlayer() && victim->IsAlive() && Tracked(victim->ToPlayer()))
            damage = 0;
    }
};

// Runs right before a command does, on the thread that runs it. What a GM's command moves is let through (OnPlayerBeforeTeleport).
class ChallengeModes_FallenGmMark : public AllCommandScript
{
public:
    ChallengeModes_FallenGmMark() : AllCommandScript("ChallengeModes_FallenGmMark", { ALLCOMMANDHOOK_ON_TRY_EXECUTE_COMMAND }) {}

    bool OnTryExecuteCommand(ChatHandler& handler, std::string_view /*command*/) override
    {
        if (!handler.GetSession() || handler.GetSession()->GetSecurity() > SEC_PLAYER)
            gmCommandAt = GameTime::GetGameTimeMS().count();
        return true;
    }
};

class ChallengeModes_FallenWorld : public WorldScript
{
public:
    ChallengeModes_FallenWorld() : WorldScript("ChallengeModes_FallenWorld", { WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE }) {}

    // Characters the last run lost in a crash, and those that died before the fallen state existed, show as dead on the character screen too.
    void OnStartup() override
    {
        if (!sChallengeModes->enabled() || !sChallengeModes->challengeEnabled(SETTING_HARDCORE))
            return;
        if (!sSpellMgr->GetSpellInfo(TofuFallen::SPELL_OATHFALLEN))
            LOG_ERROR("module", "mod-challenge-modes: spell {} (Oathfallen) is not in Spell.dbc or spell_dbc. Fallen characters are still held, without the debuff.", TofuFallen::SPELL_OATHFALLEN);
        CharacterDatabase.DirectExecute("UPDATE `characters` c JOIN `character_settings` s ON s.`guid` = c.`guid` AND s.`source` = '{}' SET c.`playerFlags` = c.`playerFlags` | {} WHERE s.`data` REGEXP '^1 ([0-9]+ ){{{}}}1( |$)'", CHALLENGE_SOURCE, uint32(PLAYER_FLAGS_GHOST), uint32(HARDCORE_DEAD) - 1);
    }

    void OnUpdate(uint32 diff) override
    {
        _elapsed += diff;
        if (_elapsed < JAILER_INTERVAL)
            return;
        _elapsed = 0;
        if (!trackedCount.load(std::memory_order_relaxed))
            return;

        std::vector<uint32> guids;
        std::unordered_set<uint32> save;
        {
            std::unique_lock<std::shared_mutex> guard(trackedLock);
            guids.assign(tracked.begin(), tracked.end());
            save.swap(unsaved);
        }
        for (uint32 const low : guids)
        {
            ObjectGuid const guid = ObjectGuid::Create<HighGuid::Player>(low);
            Player* player = ObjectAccessor::FindConnectedPlayer(guid);
            if (!player || !player->GetSession() || player->GetSession()->PlayerLogout())
                continue;
            if (save.count(low))
                player->SaveToDB(false, false);
            if (!player->IsInWorld() || player->IsBeingTeleported())
                continue;
            if (!sChallengeModes->isFallen(player)) // Hardcore was turned off in the conf
            {
                Untrack(low);
                player->RemoveAurasDueToSpell(TofuFallen::SPELL_OATHFALLEN);
                continue;
            }
            if (player->GetSession()->IsHeadless())
                LogOutBot(player);
            else
                Guard(player);
        }
    }

private:
    uint32 _elapsed = 0;
};

class ChallengeModes_FallenCommands : public CommandScript
{
public:
    ChallengeModes_FallenCommands() : CommandScript("ChallengeModes_FallenCommands") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable hardcoreTable =
        {
            { "pardon", HandlePardon, SEC_GAMEMASTER, Console::Yes }
        };
        static ChatCommandTable commandTable =
        {
            { "hardcore", hardcoreTable }
        };
        return commandTable;
    }

    // .hardcore pardon [name]: takes Oathfallen off the character for good, online or not.
    static bool HandlePardon(ChatHandler* handler, Optional<PlayerIdentifier> target)
    {
        if (!target)
            target = PlayerIdentifier::FromTargetOrSelf(handler);
        if (!target)
        {
            handler->SendErrorMessage("Name the character: .hardcore pardon <name>");
            return false;
        }

        uint32 const low = target->GetGUID().GetCounter();
        std::string const notFallen = target->GetName() + " is not Oathfallen.";
        if (Player* player = target->GetConnectedPlayer())
        {
            if (!sChallengeModes->isFallen(player))
            {
                handler->SendErrorMessage("{}", notFallen);
                return false;
            }
            if (!player->IsInWorld() || player->IsBeingTeleported() || player->GetSession()->IsHeadless())
            {
                handler->SendErrorMessage("{} is between two places right now. Try again in a moment.", target->GetName());
                return false;
            }
            if (!player->IsAlive())
            {
                player->ResurrectPlayer(1.0f);
                player->SpawnCorpseBones();
            }
            Untrack(low);
            player->UpdatePlayerSetting(CHALLENGE_SOURCE, HARDCORE_DEAD, 0);
            Set(player, FALLEN_PARDONS, Get(player, FALLEN_PARDONS) + 1);
            GiveBack(player);
            sChallengeModes->updateStatusBuff(player);
        }
        else
        {
            PlayerSettingVector challenge, own;
            CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CHAR_SETTINGS);
            stmt->SetData(0, low);
            if (PreparedQueryResult result = CharacterDatabase.Query(stmt))
                do
                {
                    Field* fields = result->Fetch();
                    std::string const source = fields[0].Get<std::string>();
                    if (source == CHALLENGE_SOURCE)
                        challenge = PlayerSettingsStore::ParseSettingsData(fields[1].Get<std::string>());
                    else if (source == FALLEN_SOURCE)
                        own = PlayerSettingsStore::ParseSettingsData(fields[1].Get<std::string>());
                } while (result->NextRow());
            if (challenge.size() <= HARDCORE_DEAD || !challenge[SETTING_HARDCORE].value || !challenge[HARDCORE_DEAD].value)
            {
                handler->SendErrorMessage("{}", notFallen);
                return false;
            }
            challenge[HARDCORE_DEAD].value = 0;
            while (own.size() <= FALLEN_PARDONS)
                own.emplace_back(0u);
            own[FALLEN_PARDONED].value = 1; // the next login gives the rest back
            ++own[FALLEN_PARDONS].value;

            CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
            trans->Append(PlayerSettingsStore::PrepareReplaceStatement(low, CHALLENGE_SOURCE, challenge));
            trans->Append(PlayerSettingsStore::PrepareReplaceStatement(low, FALLEN_SOURCE, own));
            Player::OfflineResurrect(target->GetGUID(), trans); // also stops the character list from showing a ghost
            CharacterDatabase.CommitTransaction(trans);
        }

        std::string const by = handler->GetSession() ? handler->GetSession()->GetPlayerName() : "the console";
        LOG_INFO("module", "mod-challenge-modes: {} (guid {}) was pardoned by {} and is no longer Oathfallen.", target->GetName(), low, by);
        handler->SendSysMessage(target->GetName() + " is no longer Oathfallen. Its Hardcore challenge goes on.");
        return true;
    }
};

void AddSC_mod_challenge_modes_fallen()
{
    new ChallengeModes_FallenPlayer();
    new ChallengeModes_FallenPackets();
    new ChallengeModes_FallenSpells();
    new ChallengeModes_FallenDamage();
    new ChallengeModes_FallenGmMark();
    new ChallengeModes_FallenWorld();
    new ChallengeModes_FallenCommands();
}
