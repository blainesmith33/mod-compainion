CREATE TABLE IF NOT EXISTS `mod_compainion_companion` (
  `companion_id` bigint unsigned NOT NULL AUTO_INCREMENT,
  `owner_guid` int unsigned NOT NULL,
  `roster_slot` tinyint unsigned NOT NULL DEFAULT '0',
  `role` varchar(16) NOT NULL DEFAULT 'dps',
  `combat_profile` varchar(64) NOT NULL DEFAULT 'basic-melee',
  `loadout` varchar(64) NOT NULL DEFAULT 'basic-melee-default',
  `stance` varchar(16) NOT NULL DEFAULT 'defensive',
  `created_at` timestamp NOT NULL DEFAULT CURRENT_TIMESTAMP,
  `updated_at` timestamp NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`companion_id`),
  UNIQUE KEY `uq_mod_compainion_owner` (`owner_guid`),
  UNIQUE KEY `uq_mod_compainion_owner_slot` (`owner_guid`, `roster_slot`),
  KEY `idx_mod_compainion_roster` (`owner_guid`, `roster_slot`, `companion_id`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci;
