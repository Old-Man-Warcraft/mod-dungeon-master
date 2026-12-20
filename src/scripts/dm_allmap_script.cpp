/*
 * mod-dungeon-master — dm_allmap_script.cpp
 * Triggers dungeon population when a player enters the instance map.
 */

#include "Chat.h"
#include "DMConfig.h"
#include "DungeonMasterMgr.h"
#include "Log.h"
#include "Map.h"
#include "Player.h"
#include "ScriptMgr.h"
#include <cstdio>

using namespace DungeonMaster;

namespace
{
constexpr char const* DM_LOG_CATEGORY = "module.DungeonMaster";
}

class dm_allmap_script : public AllMapScript
{
public:
    dm_allmap_script() : AllMapScript("dm_allmap_script") {}

    void OnPlayerEnterAll(Map* map, Player* player) override
    {
        if (!sDMConfig->IsEnabled() || !map || !player)
            return;

        // Only care about dungeon maps
        if (!map->IsNonRaidDungeon() || map->IsHeroic() || !map->GetInstanceId())
            return;

        Session session;
        if (!sDungeonMasterMgr->GetSessionSnapshotByPlayer(player->GetGUID(), session))
        {
            LOG_DEBUG(DM_LOG_CATEGORY, "DungeonMaster: OnPlayerEnterAll — {} entered map {} but has no session",
                player->GetName(), map->GetId());
            return;
        }

        LOG_INFO(DM_LOG_CATEGORY, "DungeonMaster: OnPlayerEnterAll — {} entered map {} (session {} state {} mapId {} mobs {} bosses {})",
            player->GetName(), map->GetId(), session.SessionId,
            static_cast<int>(session.State), session.MapId,
            session.TotalMobs, session.TotalBosses);

        if (session.State != SessionState::InProgress)
            return;

        if (map->GetId() != session.MapId || player->GetGUID() != session.LeaderGuid || session.InstanceId)
            return;

        // Only populate once — guard against duplicate triggers.
        // The Update tick also triggers populate as a reliable fallback.
        if (session.TotalMobs > 0 || session.TotalBosses > 0)
            return;

        InstanceMap* instance = map->ToInstanceMap();
        if (!instance)
            return;

        uint32 instanceId = instance->GetInstanceId();
        sDungeonMasterMgr->RegisterSessionInstance(session.SessionId, instanceId);

        // Population waits for every participant to finish the transfer.
        LOG_INFO(DM_LOG_CATEGORY, "DungeonMaster: Session {} — population deferred from OnPlayerEnterAll (player {}, map {}, inst {})",
            session.SessionId, player->GetName(), map->GetId(), instanceId);
    }
};

void AddSC_dm_allmap_script()
{
    new dm_allmap_script();
}
