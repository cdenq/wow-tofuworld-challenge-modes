/*
 * Tofu Worldview: Hardcore flight warning and safety net for flying in Eastern Kingdoms and Kalimdor.
 *
 * Why it is needed: on every area change the core re-checks every aura's location (Player::UpdateArea -> UpdateAreaDependentAuras -> SpellInfo::CheckLocation) and removes flying mounts and flight forms when the new area's AreaTable record lacks AREA_FLAG_OUTLAND (0x400). mod-fly-in-old-world flags only records of continents 0 and 1, so the few spots on those continents that report another map's area ID (dungeon entrance buildings and similar) dismount a flyer in mid-air.
 *
 * What it does, for characters with Hardcore active, on maps 0 and 1, with a flying aura:
 *   - Look-ahead warning (clients only): every Interval ms, samples the area at LookAhead yards ahead along the facing, at the current height, with the same flyable test the core uses; a non-flyable area plays the Dalaran no-fly sound (9417) and shows a center-screen notice plus a chat line, at most once per area per AreaCooldown seconds.
 *   - Takeoff reminder (clients only): one chat line when the character starts flying, at most once per TakeoffCooldown seconds.
 *   - Safety net: OnPlayerUpdateArea runs before the core removes the flying aura; when the new area is not flyable and the character is more than SafetyNet.MinHeight yards above the ground, it casts 45472 Parachute (the spell Dalaran's no-fly zone uses through 58601), whose script turns into the 44795 slow fall once the character falls. With SafetyNet.Everyone it catches every character flying on maps 0 and 1 (GMs included), not only Hardcore ones.
 */

#include "ChallengeModes.h"
#include "Chat.h"
#include "DBCStores.h"
#include "GameTime.h"
#include "GridTerrainData.h"
#include "Log.h"
#include "Map.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>
#include <sstream>
#include <unordered_map>
#include <vector>

#if __has_include("PlayerbotAI.h")
#include "PlayerbotAI.h"
#define TOFU_FLIGHT_HAS_PLAYERBOTS 1
#endif

namespace
{
    constexpr uint32 MAP_EASTERN_KINGDOMS = 0;
    constexpr uint32 MAP_KALIMDOR = 1;
    constexpr uint32 SPELL_PARACHUTE = 45472; // Dalaran's no-fly parachute (cast by 58601 Remove Flight Auras)
    constexpr uint32 SOUND_NO_FLY_ZONE = 9417; // the sound of 58600 Restricted Flight Area
    std::string const STATE_KEY = "TofuHardcoreFlight";

    struct FlightConfig
    {
        bool enable = false;
        std::vector<float> lookAhead = { 30.0f, 60.0f, 90.0f };
        uint32 intervalMs = 500;
        float warnMinHeight = 5.0f;
        uint32 areaCooldownMs = 30000;
        bool takeoffReminder = true;
        uint32 takeoffCooldownMs = 600000;
        bool safetyNet = false;
        float safetyMinHeight = 10.0f;
        bool safetyBots = true;
        bool safetyEveryone = false;
    };

    FlightConfig config;

    // Per-character state, kept on the Player itself so each map thread only touches its own players.
    struct FlightState : public DataMap::Base
    {
        uint32 timer = 0;
        bool wasFlying = false;
        bool remindedOnce = false;
        uint64 lastReminderMs = 0;
        std::unordered_map<uint32, uint64> lastAreaWarningMs;
    };

    uint64 NowMs()
    {
        return static_cast<uint64>(GameTime::GetGameTimeMS().count());
    }

    // A person at a client: not a bot, or a selfbot (a person's own character with bot AI turned on).
    bool HasClient(Player* player)
    {
#ifdef TOFU_FLIGHT_HAS_PLAYERBOTS
        return IsRealPlayer(player) || IsSelfBot(player);
#else
        return player != nullptr;
#endif
    }

    bool IsOldWorld(uint32 mapId)
    {
        return mapId == MAP_EASTERN_KINGDOMS || mapId == MAP_KALIMDOR;
    }

    bool HasFlightAura(Player* player)
    {
        return player->HasIncreaseMountedFlightSpeedAura() || player->HasFlyAura();
    }

    bool IsOldWorldFlyer(Player* player)
    {
        return player && player->IsInWorld() && player->IsAlive() && IsOldWorld(player->GetMapId()) && !player->IsInFlight() && HasFlightAura(player);
    }

    bool IsHardcoreFlyer(Player* player)
    {
        return IsOldWorldFlyer(player) && sChallengeModes->challengeEnabledForPlayer(SETTING_HARDCORE, player);
    }

    // The same test SpellInfo::CheckLocation makes on an area update: the area's record, else the zone's, must carry the flyable flag.
    AreaTableEntry const* ResolveArea(uint32 areaId, uint32 zoneId)
    {
        AreaTableEntry const* entry = sAreaTableStore.LookupEntry(areaId);
        if (!entry)
            entry = sAreaTableStore.LookupEntry(zoneId);
        return entry;
    }

    bool IsFlyableArea(uint32 areaId, uint32 zoneId)
    {
        AreaTableEntry const* entry = ResolveArea(areaId, zoneId);
        return entry && entry->IsFlyable();
    }

    std::string AreaName(Player* player, uint32 areaId, uint32 zoneId)
    {
        AreaTableEntry const* entry = ResolveArea(areaId, zoneId);
        if (!entry)
            return "an area";
        LocaleConstant locale = player->GetSession() ? player->GetSession()->GetSessionDbcLocale() : LOCALE_enUS;
        char const* name = entry->area_name[locale];
        if (!name || !*name)
            name = entry->area_name[LOCALE_enUS];
        return (name && *name) ? std::string(name) : std::string("an area");
    }

    // Yards between the character and the ground below it; very high when no ground is found.
    float HeightAboveGround(Player* player)
    {
        float ground = player->GetMap()->GetHeight(player->GetPhaseMask(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), true, MAX_FALL_DISTANCE);
        if (ground <= INVALID_HEIGHT)
            return 1000.0f;
        return player->GetPositionZ() - ground;
    }

    void LoadFloatList(std::vector<float>& out, std::string const& text)
    {
        out.clear();
        std::string normalized = text;
        for (char& c : normalized)
            if (c == ',')
                c = ' ';
        std::istringstream stream(normalized);
        float value;
        while (stream >> value)
            if (value > 0.0f && value <= 300.0f)
                out.push_back(value);
    }

    void CheckAhead(Player* player, FlightState* state)
    {
        if (config.lookAhead.empty() || HeightAboveGround(player) < config.warnMinHeight)
            return;

        Map* map = player->GetMap();
        float const x = player->GetPositionX();
        float const y = player->GetPositionY();
        float const z = player->GetPositionZ();
        float const o = player->GetOrientation();

        for (float distance : config.lookAhead)
        {
            float const px = x + distance * std::cos(o);
            float const py = y + distance * std::sin(o);
            uint32 zoneId = 0;
            uint32 areaId = 0;
            map->GetZoneAndAreaId(player->GetPhaseMask(), zoneId, areaId, px, py, z);
            if (!areaId && !zoneId)
                continue;
            if (IsFlyableArea(areaId, zoneId))
                continue;

            uint32 const key = areaId ? areaId : zoneId;
            uint64 const now = NowMs();
            auto it = state->lastAreaWarningMs.find(key);
            if (it != state->lastAreaWarningMs.end() && now - it->second < config.areaCooldownMs)
                return;
            state->lastAreaWarningMs[key] = now;

            std::string const name = AreaName(player, areaId, zoneId);
            ChatHandler handler(player->GetSession());
            player->PlayDirectSound(SOUND_NO_FLY_ZONE, player);
            handler.SendNotification("Hardcore warning: no-fly area ahead. Flying into " + name + " will dismount you!");
            std::string line = "|cffff4040Hardcore warning:|r " + name + " is about " + std::to_string(static_cast<uint32>(distance)) + " yards ahead and does not allow flying. Crossing into it dismounts you in mid-air. Turn back or land first.";
            if (config.safetyNet)
                line += " A parachute will open if it happens.";
            handler.SendSysMessage(line);
            return;
        }
    }

    void SendTakeoffReminder(Player* player, FlightState* state)
    {
        uint64 const now = NowMs();
        if (state->remindedOnce && now - state->lastReminderMs < config.takeoffCooldownMs)
            return;
        state->remindedOnce = true;
        state->lastReminderMs = now;

        std::string line = "|cffff4040Hardcore:|r you are flying in Eastern Kingdoms or Kalimdor. A few places, mostly around dungeon entrances, do not allow flying, and crossing into one dismounts you in mid-air. Watch for the no-fly warning.";
        if (config.safetyNet)
            line += " A parachute will open if it happens.";
        ChatHandler(player->GetSession()).SendSysMessage(line);
    }
}

class ChallengeModes_HardcoreFlightPlayer : public PlayerScript
{
public:
    ChallengeModes_HardcoreFlightPlayer() : PlayerScript("ChallengeModes_HardcoreFlightPlayer", { PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_UPDATE_AREA }) { }

    void OnPlayerUpdate(Player* player, uint32 diff) override
    {
        if (!config.enable || !player || !player->GetSession() || !IsOldWorld(player->GetMapId()))
            return;

        FlightState* state = player->CustomData.GetDefault<FlightState>(STATE_KEY);
        if (state->timer > diff)
        {
            state->timer -= diff;
            return;
        }
        state->timer = config.intervalMs;

        if (!IsHardcoreFlyer(player) || !HasClient(player))
        {
            state->wasFlying = false;
            return;
        }

        bool const airborne = player->IsFlying();
        if (airborne && !state->wasFlying && config.takeoffReminder)
            SendTakeoffReminder(player, state);
        state->wasFlying = airborne;

        if (airborne)
            CheckAhead(player, state);
    }

    // Runs before Player::UpdateArea removes the flying aura (UpdateAreaDependentAuras), so the character is still mounted here.
    void OnPlayerUpdateArea(Player* player, uint32 /*oldArea*/, uint32 newArea) override
    {
        if (!config.safetyNet || !IsOldWorldFlyer(player))
            return;
        if (!config.safetyEveryone && !sChallengeModes->challengeEnabledForPlayer(SETTING_HARDCORE, player))
            return;
        if (IsFlyableArea(newArea, player->GetZoneId()))
            return;

        bool const client = HasClient(player);
        if (!client && !config.safetyBots)
            return;
        if (HeightAboveGround(player) < config.safetyMinHeight)
            return;

        player->CastSpell(player, SPELL_PARACHUTE, true);
        if (client)
        {
            std::string const name = AreaName(player, newArea, player->GetZoneId());
            player->PlayDirectSound(SOUND_NO_FLY_ZONE, player);
            ChatHandler handler(player->GetSession());
            handler.SendNotification("No-fly area: " + name + ". Your parachute opened.");
            handler.SendSysMessage("|cffff4040No-fly area:|r " + name + " does not allow flying, so you were dismounted. A parachute caught you.");
        }
    }
};

class ChallengeModes_HardcoreFlightWorld : public WorldScript
{
public:
    ChallengeModes_HardcoreFlightWorld() : WorldScript("ChallengeModes_HardcoreFlightWorld") { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        config.enable = sConfigMgr->GetOption<bool>("Hardcore.FlightWarning.Enable", false);
        LoadFloatList(config.lookAhead, sConfigMgr->GetOption<std::string>("Hardcore.FlightWarning.LookAhead", "30 60 90"));
        config.intervalMs = std::max<uint32>(100, sConfigMgr->GetOption<uint32>("Hardcore.FlightWarning.Interval", 500));
        config.warnMinHeight = sConfigMgr->GetOption<float>("Hardcore.FlightWarning.MinHeight", 5.0f);
        config.areaCooldownMs = sConfigMgr->GetOption<uint32>("Hardcore.FlightWarning.AreaCooldown", 30) * 1000;
        config.takeoffReminder = sConfigMgr->GetOption<bool>("Hardcore.FlightWarning.TakeoffReminder", true);
        config.takeoffCooldownMs = sConfigMgr->GetOption<uint32>("Hardcore.FlightWarning.TakeoffCooldown", 600) * 1000;
        config.safetyNet = sConfigMgr->GetOption<bool>("Hardcore.FlightWarning.SafetyNet", false);
        config.safetyMinHeight = sConfigMgr->GetOption<float>("Hardcore.FlightWarning.SafetyNet.MinHeight", 10.0f);
        config.safetyBots = sConfigMgr->GetOption<bool>("Hardcore.FlightWarning.SafetyNet.Bots", true);
        config.safetyEveryone = sConfigMgr->GetOption<bool>("Hardcore.FlightWarning.SafetyNet.Everyone", false);

        LOG_INFO("module", "mod-challenge-modes: Hardcore flight warning {} (look-ahead {} point(s), every {} ms, takeoff reminder {}), safety net {} (parachute {}, min height {:.0f} yards, bots {}, everyone {}).", config.enable ? "on" : "off", config.lookAhead.size(), config.intervalMs, config.takeoffReminder ? 1 : 0, config.safetyNet ? "on" : "off", SPELL_PARACHUTE, config.safetyMinHeight, config.safetyBots ? 1 : 0, config.safetyEveryone ? 1 : 0);
    }
};

void AddSC_mod_challenge_modes_hardcore_flight()
{
    new ChallengeModes_HardcoreFlightPlayer();
    new ChallengeModes_HardcoreFlightWorld();
}
