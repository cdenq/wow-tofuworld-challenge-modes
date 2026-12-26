/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

// The GM commands for playtests: .challenge list, add, remove, complete, and reset. They act on an online character: the one named last, else the selected one, else the GM's own.

#include "ChallengeModes.h"
#include "CommandScript.h"
#include <algorithm>
#include <cctype>

#if __has_include("IndividualProgression.h")
#include "IndividualProgression.h"
#define TOFU_HAS_INDIVIDUAL_PROGRESSION 1
#endif

using namespace Acore::ChatCommands;

namespace
{
    std::string const SETTING_SOURCE = "mod-challenge-modes";

    struct ChallengeWord
    {
        std::string_view word;
        ChallengeModeSettings setting;
    };

    constexpr std::array<ChallengeWord, 7> WORDS =
    {{
        { "hardcore", SETTING_HARDCORE },
        { "selfmade", SETTING_SELF_CRAFTED },
        { "threadbare", SETTING_ITEM_QUALITY_LEVEL },
        { "longroad", SETTING_ONE_RATE },
        { "wayfarer", SETTING_QUEST_XP_ONLY },
        { "exiled", SETTING_EXILED },
        { "progression", SETTING_PROGRESSION }
    }};

    // Case and hyphens do not count, so "Self-Made" works too.
    Optional<ChallengeModeSettings> FindChallenge(std::string const& text)
    {
        std::string word;
        for (char const c : text)
            if (c != '-')
                word += char(std::tolower(static_cast<unsigned char>(c)));
        for (ChallengeWord const& entry : WORDS)
            if (entry.word == word)
                return entry.setting;
        return std::nullopt;
    }

    // The character a command acts on, or nullptr after telling the GM why not.
    Player* FindPlayer(ChatHandler* handler, Optional<PlayerIdentifier> target)
    {
        if (!sChallengeModes->enabled())
        {
            handler->SendErrorMessage("Challenges are off on this server.");
            return nullptr;
        }
        if (!target)
            target = PlayerIdentifier::FromTargetOrSelf(handler);
        if (!target)
        {
            handler->SendErrorMessage("Select the character, or put its name at the end.");
            return nullptr;
        }
        Player* player = target->GetConnectedPlayer();
        if (!player || !player->IsInWorld() || player->IsBeingTeleported())
        {
            handler->SendErrorMessage("{} is not online, or is on a loading screen.", target->GetName());
            return nullptr;
        }
        return player;
    }

    // Reads both arguments of the commands that change something.
    Player* Parse(ChatHandler* handler, char const* command, Optional<std::string> const& text, Optional<PlayerIdentifier> const& target, ChallengeModeSettings& setting)
    {
        Optional<ChallengeModeSettings> const found = text ? FindChallenge(*text) : std::nullopt;
        if (!found)
        {
            handler->SendErrorMessage("Usage: .challenge {} <challenge> [name]. Challenges: hardcore, selfmade, threadbare, longroad, wayfarer, exiled, and progression.", command);
            return nullptr;
        }
        setting = *found;
        return FindPlayer(handler, target);
    }

    void Report(ChatHandler* handler, Player* player, std::string const& what)
    {
        std::string const by = handler->GetSession() ? handler->GetSession()->GetPlayerName() : "the console";
        LOG_INFO("module", "mod-challenge-modes: GM command by {}: {} (guid {}): {}", by, player->GetName(), player->GetGUID().GetCounter(), what);
        handler->SendSysMessage(player->GetName() + ": " + what);
    }

    void ClearBit(Player* player, uint8 index, ChallengeModeSettings setting)
    {
        uint32 const mask = player->GetPlayerSetting(SETTING_SOURCE, index).value;
        if (mask & (1u << setting))
            player->UpdatePlayerSetting(SETTING_SOURCE, index, mask & ~(1u << setting));
    }
}

class ChallengeModes_Commands : public CommandScript
{
public:
    ChallengeModes_Commands() : CommandScript("ChallengeModes_Commands") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable challengeTable =
        {
            { "list", HandleList, SEC_GAMEMASTER, Console::Yes },
            { "add", HandleAdd, SEC_GAMEMASTER, Console::Yes },
            { "remove", HandleRemove, SEC_GAMEMASTER, Console::Yes },
            { "complete", HandleComplete, SEC_GAMEMASTER, Console::Yes },
            { "reset", HandleReset, SEC_GAMEMASTER, Console::Yes }
        };
        static ChatCommandTable commandTable =
        {
            { "challenge", challengeTable }
        };
        return commandTable;
    }

    static bool HandleList(ChatHandler* handler, Optional<PlayerIdentifier> target)
    {
        Player* player = FindPlayer(handler, target);
        if (!player)
            return false;

        std::string active, finished, paid;
        auto add = [](std::string& list, std::string const& name) { list += (list.empty() ? "" : ", ") + name; };
        for (ChallengeWord const& entry : WORDS)
        {
            std::string const& name = sChallengeModes->getDisplayName(entry.setting);
            if (sChallengeModes->challengeEnabledForPlayer(entry.setting, player))
                add(active, name);
            if (sChallengeModes->isCompleted(player, entry.setting))
                add(finished, name);
            if (sChallengeModes->rewardsPaid(player, entry.setting))
                add(paid, name);
        }
        handler->SendSysMessage(player->GetName() + ", level " + std::to_string(player->GetLevel()) + (sChallengeModes->isFallen(player) ? ", Oathfallen" : ""));
        handler->SendSysMessage("Active: " + (active.empty() ? "none" : active));
        handler->SendSysMessage("Finished: " + (finished.empty() ? "none" : finished));
        handler->SendSysMessage("Active with rewards already paid: " + (paid.empty() ? "none" : paid));
        return true;
    }

    // Every rule of taking a challenge but the level holds (group, guild, combinations).
    static bool HandleAdd(ChatHandler* handler, Optional<std::string> challenge, Optional<PlayerIdentifier> target)
    {
        ChallengeModeSettings setting;
        Player* player = Parse(handler, "add", challenge, target, setting);
        if (!player)
            return false;
        std::string const name = sChallengeModes->getDisplayName(setting);
        if (sChallengeModes->challengeEnabledForPlayer(setting, player))
        {
            handler->SendErrorMessage("{} is already on {}.", player->GetName(), name);
            return false;
        }
        if (sChallengeModes->isCompleted(player, setting))
        {
            handler->SendErrorMessage("{} has finished {}. Use .challenge reset first.", player->GetName(), name);
            return false;
        }
        std::string reason;
        if (!sChallengeModes->takeChallenge(player, setting, &reason, true))
        {
            handler->SendErrorMessage("{}: {}", player->GetName(), reason);
            return false;
        }
        Report(handler, player, name + " is on.");
        uint32 const disableLevel = sChallengeModes->getDisableLevel(setting);
        if (disableLevel && player->GetLevel() >= disableLevel && !sChallengeModes->isHeldByProgression(player))
            handler->SendSysMessage("It is past this challenge's last level, so the next login finishes it and pays its rewards.");
        return true;
    }

    // Off, as if it had never been taken. Rewards that were already paid stay.
    static bool HandleRemove(ChatHandler* handler, Optional<std::string> challenge, Optional<PlayerIdentifier> target)
    {
        ChallengeModeSettings setting;
        Player* player = Parse(handler, "remove", challenge, target, setting);
        if (!player)
            return false;
        std::string const name = sChallengeModes->getDisplayName(setting);
        if (!CheckActive(handler, player, setting, name))
            return false;

        sChallengeModes->setRewardsPaid(player, setting, false);
#ifdef TOFU_HAS_INDIVIDUAL_PROGRESSION
        if (setting == SETTING_PROGRESSION)
            sIndividualProgression->SetProgressionMode(player, false);
        else
#endif
            player->UpdatePlayerSetting(SETTING_SOURCE, setting, 0);
        sChallengeModes->updateStatusBuff(player);
        ChatHandler(player->GetSession()).SendSysMessage("A GM took " + name + " off this character.");
        Report(handler, player, name + " is off, with no rewards and not finished.");
        if (setting == SETTING_PROGRESSION && player->GetLevel() >= 80 && sChallengeModes->hasRestrictingChallenge(player))
            handler->SendSysMessage("Progression held its other challenges past level 80. They finish now, or at the next login.");
        return true;
    }

    // Pays what is still owed, whatever the level, and ends the challenge, also one that Progression holds.
    static bool HandleComplete(ChatHandler* handler, Optional<std::string> challenge, Optional<PlayerIdentifier> target)
    {
        ChallengeModeSettings setting;
        Player* player = Parse(handler, "complete", challenge, target, setting);
        if (!player)
            return false;
        if (!CheckNotProgression(handler, setting, "Progression ends with its last stage: .ip set 18"))
            return false;
        std::string const name = sChallengeModes->getDisplayName(setting);
        if (!CheckActive(handler, player, setting, name))
            return false;
        // The core gives no achievement in GM mode, so its title and letter would be lost.
        if (player->IsGameMaster())
        {
            handler->SendErrorMessage("{} is in GM mode, which blocks achievements. Use .gm off on it first.", player->GetName());
            return false;
        }

        bool const paid = sChallengeModes->rewardsPaid(player, setting);
        if (uint8 const last = sChallengeModes->lastRewardLevel(setting); last && !paid)
            for (uint32 level = std::min<uint32>(player->GetLevel() + 1, last); level <= last; ++level)
                sChallengeModes->grantLevelRewards(player, setting, uint8(level));
        sChallengeModes->endChallenge(player, setting);
        sChallengeModes->updateStatusBuff(player);
        ChatHandler(player->GetSession()).SendSysMessage("Challenge complete: " + name + ". Its restrictions are lifted.");
        Report(handler, player, name + (paid ? " is finished. Its rewards were already paid, so nothing was paid again." : " is finished, and its rewards are paid."));
        if (ChallengeDefinition const* def = sChallengeModes->getDefinition(setting))
            for (auto const& [level, ids] : def->achievementRewards)
                for (uint32 const id : ids)
                    if (!player->HasAchieved(id))
                        handler->SendSysMessage("Achievement " + std::to_string(id) + " was not given: the account or another module blocks it.");
        return true;
    }

    // Forgets that the challenge was finished or paid. It stays on or off as it is, and what was paid stays.
    static bool HandleReset(ChatHandler* handler, Optional<std::string> challenge, Optional<PlayerIdentifier> target)
    {
        ChallengeModeSettings setting;
        Player* player = Parse(handler, "reset", challenge, target, setting);
        if (!player)
            return false;
        if (!CheckNotProgression(handler, setting, "Progression goes back to its start with .ip set 0"))
            return false;
        std::string const name = sChallengeModes->getDisplayName(setting);
        if (!sChallengeModes->isCompleted(player, setting) && !sChallengeModes->rewardsPaid(player, setting))
        {
            handler->SendErrorMessage("{} has neither finished {} nor been paid for it.", player->GetName(), name);
            return false;
        }
        ClearBit(player, SETTING_COMPLETED, setting);
        ClearBit(player, SETTING_REWARDS_PAID, setting);
        sChallengeModes->updateStatusBuff(player);
        Report(handler, player, name + " no longer counts as finished or paid. What it paid stays.");
        if (!sChallengeModes->challengeEnabledForPlayer(setting, player))
            handler->SendSysMessage("Turn it on again with .challenge add.");
        return true;
    }

private:
    static bool CheckNotProgression(ChatHandler* handler, ChallengeModeSettings setting, char const* instead)
    {
        if (setting != SETTING_PROGRESSION)
            return true;
        handler->SendErrorMessage("{}", instead);
        return false;
    }

    // A dead Hardcore character keeps everything as it is until its pardon: without Hardcore its death mark would stay behind and strike when Hardcore is taken again.
    static bool CheckActive(ChatHandler* handler, Player* player, ChallengeModeSettings setting, std::string const& name)
    {
        if (!sChallengeModes->challengeEnabledForPlayer(setting, player))
        {
            handler->SendErrorMessage("{} is not on {}.", player->GetName(), name);
            return false;
        }
        if (sChallengeModes->isFallen(player))
        {
            handler->SendErrorMessage("{} is Oathfallen. Use .hardcore pardon first.", player->GetName());
            return false;
        }
        return true;
    }
};

void AddSC_mod_challenge_modes_commands()
{
    new ChallengeModes_Commands();
}
