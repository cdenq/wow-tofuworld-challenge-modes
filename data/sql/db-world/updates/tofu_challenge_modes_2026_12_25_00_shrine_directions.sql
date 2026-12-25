-- mod-challenge-modes, Tofu Worldview fork: what the Shrine of Challenge says. The shrine only gives directions; challenges are taken in the Journal.
-- IDs:      npc_text 900245 (registry/ids.tsv of the internal repo)
-- Check:    SELECT ID, LEFT(text0_0, 40) FROM acore_world.npc_text WHERE ID = 900245; -- expected 1 row
-- Re-runnable: yes

DELETE FROM `npc_text` WHERE `ID` = 900245;
INSERT INTO `npc_text` (`ID`, `text0_0`, `text0_1`, `BroadcastTextID0`, `lang0`, `Probability0`, `VerifiedBuild`) VALUES
(900245, 'The stone hums under your palm, and letters burn slowly to the surface.$B$BSo you would make the road harder. Good. But stone keeps no oaths, $n. Your Journal does.$B$BPress Y to open it, then turn to Challenges, or to Progression to walk the ages from the beginning. Read the terms before you swear. No oath is ever unsworn.$B$BChoose before you reach level 2. Death knights may choose until level 55.', '', 0, 0, 1, 0);
