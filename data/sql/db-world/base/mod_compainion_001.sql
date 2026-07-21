-- blAIne-compAInion milestone 0.1
--
-- This installation is deliberately insert-only. If entry 900000 or one of
-- the command names is already occupied, the unrelated row is left unchanged.
-- Verify entry availability against the live realm before applying this file.

SET @COMPANION_ENTRY := 900000;
SET @COMPANION_NAME := 'blAIne-compAInion';
SET @COMPANION_SCRIPT := 'npc_compainion_follower';

INSERT INTO `creature_template`
    (`entry`, `name`, `subname`, `minlevel`, `maxlevel`, `exp`, `faction`, `npcflag`,
     `speed_walk`, `speed_run`, `rank`, `DamageModifier`, `BaseAttackTime`,
     `RangeAttackTime`, `unit_class`, `unit_flags`, `unit_flags2`, `dynamicflags`,
     `family`, `type`, `type_flags`, `AIName`, `MovementType`, `HealthModifier`,
     `ManaModifier`, `ArmorModifier`, `ExperienceModifier`, `RegenHealth`,
     `flags_extra`, `ScriptName`, `VerifiedBuild`)
SELECT
    @COMPANION_ENTRY, @COMPANION_NAME, 'Follower', 1, 1, 0, 35, 0,
    1, 1.14286, 0, 1, 2000, 2000, 1, 131074, 2048, 0,
    0, 7, 0, '', 0, 1, 1, 1, 0, 1, 0, @COMPANION_SCRIPT, 12340
WHERE NOT EXISTS
    (SELECT 1 FROM `creature_template` WHERE `entry` = @COMPANION_ENTRY);

INSERT INTO `creature_template_model`
    (`CreatureID`, `Idx`, `CreatureDisplayID`, `DisplayScale`, `Probability`, `VerifiedBuild`)
SELECT @COMPANION_ENTRY, 0, 6074, 1, 1, 12340
WHERE EXISTS
    (SELECT 1 FROM `creature_template`
     WHERE `entry` = @COMPANION_ENTRY
       AND `name` = @COMPANION_NAME
       AND `ScriptName` = @COMPANION_SCRIPT)
  AND NOT EXISTS
    (SELECT 1 FROM `creature_template_model`
     WHERE `CreatureID` = @COMPANION_ENTRY AND `Idx` = 0);

INSERT INTO `command` (`name`, `security`, `help`)
SELECT 'compainion', 0,
       'Syntax: .compainion\nDisplays the available blAIne-compAInion commands.'
WHERE NOT EXISTS (SELECT 1 FROM `command` WHERE `name` = 'compainion');

INSERT INTO `command` (`name`, `security`, `help`)
SELECT 'compainion summon', 0,
       'Syntax: .compainion summon\nSummons your blAIne-compAInion follower.'
WHERE NOT EXISTS (SELECT 1 FROM `command` WHERE `name` = 'compainion summon');

INSERT INTO `command` (`name`, `security`, `help`)
SELECT 'compainion dismiss', 0,
       'Syntax: .compainion dismiss\nDismisses your blAIne-compAInion follower.'
WHERE NOT EXISTS (SELECT 1 FROM `command` WHERE `name` = 'compainion dismiss');
