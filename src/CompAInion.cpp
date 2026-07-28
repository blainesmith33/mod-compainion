/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

#include "AllCreatureScript.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "PassiveAI.h"
#include "PetDefines.h"
#include "Player.h"
#include "PlayerScript.h"
#include "ScriptMgr.h"
#include "TemporarySummon.h"
#include <algorithm>
#include <mutex>
#include <unordered_map>

namespace
{
constexpr uint32 COMPANION_ENTRY = 900000;
constexpr char COMPANION_AI_NAME[] = "npc_compainion_follower";
constexpr char PRODUCT_NAME[] = "blAIne-compAInion";

enum class CompAInionSummonResult
{
    Success,
    Disabled,
    InvalidPlayer,
    Duplicate,
    TemplateUnavailable
};

enum class CompAInionDismissResult
{
    Dismissed,
    InvalidPlayer,
    NoFollower
};

class CompAInionMgr
{
public:
    static CompAInionMgr& Instance()
    {
        static CompAInionMgr instance;
        return instance;
    }

    bool IsEnabled() const
    {
        return sConfigMgr->GetOption<bool>("CompAInion.Enable", true);
    }

    uint32 GetCombatCheckInterval() const
    {
        return std::clamp(
            sConfigMgr->GetOption<uint32>("CompAInion.CombatCheckInterval", 250), 100u, 2000u);
    }

    float GetMaxAssistDistance() const
    {
        return std::clamp(
            sConfigMgr->GetOption<float>("CompAInion.MaxAssistDistance", 60.0f), 5.0f, 100.0f);
    }

    CompAInionSummonResult Summon(Player* player)
    {
        if (!IsEnabled())
            return CompAInionSummonResult::Disabled;

        if (!IsUsablePlayer(player) || !player->IsAlive())
            return CompAInionSummonResult::InvalidPlayer;

        if (ResolveFollower(*player))
            return CompAInionSummonResult::Duplicate;

        Position spawnPosition = player->GetFirstCollisionPosition(PET_FOLLOW_DIST, MINI_PET_SUMMON_ANGLE);
        TempSummon* follower = player->SummonCreature(
            COMPANION_ENTRY, spawnPosition, TEMPSUMMON_MANUAL_DESPAWN, 0, 0, nullptr, false);

        if (!follower)
            return CompAInionSummonResult::TemplateUnavailable;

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

        follower->ToTempSummon()->UnSummon();
        return CompAInionDismissResult::Dismissed;
    }

    bool BindFollower(Creature& follower, Player& owner)
    {
        if (!IsUsablePlayer(&owner) || !owner.IsAlive() || !follower.IsInWorld() ||
            follower.FindMap() != owner.FindMap())
            return false;

        TempSummon* summon = follower.ToTempSummon();
        if (!summon || summon->GetSummonerGUID() != owner.GetGUID())
            return false;

        if (!Record(owner.GetGUID(), follower.GetGUID()))
            return false;

        follower.SetOwnerGUID(owner.GetGUID());
        follower.SetFaction(owner.GetFaction());
        follower.SetReactState(REACT_PASSIVE);
        follower.SetImmuneToAll(false);
        follower.RemoveUnitFlag(UNIT_FLAG_NON_ATTACKABLE | UNIT_FLAG_PACIFIED);
        follower.SetNoCallForHelp(true);
        follower.SetNoCallAssistance(true);
        ApplyScaling(follower, owner, true);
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
        if (!IsUsablePlayer(owner) || !owner->IsAlive() || owner->FindMap() != follower.FindMap() ||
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
            ApplyScaling(*follower, *player, false);
    }

    void ForgetOwner(ObjectGuid ownerGuid)
    {
        if (!ownerGuid)
            return;

        std::lock_guard<std::mutex> lock(_mutex);
        _followers.erase(ownerGuid);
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
    using FollowerRegistry = std::unordered_map<ObjectGuid, ObjectGuid>;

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

    static void ApplyScaling(Creature& follower, Player const& owner, bool restoreHealth)
    {
        float previousHealthPct = follower.GetHealthPct();
        uint32 healthPercent = GetClampedPercent("CompAInion.HealthPercent", 50);
        uint32 armorPercent = GetClampedPercent("CompAInion.ArmorPercent", 50);
        uint32 damagePercent = GetClampedPercent("CompAInion.DamagePercent", 20);

        follower.SetLevel(owner.GetLevel());

        uint32 scaledHealth = std::max<uint32>(
            1, uint32(float(owner.GetMaxHealth()) * float(healthPercent) / 100.0f));
        follower.SetCreateHealth(scaledHealth);
        follower.SetStatFlatModifier(UNIT_MOD_HEALTH, BASE_VALUE, float(scaledHealth));
        follower.UpdateMaxHealth();
        follower.SetHealth(restoreHealth
                ? scaledHealth
                : std::clamp(
                    uint32(float(scaledHealth) * previousHealthPct / 100.0f), 1u, scaledHealth));

        float scaledArmor = float(owner.GetArmor()) * float(armorPercent) / 100.0f;
        follower.SetStatFlatModifier(UNIT_MOD_ARMOR, BASE_VALUE, scaledArmor);
        follower.UpdateArmor();

        float attackSpeed = std::max(1.0f, float(follower.GetAttackTime(BASE_ATTACK)) / 1000.0f);
        float scaledMinDamage = std::max(
            1.0f, owner.GetFloatValue(UNIT_FIELD_MINDAMAGE) * float(damagePercent) / 100.0f);
        float scaledMaxDamage = std::max(
            scaledMinDamage,
            owner.GetFloatValue(UNIT_FIELD_MAXDAMAGE) * float(damagePercent) / 100.0f);

        follower.SetStatFlatModifier(UNIT_MOD_ATTACK_POWER, BASE_VALUE, 0.0f);
        follower.SetBaseWeaponDamage(BASE_ATTACK, MINDAMAGE, scaledMinDamage / attackSpeed);
        follower.SetBaseWeaponDamage(BASE_ATTACK, MAXDAMAGE, scaledMaxDamage / attackSpeed);
        follower.UpdateAttackPowerAndDamage();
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
        return itr == _followers.end() ? ObjectGuid::Empty : itr->second;
    }

    ObjectGuid TakeFollowerGuid(ObjectGuid ownerGuid)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto const itr = _followers.find(ownerGuid);
        if (itr == _followers.end())
            return ObjectGuid::Empty;

        ObjectGuid followerGuid = itr->second;
        _followers.erase(itr);
        return followerGuid;
    }

    bool Record(ObjectGuid ownerGuid, ObjectGuid followerGuid)
    {
        if (!ownerGuid || !followerGuid)
            return false;

        std::lock_guard<std::mutex> lock(_mutex);
        auto const [itr, inserted] = _followers.emplace(ownerGuid, followerGuid);
        return inserted || itr->second == followerGuid;
    }

    void Forget(ObjectGuid ownerGuid, ObjectGuid followerGuid)
    {
        if (!ownerGuid || !followerGuid)
            return;

        std::lock_guard<std::mutex> lock(_mutex);
        auto const itr = _followers.find(ownerGuid);
        if (itr != _followers.end() && itr->second == followerGuid)
            _followers.erase(itr);
    }

    std::mutex _mutex;
    FollowerRegistry _followers;
};

struct npc_compainion_follower : public NullCreatureAI
{
    explicit npc_compainion_follower(Creature* creature)
        : NullCreatureAI(creature), _state(CombatState::Following), _combatCheckTimer(0)
    {
    }

    void IsSummonedBy(WorldObject* summoner) override
    {
        Player* owner = summoner ? summoner->ToPlayer() : nullptr;
        if (!owner || !CompAInionMgr::Instance().BindFollower(*me, *owner))
        {
            CompAInionMgr::Instance().RemoveFollower(*me);
            return;
        }

        me->RemoveUnitFlag(UNIT_FLAG_PACIFIED);
    }

    void JustDied(Unit* /*killer*/) override
    {
        CompAInionMgr::Instance().RemoveFollower(*me);
    }

    void KilledUnit(Unit* /*victim*/) override
    {
        if (Player* owner = CompAInionMgr::Instance().GetValidOwner(*me))
            StopCombatAndFollow(*owner);
    }

    bool CanAIAttack(Unit const* target) const override
    {
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        return owner && IsOwnerCombatTarget(*owner, target);
    }

    void AttackStart(Unit* target) override
    {
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        if (!owner || !IsOwnerCombatTarget(*owner, target) || !me->CanCreatureAttack(target))
            return;

        if (me->GetVictim() != target)
            StopCombatAndFollow(*owner);

        me->SetNoCallAssistance(true);
        if (!me->Attack(target, true) && me->GetVictim() != target)
            return;

        me->SetAssistanceTimer(0);
        me->SetNoCallAssistance(true);
        me->GetMotionMaster()->Clear(false);
        me->GetMotionMaster()->MoveChase(target);
        _state = CombatState::Assisting;
    }

    void EnterEvadeMode(EvadeReason /*why*/) override
    {
        if (Player* owner = CompAInionMgr::Instance().GetValidOwner(*me))
            StopCombatAndFollow(*owner);
        else
            CompAInionMgr::Instance().RemoveFollower(*me);
    }

    void UpdateAI(uint32 diff) override
    {
        if (_combatCheckTimer > diff)
        {
            _combatCheckTimer -= diff;
            return;
        }

        _combatCheckTimer = CompAInionMgr::Instance().GetCombatCheckInterval();
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        if (!owner)
        {
            CompAInionMgr::Instance().RemoveFollower(*me);
            return;
        }

        if (me->GetFaction() != owner->GetFaction())
            me->SetFaction(owner->GetFaction());

        Unit* target = GetOwnerCombatTarget(*owner);
        if (target && IsOwnerCombatTarget(*owner, target) && me->CanCreatureAttack(target))
        {
            if (me->GetVictim() != target)
                AttackStart(target);

            if (me->GetVictim() == target)
                DoMeleeAttackIfReady();
            return;
        }

        if (_state == CombatState::Assisting || me->GetVictim() || me->IsInCombat())
            StopCombatAndFollow(*owner);
    }

private:
    enum class CombatState
    {
        Following,
        Assisting
    };

    Unit* GetOwnerCombatTarget(Player& owner) const
    {
        if (!owner.IsInCombat())
            return nullptr;

        if (Unit* selectedTarget = owner.GetSelectedUnit())
            if (owner.IsInCombatWith(selectedTarget))
                return selectedTarget;

        Unit* victim = owner.GetVictim();
        return victim && owner.IsInCombatWith(victim) ? victim : nullptr;
    }

    bool IsOwnerCombatTarget(Player const& owner, Unit const* target) const
    {
        if (!target || target == me || target == &owner || !target->IsAlive() ||
            !target->IsInWorld() || !owner.IsInCombat() || !owner.IsInCombatWith(target) ||
            owner.FindMap() != target->FindMap() || me->FindMap() != target->FindMap() ||
            !owner.InSamePhase(target) || !me->InSamePhase(target) ||
            !owner.IsValidAttackTarget(target) || !owner.CanSeeOrDetect(target) ||
            !me->CanSeeOrDetect(target))
            return false;

        float maxAssistDistance = CompAInionMgr::Instance().GetMaxAssistDistance();
        return owner.IsWithinDistInMap(target, maxAssistDistance) &&
            me->IsWithinDistInMap(&owner, maxAssistDistance) &&
            me->IsWithinDistInMap(target, maxAssistDistance) &&
            owner.IsWithinLOSInMap(target) && me->IsWithinLOSInMap(target);
    }

    void StopCombatAndFollow(Player& owner)
    {
        me->CombatStop(true);
        me->GetThreatMgr().RemoveMeFromThreatLists();
        me->GetThreatMgr().ClearAllThreat();
        me->SetNoCallAssistance(true);
        me->GetMotionMaster()->Clear(false);
        me->GetMotionMaster()->MoveFollow(
            &owner, PET_FOLLOW_DIST, MINI_PET_FOLLOW_ANGLE, MOTION_SLOT_CONTROLLED);
        _state = CombatState::Following;
    }

    CombatState _state;
    uint32 _combatCheckTimer;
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

    bool OnPlayerBeforeTeleport(Player* player, uint32 /*mapId*/, float /*x*/, float /*y*/, float /*z*/,
        float /*orientation*/, uint32 /*options*/, Unit* /*target*/) override
    {
        CompAInionMgr::Instance().Dismiss(player);

        return true;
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
            { "dismiss", HandleDismissCommand, SEC_PLAYER, Console::No }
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
        handler->SendSysMessage("  .compainion summon  - Summon your follower.");
        handler->SendSysMessage("  .compainion dismiss - Dismiss your follower.");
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
            case CompAInionSummonResult::TemplateUnavailable:
                handler->PSendSysMessage("{} is unavailable because its creature template is not installed correctly.", PRODUCT_NAME);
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
    new CompAInionCreatureLifecycleScript();
    new CompAInionPlayerScript();
    new CompAInionCommandScript();
}
