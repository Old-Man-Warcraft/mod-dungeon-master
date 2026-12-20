/*
 * mod-dungeon-master — RoguelikeMgr.cpp
 * Roguelike run manager: multi-dungeon progression, buffs, affixes, transitions.
 */

#include "RoguelikeMgr.h"
#include "Chat.h"
#include "Creature.h"
#include "DMConfig.h"
#include "DatabaseEnv.h"
#include "DungeonMasterMgr.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "WorldSession.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>

namespace DungeonMaster
{

namespace
{
constexpr char const* DM_LOG_CATEGORY = "module.DungeonMaster";
}

// RNG helpers (thread-local for safety)
static thread_local std::mt19937 tRng{ std::random_device{}() };

template<typename T>
static T RandInt(T lo, T hi)
{
    return std::uniform_int_distribution<T>(lo, hi)(tRng);
}

// Singleton
RoguelikeMgr::RoguelikeMgr()  = default;
RoguelikeMgr::~RoguelikeMgr() = default;

RoguelikeMgr* RoguelikeMgr::Instance()
{
    static RoguelikeMgr inst;
    return &inst;
}

// Initialization
void RoguelikeMgr::Initialize()
{
    BuildAffixPool();
    LoadAllRoguelikePlayerStats();
    LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: Initialized — {} affix definitions, {} buff pool entries.",
        _affixDefs.size(), sDMConfig->GetRoguelikeBuffPool().size());
}

void RoguelikeMgr::BuildAffixPool()
{
    _affixDefs.clear();

    // Fortified — trash mobs are significantly harder
    {
        AffixDef a;
        a.Id           = AFFIX_FORTIFIED;
        a.Name         = "Fortified";
        a.TrashHpMult  = 1.30f;
        a.TrashDmgMult = 1.15f;
        a.BossHpMult   = 1.0f;
        a.BossDmgMult  = 1.0f;
        _affixDefs.push_back(a);
    }
    // Tyrannical — bosses are significantly harder
    {
        AffixDef a;
        a.Id           = AFFIX_TYRANNICAL;
        a.Name         = "Tyrannical";
        a.TrashHpMult  = 1.0f;
        a.TrashDmgMult = 1.0f;
        a.BossHpMult   = 1.40f;
        a.BossDmgMult  = 1.20f;
        _affixDefs.push_back(a);
    }
    // Raging — everything hits harder
    {
        AffixDef a;
        a.Id           = AFFIX_RAGING;
        a.Name         = "Raging";
        a.TrashHpMult  = 1.0f;
        a.TrashDmgMult = 1.25f;
        a.BossHpMult   = 1.0f;
        a.BossDmgMult  = 1.25f;
        _affixDefs.push_back(a);
    }
    // Bolstering — everything has more health
    {
        AffixDef a;
        a.Id           = AFFIX_BOLSTERING;
        a.Name         = "Bolstering";
        a.TrashHpMult  = 1.20f;
        a.TrashDmgMult = 1.0f;
        a.BossHpMult   = 1.20f;
        a.BossDmgMult  = 1.0f;
        _affixDefs.push_back(a);
    }
    // Savage — more elites, elites are nastier
    {
        AffixDef a;
        a.Id              = AFFIX_SAVAGE;
        a.Name            = "Savage";
        a.TrashHpMult     = 1.0f;
        a.TrashDmgMult    = 1.10f;
        a.BossHpMult      = 1.0f;
        a.BossDmgMult     = 1.0f;
        a.EliteChanceMult = 2.0f;
        _affixDefs.push_back(a);
    }
}

// RUN LIFECYCLE

bool RoguelikeMgr::StartRun(Player* leader, uint32 difficultyId, uint32 themeId, bool scaleToParty)
{
    if (!leader)
        return false;

    if (!sDMConfig->IsRoguelikeEnabled())
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r Roguelike mode is disabled.");
        return false;
    }

    // Check: player not already in a run
    if (IsPlayerInRun(leader->GetGUID()))
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r You are already in a roguelike run!");
        return false;
    }

    // Check: player not in a DM session
    if (sDungeonMasterMgr->GetSessionIdByPlayer(leader->GetGUID()) != 0)
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r You are in an active dungeon challenge!");
        return false;
    }

    // Check: cooldown
    if (sDungeonMasterMgr->IsOnCooldown(leader->GetGUID()))
    {
        uint32 rem = sDungeonMasterMgr->GetRemainingCooldown(leader->GetGUID());
        char buf[256];
        snprintf(buf, sizeof(buf),
            "|cFFFF0000[Roguelike]|r Wait |cFFFFFFFF%u|r min |cFFFFFFFF%u|r sec before starting.",
            rem / 60, rem % 60);
        ChatHandler(leader->GetSession()).SendSysMessage(buf);
        return false;
    }

    // Check: can create a session
    if (!sDungeonMasterMgr->CanCreateNewSession())
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r Too many active challenges. Try again later.");
        return false;
    }

    // Build the run
    RoguelikeRun run;
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        run.RunId          = _nextRunId++;
    }
    run.LeaderGuid     = leader->GetGUID();
    run.State          = RoguelikeRunState::Active;
    run.ThemeId        = themeId;
    run.ScaleToParty   = scaleToParty;
    run.CurrentTier    = 1;
    run.RunStartTime   = GameTime::GetGameTime().count();

    // Use the difficulty selected by the player (or fall back to first available)
    run.BaseDifficultyId = difficultyId;
    const DifficultyTier* diff = sDMConfig->GetDifficulty(difficultyId);
    if (!diff)
    {
        const auto& diffs = sDMConfig->GetDifficulties();
        run.BaseDifficultyId = diffs.empty() ? 1 : diffs[0].Id;
    }

    // Store original positions for ALL party members
    RoguelikePlayerData ld;
    ld.PlayerGuid       = leader->GetGUID();
    ld.OriginalMapId    = leader->GetMapId();
    ld.OriginalPosition = { leader->GetPositionX(), leader->GetPositionY(),
                            leader->GetPositionZ(), leader->GetOrientation() };
    run.Players.push_back(ld);

    if (Group* g = leader->GetGroup())
    {
        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
        {
            Player* m = ref->GetSource();
            if (m && m != leader && m->IsInWorld())
            {
                // Check: group member not in another run
                if (IsPlayerInRun(m->GetGUID()))
                    continue;
                if (sDungeonMasterMgr->GetSessionIdByPlayer(m->GetGUID()) != 0)
                    continue;

                RoguelikePlayerData md;
                md.PlayerGuid       = m->GetGUID();
                md.OriginalMapId    = m->GetMapId();
                md.OriginalPosition = { m->GetPositionX(), m->GetPositionY(),
                                        m->GetPositionZ(), m->GetOrientation() };
                run.Players.push_back(md);
            }
        }
    }

    uint32 floorThemeId = ResolveFloorThemeId(run.ThemeId);
    if (!floorThemeId)
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r No roguelike themes are configured!");
        return false;
    }

    // Select the first dungeon using the actual floor theme and actual band.
    uint32 mapId = SelectRandomDungeon(run, leader, floorThemeId);
    if (!mapId)
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r No dungeons available for your level!");
        return false;
    }

    // Clear cooldowns for all party members so they can enter
    for (const auto& pd : run.Players)
        sDungeonMasterMgr->ClearCooldown(pd.PlayerGuid);

    // Create the DM session with the player's scaling choice
    Session* session = sDungeonMasterMgr->CreateSession(
        leader, run.BaseDifficultyId, floorThemeId, mapId, run.ScaleToParty);
    if (!session)
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r Failed to create dungeon session!");
        return false;
    }

    // Tag the session as roguelike
    session->RoguelikeRunId = run.RunId;
    run.CurrentSessionId    = session->SessionId;

    // Start the dungeon
    if (!sDungeonMasterMgr->StartDungeon(session))
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r Failed to initialize dungeon!");
        sDungeonMasterMgr->CleanupRoguelikeSession(session->SessionId, false);
        return false;
    }

    if (!sDungeonMasterMgr->TeleportPartyIn(session))
    {
        ChatHandler(leader->GetSession()).SendSysMessage(
            "|cFFFF0000[Roguelike]|r Teleport failed!");
        sDungeonMasterMgr->CleanupRoguelikeSession(session->SessionId, false);
        return false;
    }

    // No buff on tier 1 — first +10% earned after clearing floor 1
    run.BuffStacks = 0;

    // Grace period for async teleport
    run.TransitionStartTime = GameTime::GetGameTime().count();

    // Select affixes for tier 1 (may be none if affix start tier > 1)
    SelectAffixesForTier(run);

    // Register the run
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        _activeRuns[run.RunId] = run;
        _sessionToRun[run.CurrentSessionId] = run.RunId;
        for (const auto& pd : run.Players)
            _playerToRun[pd.PlayerGuid] = run.RunId;
    }

    // Announce
    const Theme* theme = sDMConfig->GetTheme(floorThemeId);
    char buf[256];
    snprintf(buf, sizeof(buf),
        "|cFF00FFFF[Roguelike]|r |cFFFFD700%s|r started a Roguelike Run! "
        "Theme: |cFF00FF00%s|r — How far can you go?",
        leader->GetName().c_str(),
        theme ? theme->Name.c_str() : "Random");

    for (const auto& pd : run.Players)
        if (Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid))
            ChatHandler(p->GetSession()).SendSysMessage(buf);

    // Announce active affixes if any are present at tier 1
    if (!run.ActiveAffixes.empty())
    {
        std::string affixNames = GetActiveAffixNames(run.RunId);
        if (!affixNames.empty())
        {
            char affixBuf[512];
            snprintf(affixBuf, sizeof(affixBuf),
                "|cFF00FFFF[Roguelike]|r Active affixes: %s",
                affixNames.c_str());
            for (const auto& pd : run.Players)
                if (Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid))
                    ChatHandler(p->GetSession()).SendSysMessage(affixBuf);
        }
    }

    LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: Run {} started — leader {}, party {}, theme {}, map {}",
        run.RunId, leader->GetName(), run.Players.size(),
        theme ? theme->Name.c_str() : "Random", mapId);

    return true;
}


void RoguelikeMgr::OnDungeonCompleted(uint32 runId, uint32 sessionId)
{
    // Validate session ID under lock.  All subsequent accesses use the run pointer
    // which is safe here because OnDungeonCompleted / OnPartyWipe / EndRun all run
    // on the single world-update thread — no concurrent erase of _activeRuns[runId]
    // can happen while this function is on the stack.  The lock is still used for
    // memory-ordering safety so other threads (e.g. web API) see consistent state.
    RoguelikeRun* run = nullptr;
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        auto it = _activeRuns.find(runId);
        if (it == _activeRuns.end()) return;
        if (it->second.CurrentSessionId != sessionId)
        {
            LOG_WARN(DM_LOG_CATEGORY, "RoguelikeMgr: OnDungeonCompleted — session {} != current {}",
                sessionId, it->second.CurrentSessionId);
            return;
        }
        run = &it->second;
    }

    // Copy data before cleanup invalidates the session
    uint32 sessionMobsKilled   = 0;
    uint32 sessionBossesKilled = 0;
    uint32 sessionDeaths       = 0;
    uint32 sessionMapId        = 0;
    {
        Session sessionSnapshot;
        if (sDungeonMasterMgr->GetSessionSnapshot(sessionId, sessionSnapshot))
        {
            sessionMobsKilled   = sessionSnapshot.MobsKilled;
            sessionBossesKilled = sessionSnapshot.BossesKilled;
            sessionMapId        = sessionSnapshot.MapId;
            for (const auto& pd : sessionSnapshot.Players)
                sessionDeaths += pd.Deaths;

            // Distribute per-floor rewards from a stable snapshot before cleanup.
            sDungeonMasterMgr->DistributeRewards(&sessionSnapshot);
        }
    }

    // Accumulate stats
    run->TotalMobsKilled   += sessionMobsKilled;
    run->TotalBossesKilled += sessionBossesKilled;
    run->TotalDeaths       += sessionDeaths;

    ++run->DungeonsCleared;
    run->PreviousMapId = sessionMapId;

    // Clean up the DM session (no teleport, no cooldown)
    sDungeonMasterMgr->CleanupRoguelikeSession(sessionId, true);

    // Remove old session mapping
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        _sessionToRun.erase(sessionId);
    }

    // Increment tier
    ++run->CurrentTier;

    // Select new affixes
    SelectAffixesForTier(*run);

    // Apply a new buff stack (+10% all stats)
    IncrementBuffStacks(run->RunId);

    // Build announcement with std::string to avoid overflowing a fixed buffer when
    // many affixes have long names (the old char[512] + double-snprintf could silently
    // truncate or — with very many affixes — write past the end of the buffer).
    std::string msg = Acore::StringFormat(
        "|cFF00FFFF[Roguelike]|r |cFFFFD700Floor {} cleared!|r "
        "Advancing to |cFFFF0000Tier {}|r...",
        run->DungeonsCleared, run->CurrentTier);

    // Append active affixes
    std::string affixStr;
    for (RoguelikeAffix afxId : run->ActiveAffixes)
    {
        for (const auto& def : _affixDefs)
        {
            if (def.Id == afxId)
            {
                if (!affixStr.empty()) affixStr += ", ";
                affixStr += "|cFFFF8800" + def.Name + "|r";
                break;
            }
        }
    }
    if (!affixStr.empty())
        msg += " Affixes: " + affixStr;

    AnnounceToRun(*run, msg.c_str());

    // Grace period for abandoned detection
    run->TransitionStartTime = GameTime::GetGameTime().count();

    // Transition to the next dungeon
    if (!TransitionToNextDungeon(*run))
    {
        // Failed to create next dungeon — end the run gracefully
        char failBuf[256];
        snprintf(failBuf, sizeof(failBuf),
            "|cFFFF0000[Roguelike]|r No more dungeons available! "
            "Run ended at |cFFFFD700Tier %u|r after |cFFFFFFFF%u|r floors.",
            run->CurrentTier, run->DungeonsCleared);
        AnnounceToRun(*run, failBuf);
        EndRun(run->RunId, true);
    }
}

// Handle party wipe
void RoguelikeMgr::OnPartyWipe(uint32 runId)
{
    // Same single-thread safety note as OnDungeonCompleted: all callers are on the
    // world-update thread so the run pointer is stable while this function executes.
    RoguelikeRun* run = nullptr;
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        auto it = _activeRuns.find(runId);
        if (it == _activeRuns.end()) return;
        run = &it->second;
    }

    // Accumulate stats from the final session
    Session sessionSnapshot;
    if (sDungeonMasterMgr->GetSessionSnapshot(run->CurrentSessionId, sessionSnapshot))
    {
        run->TotalMobsKilled   += sessionSnapshot.MobsKilled;
        run->TotalBossesKilled += sessionSnapshot.BossesKilled;
        for (const auto& pd : sessionSnapshot.Players)
            run->TotalDeaths += pd.Deaths;
    }

    // Announce the wipe
    uint32 duration = static_cast<uint32>(
        GameTime::GetGameTime().count() - run->RunStartTime);
    uint32 dm = duration / 60, ds = duration % 60;

    char buf[512];
    snprintf(buf, sizeof(buf),
        "|cFFFF0000[Roguelike]|r |cFFFF4444TOTAL PARTY WIPE!|r "
        "Your run has ended.\n"
        "|cFF00FFFF[Roguelike]|r Final Results:\n"
        "  Tier Reached: |cFFFFD700%u|r\n"
        "  Floors Cleared: |cFFFFFFFF%u|r\n"
        "  Mobs Killed: |cFFFFFFFF%u|r\n"
        "  Bosses Slain: |cFFFFFFFF%u|r\n"
        "  Total Deaths: |cFFFF0000%u|r\n"
        "  Run Duration: |cFF00FFFF%um %02us|r",
        run->CurrentTier, run->DungeonsCleared,
        run->TotalMobsKilled, run->TotalBossesKilled,
        run->TotalDeaths, dm, ds);

    // Resurrect dead players
    for (const auto& pd : run->Players)
    {
        Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid);
        if (!p || !p->IsInWorld()) continue;
        p->RemoveFlag(PLAYER_FIELD_BYTES, PLAYER_FIELD_BYTE_NO_RELEASE_WINDOW);
        if (!p->IsAlive())
        {
            p->ResurrectPlayer(1.0f);
            p->SpawnCorpseBones();
        }
    }

    AnnounceToRun(*run, buf);

    // Save leaderboard
    SaveRoguelikeLeaderboard(*run);

    // Remove all buff stacks (skip mid-teleport players)
    for (const auto& pd : run->Players)
    {
        Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid);
        if (p && p->IsInWorld())
            RemoveBuffStacks(p, run->RunId);
    }

    // Clean up the DM session
    if (run->CurrentSessionId != 0)
        sDungeonMasterMgr->CleanupRoguelikeSession(run->CurrentSessionId, false);

    // Teleport everyone back to their original positions
    TeleportRunPlayersOut(*run);

    // Set cooldowns
    for (const auto& pd : run->Players)
        sDungeonMasterMgr->SetCooldown(pd.PlayerGuid);

    // Save before erase invalidates the pointer
    uint32 savedTier    = run->CurrentTier;
    uint32 savedCleared = run->DungeonsCleared;
    uint32 savedSessId  = run->CurrentSessionId;

    // Clean up run
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        _sessionToRun.erase(savedSessId);
        for (const auto& pd : run->Players)
            _playerToRun.erase(pd.PlayerGuid);
        _activeRuns.erase(runId);
    }


    LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: Run {} ended (wipe) — tier {}, {} floors cleared.",
        runId, savedTier, savedCleared);
}

// End run gracefully (voluntary exit or no dungeons left)
void RoguelikeMgr::EndRun(uint32 runId, bool announceResults)
{
    // Same single-thread safety note as OnDungeonCompleted.
    RoguelikeRun* run = nullptr;
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        auto it = _activeRuns.find(runId);
        if (it == _activeRuns.end()) return;
        run = &it->second;
    }

    if (announceResults)
    {
        uint32 duration = static_cast<uint32>(
            GameTime::GetGameTime().count() - run->RunStartTime);
        uint32 dm = duration / 60, ds = duration % 60;

        char buf[512];
        snprintf(buf, sizeof(buf),
            "|cFF00FFFF[Roguelike]|r Run complete!\n"
            "  Tier Reached: |cFFFFD700%u|r\n"
            "  Floors Cleared: |cFFFFFFFF%u|r\n"
            "  Mobs Killed: |cFFFFFFFF%u|r\n"
            "  Bosses Slain: |cFFFFFFFF%u|r\n"
            "  Run Duration: |cFF00FFFF%um %02us|r",
            run->CurrentTier, run->DungeonsCleared,
            run->TotalMobsKilled, run->TotalBossesKilled,
            dm, ds);
        AnnounceToRun(*run, buf);

        SaveRoguelikeLeaderboard(*run);
    }

    // Resurrect all dead players (skip mid-teleport players)
    for (const auto& pd : run->Players)
    {
        Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid);
        if (!p || !p->IsInWorld()) continue;
        p->RemoveFlag(PLAYER_FIELD_BYTES, PLAYER_FIELD_BYTE_NO_RELEASE_WINDOW);
        if (!p->IsAlive())
        {
            p->ResurrectPlayer(1.0f);
            p->SpawnCorpseBones();
        }
    }

    // Remove buff stacks (skip mid-teleport players)
    for (const auto& pd : run->Players)
        if (Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid))
            if (p->IsInWorld())
                RemoveBuffStacks(p, run->RunId);

    // Distribute roguelike rewards (scaled by tier)
    if (run->DungeonsCleared > 0)
    {
        // Party average level (same as DM sessions), clamped to the run's base difficulty tier.
        Player* levelRef = ObjectAccessor::FindPlayer(run->LeaderGuid);
        if (!levelRef)
            for (const auto& pd : run->Players)
                if ((levelRef = ObjectAccessor::FindPlayer(pd.PlayerGuid)))
                    break;

        uint8 effectiveLevel = levelRef
            ? sDungeonMasterMgr->ComputeEffectiveLevel(levelRef)
            : 1;
        if (const DifficultyTier* diffTier = sDMConfig->GetDifficulty(run->BaseDifficultyId))
            effectiveLevel = diffTier->ClampLevel(effectiveLevel);

        std::vector<ObjectGuid> guids;
        for (const auto& pd : run->Players)
            guids.push_back(pd.PlayerGuid);

        sDungeonMasterMgr->DistributeRoguelikeRewards(
            run->CurrentTier, effectiveLevel, guids);
    }

    // Clean up DM session if one is active
    if (run->CurrentSessionId != 0)
        sDungeonMasterMgr->CleanupRoguelikeSession(run->CurrentSessionId, false);

    // Teleport out
    TeleportRunPlayersOut(*run);

    // Set cooldowns
    for (const auto& pd : run->Players)
        sDungeonMasterMgr->SetCooldown(pd.PlayerGuid);

    // Save before erase invalidates the pointer
    uint32 savedTier    = run->CurrentTier;
    uint32 savedCleared = run->DungeonsCleared;
    uint32 savedSessId  = run->CurrentSessionId;

    // Erase run
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        _sessionToRun.erase(savedSessId);
        for (const auto& pd : run->Players)
            _playerToRun.erase(pd.PlayerGuid);
        _activeRuns.erase(runId);
    }


    LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: Run {} ended (graceful) — tier {}, {} floors.",
        runId, savedTier, savedCleared);
}

void RoguelikeMgr::AbandonRun(uint32 runId)
{
    EndRun(runId, true);
}

void RoguelikeMgr::QuitRun(ObjectGuid playerGuid)
{
    uint32 runId = 0;
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        auto it = _playerToRun.find(playerGuid);
        if (it != _playerToRun.end())
            runId = it->second;
    }
    if (runId != 0)
        AbandonRun(runId);
}

// QUERIES

RoguelikeRun* RoguelikeMgr::GetRun(uint32 runId)
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _activeRuns.find(runId);
    return it != _activeRuns.end() ? &it->second : nullptr;
}

RoguelikeRun* RoguelikeMgr::GetRunBySession(uint32 sessionId)
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _sessionToRun.find(sessionId);
    if (it != _sessionToRun.end())
    {
        auto rit = _activeRuns.find(it->second);
        return rit != _activeRuns.end() ? &rit->second : nullptr;
    }
    return nullptr;
}

RoguelikeRun* RoguelikeMgr::GetRunByPlayer(ObjectGuid guid)
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _playerToRun.find(guid);
    if (it != _playerToRun.end())
    {
        auto rit = _activeRuns.find(it->second);
        return rit != _activeRuns.end() ? &rit->second : nullptr;
    }
    return nullptr;
}

uint32 RoguelikeMgr::GetRunIdBySession(uint32 sessionId) const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _sessionToRun.find(sessionId);
    return it != _sessionToRun.end() ? it->second : 0;
}

bool RoguelikeMgr::IsPlayerInRun(ObjectGuid guid) const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    return _playerToRun.count(guid) > 0;
}

uint32 RoguelikeMgr::GetActiveRunCount() const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    return static_cast<uint32>(_activeRuns.size());
}

// Scaling (called from PopulateDungeon)

float RoguelikeMgr::GetTierHealthMultiplier(uint32 runId) const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _activeRuns.find(runId);
    if (it == _activeRuns.end()) return 1.0f;

    uint32 tier = it->second.CurrentTier;
    if (tier <= 1) return 1.0f;

    float baseScale = sDMConfig->GetRoguelikeHpScaling();
    uint32 expThresh = sDMConfig->GetRoguelikeExpThreshold();
    float  expFactor = sDMConfig->GetRoguelikeExpFactor();

    if (tier <= expThresh)
        return 1.0f + (tier - 1) * baseScale;

    // Exponential scaling past threshold
    float linearPart = (expThresh - 1) * baseScale;
    float expPart    = 0.0f;
    for (uint32 t = expThresh; t < tier; ++t)
        expPart += baseScale * std::pow(expFactor, static_cast<float>(t - expThresh + 1));

    return 1.0f + linearPart + expPart;
}

float RoguelikeMgr::GetTierDamageMultiplier(uint32 runId) const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _activeRuns.find(runId);
    if (it == _activeRuns.end()) return 1.0f;

    uint32 tier = it->second.CurrentTier;
    if (tier <= 1) return 1.0f;

    float baseScale = sDMConfig->GetRoguelikeDmgScaling();
    uint32 expThresh = sDMConfig->GetRoguelikeExpThreshold();
    float  expFactor = sDMConfig->GetRoguelikeExpFactor();

    if (tier <= expThresh)
        return 1.0f + (tier - 1) * baseScale;

    float linearPart = (expThresh - 1) * baseScale;
    float expPart    = 0.0f;
    for (uint32 t = expThresh; t < tier; ++t)
        expPart += baseScale * std::pow(expFactor, static_cast<float>(t - expThresh + 1));

    return 1.0f + linearPart + expPart;
}

float RoguelikeMgr::GetTierArmorMultiplier(uint32 runId) const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _activeRuns.find(runId);
    if (it == _activeRuns.end()) return 1.0f;

    uint32 tier = it->second.CurrentTier;
    if (tier <= 1) return 1.0f;

    float baseScale = sDMConfig->GetRoguelikeArmorScaling();
    return 1.0f + (tier - 1) * baseScale;   // Armor scales linearly only
}

void RoguelikeMgr::GetAffixMultipliers(
    uint32 runId, bool isBoss, bool /*isElite*/,
    float& outHpMult, float& outDmgMult, float& outEliteChanceMult) const
{
    outHpMult   = 1.0f;
    outDmgMult  = 1.0f;
    outEliteChanceMult = 1.0f;

    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _activeRuns.find(runId);
    if (it == _activeRuns.end()) return;

    for (RoguelikeAffix afxId : it->second.ActiveAffixes)
    {
        for (const auto& def : _affixDefs)
        {
            if (def.Id == afxId)
            {
                if (isBoss)
                {
                    outHpMult  *= def.BossHpMult;
                    outDmgMult *= def.BossDmgMult;
                }
                else
                {
                    outHpMult  *= def.TrashHpMult;
                    outDmgMult *= def.TrashDmgMult;
                }
                outEliteChanceMult *= def.EliteChanceMult;
                break;
            }
        }
    }
}

bool RoguelikeMgr::HasActiveAffixes(uint32 runId) const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _activeRuns.find(runId);
    return it != _activeRuns.end() && !it->second.ActiveAffixes.empty();
}

std::string RoguelikeMgr::GetActiveAffixNames(uint32 runId) const
{
    std::lock_guard<std::mutex> lock(_runMutex);
    auto it = _activeRuns.find(runId);
    if (it == _activeRuns.end()) return "";

    std::string result;
    for (RoguelikeAffix afxId : it->second.ActiveAffixes)
    {
        for (const auto& def : _affixDefs)
        {
            if (def.Id == afxId)
            {
                if (!result.empty()) result += ", ";
                result += "|cFFFF8800" + def.Name + "|r";
                break;
            }
        }
    }
    return result;
}

// Roguelike permanent buff: reuse Greater Blessing of Kings (25898) for the
// SPELL_AURA_MOD_TOTAL_STAT_PERCENTAGE effect so stack count scales stats on
// the server via SetStackAmount (DBC StackAmount stays 0 so normal paladin
// refreshes never climb stacks — see dm_world_script OnStartup).

static constexpr uint32 BUFF_SPELL_ID = 25898;  // Greater Blessing of Kings

// A short lease bounds the effect even if logout or a server interruption skips cleanup.
static constexpr int32 RunBuffDuration = 15000;

void RoguelikeMgr::ApplyBuffAura(Player* player, uint32 stacks)
{
    if (!player || !player->IsInWorld() || !stacks || !sDungeonMasterMgr->IsParticipant(player))
        return;

    Aura* aura = player->GetAura(BUFF_SPELL_ID, player->GetGUID());
    if (aura)
    {
        if (aura->GetMaxDuration() != RunBuffDuration)
            return;
    }
    else
    {
        // Preserve ordinary Kings buffs, including those from grouped bots.
        if (player->HasAura(BUFF_SPELL_ID) || player->HasAura(20217))
            return;

        aura = player->AddAura(BUFF_SPELL_ID, player);
        if (!aura)
            return;

        aura->SetMaxDuration(RunBuffDuration);
        aura->SetDuration(RunBuffDuration);
    }

    if (aura->GetDuration() < RunBuffDuration / 2)
        aura->SetDuration(RunBuffDuration);

    if (aura->GetStackAmount() != stacks)
        aura->SetStackAmount(static_cast<uint8>(stacks));
}

void RoguelikeMgr::IncrementBuffStacks(uint32 runId)
{
    // Capture all data needed for player iteration and announcement while the
    // lock is held, so we never dereference a potentially-stale run pointer
    // after the lock is released.
    uint32 newStacks = 0;
    std::vector<RoguelikePlayerData> players;
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        auto it = _activeRuns.find(runId);
        if (it == _activeRuns.end()) return;
        it->second.BuffStacks = std::min({ it->second.BuffStacks + 1u, sDMConfig->GetRoguelikeMaxBuffs(), 255u });
        newStacks = it->second.BuffStacks;
        players   = it->second.Players;
    }

    // The next floor applies its stacks after the party arrives in the new instance.
    float totalPct = BUFF_PCT_PER_STACK * newStacks;
    char buf[256];
    snprintf(buf, sizeof(buf),
        "|cFF00FFFF[Roguelike]|r |cFF00FF00+%.0f%% All Stats|r (Stack %u)",
        totalPct, newStacks);
    for (const auto& pd : players)
        if (Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid))
            if (p->GetSession())
                ChatHandler(p->GetSession()).SendSysMessage(buf);
}

void RoguelikeMgr::ApplyBuffStacks(Player* player, uint32 runId)
{
    uint32 stacks = 0;
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        auto it = _activeRuns.find(runId);
        if (it == _activeRuns.end())
            return;

        stacks = it->second.BuffStacks;
    }

    ApplyBuffAura(player, stacks);
}

void RoguelikeMgr::RemoveBuffStacks(Player* player, uint32 /*runId*/)
{
    if (!player || !player->IsInWorld())
        return;

    if (Aura* aura = player->GetAura(BUFF_SPELL_ID, player->GetGUID()))
        if (aura->GetMaxDuration() == RunBuffDuration)
            player->RemoveAura(aura);
}

void RoguelikeMgr::SelectAffixesForTier(RoguelikeRun& run)
{
    run.ActiveAffixes.clear();

    uint32 affixStart  = sDMConfig->GetRoguelikeAffixStartTier();
    uint32 secondAffix = sDMConfig->GetRoguelikeSecondAffixTier();
    uint32 thirdAffix  = sDMConfig->GetRoguelikeThirdAffixTier();

    if (run.CurrentTier < affixStart || _affixDefs.empty())
        return;

    uint32 numAffixes = 1;
    if (run.CurrentTier >= thirdAffix)
        numAffixes = 3;
    else if (run.CurrentTier >= secondAffix)
        numAffixes = 2;


    std::vector<RoguelikeAffix> pool;
    for (const auto& def : _affixDefs)
        if (def.Id != AFFIX_NONE)
            pool.push_back(def.Id);

    std::shuffle(pool.begin(), pool.end(), tRng);

    for (uint32 i = 0; i < numAffixes && i < pool.size(); ++i)
        run.ActiveAffixes.push_back(pool[i]);
}

// DUNGEON SELECTION

uint32 RoguelikeMgr::ResolveFloorThemeId(uint32 requestedThemeId) const
{
    if (requestedThemeId != 0)
        return requestedThemeId;

    std::vector<uint32> concreteThemeIds;
    std::vector<uint32> fallbackThemeIds;
    for (const Theme& theme : sDMConfig->GetThemes())
    {
        fallbackThemeIds.push_back(theme.Id);
        if (!theme.IsRandom())
            concreteThemeIds.push_back(theme.Id);
    }

    std::vector<uint32> const& pool = !concreteThemeIds.empty() ? concreteThemeIds : fallbackThemeIds;
    if (pool.empty())
        return 0;

    return pool[RandInt<size_t>(0, pool.size() - 1)];
}

void RoguelikeMgr::BuildSelectionBand(Player* leader, uint32 difficultyId, bool scaleToParty,
    uint8& outBandMin, uint8& outBandMax) const
{
    DifficultyTier const* difficulty = sDMConfig->GetDifficulty(difficultyId);
    if (!difficulty)
    {
        outBandMin = 1;
        outBandMax = 80;
        return;
    }

    if (!scaleToParty || !leader)
    {
        outBandMin = difficulty->MinLevel;
        outBandMax = difficulty->MaxLevel;
        return;
    }

    uint8 effectiveLevel = sDungeonMasterMgr->ComputeEffectiveLevelForDifficulty(leader, difficultyId);
    uint8 band = sDMConfig->GetLevelBand();
    outBandMin = (effectiveLevel > band) ? (effectiveLevel - band) : difficulty->MinLevel;
    uint16 rawBandMax = uint16(effectiveLevel) + band;
    outBandMax = static_cast<uint8>(std::min<uint16>(rawBandMax, difficulty->MaxLevel));
    outBandMin = std::max(outBandMin, difficulty->MinLevel);
    outBandMax = std::min(outBandMax, difficulty->MaxLevel);
    if (outBandMin > outBandMax)
        outBandMin = outBandMax;
}

uint32 RoguelikeMgr::SelectRandomDungeon(const RoguelikeRun& run, Player* leader, uint32 floorThemeId) const
{
    uint8 bandMin = 1;
    uint8 bandMax = 80;
    BuildSelectionBand(leader, run.BaseDifficultyId, run.ScaleToParty, bandMin, bandMax);
    return sDungeonMasterMgr->SelectWeightedDungeon(run.BaseDifficultyId, floorThemeId, run.PreviousMapId,
        bandMin, bandMax);
}

// Transition between dungeons

bool RoguelikeMgr::TransitionToNextDungeon(RoguelikeRun& run)
{
    // Find leader or first online player
    Player* leader = ObjectAccessor::FindPlayer(run.LeaderGuid);
    if (!leader)
    {
        for (const auto& pd : run.Players)
        {
            leader = ObjectAccessor::FindPlayer(pd.PlayerGuid);
            if (leader) { run.LeaderGuid = leader->GetGUID(); break; }
        }
    }

    if (!leader)
    {
        LOG_WARN(DM_LOG_CATEGORY, "RoguelikeMgr: No online leader for run {}", run.RunId);
        return false;
    }

    uint32 themeId = ResolveFloorThemeId(run.ThemeId);
    if (!themeId)
    {
        LOG_WARN(DM_LOG_CATEGORY, "RoguelikeMgr: No valid floor theme available for run {}", run.RunId);
        return false;
    }

    uint32 mapId = SelectRandomDungeon(run, leader, themeId);
    if (!mapId)
    {
        LOG_WARN(DM_LOG_CATEGORY, "RoguelikeMgr: No dungeon available for run {} tier {} theme {}",
            run.RunId, run.CurrentTier, themeId);
        return false;
    }

    // Clear cooldowns (EndSession might have set them)
    for (const auto& pd : run.Players)
        sDungeonMasterMgr->ClearCooldown(pd.PlayerGuid);

    // Create the new DM session
    Session* session = sDungeonMasterMgr->CreateSession(
        leader, run.BaseDifficultyId, themeId, mapId, run.ScaleToParty);
    if (!session)
    {
        LOG_ERROR(DM_LOG_CATEGORY, "RoguelikeMgr: Failed to create session for run {} tier {}",
            run.RunId, run.CurrentTier);
        return false;
    }

    uint32 const sessionId = session->SessionId;
    session->RoguelikeRunId = run.RunId;
    run.CurrentSessionId    = sessionId;

    // Register session mapping
    {
        std::lock_guard<std::mutex> lock(_runMutex);
        _sessionToRun[sessionId] = run.RunId;
    }

    // Start and teleport
    if (!sDungeonMasterMgr->StartDungeon(session))
    {
        LOG_ERROR(DM_LOG_CATEGORY, "RoguelikeMgr: StartDungeon failed for run {}", run.RunId);
        sDungeonMasterMgr->CleanupRoguelikeSession(sessionId, false);
        run.CurrentSessionId = 0;
        {
            std::lock_guard<std::mutex> lock2(_runMutex);
            _sessionToRun.erase(sessionId);
        }
        return false;
    }

    if (!sDungeonMasterMgr->TeleportPartyIn(session))
    {
        LOG_ERROR(DM_LOG_CATEGORY, "RoguelikeMgr: Teleport failed for run {}", run.RunId);
        sDungeonMasterMgr->CleanupRoguelikeSession(sessionId, false);
        run.CurrentSessionId = 0;
        {
            std::lock_guard<std::mutex> lock2(_runMutex);
            _sessionToRun.erase(sessionId);
        }
        return false;
    }

    run.State = RoguelikeRunState::Active;

    const DungeonInfo* dg = sDMConfig->GetDungeon(mapId);
    char buf[256];
    snprintf(buf, sizeof(buf),
        "|cFF00FFFF[Roguelike]|r Entering |cFFFFFFFF%s|r — Tier |cFFFF0000%u|r",
        dg ? dg->Name.c_str() : "Unknown", run.CurrentTier);
    AnnounceToRun(run, buf);

    LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: Run {} transitioned to tier {} — map {} ({})",
        run.RunId, run.CurrentTier, mapId,
        dg ? dg->Name.c_str() : "?");

    return true;
}

void RoguelikeMgr::TeleportRunPlayersOut(RoguelikeRun& run)
{
    for (const auto& pd : run.Players)
    {
        Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid);
        if (!p) continue;

        // Skip players that are mid-teleport or not fully in the world.
        if (!p->IsInWorld())
            continue;

        p->RemoveFlag(PLAYER_FIELD_BYTES, PLAYER_FIELD_BYTE_NO_RELEASE_WINDOW);
        if (!p->IsAlive())
        {
            p->ResurrectPlayer(1.0f);
            p->SpawnCorpseBones();
        }

        p->TeleportTo(pd.OriginalMapId,
            pd.OriginalPosition.GetPositionX(),
            pd.OriginalPosition.GetPositionY(),
            pd.OriginalPosition.GetPositionZ(),
            pd.OriginalPosition.GetOrientation());
    }
}

// ANNOUNCEMENTS

void RoguelikeMgr::AnnounceToRun(const RoguelikeRun& run, const char* msg)
{
    for (const auto& pd : run.Players)
        if (Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid))
            if (p->GetSession())
                ChatHandler(p->GetSession()).SendSysMessage(msg);
}

void RoguelikeMgr::AnnounceCountdown(const RoguelikeRun& run, uint32 remainingSec)
{
    char buf[128];
    snprintf(buf, sizeof(buf),
        "|cFF00FFFF[Roguelike]|r Next dungeon in |cFFFFFFFF%u|r second%s...",
        remainingSec, remainingSec != 1 ? "s" : "");
    AnnounceToRun(run, buf);
}


void RoguelikeMgr::Update(uint32 diff)
{
    _updateTimer += diff;
    if (_updateTimer < UPDATE_INTERVAL)
        return;
    _updateTimer = 0;

    std::vector<uint32> toAbandon;

    // Collect pending buff re-applications; applied AFTER releasing _runMutex so that
    // AddAura/RemoveAura cannot trigger script hooks that call back into this manager
    // (which would deadlock on _runMutex).
    struct PendingBuff { ObjectGuid Guid; uint32 Stacks; };
    std::vector<PendingBuff> pendingBuffs;

    {
        std::lock_guard<std::mutex> lock(_runMutex);

        for (auto& [rid, run] : _activeRuns)
        {
            // ---- Transition grace period ----
            if (run.TransitionStartTime > 0)
            {
                uint64 elapsed = GameTime::GetGameTime().count() - run.TransitionStartTime;
                if (elapsed >= 30)
                    run.TransitionStartTime = 0;
            }

            // ---- Abandoned detection: all players offline ----
            bool anyOnline = false;
            for (const auto& pd : run.Players)
            {
                Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid);
                if (p && p->IsInWorld() && p->GetSession() && !p->GetSession()->IsHeadless())
                {
                    anyOnline = true;
                    break;
                }
            }

            if (!anyOnline && !run.TransitionStartTime)
            {
                toAbandon.push_back(rid);
                continue;
            }

            // ---- Re-apply buff aura after death ----
            if (run.State == RoguelikeRunState::Active && run.BuffStacks > 0)
            {
                for (const auto& pd : run.Players)
                {
                    Player* p = ObjectAccessor::FindPlayer(pd.PlayerGuid);
                    if (!p || !p->IsInWorld() || !p->IsAlive()) continue;

                    pendingBuffs.push_back({pd.PlayerGuid, run.BuffStacks});
                }
            }
        }
    }

    // Apply buffs outside the lock — safe against re-entrant locking from spell scripts.
    for (auto const& pb : pendingBuffs)
        ApplyBuffAura(ObjectAccessor::FindPlayer(pb.Guid), pb.Stacks);

    for (uint32 rid : toAbandon)
    {
        LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: Run {} — all players offline, abandoning.", rid);
        EndRun(rid, false);
    }
}

// LEADERBOARD

void RoguelikeMgr::SaveRoguelikeLeaderboard(const RoguelikeRun& run)
{
    uint32 duration = 0;
    if (GameTime::GetGameTime().count() > static_cast<time_t>(run.RunStartTime))
        duration = static_cast<uint32>(GameTime::GetGameTime().count() - run.RunStartTime);

    std::string leaderName = "Unknown";
    if (Player* leader = ObjectAccessor::FindPlayer(run.LeaderGuid))
        leaderName = leader->GetName();

    // Use the database driver's escape function — handles backslash and NUL bytes
    // that the old single-quote-doubling loop missed.
    CharacterDatabase.EscapeString(leaderName);

    uint8 partySize = static_cast<uint8>(run.Players.size());

    char query[512];
    snprintf(query, sizeof(query),
        "INSERT INTO dm_roguelike_leaderboard "
        "(guid, char_name, tier_reached, dungeons_cleared, total_kills, "
        "total_bosses, total_deaths, run_duration, party_size) "
        "VALUES (%u, '%s', %u, %u, %u, %u, %u, %u, %u)",
        run.LeaderGuid.GetCounter(), leaderName.c_str(),
        run.CurrentTier, run.DungeonsCleared,
        run.TotalMobsKilled + run.TotalBossesKilled,
        run.TotalBossesKilled, run.TotalDeaths,
        duration, partySize);
    CharacterDatabase.Execute(query);

    // Also update per-player roguelike stats
    UpdateRoguelikePlayerStats(run);
}

std::vector<RoguelikeLeaderboardEntry> RoguelikeMgr::GetRoguelikeLeaderboard(
    uint32 limit, bool sortByFloors) const
{
    std::vector<RoguelikeLeaderboardEntry> entries;

    char query[512];
    if (sortByFloors)
        snprintf(query, sizeof(query),
            "SELECT id, guid, char_name, tier_reached, dungeons_cleared, "
            "total_kills, total_bosses, total_deaths, run_duration, party_size "
            "FROM dm_roguelike_leaderboard "
            "ORDER BY dungeons_cleared DESC, tier_reached DESC, run_duration ASC "
            "LIMIT %u", limit);
    else
        snprintf(query, sizeof(query),
            "SELECT id, guid, char_name, tier_reached, dungeons_cleared, "
            "total_kills, total_bosses, total_deaths, run_duration, party_size "
            "FROM dm_roguelike_leaderboard "
            "ORDER BY tier_reached DESC, dungeons_cleared DESC, run_duration ASC "
            "LIMIT %u", limit);

    QueryResult result = CharacterDatabase.Query(query);
    if (!result) return entries;

    do
    {
        Field* f = result->Fetch();
        RoguelikeLeaderboardEntry e;
        e.Id              = f[0].Get<uint32>();
        e.Guid            = f[1].Get<uint32>();
        e.CharName        = f[2].Get<std::string>();
        e.TierReached     = f[3].Get<uint32>();
        e.DungeonsCleared = f[4].Get<uint32>();
        e.TotalKills      = f[5].Get<uint32>();
        e.TotalBosses     = f[6].Get<uint32>();
        e.TotalDeaths     = f[7].Get<uint32>();
        e.RunDuration     = f[8].Get<uint32>();
        e.PartySize       = f[9].Get<uint8>();
        entries.push_back(e);
    } while (result->NextRow());

    return entries;
}

// ---------------------------------------------------------------------------
// Roguelike Player Stats
// ---------------------------------------------------------------------------

void RoguelikeMgr::LoadAllRoguelikePlayerStats()
{
    std::lock_guard<std::mutex> lock(_rlStatsMutex);
    _roguelikeStats.clear();

    QueryResult result = CharacterDatabase.Query(
        "SELECT guid, total_runs, highest_tier, most_floors_cleared, "
        "total_floors_cleared, total_mobs_killed, total_bosses_killed, "
        "total_deaths, longest_run_time "
        "FROM dm_roguelike_player_stats");

    if (!result)
    {
        LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: No roguelike player stats found.");
        return;
    }

    uint32 count = 0;
    do
    {
        Field* f = result->Fetch();
        uint32 guidLow = f[0].Get<uint32>();

        RoguelikePlayerStats ps;
        ps.TotalRuns          = f[1].Get<uint32>();
        ps.HighestTier        = f[2].Get<uint32>();
        ps.MostFloorsCleared  = f[3].Get<uint32>();
        ps.TotalFloorsCleared = f[4].Get<uint32>();
        ps.TotalMobsKilled    = f[5].Get<uint32>();
        ps.TotalBossesKilled  = f[6].Get<uint32>();
        ps.TotalDeaths        = f[7].Get<uint32>();
        ps.LongestRunTime     = f[8].Get<uint32>();

        _roguelikeStats[guidLow] = ps;
        ++count;
    } while (result->NextRow());

    LOG_INFO(DM_LOG_CATEGORY, "RoguelikeMgr: Loaded roguelike stats for {} players.", count);
}

RoguelikePlayerStats RoguelikeMgr::GetRoguelikePlayerStats(ObjectGuid guid) const
{
    std::lock_guard<std::mutex> lock(_rlStatsMutex);
    uint32 guidLow = guid.GetCounter();
    auto it = _roguelikeStats.find(guidLow);
    if (it != _roguelikeStats.end())
        return it->second;
    return {};
}

void RoguelikeMgr::UpdateRoguelikePlayerStats(const RoguelikeRun& run)
{
    uint32 duration = 0;
    if (GameTime::GetGameTime().count() > static_cast<time_t>(run.RunStartTime))
        duration = static_cast<uint32>(GameTime::GetGameTime().count() - run.RunStartTime);

    for (const auto& pd : run.Players)
    {
        uint32 guidLow = pd.PlayerGuid.GetCounter();

        {
            std::lock_guard<std::mutex> lock(_rlStatsMutex);
            auto& ps = _roguelikeStats[guidLow];
            ps.TotalRuns++;
            if (run.CurrentTier > ps.HighestTier)
                ps.HighestTier = run.CurrentTier;
            if (run.DungeonsCleared > ps.MostFloorsCleared)
                ps.MostFloorsCleared = run.DungeonsCleared;
            ps.TotalFloorsCleared += run.DungeonsCleared;
            ps.TotalMobsKilled    += run.TotalMobsKilled;
            ps.TotalBossesKilled  += run.TotalBossesKilled;
            ps.TotalDeaths        += run.TotalDeaths;
            if (duration > ps.LongestRunTime)
                ps.LongestRunTime = duration;
        }

        // Persist
        RoguelikePlayerStats ps;
        {
            std::lock_guard<std::mutex> lock(_rlStatsMutex);
            ps = _roguelikeStats[guidLow];
        }

        char query[512];
        snprintf(query, sizeof(query),
            "REPLACE INTO dm_roguelike_player_stats "
            "(guid, total_runs, highest_tier, most_floors_cleared, "
            "total_floors_cleared, total_mobs_killed, total_bosses_killed, "
            "total_deaths, longest_run_time) "
            "VALUES (%u, %u, %u, %u, %u, %u, %u, %u, %u)",
            guidLow, ps.TotalRuns, ps.HighestTier, ps.MostFloorsCleared,
            ps.TotalFloorsCleared, ps.TotalMobsKilled, ps.TotalBossesKilled,
            ps.TotalDeaths, ps.LongestRunTime);
        CharacterDatabase.Execute(query);
    }
}

} // namespace DungeonMaster
