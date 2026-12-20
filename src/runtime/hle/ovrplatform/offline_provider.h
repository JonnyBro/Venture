#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "hle/ovrplatform/provider.h"

namespace venture::ovrplatform {
// One add-on the install's own plan.json catalog lists (sku and, when Meta
// gave it, its IAP item id). Offline mode answers ownership for these without
// Meta, so every DLC of the install counts as purchased.
struct CatalogAddon {
  std::string sku, iap_id;
};
// The local profile's identity and DLC rules for offline mode, read from the
// environment the launcher sets for an offline launch. Empty values keep the
// defaults; an invalid one is ignored and named in `problems`, so the runtime
// log can say why a setting did not take.
struct OfflineSettings {
  Id user_id = 1000000000000001;
  std::string alias = "local", display_name = "Offline Player";
  // Whether the install's catalog add-ons answer as owned. Off leaves the
  // purchase list empty, as an install with no DLC would.
  bool own_dlcs = true;
  std::vector<std::string> problems;
};
// Reads VENTURE_OFFLINE_USER_ID, VENTURE_OFFLINE_USER_ALIAS,
// VENTURE_OFFLINE_USER_NAME and VENTURE_OFFLINE_OWN_DLCS through `get`, which
// returns null for a variable that is not set. Exposed for tests.
OfflineSettings offline_settings(const std::function<const char*(const char*)>& get);
// The offline Graph replies: 200 with canned data, so a game that asks for
// age, a user, leaderboards, achievements or invites finds nothing instead of
// an error. Exposed for tests.
HttpResponse offline_graph_response(const HttpRequest& request, const OfflineSettings& settings = {});
// Offline mode: a local profile that never contacts Meta. Games see a signed-in
// user and a successful entitlement, while anything that needs Meta's servers
// (IAP checkout, presence, leaderboards) answers as unavailable or empty. The
// catalog's add-ons answer as owned and unlocked unless the settings turn that
// off; an empty catalog keeps the empty purchase list. Used when the launch has
// no account and when the launcher starts a game in offline mode.
std::shared_ptr<Provider> offline_provider(AppIdentity, std::vector<CatalogAddon> catalog = {},
                                           OfflineSettings settings = {});
}  // namespace venture::ovrplatform
