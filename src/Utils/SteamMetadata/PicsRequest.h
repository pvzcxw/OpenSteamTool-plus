#pragma once

#include "steam_messages.pb.h"

#include <cstdint>
#include <unordered_set>
#include <utility>
#include <vector>

namespace PicsRequest {
    using ConfiguredApp = std::pair<uint32_t, uint64_t>;
    constexpr int kMaxExpandedApps = 64;

    // Amend the request belonging to Steam's registered UpdatesJob. Sending a
    // second frame with its jobid_source produces unrelated replies to one job.
    // Leave large refresh batches untouched: forcing their entire contents to
    // full data makes routine metadata refreshes unnecessarily expensive.
    inline bool Amend(CMsgClientPICSProductInfoRequest& request,
                      const std::vector<ConfiguredApp>& configured)
    {
        if (configured.empty() || request.apps_size() > kMaxExpandedApps)
            return false;

        auto amended = request;
        bool changed = false;
        bool hasConfigured = false;
        for (const auto& [appId, token] : configured)
        {
            if (!appId) continue;
            CMsgClientPICSProductInfoRequest::AppInfo* existing = nullptr;
            for (auto& app : *amended.mutable_apps())
            {
                if (app.appid() == appId)
                {
                    existing = &app;
                    break;
                }
            }

            if (existing)
            {
                hasConfigured = true;
                if (token && (!existing->has_access_token() || !existing->access_token()))
                {
                    existing->set_access_token(token);
                    changed = true;
                }
                continue;
            }

            // Never publish a partially expanded batch. The native package
            // appinfo walk can issue the remaining IDs in its following jobs.
            if (amended.apps_size() == kMaxExpandedApps) return false;
            auto* app = amended.add_apps();
            app->set_appid(appId);
            if (token) app->set_access_token(token);
            changed = true;
            hasConfigured = true;
        }
        if (!hasConfigured) return false;
        changed = changed || !amended.has_meta_data_only() || amended.meta_data_only();
        if (!changed) return false;
        amended.set_meta_data_only(false);
        request.Swap(&amended);
        return true;
    }
}
