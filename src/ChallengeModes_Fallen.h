#ifndef AZEROTHCORE_CHALLENGEMODES_FALLEN_H
#define AZEROTHCORE_CHALLENGEMODES_FALLEN_H

#include "Define.h"

class Player;

// The fallen state: what a Hardcore character becomes when it dies. The state itself is ChallengeModes::isFallen (Hardcore on, HARDCORE_DEAD set); everything it does is in ChallengeModes_Fallen.cpp.
namespace TofuFallen
{
    constexpr uint32 SPELL_OATHFALLEN = 900083; // spell_dbc and the client's Spell.dbc

    // Marks a dying Hardcore character as fallen for good and has it saved within a second. Safe on map threads, and to call again.
    void Fall(Player* player);

    // Whether a GM has pardoned the character and its next login still has to give everything back.
    bool PardonPending(Player* player);
}

#endif
