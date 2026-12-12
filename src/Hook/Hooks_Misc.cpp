#include "Hooks_Misc.h"
#include "HookMacros.h"
#include "Utils/HookSupport/VehCommon.h"
#include "dllmain.h"
#include <mutex>

namespace {
    // ── Resolve-only functions ─────────────────────────────────────
    RESOLVE_FUNC(CUtlBufferEnsureCapacity, void*, CUtlBuffer* pCUtlBuffer, uint32 newCapacity);

    // ── VEH-captured functions (one-shot int3) ───────────────────────────────
    // On int3 hit, ctx->Rcx is stored to the named output variable.
    CAPTURE_THIS_FUNC(GetAppIDForCurrentPipe, AppId_t,      g_steamEngine,    void*);
    RESOLVE_FUNC(GetAppDataFromAppInfo, int64, void* pCache, AppId_t appId,
                 const char* key, uint8* out, int32 outSize);
    std::atomic<void*> g_pCAppInfoCache{nullptr};

    // Assumes one game at a time.  Set by SpawnProcess VEH when -onlinefix
    // is detected; cleared when a non-onlinefix game launches.
    AppId_t   g_OnlineFixRealAppId;
    // True once the game starts SteamNetworkingSockets P2P (see GetAppID handler).
    bool      g_NetworkingSocketsActive;
    std::unordered_map<AppId_t, std::string> g_GameNameCache;
    std::mutex g_appInfoKindMutex;
    std::unordered_map<AppId_t, bool> g_picsAppIds;


    // ── SpawnProcess interception ────────────────────────────────────────────
    // CUser_SpawnProcess(pCUser, pExePath, pCommandLine, pWorkingDir,
    //                    pGameID, ...)
    // arg1=pCUser, arg2=pExePath, arg3=pCommandLine, arg4=pWorkingDir
    // arg5=pGameID (CGameID*; low 24 bits = AppId)
    static void OnSpawnProcessHit(OSTPlatform::Trap::Context& ctx, const VehCommon::Int3Site& /*site*/) {
        CGameID* pGameID = VehCommon::GetArg<CGameID*>(ctx, 5);
        AppId_t appId = static_cast<AppId_t>(pGameID->AppID(true));
        const char* cmdLine = VehCommon::GetArg<const char*>(ctx, 3);

        if (LuaConfig::HasDepot(appId) && cmdLine && strstr(cmdLine, "-onlinefix")) 
        {
            g_OnlineFixRealAppId = appId;
            g_NetworkingSocketsActive = false;
            pGameID->SetAppID(kOnlineFixAppId);
            LOG_MISC_INFO("SpawnProcess: appid {} -> {}, cmd=\"{}\"",appId, kOnlineFixAppId, cmdLine);
        } else {
            g_OnlineFixRealAppId = 0;
        }
    }

    // ── SteamController_OptedInMask ──────────────────────────────────────────
    // Called by CUser_BuildSpawnEnvBlock with pGameID's appid to
    // compute EnableConfiguratorSupport and the SDL_* env vars.
    // With 480 the spawned game inherits Spacewar's Steam Input
    // opt-in and gameoverlayrenderer hijacks the XInput stream.
    HOOK_FUNC(OptedInMask, int64,void* pThis, AppId_t appId)
    {
        if (appId == kOnlineFixAppId && g_OnlineFixRealAppId) {
            LOG_MISC_INFO("OptedInMask: appid {} -> {}",appId, g_OnlineFixRealAppId);
            appId = g_OnlineFixRealAppId;
        }
        return oOptedInMask(pThis, appId);
    }

    // ── CUser_BuildSpawnEnvBlock ─────────────────────────────────────────────
    // pOverlayCGameID drives SteamOverlayGameId, which the in-game
    // overlay reads for screenshot tags, community URLs, and asset
    // selection.  pCGameID drives SteamGameId / SteamAppId; leave it
    // at 480 so the in-game ownership bypass holds.
    HOOK_FUNC(BuildSpawnEnvBlock, int64,
              void* pThis, CGameID* pCGameID, void* a3, void* env,
              CGameID* pOverlayCGameID, void* a6, int a7,
              void* a8, void* a9, unsigned int a10, char a11)
    {
        if (g_OnlineFixRealAppId && pOverlayCGameID
            && pOverlayCGameID->AppID(true) == kOnlineFixAppId) 
        {
            LOG_MISC_INFO("BuildSpawnEnvBlock: SetAppID in OverlayCGameID {} -> {}",
                          pOverlayCGameID->AppID(true), g_OnlineFixRealAppId);
            pOverlayCGameID->SetAppID(g_OnlineFixRealAppId);
        }
        return oBuildSpawnEnvBlock(pThis, pCGameID, a3, env,
                                    pOverlayCGameID, a6, a7,
                                    a8, a9, a10, a11);
    }

    // CAppInfoCache::GetOrAddAppData
    // Unresolved does not mean unknown: setting bSkipFlag here suppresses
    // Steam's pending appinfo work for actual apps as well as depots. Let the
    // native PICS response handler set that flag for explicit unknown_appids.
    HOOK_FUNC(GetOrAddAppData,CAppData*,void* pCache, AppId_t appId,bool bCreate)
    {
        void* expected = nullptr;
        if (pCache && g_pCAppInfoCache.compare_exchange_strong(
                expected, pCache, std::memory_order_release, std::memory_order_relaxed))
            LOG_MISC_INFO("GetOrAddAppData: captured CAppInfoCache {}", pCache);

        CAppData* pData = oGetOrAddAppData(pCache, appId, bCreate);
        if (pData && LuaConfig::HasDepot(appId, false))
        {
            if (!pData->HasEmptyAppInfoSha())
                Hooks_Misc::ObservePicsAppId(appId, true);
            else if (!bCreate && pData->IsUnresolvedAppInfo())
            {
                LOG_MISC_DEBUG("GetOrAddAppData: marking unresolved configured ID {} skip_flag=true", appId);
                pData->bSkipFlag = true;
            }
        }
        return pData;
    }
}

namespace Hooks_Misc {
    void Install() {
        RESOLVE_C(CUtlBufferEnsureCapacity);
        RESOLVE_C(GetAppDataFromAppInfo);
        g_pCAppInfoCache.store(nullptr, std::memory_order_release);

        ARM_CAPTURE_C(GetAppIDForCurrentPipe);

        ARM_INT3_C(SpawnProcess, true, &OnSpawnProcessHit, nullptr);

        HOOK_BEGIN();
        INSTALL_HOOK_C(BuildSpawnEnvBlock);
        INSTALL_HOOK_C(OptedInMask);
        // Observe resolved app metadata without mutating native pending flags.
        INSTALL_HOOK_C(GetOrAddAppData);
        HOOK_END();
    }

    void Uninstall() {
        g_pCAppInfoCache.store(nullptr, std::memory_order_release);
        UNHOOK_BEGIN();
        UNINSTALL_HOOK(BuildSpawnEnvBlock);
        UNINSTALL_HOOK(OptedInMask);
        UNINSTALL_HOOK(GetOrAddAppData);
        UNHOOK_END();
    }

    AppId_t GetAppIDForCurrentPipeWrap() {
        if (!CAPTURE_READY(GetAppIDForCurrentPipe)) {
            LOG_MISC_WARN("GetAppIDForCurrentPipeWrap called before capture — returning 0");
            return 0;
        }
        auto appid = oGetAppIDForCurrentPipe(g_steamEngine);
        if (!appid) {
            LOG_MISC_TRACE("GetAppIDForCurrentPipeWrap: AppId=0(Not GamePipe)");
        } else {
            LOG_MISC_TRACE("GetAppIDForCurrentPipeWrap: AppId={}", appid);
        }
        return appid;
    }

    
    AppId_t ResolveAppId() {
        if (g_OnlineFixRealAppId) return g_OnlineFixRealAppId;
        return GetAppIDForCurrentPipeWrap();
    }

    bool IsOnlineFixActive() {
        return g_OnlineFixRealAppId != 0;
    }

    void NotifyNetworkingSocketsUsed() {
        if (g_OnlineFixRealAppId && !g_NetworkingSocketsActive) {
            g_NetworkingSocketsActive = true;
            LOG_MISC_INFO("NetworkingSockets active: GetAppID now reports 480 for cert match");
        }
    }

    bool ShouldReportOnlineFixAppId() {
        return g_OnlineFixRealAppId != 0 && g_NetworkingSocketsActive;
    }
    
    bool EnsureBufferCapacity(CUtlBuffer* pWrite, uint32 newCapacity,bool updatePut)
    {
        if (oCUtlBufferEnsureCapacity) {
            LOG_MISC_DEBUG("Before ensuring CUtlBuffer capacity: {}", pWrite->DebugString());
            oCUtlBufferEnsureCapacity(pWrite, newCapacity);
            LOG_MISC_DEBUG("After ensuring CUtlBuffer capacity: {}", pWrite->DebugString());
            if(updatePut) pWrite->m_Put = newCapacity;
            return true;
        }
        LOG_MISC_WARN("EnsureBufferCapacity: oCUtlBufferEnsureCapacity not resolved");
        return false;
    }

    // ── Game name ────────────────────────────────────────────────
    std::string GetGameNameByAppID(AppId_t appId)
    {
        auto it = g_GameNameCache.find(appId);
        if (it != g_GameNameCache.end()) return it->second;

        std::string name;

        void* pAppInfoCache = g_pCAppInfoCache.load(std::memory_order_acquire);
        if (pAppInfoCache && oGetAppDataFromAppInfo) {
            char buf[256] = {};
            // "common/name" triggers auto-localization: the function detects
            // prefix "common" (keyType=2) + key "name", then tries
            // "name_localized/<current_lang>" before falling back to "name".
            // Returns strlen+1 on success, -1 on failure.
            int64 len = oGetAppDataFromAppInfo(pAppInfoCache, appId, "common/name",
                reinterpret_cast<uint8*>(buf), sizeof(buf));
            if (len > 1)
                name.assign(buf, static_cast<size_t>(len - 1));
        }

        LOG_MISC_DEBUG("GetGameNameByAppID({}): {}", appId, name);
        g_GameNameCache[appId] = name;
        return name;
    }

    bool IsAppInfoId(AppId_t appId)
    {
        bool explicitlyUnknown = false;
        {
            std::lock_guard lock(g_appInfoKindMutex);
            const auto it = g_picsAppIds.find(appId);
            if (it != g_picsAppIds.end())
            {
                if (it->second) return true;
                explicitlyUnknown = true;
            }
        }
        void* pAppInfoCache = g_pCAppInfoCache.load(std::memory_order_acquire);
        if (appId == 0 || !pAppInfoCache || !oGetAppDataFromAppInfo)
            return false;

        // Appinfo's common/name is present for ordinary app records but is
        // absent for depot-only IDs. Do not cache misses: a PICS response may
        // populate the cache later in the same Steam session.
        char name[256] = {};
        const int64 len = oGetAppDataFromAppInfo(
            pAppInfoCache, appId, "common/name",
            reinterpret_cast<uint8*>(name), static_cast<int32>(sizeof(name)));
        if (len > 1)
        {
            if (explicitlyUnknown)
                ObservePicsAppId(appId, true);
            return true;
        }
        return false;
    }

    bool IsDepotOnlyId(AppId_t appId)
    {
        std::lock_guard lock(g_appInfoKindMutex);
        const auto it = g_picsAppIds.find(appId);
        return it != g_picsAppIds.end() && !it->second;
    }

    bool ObservePicsAppId(AppId_t appId, bool exists)
    {
        if (!appId) return false;
        std::lock_guard lock(g_appInfoKindMutex);
        const auto it = g_picsAppIds.find(appId);
        if (it != g_picsAppIds.end() && it->second == exists) return false;
        g_picsAppIds.insert_or_assign(appId, exists);
        LOG_MISC_INFO("Appinfo classification: id={} kind={} (PICS/local cache)",
                      appId, exists ? "app" : "depot-only");
        return true;
    }

}
