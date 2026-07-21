-- blAIne-compAInion milestone 0.1 command aliases
--
-- Insert-only command metadata. Existing command rows are never replaced or
-- modified, so an unexpected collision remains owned by its original source.

INSERT INTO `command` (`name`, `security`, `help`)
SELECT 'cs', 0,
       'Syntax: .cs\nSummons your blAIne-compAInion follower.'
WHERE NOT EXISTS (SELECT 1 FROM `command` WHERE `name` = 'cs');

INSERT INTO `command` (`name`, `security`, `help`)
SELECT 'cd', 0,
       'Syntax: .cd\nDismisses your blAIne-compAInion follower.'
WHERE NOT EXISTS (SELECT 1 FROM `command` WHERE `name` = 'cd');
