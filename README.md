# blAIne-compAInion

`mod-compainion` provides the first two deliberately small milestones of
blAIne-compAInion for AzerothCore WotLK 3.3.5a.

Milestone 0.2 keeps the milestone 0.1 summon, follow, duplicate-rejection, and
dismiss behavior, and adds a conservative server-authoritative melee assist
loop. The companion attacks only a valid target already in direct combat with
its owner. It never selects a target independently, never retaliates on its
own, and returns to following when the owner changes or loses the target,
combat ends, the target becomes illegal or inaccessible, or the target dies.

The follower is removed on owner death, companion death, logout, disconnect
cleanup, or any teleport. It is a temporary summon and is never persisted
across a worldserver restart.

## Configuration

```ini
CompAInion.Enable = 1
CompAInion.CombatCheckInterval = 250
CompAInion.MaxAssistDistance = 60
CompAInion.HealthPercent = 50
CompAInion.ArmorPercent = 50
CompAInion.DamagePercent = 20
```

The combat interval and assist distance are read while the follower is active.
Scaling percentages are sampled when the follower is summoned and when its
owner gains a level. Configuration values are clamped to the ranges documented
in `mod_compainion.conf.dist`.

Disabling the module affects subsequent summon commands. It does not sweep
existing followers because resolving world objects globally from the
configuration-reload context would be unsafe in the threaded map
implementation. Existing followers remain owner-bound and are removed by
normal dismiss, death, logout, teleport, or owner-validation cleanup.

## Commands

- `.cs` summons the character's follower.
- `.cd` dismisses the character's follower.
- `.compainion` displays concise usage help.
- `.compainion summon` summons the character's follower.
- `.compainion dismiss` dismisses the character's follower.

The short and long forms use the same summon and dismiss handlers. All commands
are available to ordinary in-world players and are unavailable from the server
console.

## Combat behavior

The companion considers the owner's selected unit first, then the owner's
active victim. A target is eligible only when it is alive, hostile and legally
attackable, visible, in line of sight, accessible to AzerothCore creature
movement, on the same map and phase, within the configured assist distance, and
already has a direct combat reference with the owner.

The companion uses only basic melee swings. It cannot call nearby creatures
for assistance. Its level matches its owner, while health, armor, and melee
damage use conservative configurable percentages of the owner's current
values. Scaling is intended for baseline testing, not final balance.

## Database

The module provisionally reserves world creature entry `900000` and uses the
3.3.5a client display ID `6074`. The SQL is insert-only: if entry `900000` is
already occupied, it leaves the existing row untouched. Verify that entry
against the live realm database before installing the module.

Milestone 0.2 requires no database migration. The template remains pacified and
non-attackable by default; those flags are removed only after the runtime
summon is successfully bound to its owner.

## Current limitations

Milestone 0.2 has no role selection, abilities, spellcasting, equipment,
inventory, persistence, addon interface, race/class selection, or LLM
integration. The companion does not search for alternate enemies and does not
continue fighting a target after the owner leaves direct combat with it.

## Intended progression

Later milestones may add, in order:

1. Persistent companion identity
2. Tank, healer, and DPS behavior profiles
3. Race, class, gender, and appearance selection
4. In-game blAIne-compAInion addon
5. Structured game-state observation
6. Grounded walkthrough and leveling guidance
7. External local reasoning service
8. Goal planning and adaptive XP-per-hour coaching
9. Optional GlueXML integration

None of those systems are implemented in milestone 0.2.
