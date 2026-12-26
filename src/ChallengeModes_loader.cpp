/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

// From SC
void AddSC_mod_challenge_modes();
void AddSC_mod_challenge_modes_hardcore_flight();
void AddSC_mod_challenge_modes_fallen();
void AddSC_mod_challenge_modes_commands();

// Add all
// cf. the naming convention https://github.com/azerothcore/azerothcore-wotlk/blob/master/doc/changelog/master.md#how-to-upgrade-4
// additionally replace all '-' in the module folder name with '_' here
void Addmod_challenge_modesScripts()
{
    AddSC_mod_challenge_modes();
    AddSC_mod_challenge_modes_hardcore_flight();
    AddSC_mod_challenge_modes_fallen();
    AddSC_mod_challenge_modes_commands();
}
