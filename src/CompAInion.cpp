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

    CompAInionSummonResult Summon(Player* player)
    {
        if (!IsEnabled())
            return CompAInionSummonResult::Disabled;

        if (!IsUsablePlayer(player))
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
        if (!IsUsablePlayer(&owner) || !follower.IsInWorld() || follower.FindMap() != owner.FindMap())
            return false;

        TempSummon* summon = follower.ToTempSummon();
        if (!summon || summon->GetSummonerGUID() != owner.GetGUID())
            return false;

        if (!Record(owner.GetGUID(), follower.GetGUID()))
            return false;

        follower.SetOwnerGUID(owner.GetGUID());
        follower.SetFaction(owner.GetFaction());
        follower.SetReactState(REACT_PASSIVE);
        follower.SetImmuneToAll(true);
        follower.SetUnitFlag(UNIT_FLAG_NON_ATTACKABLE | UNIT_FLAG_PACIFIED);
        follower.GetMotionMaster()->Clear(false);
        follower.GetMotionMaster()->MoveFollow(
            &owner, PET_FOLLOW_DIST, MINI_PET_FOLLOW_ANGLE, MOTION_SLOT_CONTROLLED);
        return true;
    }

    bool HasValidOwner(Creature& follower)
    {
        TempSummon* summon = follower.ToTempSummon();
        if (!summon)
            return false;

        Unit* ownerUnit = summon->GetSummonerUnit();
        Player* owner = ownerUnit ? ownerUnit->ToPlayer() : nullptr;
        return IsUsablePlayer(owner) && owner->FindMap() == follower.FindMap() &&
            follower.GetOwnerGUID() == owner->GetGUID();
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
    explicit npc_compainion_follower(Creature* creature) : NullCreatureAI(creature), _ownerCheckTimer(1000) { }

    void IsSummonedBy(WorldObject* summoner) override
    {
        Player* owner = summoner ? summoner->ToPlayer() : nullptr;
        if (!owner || !CompAInionMgr::Instance().BindFollower(*me, *owner))
            CompAInionMgr::Instance().RemoveFollower(*me);
    }

    void JustDied(Unit* /*killer*/) override
    {
        CompAInionMgr::Instance().RemoveFollower(*me);
    }

    void UpdateAI(uint32 diff) override
    {
        if (_ownerCheckTimer > diff)
        {
            _ownerCheckTimer -= diff;
            return;
        }

        _ownerCheckTimer = 1000;
        if (!CompAInionMgr::Instance().HasValidOwner(*me))
            CompAInionMgr::Instance().RemoveFollower(*me);
    }

private:
    uint32 _ownerCheckTimer;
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

    void OnPlayerBeforeLogout(Player* player) override
    {
        CompAInionMgr::Instance().Dismiss(player);
    }

    bool OnPlayerBeforeTeleport(Player* player, uint32 mapId, float /*x*/, float /*y*/, float /*z*/,
        float /*orientation*/, uint32 /*options*/, Unit* /*target*/) override
    {
        if (player && player->GetMapId() != mapId)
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
