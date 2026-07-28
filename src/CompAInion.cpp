/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

#include "AllCreatureScript.h"
#include "Chat.h"
#include "CombatManager.h"
#include "CommandScript.h"
#include "Config.h"
#include "GameTime.h"
#include "Log.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "PassiveAI.h"
#include "PetDefines.h"
#include "Player.h"
#include "PlayerScript.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "TemporarySummon.h"
#include <algorithm>
#include <mutex>
#include <string>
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

    bool IsDiagnosticLoggingEnabled() const
    {
        return sConfigMgr->GetOption<bool>("CompAInion.DiagnosticLogging", false);
    }

    uint32 GetDiagnosticLogInterval() const
    {
        return std::clamp(
            sConfigMgr->GetOption<uint32>("CompAInion.DiagnosticLogInterval", 2000), 500u, 10000u);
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
        follower.SetUnitFlag(UNIT_FLAG_PLAYER_CONTROLLED);
        follower.SetFaction(owner.GetFaction());
        follower.SetReactState(REACT_PASSIVE);
        follower.SetImmuneToAll(false);
        follower.RemoveUnitFlag(UNIT_FLAG_PACIFIED);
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
        : NullCreatureAI(creature), _state(CombatState::Following), _combatCheckTimer(0),
          _updateCount(0), _attackStartCount(0), _attackAcceptedCount(0), _chaseStartCount(0),
          _meleePathCount(0), _lastDiagnosticTime(0)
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
        LogSummonState(*owner);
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
        ++_attackStartCount;
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        bool ownerEligible = owner && IsOwnerCombatTarget(*owner, target);
        bool canCreatureAttack = ownerEligible && me->CanCreatureAttack(target);

        if (IsDiagnosticsEnabled())
        {
            LOG_INFO("module",
                "[CompAInionDiag] event=AttackStart.enter follower={} target={} ownerResolved={} "
                "owner={} ownerEligible={} canCreatureAttack={} count={}",
                GuidText(me), GuidText(target), Pass(owner != nullptr), GuidText(owner),
                Pass(ownerEligible), Pass(canCreatureAttack), _attackStartCount);
        }

        if (!owner || !ownerEligible || !canCreatureAttack)
        {
            if (IsDiagnosticsEnabled())
                LOG_INFO("module",
                    "[CompAInionDiag] event=AttackStart.reject follower={} target={} reason={}",
                    GuidText(me), GuidText(target),
                    GetRejectionReason(owner, target, ownerEligible, canCreatureAttack));
            return;
        }

        if (me->GetVictim() != target)
            StopCombatAndFollow(*owner);

        me->SetNoCallAssistance(true);
        bool attackAccepted = me->Attack(target, true);
        if (!attackAccepted && me->GetVictim() != target)
        {
            if (IsDiagnosticsEnabled())
                LOG_INFO("module",
                    "[CompAInionDiag] event=AttackStart.attack_reject follower={} target={} "
                    "attackReturn={} victim={} engaged={} inCombat={}",
                    GuidText(me), GuidText(target), Pass(attackAccepted), GuidText(me->GetVictim()),
                    Pass(me->IsEngaged()), Pass(me->IsInCombat()));
            return;
        }

        ++_attackAcceptedCount;
        me->SetAssistanceTimer(0);
        me->SetNoCallAssistance(true);
        me->GetMotionMaster()->Clear(false);
        me->GetMotionMaster()->MoveChase(target);
        ++_chaseStartCount;
        _state = CombatState::Assisting;

        if (IsDiagnosticsEnabled())
        {
            bool updateVictimWouldReturn = WouldUpdateVictimReturn();
            bool updateVictimWouldStopAttack = me->HasReactState(REACT_PASSIVE) &&
                me->IsEngaged() && me->IsInCombat() && me->GetVictim();
            LOG_INFO("module",
                "[CompAInionDiag] event=AttackStart.after follower={} target={} attackReturn={} "
                "victim={} engaged={} inCombat={} react={} flags={} pacified={} motion={} "
                "chaseStarted={} updateVictimCalled=NO updateVictimResult=NOT_CALLED "
                "updateVictimWouldReturn={} updateVictimWouldStopAttack={}",
                GuidText(me), GuidText(target), Pass(attackAccepted), GuidText(me->GetVictim()),
                Pass(me->IsEngaged()), Pass(me->IsInCombat()), uint32(me->GetReactState()),
                uint32(me->GetUnitFlags()), Pass(me->HasUnitFlag(UNIT_FLAG_PACIFIED)),
                uint32(me->GetMotionMaster()->GetCurrentMovementGeneratorType()),
                Pass(me->GetMotionMaster()->GetCurrentMovementGeneratorType() == CHASE_MOTION_TYPE),
                Pass(updateVictimWouldReturn), Pass(updateVictimWouldStopAttack));
        }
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
        ++_updateCount;
        if (_combatCheckTimer > diff)
        {
            _combatCheckTimer -= diff;
            return;
        }

        _combatCheckTimer = CompAInionMgr::Instance().GetCombatCheckInterval();
        Player* rawOwner = GetSummonerPlayer();
        Player* owner = CompAInionMgr::Instance().GetValidOwner(*me);
        if (!owner)
        {
            LogMissingOwner(rawOwner);
            CompAInionMgr::Instance().RemoveFollower(*me);
            return;
        }

        if (me->GetFaction() != owner->GetFaction())
            me->SetFaction(owner->GetFaction());

        Unit* target = GetOwnerCombatTarget(*owner);
        bool ownerEligible = target && IsOwnerCombatTarget(*owner, target);
        bool canCreatureAttack = ownerEligible && me->CanCreatureAttack(target);
        LogDecision(*owner, target, ownerEligible, canCreatureAttack);

        if (ownerEligible && canCreatureAttack)
        {
            if (me->GetVictim() != target)
                AttackStart(target);

            if (me->GetVictim() == target)
            {
                ++_meleePathCount;
                LogMeleeState(*owner, *target);
                DoMeleeAttackIfReady();
            }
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

    static char const* Pass(bool value)
    {
        return value ? "PASS" : "FAIL";
    }

    static std::string GuidText(Unit const* unit)
    {
        return unit ? unit->GetGUID().ToString() : "none";
    }

    static char const* UnitTypeText(Unit const* unit)
    {
        if (!unit)
            return "none";
        if (unit->IsPlayer())
            return "player";
        if (unit->IsCreature())
            return "creature";
        return "unit";
    }

    bool IsDiagnosticsEnabled() const
    {
        return CompAInionMgr::Instance().IsDiagnosticLoggingEnabled();
    }

    Player* GetSummonerPlayer() const
    {
        TempSummon* summon = me->ToTempSummon();
        Unit* owner = summon ? summon->GetSummonerUnit() : nullptr;
        return owner ? owner->ToPlayer() : nullptr;
    }

    bool IsOwnerAttacker(Player const& owner, Unit const* target) const
    {
        if (!target)
            return false;

        return owner.getAttackers().find(const_cast<Unit*>(target)) != owner.getAttackers().end();
    }

    bool IsOwnerCombatReference(Player const& owner, Unit const* target, bool pvp) const
    {
        if (!target)
            return false;

        CombatManager const& combatManager = owner.GetCombatManager();
        if (pvp)
            return combatManager.GetPvPCombatRefs().find(target->GetGUID()) !=
                combatManager.GetPvPCombatRefs().end();

        return combatManager.GetPvECombatRefs().find(target->GetGUID()) !=
            combatManager.GetPvECombatRefs().end();
    }

    std::string GetOwnerAttackers(Player const& owner) const
    {
        std::string result;
        for (Unit const* attacker : owner.getAttackers())
        {
            if (!result.empty())
                result += ",";
            result += GuidText(attacker);
        }

        return result.empty() ? "none" : result;
    }

    std::string GetOwnerCombatReferences(Player const& owner, bool pvp) const
    {
        std::string result;
        CombatManager const& combatManager = owner.GetCombatManager();

        if (pvp)
        {
            for (auto const& [guid, reference] : combatManager.GetPvPCombatRefs())
            {
                Unit* other = reference->GetOther(&owner);
                if (!result.empty())
                    result += ",";
                result += Acore::StringFormat(
                    "{}(other={},suppressed={})", guid.ToString(), GuidText(other),
                    reference->IsSuppressedFor(&owner) ? "yes" : "no");
            }
        }
        else
        {
            for (auto const& [guid, reference] : combatManager.GetPvECombatRefs())
            {
                Unit* other = reference->GetOther(&owner);
                if (!result.empty())
                    result += ",";
                result += Acore::StringFormat(
                    "{}(other={},suppressed={})", guid.ToString(), GuidText(other),
                    reference->IsSuppressedFor(&owner) ? "yes" : "no");
            }
        }

        return result.empty() ? "none" : result;
    }

    std::string GetRejectionReason(Player const* owner, Unit const* target,
        bool ownerEligible, bool canCreatureAttack) const
    {
        if (!owner)
            return "owner_resolution_failed";
        if (!owner->IsAlive())
            return "owner_dead";
        if (!target)
        {
            if (!owner->IsInCombat())
                return "owner_not_in_combat";
            if (owner->GetSelectedUnit() && !owner->IsInCombatWith(owner->GetSelectedUnit()))
                return "selected_target_not_directly_engaged_and_no_direct_victim";
            return "no_direct_selected_or_victim_target";
        }
        if (target == me)
            return "candidate_is_follower";
        if (target == owner)
            return "candidate_is_owner";
        if (!target->IsAlive())
            return "candidate_dead";
        if (!target->IsInWorld())
            return "candidate_not_in_world";
        if (!owner->IsInCombat())
            return "owner_not_in_combat";
        if (!owner->IsInCombatWith(target))
            return "candidate_not_directly_engaged_with_owner";
        if (owner->FindMap() != target->FindMap())
            return "owner_candidate_map_mismatch";
        if (me->FindMap() != target->FindMap())
            return "follower_candidate_map_mismatch";
        if (!owner->InSamePhase(target))
            return "owner_candidate_phase_mismatch";
        if (!me->InSamePhase(target))
            return "follower_candidate_phase_mismatch";
        if (!owner->IsValidAttackTarget(target))
            return "owner_legal_attack_failed";
        if (!owner->CanSeeOrDetect(target))
            return "owner_visibility_failed";
        if (!me->CanSeeOrDetect(target))
            return "follower_visibility_failed";

        float maxAssistDistance = CompAInionMgr::Instance().GetMaxAssistDistance();
        if (!owner->IsWithinDistInMap(target, maxAssistDistance))
            return "owner_candidate_distance_failed";
        if (!me->IsWithinDistInMap(owner, maxAssistDistance))
            return "follower_owner_distance_failed";
        if (!me->IsWithinDistInMap(target, maxAssistDistance))
            return "follower_candidate_distance_failed";
        if (!owner->IsWithinLOSInMap(target))
            return "owner_line_of_sight_failed";
        if (!me->IsWithinLOSInMap(target))
            return "follower_line_of_sight_failed";
        if (!ownerEligible)
            return "owner_target_eligibility_failed";
        if (!me->IsValidAttackTarget(target))
            return "follower_legal_attack_failed";
        if (!target->isInAccessiblePlaceFor(me))
            return "candidate_inaccessible_for_follower";
        if (!canCreatureAttack)
            return "can_creature_attack_failed";
        return "eligible";
    }

    bool WouldUpdateVictimReturn() const
    {
        if (!me->IsEngaged() || !me->IsAlive())
            return false;
        if (me->IsCharmed())
            return me->GetVictim() != nullptr;
        if (me->HasReactState(REACT_PASSIVE))
            return me->IsInCombat();
        return me->GetVictim() != nullptr;
    }

    void LogSummonState(Player const& owner)
    {
        if (!IsDiagnosticsEnabled())
            return;

        LOG_INFO("module",
            "[CompAInionDiag] event=summoned follower={} owner={} ownerAlive={} react={} flags={} "
            "pacified={} motion={} victim={}",
            GuidText(me), GuidText(&owner), Pass(owner.IsAlive()), uint32(me->GetReactState()),
            uint32(me->GetUnitFlags()), Pass(me->HasUnitFlag(UNIT_FLAG_PACIFIED)),
            uint32(me->GetMotionMaster()->GetCurrentMovementGeneratorType()),
            GuidText(me->GetVictim()));
    }

    void LogMissingOwner(Player const* rawOwner)
    {
        if (!IsDiagnosticsEnabled())
            return;

        LOG_INFO("module",
            "[CompAInionDiag] event=UpdateAI.reject follower={} updates={} rawOwner={} "
            "rawOwnerAlive={} ownerResolved=FAIL flags={} pacified={} motion={} victim={} "
            "reason=owner_resolution_failed",
            GuidText(me), _updateCount, GuidText(rawOwner),
            Pass(rawOwner && rawOwner->IsAlive()), uint32(me->GetUnitFlags()),
            Pass(me->HasUnitFlag(UNIT_FLAG_PACIFIED)),
            uint32(me->GetMotionMaster()->GetCurrentMovementGeneratorType()),
            GuidText(me->GetVictim()));
    }

    void LogDecision(Player const& owner, Unit const* target, bool ownerEligible,
        bool canCreatureAttack)
    {
        if (!IsDiagnosticsEnabled())
            return;

        Unit* selected = owner.GetSelectedUnit();
        Unit* victim = owner.GetVictim();
        std::string reason = GetRejectionReason(&owner, target, ownerEligible, canCreatureAttack);
        uint32 motion = uint32(me->GetMotionMaster()->GetCurrentMovementGeneratorType());
        std::string signature = Acore::StringFormat(
            "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
            reason, GuidText(selected), GuidText(victim), GuidText(target),
            owner.IsInCombat(), GuidText(me->GetVictim()), motion, uint32(me->GetUnitFlags()),
            _state == CombatState::Assisting, canCreatureAttack);
        uint32 now = GameTime::GetGameTimeMS().count();
        bool stateChanged = signature != _lastDiagnosticSignature;
        bool heartbeatDue = !_lastDiagnosticTime ||
            getMSTimeDiff(_lastDiagnosticTime, now) >=
                CompAInionMgr::Instance().GetDiagnosticLogInterval();
        if (!stateChanged && !heartbeatDue)
            return;

        _lastDiagnosticSignature = std::move(signature);
        _lastDiagnosticTime = now;

        bool selectedDirect = selected && owner.IsInCombatWith(selected);
        bool victimDirect = victim && owner.IsInCombatWith(victim);
        bool sameOwnerMap = target && owner.FindMap() == target->FindMap();
        bool sameFollowerMap = target && me->FindMap() == target->FindMap();
        bool sameOwnerPhase = target && owner.InSamePhase(target);
        bool sameFollowerPhase = target && me->InSamePhase(target);
        bool ownerVisible = target && owner.CanSeeOrDetect(target);
        bool followerVisible = target && me->CanSeeOrDetect(target);
        bool ownerLos = sameOwnerMap && owner.IsWithinLOSInMap(target);
        bool followerLos = sameFollowerMap && me->IsWithinLOSInMap(target);
        bool accessible = sameFollowerMap && target->isInAccessiblePlaceFor(me);
        bool ownerLegal = target && owner.IsValidAttackTarget(target);
        bool followerLegal = target && me->IsValidAttackTarget(target);
        bool ownerHostile = target && owner.IsHostileTo(target);
        bool followerHostile = target && me->IsHostileTo(target);
        float ownerDistance = sameOwnerMap ? owner.GetDistance(target) : -1.0f;
        float followerDistance = sameFollowerMap ? me->GetDistance(target) : -1.0f;
        float followerOwnerDistance = me->FindMap() == owner.FindMap() ?
            me->GetDistance(&owner) : -1.0f;
        uint32 targetEntry = target && target->IsCreature() ? target->ToCreature()->GetEntry() : 0;

        LOG_INFO("module",
            "[CompAInionDiag] event=UpdateAI follower={} updates={} ownerResolved=PASS owner={} "
            "ownerAlive={} ownerCombat={} selected={} selectedDirect={} victim={} victimDirect={} "
            "currentVictim={} state={} react={} flags={} pacified={} motion={}",
            GuidText(me), _updateCount, GuidText(&owner), Pass(owner.IsAlive()),
            Pass(owner.IsInCombat()), GuidText(selected), Pass(selectedDirect), GuidText(victim),
            Pass(victimDirect), GuidText(me->GetVictim()),
            _state == CombatState::Assisting ? "assisting" : "following",
            uint32(me->GetReactState()), uint32(me->GetUnitFlags()),
            Pass(me->HasUnitFlag(UNIT_FLAG_PACIFIED)), motion);
        LOG_INFO("module",
            "[CompAInionDiag] event=owner_relations owner={} attackers=[{}] pveRefs=[{}] pvpRefs=[{}]",
            GuidText(&owner), GetOwnerAttackers(owner), GetOwnerCombatReferences(owner, false),
            GetOwnerCombatReferences(owner, true));
        LOG_INFO("module",
            "[CompAInionDiag] event=candidate follower={} candidate={} type={} entry={} "
            "isSelected={} isVictim={} isAttacker={} isPveRef={} isPvpRef={} direct={} "
            "ownerHostile={} followerHostile={} ownerLegal={} followerLegal={} alive={} inWorld={}",
            GuidText(me), GuidText(target), UnitTypeText(target), targetEntry,
            Pass(target && target == selected), Pass(target && target == victim),
            Pass(IsOwnerAttacker(owner, target)), Pass(IsOwnerCombatReference(owner, target, false)),
            Pass(IsOwnerCombatReference(owner, target, true)),
            Pass(target && owner.IsInCombatWith(target)), Pass(ownerHostile),
            Pass(followerHostile), Pass(ownerLegal), Pass(followerLegal),
            Pass(target && target->IsAlive()), Pass(target && target->IsInWorld()));
        LOG_INFO("module",
            "[CompAInionDiag] event=predicates candidate={} ownerMap={} followerMap={} "
            "ownerPhase={} followerPhase={} ownerVisible={} followerVisible={} ownerLOS={} "
            "followerLOS={} accessible={} ownerDistance={:.2f} followerDistance={:.2f} "
            "followerOwnerDistance={:.2f} ownerEligible={} canCreatureAttack={}",
            GuidText(target), Pass(sameOwnerMap), Pass(sameFollowerMap), Pass(sameOwnerPhase),
            Pass(sameFollowerPhase), Pass(ownerVisible), Pass(followerVisible), Pass(ownerLos),
            Pass(followerLos), Pass(accessible), ownerDistance, followerDistance,
            followerOwnerDistance, Pass(ownerEligible), Pass(canCreatureAttack));
        LOG_INFO("module",
            "[CompAInionDiag] event=decision follower={} candidate={} result={} reason={} "
            "attackStartCount={} attackAcceptedCount={} chaseStartCount={} meleePathCount={} "
            "updateVictimCalled=NO updateVictimResult=NOT_CALLED updateVictimWouldReturn={}",
            GuidText(me), GuidText(target), reason == "eligible" ? "ENGAGE" : "REJECT", reason,
            _attackStartCount, _attackAcceptedCount, _chaseStartCount, _meleePathCount,
            Pass(WouldUpdateVictimReturn()));
    }

    void LogMeleeState(Player const& owner, Unit const& target)
    {
        if (!IsDiagnosticsEnabled())
            return;

        bool meleeRange = me->IsWithinMeleeRange(&target);
        bool attackReady = me->isAttackReady();
        bool casting = me->HasUnitState(UNIT_STATE_CASTING);
        uint32 motion = uint32(me->GetMotionMaster()->GetCurrentMovementGeneratorType());
        std::string signature = Acore::StringFormat(
            "melee|{}|{}|{}|{}|{}|{}", GuidText(&target), meleeRange, attackReady, casting,
            motion, uint32(me->GetUnitFlags()));
        uint32 now = GameTime::GetGameTimeMS().count();
        bool stateChanged = signature != _lastMeleeSignature;
        bool heartbeatDue = !_lastDiagnosticTime ||
            getMSTimeDiff(_lastDiagnosticTime, now) >=
                CompAInionMgr::Instance().GetDiagnosticLogInterval();
        if (!stateChanged && !heartbeatDue)
            return;

        _lastMeleeSignature = std::move(signature);
        LOG_INFO("module",
            "[CompAInionDiag] event=melee follower={} owner={} target={} pathReached=PASS "
            "meleeRange={} attackReady={} casting={} pacified={} victimMatches={} motion={} "
            "chaseActive={} count={}",
            GuidText(me), GuidText(&owner), GuidText(&target), Pass(meleeRange), Pass(attackReady),
            Pass(casting), Pass(me->HasUnitFlag(UNIT_FLAG_PACIFIED)),
            Pass(me->GetVictim() == &target), motion, Pass(motion == CHASE_MOTION_TYPE),
            _meleePathCount);
    }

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
    uint64 _updateCount;
    uint64 _attackStartCount;
    uint64 _attackAcceptedCount;
    uint64 _chaseStartCount;
    uint64 _meleePathCount;
    uint32 _lastDiagnosticTime;
    std::string _lastDiagnosticSignature;
    std::string _lastMeleeSignature;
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
