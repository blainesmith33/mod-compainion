# blAIne-compAInion

`mod-compainion` provides the milestone 0.3A server-side identity, profile, and
stance foundation for one active companion per player on AzerothCore WotLK
3.3.5a.

## Persistent model

Per-character companion state is stored in the characters database table
`mod_compainion_companion`. Each row has its own stable `companion_id`, owner
character GUID, roster slot, role, combat profile, loadout, stance, and
creation/update timestamps.

Milestone 0.3A enforces one row per owner and roster slot zero. The independent
identity and slot mean a later roster migration can remove the temporary
owner-uniqueness constraint without moving these fields onto the character or
replacing companion IDs. Character deletion removes the module-owned row in
the same character-database transaction.

The safe default is role `dps`, profile `basic-melee`, loadout
`basic-melee-default`, and stance `defensive`. Missing records are created when
a player first summons or queries companion state. Unsupported profile data is
repaired to this implemented baseline.

## Architecture

Role classifies a companion as Tank, Healer, or DPS. A combat profile owns the
class-style behavior and delivery model. A loadout owns equipment displays,
future spells/resources, and tuning. Stance controls target policy. The
temporary summoned creature is only the current runtime instance of the
persistent record.

Only `basic-melee` is implemented in 0.3A. It is a melee-physical DPS profile.
The profile interface, rather than the stance engine, owns chase and melee
execution so later ranged-physical, ranged-caster, and hybrid DPS profiles do
not inherit melee behavior.

## Stances

- Passive never acquires or assists automatically. A valid
  `.compainion attack` order is the only combat entry.
- Defensive is the default. It assists only a valid target already in direct
  combat with the owner and never selects a replacement independently.
- Aggressive may acquire the nearest eligible hostile inside the configured
  radius while the companion remains inside its owner leash. It excludes
  neutral, friendly, dead, illegal, inaccessible, invisible, out-of-phase,
  out-of-line-of-sight, evading, crowd-controlled, and unrelated-player-tapped
  targets.

All stances return to follow when their current target is no longer valid.
`.compainion follow` clears combat, threat, chase, and target intent
immediately. It suppresses Defensive and Aggressive reacquisition for
`CompAInion.RecallSuppressionMs`; a later explicit attack command intentionally
overrides the suppression.

## Commands

- `.cs` / `.compainion summon`
- `.cd` / `.compainion dismiss`
- `.compainion stance`
- `.compainion stance passive`
- `.compainion stance defensive`
- `.compainion stance aggressive`
- `.compainion attack`
- `.compainion follow`
- `.compainion role`
- `.compainion profile`

The role and profile commands report the foundation state only. They do not
claim unimplemented Tank, Healer, ranged, caster, or class-kit behavior.

## Configuration

```ini
CompAInion.Enable = 1
CompAInion.CombatCheckInterval = 250
CompAInion.MaxAssistDistance = 60
CompAInion.AggressiveAcquisitionRadius = 15
CompAInion.OwnerLeashDistance = 40
CompAInion.RecallSuppressionMs = 5000
CompAInion.HealthPercent = 50
CompAInion.ArmorPercent = 50
CompAInion.DamagePercent = 20
CompAInion.DiagnosticLogging = 0
```

Values are cached at configuration load/reload and clamped to the documented
ranges. Diagnostics are disabled by default and, when enabled, emit only
decision and combat state transitions rather than periodic heartbeat logging.

## Runtime and lifecycle

The follower remains a manual-despawn temporary summon. The module registry
allows only one live instance per owner and rejects duplicate summons. The
follower is player-controlled, keeps `UNIT_FLAG_NON_ATTACKABLE`, removes
runtime pacification only after successful owner binding, and cannot call
nearby creatures for assistance.

Dismissal, companion death, owner death, logout/disconnect cleanup, and
teleport remove the runtime creature and registry entry but preserve the
persistent record. Server restart therefore preserves identity and stance but
does not automatically resummon a companion.

## Database installation

World creature entry `900000` and script `npc_compainion_follower` remain owned
by the module's world migration. The identity table is installed through the
module updater from `data/sql/db-characters`; do not patch a live characters
database independently of that updater.

## Current limitations

Milestone 0.3A still provides one companion, one `basic-melee` DPS profile, and
one empty baseline loadout. It does not provide a party, multiple roster
entries, role switching, Tank or Healer behavior, class ability kits,
spell/resource systems, inventory, appearance selection, addon UI, or LLM
integration.
