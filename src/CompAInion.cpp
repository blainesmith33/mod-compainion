/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

#include "AllCreatureScript.h"
#include "CellImpl.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Log.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "PassiveAI.h"
#include "PetDefines.h"
#include "Player.h"
#include "PlayerScript.h"
#include "ScriptMgr.h"
#include "TemporarySummon.h"
#include "WorldScript.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>

namespace
{
constexpr uint32 COMPANION_ENTRY = 900000;
constexpr char COMPANION_AI_NAME[] = "npc_compainion_follower";
constexpr char COMPANION_TABLE[] = "mod_compainion_companion";
constexpr char PRODUCT_NAME[] = "blAIne-compAInion";
constexpr char DEFAULT_PROFILE[] = "basic-melee";
constexpr char DEFAULT_LOADOUT[] = "basic-melee-default";

enum class CompanionRole : uint8
{
    Tank,
    Healer,
    Dps
};

enum class CompanionStance : uint8
{
    Passive,
    Defensive,
    Aggressive
};

enum class CombatDelivery : uint8
{
    MeleePhysical,
    RangedPhysical,
    RangedCaster,
    Hybrid
};

enum class CompanionResourceModel : uint8
{
    None,
    Rage,
    Mana,
    Energy
};

enum class TargetIntent : uint8
{
    None,
    Commanded,
    DefensiveAssist,
    AggressiveAcquire
};

enum CompAInionAIData : uint32
{
    DATA_STANCE = 1,
    DATA_COMMAND_SUCCEEDED = 2
};

enum CompAInionAIActions : int32
{
    ACTION_ATTACK_SELECTED = 1,
    ACTION_FOLLOW = 2
};

struct CompanionRecord
{
    uint64 CompanionId = 0;
    uint32 OwnerGuid = 0;
    uint8 RosterSlot = 0;
    CompanionRole Role = CompanionRole::Dps;
    std::string Profile = DEFAULT_PROFILE;
    std::string Loadout = DEFAULT_LOADOUT;
    CompanionStance Stance = CompanionStance::Defensive;
};

struct CompanionLoadoutDefinition
{
    char const* Id;
    uint32 MainHandDisplay;
    uint32 OffHandDisplay;
    uint32 RangedDisplay;
    std::array<uint32, 4> Spells;
    CompanionResourceModel Resource;
    char const* TuningId;
};

class CompanionCombatProfile
{
public:
    virtual ~CompanionCombatProfile() = default;
    virtual char const* GetId() const = 0;
    virtual CompanionRole GetRole() const = 0;
    virtual CombatDelivery GetDelivery() const = 0;
    virtual CompanionLoadoutDefinition const& GetLoadout() const = 0;
    virtual void BeginCombat(Creature& companion, Unit& target) const = 0;
    virtual void ExecuteCombat(UnitAI& ai) const = 0;
};

class BasicMeleeProfile final : public CompanionCombatProfile
{
public:
    char const* GetId() const override { return DEFAULT_PROFILE; }
    CompanionRole GetRole() const override { return CompanionRole::Dps; }
    CombatDelivery GetDelivery() const override { return CombatDelivery::MeleePhysical; }

    CompanionLoadoutDefinition const& GetLoadout() const override
    {
        static CompanionLoadoutDefinition const loadout =
        {
            DEFAULT_LOADOUT,
            0,
            0,
            0,
            { 0, 0, 0, 0 },
            CompanionResourceModel::None,
            "basic-melee-baseline"
        };
        return loadout;
    }

    void BeginCombat(Creature& companion, Unit& target) const override
    {
        companion.GetMotionMaster()->Clear(false);
        companion.GetMotionMaster()->MoveChase(&target);
    }

    void ExecuteCombat(UnitAI& ai) const override
    {
        ai.DoMeleeAttackIfReady();
    }
};

BasicMeleeProfile const BASIC_MELEE_PROFILE;

char const* RoleName(CompanionRole role)
{
    switch (role)
    {
        case CompanionRole::Tank:
            return "tank";
        case CompanionRole::Healer:
            return "healer";
        case CompanionRole::Dps:
            return "dps";
    }

    return "dps";
}

char const* StanceName(CompanionStance stance)
{
    switch (stance)
    {
        case CompanionStance::Passive:
            return "passive";
        case CompanionStance::Defensive:
            return "defensive";
        case CompanionStance::Aggressive:
            return "aggressive";
    }

    return "defensive";
}

char const* IntentName(TargetIntent intent)
{
    switch (intent)
    {
        case TargetIntent::None:
            return "none";
        case TargetIntent::Commanded:
            return "commanded";
        case TargetIntent::DefensiveAssist:
            return "defensive-assist";
        case TargetIntent::AggressiveAcquire:
            return "aggressive-acquire";
    }

    return "none";
}

std::string Lowercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char character) { return char(std::tolower(character)); });
    return value;
}

bool ParseStance(std::string const& value, CompanionStance& stance)
{
    std::string normalized = Lowercase(value);
    if (normalized == "passive")
        stance = CompanionStance::Passive;
    else if (normalized == "defensive")
        stance = CompanionStance::Defensive;
    else if (normalized == "aggressive")
        stance = CompanionStance::Aggressive;
    else
        return false;

    return true;
}

bool ParseRole(std::string const& value, CompanionRole& role)
{
    std::string normalized = Lowercase(value);
    if (normalized == "tank")
        role = CompanionRole::Tank;
    else if (normalized == "healer")
        role = CompanionRole::Healer;
    else if (normalized == "dps")
        role = CompanionRole::Dps;
    else
        return false;

    return true;
}

enum class CompAInionSummonResult
{
    Success,
    Disabled,
    InvalidPlayer,
    Duplicate,
    PersistenceUnavailable,
    TemplateUnavailable
};

enum class CompAInionDismissResult
{
    Dismissed,
    InvalidPlayer,
    NoFollower
};

enum class CompAInionOrderResult
{
    Success,
    InvalidPlayer,
    NoFollower,
    NoSelectedTarget,
    InvalidTarget,
    Rejected
};

struct CompAInionConfig
{
    bool Enabled = true;
    uint32 CombatCheckInterval = 250;
    float MaxAssistDistance = 60.0f;
    float AggressiveAcquisitionRadius = 15.0f;
    float OwnerLeashDistance = 40.0f;
    uint32 RecallSuppressionMs = 5000;
    uint32 HealthPercent = 50;
    uint32 ArmorPercent = 50;
    uint32 DamagePercent = 20;
    bool DiagnosticLogging = false;
};

class CompAInionMgr
{
public:
    static CompAInionMgr& Instance()
    {
        static CompAInionMgr instance;
        return instance;
    }

    void LoadConfig()
    {
        CompAInionConfig config;
        config.Enabled = sConfigMgr->GetOption<bool>("CompAInion.Enable", true);
        config.CombatCheckInterval = std::clamp(
            sConfigMgr->GetOption<uint32>("CompAInion.CombatCheckInterval", 250), 100u, 2000u);
        config.MaxAssistDistance = std::clamp(
            sConfigMgr->GetOption<float>("CompAInion.MaxAssistDistance", 60.0f), 5.0f, 100.0f);
        config.AggressiveAcquisitionRadius = std::clamp(
            sConfigMgr->GetOption<float>("CompAInion.AggressiveAcquisitionRadius", 15.0f),
            5.0f, 40.0f);
        config.OwnerLeashDistance = std::clamp(
            sConfigMgr->GetOption<float>("CompAInion.OwnerLeashDistance", 40.0f), 10.0f, 100.0f);
        config.RecallSuppressionMs = std::clamp(
            sConfigMgr->GetOption<uint32>("CompAInion.RecallSuppressionMs", 5000), 500u, 30000u);
        config.HealthPercent = GetClampedPercent("CompAInion.HealthPercent", 50);
        config.ArmorPercent = GetClampedPercent("CompAInion.ArmorPercent", 50);
        config.DamagePercent = GetClampedPercent("CompAInion.DamagePercent", 20);
        config.DiagnosticLogging =
            sConfigMgr->GetOption<bool>("CompAInion.DiagnosticLogging", false);

        std::lock_guard<std::mutex> lock(_mutex);
        _config = config;
    }

    CompAInionConfig GetConfig() const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _config;
    }

    CompanionCombatProfile const* GetProfile(std::string const& profileId) const
    {
        return profileId == DEFAULT_PROFILE ? &BASIC_MELEE_PROFILE : nullptr;
    }

    bool LoadOrCreateRecord(Player const& owner, CompanionRecord& record)
    {
        uint32 ownerGuid = owner.GetGUID().GetCounter();
        QueryResult result = CharacterDatabase.Query(
            "SELECT `companion_id`, `owner_guid`, `roster_slot`, `role`, `combat_profile`, "
            "`loadout`, `stance` FROM `{}` WHERE `owner_guid` = {} LIMIT 1",
            COMPANION_TABLE, ownerGuid);

        if (!result)
        {
            CharacterDatabase.DirectExecute(
                "INSERT IGNORE INTO `{}` "
                "(`owner_guid`, `roster_slot`, `role`, `combat_profile`, `loadout`, `stance`) "
                "VALUES ({}, 0, 'dps', '{}', '{}', 'defensive')",
                COMPANION_TABLE, ownerGuid, DEFAULT_PROFILE, DEFAULT_LOADOUT);
            result = CharacterDatabase.Query(
                "SELECT `companion_id`, `owner_guid`, `roster_slot`, `role`, `combat_profile`, "
                "`loadout`, `stance` FROM `{}` WHERE `owner_guid` = {} LIMIT 1",
                COMPANION_TABLE, ownerGuid);
        }

        if (!result)
        {
            LOG_ERROR("module",
                "CompAInion could not load or create a persistent record for character {}.",
                ownerGuid);
            return false;
        }

        Field* fields = result->Fetch();
        record.CompanionId = fields[0].Get<uint64>();
        record.OwnerGuid = fields[1].Get<uint32>();
        record.RosterSlot = fields[2].Get<uint8>();
        bool roleParsed = ParseRole(fields[3].Get<std::string>(), record.Role);
        record.Profile = fields[4].Get<std::string>();
        record.Loadout = fields[5].Get<std::string>();
        CompanionStance parsedStance;
        bool stanceValid = ParseStance(fields[6].Get<std::string>(), parsedStance);
        if (stanceValid)
            record.Stance = parsedStance;

        bool profileValid = GetProfile(record.Profile) != nullptr;
        bool roleValid = roleParsed && record.Role == CompanionRole::Dps;
        bool loadoutValid = record.Loadout == DEFAULT_LOADOUT;
        if (!profileValid || !roleValid || !loadoutValid || !stanceValid)
        {
            record.Role = CompanionRole::Dps;
            record.Profile = DEFAULT_PROFILE;
            record.Loadout = DEFAULT_LOADOUT;
            if (!stanceValid)
                record.Stance = CompanionStance::Defensive;
            CharacterDatabase.DirectExecute(
                "UPDATE `{}` SET `role` = 'dps', `combat_profile` = '{}', `loadout` = '{}', "
                "`stance` = '{}' WHERE `companion_id` = {}",
                COMPANION_TABLE, DEFAULT_PROFILE, DEFAULT_LOADOUT, StanceName(record.Stance),
                record.CompanionId);
            LOG_WARN("module",
                "CompAInion repaired unsupported profile data for persistent companion {}.",
                record.CompanionId);
        }

        return record.OwnerGuid == ownerGuid;
    }

    bool SetStance(Player& owner, CompanionStance stance, CompanionRecord& record)
    {
        if (!LoadOrCreateRecord(owner, record))
            return false;

        CharacterDatabase.DirectExecute(
            "UPDATE `{}` SET `stance` = '{}' WHERE `companion_id` = {} AND `owner_guid` = {}",
            COMPANION_TABLE, StanceName(stance), record.CompanionId, record.OwnerGuid);
        record.Stance = stance;

        if (Creature* follower = ResolveFollower(owner))
        {
            UpdateActiveRecord(owner.GetGUID(), record);
            follower->AI()->SetData(DATA_STANCE, uint32(stance));
        }

        return true;
    }

    CompAInionSummonResult Summon(Player* player)
    {
        CompAInionConfig config = GetConfig();
        if (!config.Enabled)
            return CompAInionSummonResult::Disabled;
        if (!IsUsablePlayer(player) || !player->IsAlive())
            return CompAInionSummonResult::InvalidPlayer;
        if (ResolveFollower(*player))
            return CompAInionSummonResult::Duplicate;

        CompanionRecord record;
        if (!LoadOrCreateRecord(*player, record))
            return CompAInionSummonResult::PersistenceUnavailable;

        {
            std::lock_guard<std::mutex> lock(_mutex);
            _pending[player->GetGUID()] = record;
        }

        Position spawnPosition =
            player->GetFirstCollisionPosition(PET_FOLLOW_DIST, MINI_PET_SUMMON_ANGLE);
        TempSummon* follower = player->SummonCreature(
            COMPANION_ENTRY, spawnPosition, TEMPSUMMON_MANUAL_DESPAWN, 0, 0, nullptr, false);

        if (!follower)
        {
            ClearPending(player->GetGUID());
            return CompAInionSummonResult::TemplateUnavailable;
        }

        if (follower->GetScriptName() != COMPANION_AI_NAME)
        {
            Forget(player->GetGUID(), follower->GetGUID());
            follower->UnSummon();
            return CompAInionSummonResult::TemplateUnavailable;
        }

        return CompAInionSummonResult::Success;
    }

    CompAInionDismissResult Dismiss(Player* player)
    {
        if (!IsUsablePlayer(player))
            return CompAInionDismissResult::InvalidPlayer;

        ObjectGuid followerGuid = TakeFollowerGuid(player->GetGUID());
        if (!followerGuid)
            return CompAInionDismissResult::NoFollower;

        Creature* follower = ObjectAccessor::GetCreature(*player, followerGuid);
        if (!IsOwnedFollower(follower, player->GetGUID()))
            return CompAInionDismissResult::NoFollower;

        follower->AI()->DoAction(ACTION_FOLLOW);
        follower->ToTempSummon()->UnSummon();
        return CompAInionDismissResult::Dismissed;
    }

    CompAInionOrderResult OrderAttack(Player* player)
    {
        if (!IsUsablePlayer(player) || !player->IsAlive())
            return CompAInionOrderResult::InvalidPlayer;

        Creature* follower = ResolveFollower(*player);
        if (!follower)
            return CompAInionOrderResult::NoFollower;

        Unit* target = player->GetSelectedUnit();
        if (!target)
            return CompAInionOrderResult::NoSelectedTarget;
        if (!target->IsAlive() || !target->IsInWorld() ||
            player->FindMap() != target->FindMap() || !player->InSamePhase(target) ||
            !player->IsValidAttackTarget(target))
            return CompAInionOrderResult::InvalidTarget;

        follower->AI()->SetGUID(target->GetGUID());
        follower->AI()->DoAction(ACTION_ATTACK_SELECTED);
        return follower->AI()->GetData(DATA_COMMAND_SUCCEEDED)
            ? CompAInionOrderResult::Success
            : CompAInionOrderResult::Rejected;
    }

    CompAInionOrderResult OrderFollow(Player* player)
    {
        if (!IsUsablePlayer(player))
            return CompAInionOrderResult::InvalidPlayer;

        Creature* follower = ResolveFollower(*player);
        if (!follower)
            return CompAInionOrderResult::NoFollower;

        follower->AI()->DoAction(ACTION_FOLLOW);
        return CompAInionOrderResult::Success;
    }

    bool BindFollower(Creature& follower, Player& owner, CompanionRecord& record)
    {
        if (!IsUsablePlayer(&owner) || !owner.IsAlive() || !follower.IsInWorld() ||
            follower.FindMap() != owner.FindMap())
            return false;

        TempSummon* summon = follower.ToTempSummon();
        if (!summon || summon->GetSummonerGUID() != owner.GetGUID())
            return false;

        if (!TakePending(owner.GetGUID(), record) && !LoadOrCreateRecord(owner, record))
            return false;
        if (!Record(owner.GetGUID(), follower.GetGUID(), record))
            return false;

        follower.SetOwnerGUID(owner.GetGUID());
        follower.SetUnitFlag(UNIT_FLAG_PLAYER_CONTROLLED);
        follower.SetFaction(owner.GetFaction());
        follower.SetReactState(REACT_PASSIVE);
        follower.SetImmuneToAll(false);
        follower.RemoveUnitFlag(UNIT_FLAG_PACIFIED);
        follower.SetNoCallForHelp(true);
        follower.SetNoCallAssistance(true);
        ApplyScaling(follower, owner, true, false);
        ApplyLoadout(follower, record);
        follower.GetMotionMaster()->Clear(false);
        follower.GetMotionMaster()->MoveFollow(
            &owner, PET_FOLLOW_DIST, MINI_PET_FOLLOW_ANGLE, MOTION_SLOT_CONTROLLED);
        return true;
    }

    Player* GetValidOwner(Creature& follower)
    {
        TempSummon* summon = follower.ToTempSummon();
        if (!summon)
            return nullptr;

        Unit* ownerUnit = summon->GetSummonerUnit();
        Player* owner = ownerUnit ? ownerUnit->ToPlayer() : nullptr;
        if (!IsUsablePlayer(owner) || !owner->IsAlive() ||
            owner->FindMap() != follower.FindMap() ||
            summon->GetSummonerGUID() != owner->GetGUID() ||
            follower.GetOwnerGUID() != owner->GetGUID())
            return nullptr;

        return owner;
    }

    void UpdateFollowerScaling(Player* player)
    {
        if (!IsUsablePlayer(player))
            return;
        if (Creature* follower = ResolveFollower(*player))
            ApplyScaling(*follower, *player, false, true);
    }

    void ForgetOwner(ObjectGuid ownerGuid)
    {
        if (!ownerGuid)
            return;

        std::lock_guard<std::mutex> lock(_mutex);
        _followers.erase(ownerGuid);
        _pending.erase(ownerGuid);
    }

    void OnCreatureRemoved(Creature& creature)
    {
        if (creature.GetEntry() != COMPANION_ENTRY)
            return;
        if (TempSummon* summon = creature.ToTempSummon())
            Forget(summon->GetSummonerGUID(), creature.GetGUID());
    }

    void RemoveFollower(Creature& follower)
    {
        if (TempSummon* summon = follower.ToTempSummon())
        {
            Forget(summon->GetSummonerGUID(), follower.GetGUID());
            summon->UnSummon();
        }
    }

private:
    struct ActiveFollower
    {
        ObjectGuid FollowerGuid;
        CompanionRecord Record;
    };

    using FollowerRegistry = std::unordered_map<ObjectGuid, ActiveFollower>;
    using PendingRegistry = std::unordered_map<ObjectGuid, CompanionRecord>;

    static bool IsUsablePlayer(Player const* player)
    {
        return player && player->IsInWorld() && player->FindMap();
    }

    static bool IsOwnedFollower(Creature* creature, ObjectGuid ownerGuid)
    {
        if (!creature || creature->GetEntry() != COMPANION_ENTRY || !creature->IsInWorld())
            return false;

        TempSummon* summon = creature->ToTempSummon();
        return summon && summon->GetSummonerGUID() == ownerGuid;
    }

    static uint32 GetClampedPercent(char const* option, uint32 defaultValue)
    {
        return std::clamp(sConfigMgr->GetOption<uint32>(option, defaultValue), 1u, 100u);
    }

    void ApplyScaling(Creature& follower, Player const& owner, bool restoreHealth,
        bool showLevelChange) const
    {
        CompAInionConfig config = GetConfig();
        float previousHealthPct = follower.GetHealthPct();
        if (follower.GetLevel() != owner.GetLevel())
            follower.SetLevel(owner.GetLevel(), showLevelChange);

        uint32 scaledHealth = std::max<uint32>(
            1, uint32(float(owner.GetMaxHealth()) * float(config.HealthPercent) / 100.0f));
        follower.SetCreateHealth(scaledHealth);
        follower.SetStatFlatModifier(UNIT_MOD_HEALTH, BASE_VALUE, float(scaledHealth));
        follower.UpdateMaxHealth();
        follower.SetHealth(restoreHealth
                ? scaledHealth
                : std::clamp(
                    uint32(float(scaledHealth) * previousHealthPct / 100.0f), 1u, scaledHealth));

        float scaledArmor = float(owner.GetArmor()) * float(config.ArmorPercent) / 100.0f;
        follower.SetStatFlatModifier(UNIT_MOD_ARMOR, BASE_VALUE, scaledArmor);
        follower.UpdateArmor();

        float attackSpeed = std::max(1.0f, float(follower.GetAttackTime(BASE_ATTACK)) / 1000.0f);
        float scaledMinDamage = std::max(
            1.0f, owner.GetFloatValue(UNIT_FIELD_MINDAMAGE) *
                float(config.DamagePercent) / 100.0f);
        float scaledMaxDamage = std::max(
            scaledMinDamage, owner.GetFloatValue(UNIT_FIELD_MAXDAMAGE) *
                float(config.DamagePercent) / 100.0f);

        follower.SetStatFlatModifier(UNIT_MOD_ATTACK_POWER, BASE_VALUE, 0.0f);
        follower.SetBaseWeaponDamage(BASE_ATTACK, MINDAMAGE, scaledMinDamage / attackSpeed);
        follower.SetBaseWeaponDamage(BASE_ATTACK, MAXDAMAGE, scaledMaxDamage / attackSpeed);
        follower.UpdateAttackPowerAndDamage();
    }

    void ApplyLoadout(Creature& follower, CompanionRecord const& record) const
    {
        CompanionCombatProfile const* profile = GetProfile(record.Profile);
        if (!profile)
            return;

        CompanionLoadoutDefinition const& loadout = profile->GetLoadout();
        follower.SetVirtualItem(0, loadout.MainHandDisplay);
        follower.SetVirtualItem(1, loadout.OffHandDisplay);
        follower.SetVirtualItem(2, loadout.RangedDisplay);
    }

    Creature* ResolveFollower(Player& owner)
    {
        ObjectGuid followerGuid = GetFollowerGuid(owner.GetGUID());
        if (!followerGuid)
            return nullptr;

        Creature* follower = ObjectAccessor::GetCreature(owner, followerGuid);
        if (!IsOwnedFollower(follower, owner.GetGUID()) || !follower->IsAlive())
        {
            Forget(owner.GetGUID(), followerGuid);
            if (follower && follower->ToTempSummon())
                follower->ToTempSummon()->UnSummon();
            return nullptr;
        }

        return follower;
    }

    ObjectGuid GetFollowerGuid(ObjectGuid ownerGuid)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto const itr = _followers.find(ownerGuid);
        return itr == _followers.end() ? ObjectGuid::Empty : itr->second.FollowerGuid;
    }

    ObjectGuid TakeFollowerGuid(ObjectGuid ownerGuid)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto const itr = _followers.find(ownerGuid);
        if (itr == _followers.end())
            return ObjectGuid::Empty;

        ObjectGuid followerGuid = itr->second.FollowerGuid;
        _followers.erase(itr);
        return followerGuid;
    }

    bool TakePending(ObjectGuid ownerGuid, CompanionRecord& record)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto const itr = _pending.find(ownerGuid);
        if (itr == _pending.end())
            return false;

        record = itr->second;
        _pending.erase(itr);
        return true;
    }

    void ClearPending(ObjectGuid ownerGuid)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _pending.erase(ownerGuid);
    }

    bool Record(ObjectGuid ownerGuid, ObjectGuid followerGuid, CompanionRecord const& record)
    {
        if (!ownerGuid || !followerGuid)
            return false;

        std::lock_guard<std::mutex> lock(_mutex);
        auto const [itr, inserted] =
            _followers.emplace(ownerGuid, ActiveFollower{ followerGuid, record });
        return inserted || itr->second.FollowerGuid == followerGuid;
    }

    void UpdateActiveRecord(ObjectGuid ownerGuid, CompanionRecord const& record)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto itr = _followers.find(ownerGuid);
        if (itr != _followers.end())
            itr->second.Record = record;
    }

    void Forget(ObjectGuid ownerGuid, ObjectGuid followerGuid)
    {
        if (!ownerGuid || !followerGuid)
            return;

        std::lock_guard<std::mutex> lock(_mutex);
        auto const itr = _followers.find(ownerGuid);
        if (itr != _followers.end() && itr->second.FollowerGuid == followerGuid)
            _followers.erase(itr);
        _pending.erase(ownerGuid);
    }

    mutable std::mutex _mutex;
    CompAInionConfig _config;
    FollowerRegistry _followers;
    PendingRegistry _pending;
};

struct npc_compainion_follower : public NullCreatureAI
{
    explicit npc_compainion_follower(Creature* creature)
        : NullCreatureAI(creature), _profile(&BASIC_MELEE_PROFILE)
    {
    }

    void IsSummonedBy(WorldObject* summoner) override
    {
        Player* owner = summoner ? summoner->ToPlayer() : nullptr;
        if (!owner || !CompAInionMgr::Instance().BindFollower(*me, *owner, _record))
        {
            CompAInionMgr::Instance().RemoveFollower(*me);
            return;
        }

        _profile = CompAInionMgr::Instance().GetProfile(_record.Profile);
        if (!_profile)
        {
            CompAInionMgr::Instance().RemoveFollower(*me);
            return;
        }

        me->RemoveUnitFlag(UNIT_FLAG_PACIFIED);
        LogTransition("summoned", *owner, nullptr, "ready");
    }

    void JustDied(Unit* /*killer*/) override
    {
        CompAInionMgr::Instance().RemoveFollower(*me);
    }

    void KilledUnit(Unit* /*victim*/) override
    {
        if (Player* owner = CompAInionMgr::Instance().GetValidOwner(*me))
            Recall(*owner, false);
    }

    void SetGUID(ObjectGuid const& guid, int32 /*id*/) override
    {
        _commandTargetGuid = guid;
    }

    void SetData(uint32 id, uint32 value) override
    {
        if (id != DATA_STANCE || value > uint32(CompanionStance::Aggressive))
            return;

        _record.Stance = CompanionStance(value);
        if (_record.Stance == CompanionStance::Passive &&
            _intent != TargetIntent::Commanded)
            if (Player* owner = CompAInionMgr::Instance().GetValidOwner(*me))
                Recall(*owner, false);
    }

    uint32 GetData(uint32 id) const override
    {
        return id == DATA_COMMAND_SUCCEEDED && _commandSucceeded ? 1 : 0;
    }

    void DoAction(int32 action) override
    {
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        _commandSucceeded = false;
        if (!owner)
            return;

        if (action == ACTION_FOLLOW)
        {
            Recall(*owner, true);
            _commandSucceeded = true;
            return;
        }

        if (action != ACTION_ATTACK_SELECTED)
            return;

        Unit* target = ObjectAccessor::GetUnit(*me, _commandTargetGuid);
        _intent = TargetIntent::Commanded;
        _intentTargetGuid = _commandTargetGuid;
        _recallSuppressionRemaining = 0;
        std::string reason;
        if (!TryEngage(*owner, target, TargetIntent::Commanded, reason))
        {
            LogTransition("command-attack", *owner, target, reason);
            ClearIntent();
            Recall(*owner, false);
            return;
        }

        _commandSucceeded = true;
    }

    bool CanAIAttack(Unit const* target) const override
    {
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        if (!owner || !target || target->GetGUID() != _intentTargetGuid)
            return false;

        std::string reason;
        return IsEligibleTarget(*owner, target, _intent, reason);
    }

    void AttackStart(Unit* target) override
    {
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        std::string reason;
        bool eligible = owner && target && target->GetGUID() == _intentTargetGuid &&
            IsEligibleTarget(*owner, target, _intent, reason);
        bool canCreatureAttack = eligible && me->CanCreatureAttack(target);

        if (!owner || !eligible || !canCreatureAttack)
        {
            if (eligible)
                reason = "can-creature-attack-failed";
            if (owner)
                LogTransition("attack-start-rejected", *owner, target, reason);
            return;
        }

        if (me->GetVictim() != target)
            ClearCombat();

        me->SetNoCallAssistance(true);
        bool attackAccepted = me->Attack(target, true);
        if (!attackAccepted && me->GetVictim() != target)
        {
            LogTransition("attack-start-rejected", *owner, target, "unit-attack-failed");
            return;
        }

        me->SetAssistanceTimer(0);
        me->SetNoCallAssistance(true);
        _profile->BeginCombat(*me, *target);
        _state = CombatState::Fighting;
        LogTransition("attack-started", *owner, target, "victim-and-profile-movement-set");
    }

    void EnterEvadeMode(EvadeReason /*why*/) override
    {
        if (Player* owner = CompAInionMgr::Instance().GetValidOwner(*me))
            Recall(*owner, true);
        else
            CompAInionMgr::Instance().RemoveFollower(*me);
    }

    void UpdateAI(uint32 diff) override
    {
        if (_recallSuppressionRemaining > diff)
            _recallSuppressionRemaining -= diff;
        else
            _recallSuppressionRemaining = 0;

        if (_combatCheckTimer > diff)
        {
            _combatCheckTimer -= diff;
            ExecuteProfile();
            return;
        }

        CompAInionConfig config = CompAInionMgr::Instance().GetConfig();
        _combatCheckTimer = config.CombatCheckInterval;
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        if (!owner)
        {
            CompAInionMgr::Instance().RemoveFollower(*me);
            return;
        }

        if (me->GetFaction() != owner->GetFaction())
            me->SetFaction(owner->GetFaction());
        me->RemoveUnitFlag(UNIT_FLAG_PACIFIED);

        Unit* target = SelectTarget(*owner);
        if (target)
        {
            std::string reason;
            if (TryEngage(*owner, target, _intent, reason))
            {
                ExecuteProfile();
                return;
            }
            LogTransition("decision-rejected", *owner, target, reason);
        }

        if (_state == CombatState::Fighting || me->GetVictim() || me->IsInCombat())
            Recall(*owner, false);
        else
            LogDecisionOnce(*owner, target, "no-eligible-target");
    }

private:
    enum class CombatState : uint8
    {
        Following,
        Fighting
    };

    static std::string GuidText(Unit const* unit)
    {
        return unit ? unit->GetGUID().ToString() : "none";
    }

    bool DiagnosticsEnabled() const
    {
        return CompAInionMgr::Instance().GetConfig().DiagnosticLogging;
    }

    Unit* SelectTarget(Player& owner)
    {
        if (_intent == TargetIntent::Commanded && _intentTargetGuid)
            return ObjectAccessor::GetUnit(*me, _intentTargetGuid);

        if (_recallSuppressionRemaining)
        {
            ClearIntent();
            return nullptr;
        }

        if (_record.Stance == CompanionStance::Passive)
        {
            ClearIntent();
            return nullptr;
        }

        if (_record.Stance == CompanionStance::Defensive)
        {
            Unit* target = GetOwnerDirectTarget(owner);
            SetIntent(target ? TargetIntent::DefensiveAssist : TargetIntent::None, target);
            return target;
        }

        if (_intent == TargetIntent::AggressiveAcquire && me->GetVictim() &&
            me->GetVictim()->GetGUID() == _intentTargetGuid)
        {
            std::string reason;
            if (IsEligibleTarget(owner, me->GetVictim(), TargetIntent::AggressiveAcquire, reason))
                return me->GetVictim();
        }

        if (Unit* directTarget = GetOwnerDirectTarget(owner))
        {
            SetIntent(TargetIntent::DefensiveAssist, directTarget);
            return directTarget;
        }

        Unit* target = FindAggressiveTarget(owner);
        SetIntent(target ? TargetIntent::AggressiveAcquire : TargetIntent::None, target);
        return target;
    }

    Unit* GetOwnerDirectTarget(Player& owner) const
    {
        if (!owner.IsInCombat())
            return nullptr;

        if (Unit* selectedTarget = owner.GetSelectedUnit())
            if (owner.IsInCombatWith(selectedTarget))
                return selectedTarget;

        Unit* victim = owner.GetVictim();
        return victim && owner.IsInCombatWith(victim) ? victim : nullptr;
    }

    Unit* FindAggressiveTarget(Player& owner)
    {
        CompAInionConfig config = CompAInionMgr::Instance().GetConfig();
        if (!me->IsWithinDistInMap(&owner, config.OwnerLeashDistance))
            return nullptr;

        std::list<Unit*> candidates;
        Acore::AnyUnfriendlyUnitInObjectRangeCheck check(me, &owner,
            config.AggressiveAcquisitionRadius);
        Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> searcher(
            me, candidates, check);
        Cell::VisitObjects(me, searcher, config.AggressiveAcquisitionRadius);
        candidates.sort([this](Unit const* left, Unit const* right)
        {
            return me->GetDistance(left) < me->GetDistance(right);
        });

        for (Unit* candidate : candidates)
        {
            std::string reason;
            if (IsEligibleTarget(owner, candidate, TargetIntent::AggressiveAcquire, reason))
                return candidate;
        }

        return nullptr;
    }

    bool IsEligibleTarget(Player const& owner, Unit const* target, TargetIntent intent,
        std::string& reason) const
    {
        if (!target)
            return Reject(reason, "target-missing");
        if (target == me || target == &owner)
            return Reject(reason, "self-or-owner-target");
        if (!target->IsAlive())
            return Reject(reason, "target-dead");
        if (!target->IsInWorld())
            return Reject(reason, "target-not-in-world");
        if (owner.FindMap() != target->FindMap() || me->FindMap() != target->FindMap())
            return Reject(reason, "map-mismatch");
        if (!owner.InSamePhase(target) || !me->InSamePhase(target))
            return Reject(reason, "phase-mismatch");
        if (!owner.IsValidAttackTarget(target))
            return Reject(reason, "owner-legal-attack-failed");
        if (!me->IsValidAttackTarget(target))
            return Reject(reason, "companion-legal-attack-failed");
        if (!owner.CanSeeOrDetect(target) || !me->CanSeeOrDetect(target))
            return Reject(reason, "visibility-failed");
        if (!owner.IsWithinLOSInMap(target) || !me->IsWithinLOSInMap(target))
            return Reject(reason, "line-of-sight-failed");
        if (!target->isInAccessiblePlaceFor(me))
            return Reject(reason, "target-inaccessible");

        CompAInionConfig config = CompAInionMgr::Instance().GetConfig();
        float targetDistance = intent == TargetIntent::AggressiveAcquire
            ? config.AggressiveAcquisitionRadius
            : config.MaxAssistDistance;
        if (!owner.IsWithinDistInMap(target, targetDistance) ||
            !me->IsWithinDistInMap(target, targetDistance))
            return Reject(reason, "target-distance-failed");
        if (!me->IsWithinDistInMap(&owner, config.OwnerLeashDistance))
            return Reject(reason, "owner-leash-exceeded");

        if (intent == TargetIntent::DefensiveAssist &&
            (!owner.IsInCombat() || !owner.IsInCombatWith(target)))
            return Reject(reason, "owner-not-directly-engaged");

        if (intent == TargetIntent::AggressiveAcquire)
        {
            if (owner.GetReactionTo(target) > REP_HOSTILE &&
                target->GetReactionTo(&owner) > REP_HOSTILE)
                return Reject(reason, "target-not-hostile");
            if (target->IsCrowdControlled() || target->HasUnitState(UNIT_STATE_ROOT) ||
                target->HasBreakableByDamageCrowdControlAura())
                return Reject(reason, "target-crowd-controlled");
            if (Creature const* creature = target->ToCreature())
            {
                if (creature->IsEvadingAttacks())
                    return Reject(reason, "target-evading");
                if (creature->hasLootRecipient() && !creature->isTappedBy(&owner))
                    return Reject(reason, "target-claimed-by-other-player");
            }
        }

        reason = "eligible";
        return true;
    }

    static bool Reject(std::string& reason, char const* value)
    {
        reason = value;
        return false;
    }

    bool TryEngage(Player& owner, Unit* target, TargetIntent intent, std::string& reason)
    {
        if (!IsEligibleTarget(owner, target, intent, reason))
            return false;

        if (me->GetVictim() != target)
        {
            AttackStart(target);
            if (me->GetVictim() != target)
            {
                reason = "attack-start-did-not-set-victim";
                return false;
            }
        }

        LogDecisionOnce(owner, target, "engaged");
        return true;
    }

    void ExecuteProfile()
    {
        if (_state != CombatState::Fighting || !_profile)
            return;

        Unit* victim = me->GetVictim();
        if (!victim || !victim->IsAlive())
            return;

        _profile->ExecuteCombat(*this);
        if (!_executionLogged)
        {
            if (Player* owner = CompAInionMgr::Instance().GetValidOwner(*me))
                LogTransition("profile-execution", *owner, victim, _profile->GetId());
            _executionLogged = true;
        }
    }

    void SetIntent(TargetIntent intent, Unit const* target)
    {
        ObjectGuid targetGuid = target ? target->GetGUID() : ObjectGuid::Empty;
        if (_intent != intent || _intentTargetGuid != targetGuid)
            _executionLogged = false;
        _intent = intent;
        _intentTargetGuid = targetGuid;
    }

    void ClearIntent()
    {
        _intent = TargetIntent::None;
        _intentTargetGuid.Clear();
        _commandTargetGuid.Clear();
        _executionLogged = false;
    }

    void ClearCombat()
    {
        me->CombatStop(true);
        me->GetThreatMgr().RemoveMeFromThreatLists();
        me->GetThreatMgr().ClearAllThreat();
        me->SetNoCallAssistance(true);
        me->GetMotionMaster()->Clear(false);
        _state = CombatState::Following;
    }

    void Recall(Player& owner, bool suppressReacquisition)
    {
        ClearCombat();
        ClearIntent();
        if (suppressReacquisition)
            _recallSuppressionRemaining =
                CompAInionMgr::Instance().GetConfig().RecallSuppressionMs;
        me->GetMotionMaster()->MoveFollow(
            &owner, PET_FOLLOW_DIST, MINI_PET_FOLLOW_ANGLE, MOTION_SLOT_CONTROLLED);
        LogTransition("following", owner, nullptr,
            suppressReacquisition ? "reacquisition-suppressed" : "recalled");
    }

    void LogDecisionOnce(Player const& owner, Unit const* target, char const* reason)
    {
        if (!DiagnosticsEnabled())
            return;

        std::string signature = std::string(StanceName(_record.Stance)) + "|" +
            IntentName(_intent) + "|" + GuidText(target) + "|" + reason;
        if (signature == _lastDiagnosticSignature)
            return;

        _lastDiagnosticSignature = std::move(signature);
        LogTransition("decision", owner, target, reason);
    }

    void LogTransition(char const* event, Player const& owner, Unit const* target,
        std::string const& result)
    {
        if (!DiagnosticsEnabled())
            return;

        LOG_INFO("module",
            "[CompAInionDiag] event={} companion={} persistentId={} owner={} stance={} "
            "profile={} intent={} target={} ownerCombat={} victim={} react={} flags={} "
            "pacified={} motion={} result={}",
            event, me->GetGUID().ToString(), _record.CompanionId, owner.GetGUID().ToString(),
            StanceName(_record.Stance), _record.Profile, IntentName(_intent), GuidText(target),
            owner.IsInCombat() ? "yes" : "no", GuidText(me->GetVictim()),
            uint32(me->GetReactState()), uint32(me->GetUnitFlags()),
            me->HasUnitFlag(UNIT_FLAG_PACIFIED) ? "yes" : "no",
            uint32(me->GetMotionMaster()->GetCurrentMovementGeneratorType()), result);
    }

    CompanionRecord _record;
    CompanionCombatProfile const* _profile;
    CombatState _state = CombatState::Following;
    TargetIntent _intent = TargetIntent::None;
    ObjectGuid _intentTargetGuid;
    ObjectGuid _commandTargetGuid;
    uint32 _combatCheckTimer = 0;
    uint32 _recallSuppressionRemaining = 0;
    bool _commandSucceeded = false;
    bool _executionLogged = false;
    std::string _lastDiagnosticSignature;
};

class CompAInionWorldScript : public WorldScript
{
public:
    CompAInionWorldScript() : WorldScript("CompAInionWorldScript") { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        CompAInionMgr::Instance().LoadConfig();
    }
};

class CompAInionCreatureLifecycleScript : public AllCreatureScript
{
public:
    CompAInionCreatureLifecycleScript() : AllCreatureScript("CompAInionCreatureLifecycleScript") { }

    void OnCreatureRemoveWorld(Creature* creature) override
    {
        if (creature)
            CompAInionMgr::Instance().OnCreatureRemoved(*creature);
    }
};

class CompAInionPlayerScript : public PlayerScript
{
public:
    CompAInionPlayerScript() : PlayerScript("CompAInionPlayerScript") { }

    void OnPlayerBeforeTempSummonInitStats(Player* player, TempSummon* summon,
        uint32& /*duration*/) override
    {
        if (!player || !summon || summon->GetEntry() != COMPANION_ENTRY ||
            summon->GetSummonerGUID() != player->GetGUID() ||
            summon->GetScriptName() != COMPANION_AI_NAME)
            return;

        summon->SetLevel(player->GetLevel(), false);
    }

    void OnPlayerJustDied(Player* player) override
    {
        CompAInionMgr::Instance().Dismiss(player);
    }

    void OnPlayerLevelChanged(Player* player, uint8 /*oldLevel*/) override
    {
        CompAInionMgr::Instance().UpdateFollowerScaling(player);
    }

    void OnPlayerBeforeLogout(Player* player) override
    {
        CompAInionMgr::Instance().Dismiss(player);
    }

    void OnPlayerLogout(Player* player) override
    {
        if (player)
            CompAInionMgr::Instance().ForgetOwner(player->GetGUID());
    }

    bool OnPlayerBeforeTeleport(Player* player, uint32 /*mapId*/, float /*x*/, float /*y*/,
        float /*z*/, float /*orientation*/, uint32 /*options*/, Unit* /*target*/) override
    {
        CompAInionMgr::Instance().Dismiss(player);
        return true;
    }

    void OnPlayerDeleteFromDB(CharacterDatabaseTransaction transaction, uint32 guid) override
    {
        transaction->Append("DELETE FROM `{}` WHERE `owner_guid` = {}", COMPANION_TABLE, guid);
    }
};

class CompAInionCommandScript : public CommandScript
{
public:
    CompAInionCommandScript() : CommandScript("CompAInionCommandScript") { }

    Acore::ChatCommands::ChatCommandTable GetCommands() const override
    {
        using namespace Acore::ChatCommands;

        static ChatCommandTable compainionCommands =
        {
            { "",        HandleHelpCommand,    SEC_PLAYER, Console::No },
            { "summon",  HandleSummonCommand,  SEC_PLAYER, Console::No },
            { "dismiss", HandleDismissCommand, SEC_PLAYER, Console::No },
            { "stance",  HandleStanceCommand,  SEC_PLAYER, Console::No },
            { "attack",  HandleAttackCommand,  SEC_PLAYER, Console::No },
            { "follow",  HandleFollowCommand,  SEC_PLAYER, Console::No },
            { "role",    HandleRoleCommand,    SEC_PLAYER, Console::No },
            { "profile", HandleProfileCommand, SEC_PLAYER, Console::No }
        };

        static ChatCommandTable commandTable =
        {
            { "compainion", compainionCommands },
            { "cs", HandleSummonCommand, SEC_PLAYER, Console::No },
            { "cd", HandleDismissCommand, SEC_PLAYER, Console::No }
        };

        return commandTable;
    }

    static bool HandleHelpCommand(ChatHandler* handler)
    {
        if (!GetUsablePlayer(handler))
            return false;

        handler->PSendSysMessage("{} commands:", PRODUCT_NAME);
        handler->SendSysMessage("  .compainion summon");
        handler->SendSysMessage("  .compainion dismiss");
        handler->SendSysMessage("  .compainion stance [passive|defensive|aggressive]");
        handler->SendSysMessage("  .compainion attack - Attack your selected valid target.");
        handler->SendSysMessage("  .compainion follow - Recall and temporarily suppress reacquisition.");
        handler->SendSysMessage("  .compainion role");
        handler->SendSysMessage("  .compainion profile");
        return true;
    }

    static bool HandleSummonCommand(ChatHandler* handler)
    {
        Player* player = GetUsablePlayer(handler);
        if (!player)
            return false;

        switch (CompAInionMgr::Instance().Summon(player))
        {
            case CompAInionSummonResult::Success:
                handler->PSendSysMessage("{} is now following you.", PRODUCT_NAME);
                return true;
            case CompAInionSummonResult::Disabled:
                handler->PSendSysMessage("{} is currently disabled.", PRODUCT_NAME);
                return true;
            case CompAInionSummonResult::Duplicate:
                handler->PSendSysMessage("{} is already following you.", PRODUCT_NAME);
                return true;
            case CompAInionSummonResult::PersistenceUnavailable:
                handler->PSendSysMessage(
                    "{} could not load its persistent character record.", PRODUCT_NAME);
                return true;
            case CompAInionSummonResult::TemplateUnavailable:
                handler->PSendSysMessage(
                    "{} is unavailable because its creature template is not installed correctly.",
                    PRODUCT_NAME);
                return true;
            case CompAInionSummonResult::InvalidPlayer:
                return false;
        }

        return false;
    }

    static bool HandleDismissCommand(ChatHandler* handler)
    {
        Player* player = GetUsablePlayer(handler);
        if (!player)
            return false;

        switch (CompAInionMgr::Instance().Dismiss(player))
        {
            case CompAInionDismissResult::Dismissed:
                handler->PSendSysMessage("{} has been dismissed.", PRODUCT_NAME);
                return true;
            case CompAInionDismissResult::NoFollower:
                handler->PSendSysMessage("You do not have an active {} follower.", PRODUCT_NAME);
                return true;
            case CompAInionDismissResult::InvalidPlayer:
                return false;
        }

        return false;
    }

    static bool HandleStanceCommand(ChatHandler* handler, Optional<std::string> argument)
    {
        Player* player = GetUsablePlayer(handler);
        if (!player)
            return false;

        CompanionRecord record;
        if (!argument)
        {
            if (!CompAInionMgr::Instance().LoadOrCreateRecord(*player, record))
            {
                handler->SendSysMessage("The persistent companion record is unavailable.");
                return true;
            }

            handler->PSendSysMessage("CompAInion stance: {}.", StanceName(record.Stance));
            return true;
        }

        CompanionStance stance;
        if (!ParseStance(*argument, stance))
        {
            handler->PSendSysMessage(
                "Unknown stance '{}'. Use passive, defensive, or aggressive.", *argument);
            return true;
        }

        if (!CompAInionMgr::Instance().SetStance(*player, stance, record))
        {
            handler->SendSysMessage("The persistent companion record could not be updated.");
            return true;
        }

        handler->PSendSysMessage("CompAInion stance set to {}.", StanceName(stance));
        return true;
    }

    static bool HandleAttackCommand(ChatHandler* handler)
    {
        Player* player = GetUsablePlayer(handler);
        if (!player)
            return false;

        switch (CompAInionMgr::Instance().OrderAttack(player))
        {
            case CompAInionOrderResult::Success:
                handler->SendSysMessage("CompAInion is attacking your selected target.");
                return true;
            case CompAInionOrderResult::NoFollower:
                handler->SendSysMessage("Summon your CompAInion before issuing an attack order.");
                return true;
            case CompAInionOrderResult::NoSelectedTarget:
                handler->SendSysMessage("Select a hostile target first.");
                return true;
            case CompAInionOrderResult::InvalidTarget:
                handler->SendSysMessage("That selection is not a valid hostile target.");
                return true;
            case CompAInionOrderResult::Rejected:
                handler->SendSysMessage(
                    "CompAInion cannot reach or legally attack that target from here.");
                return true;
            case CompAInionOrderResult::InvalidPlayer:
                return false;
        }

        return false;
    }

    static bool HandleFollowCommand(ChatHandler* handler)
    {
        Player* player = GetUsablePlayer(handler);
        if (!player)
            return false;

        switch (CompAInionMgr::Instance().OrderFollow(player))
        {
            case CompAInionOrderResult::Success:
                handler->SendSysMessage(
                    "CompAInion recalled; automatic reacquisition is temporarily suppressed.");
                return true;
            case CompAInionOrderResult::NoFollower:
                handler->SendSysMessage("You do not have an active CompAInion follower.");
                return true;
            case CompAInionOrderResult::InvalidPlayer:
                return false;
            default:
                return false;
        }
    }

    static bool HandleRoleCommand(ChatHandler* handler)
    {
        Player* player = GetUsablePlayer(handler);
        if (!player)
            return false;

        CompanionRecord record;
        if (!CompAInionMgr::Instance().LoadOrCreateRecord(*player, record))
        {
            handler->SendSysMessage("The persistent companion record is unavailable.");
            return true;
        }

        handler->PSendSysMessage(
            "CompAInion role: {}. Milestone 0.3A implements only the DPS basic-melee profile.",
            RoleName(record.Role));
        return true;
    }

    static bool HandleProfileCommand(ChatHandler* handler)
    {
        Player* player = GetUsablePlayer(handler);
        if (!player)
            return false;

        CompanionRecord record;
        if (!CompAInionMgr::Instance().LoadOrCreateRecord(*player, record))
        {
            handler->SendSysMessage("The persistent companion record is unavailable.");
            return true;
        }

        handler->PSendSysMessage(
            "CompAInion profile: {} (role {}, loadout {}).",
            record.Profile, RoleName(record.Role), record.Loadout);
        return true;
    }

private:
    static Player* GetUsablePlayer(ChatHandler* handler)
    {
        Player* player = handler ? handler->GetPlayer() : nullptr;
        return player && player->IsInWorld() && player->FindMap() ? player : nullptr;
    }
};
}

void AddCompAInionScripts()
{
    RegisterCreatureAI(npc_compainion_follower);
    new CompAInionWorldScript();
    new CompAInionCreatureLifecycleScript();
    new CompAInionPlayerScript();
    new CompAInionCommandScript();
}
