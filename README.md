# AzerothCore Challenge Modes
Challenge Modes Module for AzerothCore

This module adds the following challenge modes:

- **Hardcore** - Players who die are permanently ghosts and can never be revived.
- **Semi-Hardcore** - Players who die lose all worn equipment and carried gold.
- **Self-Made** (`SelfCrafted`) - Players can only wear equipment that they have crafted.
- **Threadbare** (`ItemQualityLevel`) - Players can only wear equipment up to a set quality (green), and with Progression also blue gear of an expansion from its level cap on.
- **The Long Road** (`OneRate`) - The personal XP rate stays at x1 (needs the Tofu fork of mod-individual-xp).
- **Slow XP Gain** - Players receive 0.5x the normal amount of XP.
- **Very Slow XP Gain** - Players receive 0.25x the normal amount of XP.
- **Wayfarer** (`QuestXpOnly`) - Players receive XP only from quests and exploration, and take no instant flights.
- **Exiled** (`Exiled`) - Players cannot enter GM Island.
- **Iron Man Mode** - Enforces the [Iron Man Ruleset](https://wowchallenges.com/challangeinfo/iron-man/)

Challenges are taken in the Journal (mod-forever-journal, Tofu fork), which calls `ChallengeModes::takeChallenge`; the Shrine of Challenge near the graveyard of each starting area says so.
Challenges can only be enabled on characters at level 1 (or level 55 for Death Knights).

Multiple challenges can be activated on a single character as long as they do not conflict, such as Hardcore and Semi-Hardcore.

Rewards for reaching level thresholds for each challenge can be added using the Config file, and can include:
- Items
- Titles
- Talent Points
- Increased XP Rate

Please note that this module uses Player Settings to store enabled challenges, so please ensure EnablePlayerSettings is set to 1 in your worldserver.conf.

## Hardcore flight warning (Tofu Worldview)

With mod-fly-in-old-world, a few spots in Eastern Kingdoms and Kalimdor (mostly around dungeon entrances) report an area that does not allow flying, and the core dismounts a flyer in mid-air when it crosses into one. `src/ChallengeModes_HardcoreFlight.cpp` warns Hardcore characters before that happens: a look-ahead check along the facing shows a center-screen notice with the Dalaran no-fly sound, and a chat reminder appears on takeoff (`Hardcore.FlightWarning.Enable`). With `Hardcore.FlightWarning.SafetyNet = 1` it casts Dalaran's Parachute (45472) just before the dismount so the character floats down; `Hardcore.FlightWarning.SafetyNet.Everyone = 1` extends the parachute to every character flying in the old world, GMs included. All keys are in `conf/challenge_modes.conf.dist` and are off by default.
