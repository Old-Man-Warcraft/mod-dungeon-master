/*
 * mod-dungeon-master — dm_player_script.cpp
 * Player death handling: blocks spirit release, checks for wipe.
 */

#include "Creature.h"
#include "DMConfig.h"
#include "DungeonMasterMgr.h"
#include "Item.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "RoguelikeMgr.h"
#include "ScriptMgr.h"

using namespace DungeonMaster;

class dm_player_script : public PlayerScript
{
public:
    dm_player_script() : PlayerScript("dm_player_script") {}

    bool OnPlayerCanUseItem(Player* player, ItemTemplate const* item, InventoryResult& result) override
    {
        if (!player || !item || !item->ScriptId || !sDMConfig->IsEnabled() ||
            sObjectMgr->GetScriptName(item->ScriptId) != "mythic_plus_keystone" ||
            !sDungeonMasterMgr->GetSessionIdByPlayer(player->GetGUID()))
            return true;

        result = EQUIP_ERR_CANT_DO_RIGHT_NOW;
        return false;
    }

    void OnPlayerMapChanged(Player* player) override
    {
        if (!sDungeonMasterMgr->IsParticipant(player))
            sRoguelikeMgr->RemoveBuffStacks(player, 0);
    }

    void OnPlayerBeforeLogout(Player* player) override
    {
        sRoguelikeMgr->RemoveBuffStacks(player, 0);
    }

    void OnPlayerKilledByCreature(Creature* /*killer*/, Player* player) override
    {
        if (!sDMConfig->IsEnabled() || !player)
            return;

        Session session;
        if (!sDungeonMasterMgr->GetSessionSnapshotByPlayer(player->GetGUID(), session) || !session.IsActive())
            return;

        if (!session.Matches(player->GetMapId(), player->GetInstanceId()))
            return;

        sDungeonMasterMgr->HandlePlayerDeath(player);
    }
};

void AddSC_dm_player_script()
{
    new dm_player_script();
}
