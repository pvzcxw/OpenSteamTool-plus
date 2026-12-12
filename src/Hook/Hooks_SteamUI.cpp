#include "Hooks_SteamUI.h"
#include "Hooks_Misc.h"
#include "HookManager.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "steam_messages.pb.h"
#include "Utils/HookSupport/VehCommon.h"
#include <algorithm>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace
{
    RESOLVE_FUNC(RepeatedFieldUint32_Add, void, void* field, const uint32* value);

    CAPTURE_THIS_FUNC(GetAppByID, CSteamApp*, g_pController,void* pThis, AppId_t appId, bool bCreate);
    CAPTURE_THIS_FUNC(MarkAppChange,void*,g_pAppChangeSource,void* pThis,AppId_t appId, EAppChangeFlags changeFlags);

    HOOK_FUNC(FillInAppOverview, void *, void *pThis, void *pAppOverview, CSteamApp *pApp)
    {
        if (pApp && LuaConfig::HasDepot(pApp->nAppID, false))
        {
            uint32_t t = LuaConfig::GetPurchaseTime(pApp->nAppID);
            if (t)
            {
                pApp->PurchasedTime = t;
                LOG_STEAMUI_TRACE("FillInAppOverview: set PurchasedTime={} for appId={}",
                                  pApp->PurchasedTime, pApp->nAppID);
            }
        }
        return oFillInAppOverview(pThis, pAppOverview, pApp);
    }

    // Apps to drop from the library: queued off-thread, marked on the UI thread.
    std::mutex g_removalMutex;
    // Newly configured app IDs must be announced on SteamUI's frame thread.
    std::vector<AppId_t> g_pendingAdditions;
    std::unordered_set<AppId_t> g_waitingForAppInfo;
    std::vector<AppId_t> g_pendingRemovals;
    std::unordered_set<AppId_t> g_removedAppIds;

    // A full rebuild never lists removed_appid for apps still in the map
    // so re-assert our set after the snapshot is built.
    HOOK_FUNC(BuildCompleteAppOverviewChange, void, void *pController,
              CAppOverview_Change *pChange, void *optionalCallbackSlot)
    {
        oBuildCompleteAppOverviewChange(pController, pChange, optionalCallbackSlot);
        std::lock_guard<std::mutex> lock(g_removalMutex);
        if (g_removedAppIds.empty()) return;

        // The just-built snapshot carries these removals. Keep them queued if
        // appending failed, otherwise consume them so stale entries cannot
        // poison later snapshots after apps are added again.
        if (pChange && oRepeatedFieldUint32_Add)
        {
            auto* field = pChange->mutable_removed_appid();
            for (AppId_t appId : g_removedAppIds){
                oRepeatedFieldUint32_Add(field, &appId);
            }
            LOG_STEAMUI_DEBUG("BuildCompleteAppOverviewChange: appended {} removed_appid entries",
                              g_removedAppIds.size());
            g_removedAppIds.clear();
        }
    }


    // Clearing ownership makes ShouldShowAppInLibrary() false (delta drops it,
    // the full snapshot skips it); MarkAppChange triggers the flush.
    HOOK_FUNC(CSteamUIAppControllerRunFrame, void *, void *pController)
    {
        if (CAPTURE_READY(GetAppByID) && CAPTURE_READY(MarkAppChange))
        {
            // Process additions before removals so a same-refresh re-add does
            // not get hidden by the removal delta.
            std::vector<AppId_t> adding;
            {
                std::lock_guard<std::mutex> lock(g_removalMutex);
                adding.swap(g_pendingAdditions);
            }
            std::vector<AppId_t> awaitingAppInfo;
            for (AppId_t appId : adding)
            {
                if (!LuaConfig::HasDepot(appId, false))
                {
                    LOG_STEAMUI_DEBUG("RunFrame: appId {} is no longer configured; skipping addition", appId);
                    continue;
                }

                if (!Hooks_Misc::IsAppInfoId(appId))
                {
                    // Keep unresolved apps queued; explicit unknown IDs are
                    // depots and must never create phantom library entries.
                    if (!Hooks_Misc::IsDepotOnlyId(appId))
                    {
                        std::lock_guard<std::mutex> lock(g_removalMutex);
                        if (g_waitingForAppInfo.insert(appId).second)
                            awaitingAppInfo.push_back(appId);
                    }
                    continue;
                }

                oMarkAppChange(g_pAppChangeSource, appId,
                               EAppChangeFlags::AddedOrCreated);
                LOG_STEAMUI_DEBUG("RunFrame: appId {} marked AddedOrCreated", appId);
            }
            {
                for (AppId_t id : awaitingAppInfo)
                    LOG_STEAMUI_DEBUG("RunFrame: appId {} awaits PICS/appinfo confirmation", id);
            }

            std::vector<AppId_t> draining;
            {
                std::lock_guard<std::mutex> lock(g_removalMutex);
                draining.swap(g_pendingRemovals);
            }
            for (AppId_t appId : draining)
            {
                if (LuaConfig::IsOwned(appId))
                {
                    LOG_STEAMUI_DEBUG("RunFrame: appId {} is owned again, skipping removal", appId);
                    continue;
                }
                if (CSteamApp *pApp = oGetAppByID(g_pController, appId, false))
                {
                    // Only remove from the library if it's not already uninstalled
                    pApp->OwnershipFlags = k_EAppOwnershipFlags_None;
                    if(pApp->AppStateFlags == k_EAppStateUninstalled){
                        std::lock_guard<std::mutex> lock(g_removalMutex);
                        g_removedAppIds.insert(appId);
                    }
                }
                
                oMarkAppChange(g_pAppChangeSource, appId, EAppChangeFlags::AppInfoOrConfig);
            }
        }
        return oCSteamUIAppControllerRunFrame(pController);
    }
}

namespace Hooks_SteamUI
{
    void Install()
    {
        ARM_CAPTURE_U(GetAppByID);
        ARM_CAPTURE_U(MarkAppChange);

        RESOLVE_U(RepeatedFieldUint32_Add);

        HOOK_BEGIN();
        INSTALL_HOOK_U(FillInAppOverview);
        INSTALL_HOOK_U(BuildCompleteAppOverviewChange);
        INSTALL_HOOK_U(CSteamUIAppControllerRunFrame);
        HOOK_END();
    }

    void Uninstall()
    {
        {
            std::lock_guard<std::mutex> lock(g_removalMutex);
            g_pendingAdditions.clear();
            g_waitingForAppInfo.clear();
            g_pendingRemovals.clear();
            g_removedAppIds.clear();
        }
        UNHOOK_BEGIN();
        UNINSTALL_HOOK(FillInAppOverview);
        UNINSTALL_HOOK(BuildCompleteAppOverviewChange);
        UNINSTALL_HOOK(CSteamUIAppControllerRunFrame);
        UNHOOK_END();
    }

    void QueueRemoval(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_removalMutex);
        std::erase(g_pendingAdditions, appId);
        g_waitingForAppInfo.erase(appId);
        g_pendingRemovals.push_back(appId);
    }

    void QueueAddition(AppId_t appId)
    {
        if (!appId) return;

        std::lock_guard<std::mutex> lock(g_removalMutex);
        g_waitingForAppInfo.erase(appId);
        if (std::find(g_pendingAdditions.begin(), g_pendingAdditions.end(), appId) ==
            g_pendingAdditions.end())
        {
            g_pendingAdditions.push_back(appId);
            LOG_STEAMUI_DEBUG("QueueAddition: appId {} queued", appId);
        }
    }

    void CancelRemoval(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_removalMutex);
        g_waitingForAppInfo.erase(appId);
        std::erase(g_pendingRemovals, appId);
        g_removedAppIds.erase(appId);
    }
}
