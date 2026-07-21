# blAIne-compAInion

`mod-compainion` provides the first, deliberately small milestone of
blAIne-compAInion for AzerothCore WotLK 3.3.5a.

Milestone 0.1 lets each character summon one harmless humanoid follower. The
follower records its owner, follows that owner, rejects duplicates, can be
dismissed, and is removed on death, logout, or a map-changing teleport. It is
a temporary summon and is never persisted across a worldserver restart.

## Configuration

```ini
CompAInion.Enable = 1
```

Configuration reloads affect subsequent summon commands. Disabling the module
does not sweep existing followers because resolving world objects globally
from the configuration-reload context would be unsafe in the threaded map
implementation. Existing followers remain harmless and are removed by normal
dismiss, death, logout, teleport, or owner-validation cleanup.

## Commands

- `.cs` summons the character's follower.
- `.cd` dismisses the character's follower.
- `.compainion` displays concise usage help.
- `.compainion summon` summons the character's follower.
- `.compainion dismiss` dismisses the character's follower.

The short and long forms use the same summon and dismiss handlers. All commands
are available to ordinary in-world players and are unavailable from the server
console.

## Database

The module provisionally reserves world creature entry `900000` and uses the
3.3.5a client display ID `6074`. The SQL is insert-only: if entry `900000` is
already occupied, it leaves the existing row untouched. Verify that entry
against the live realm database before installing the module.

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

None of those systems are implemented in milestone 0.1.
