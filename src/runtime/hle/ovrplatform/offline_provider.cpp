#include "hle/ovrplatform/offline_provider.h"

#include <charconv>
#include <nlohmann/json.hpp>

#include "common/log.h"
#include "hle/ovrplatform/model.h"
#include "hle/ovrplatform/request_args.h"

namespace venture::ovrplatform {
namespace {
using Json = nlohmann::json;

bool printable_name(std::string_view text) {
  if (text.empty() || text.size() > 64) return false;
  for (unsigned char c : text)
    if (c < 0x20 || c > 0x7e) return false;
  return true;
}

class Offline final : public Provider {
 public:
  Offline(AppIdentity app, std::vector<CatalogAddon> catalog, OfflineSettings settings)
      : app_(std::move(app)), catalog_(std::move(catalog)), settings_(std::move(settings)) {
    if (!settings_.own_dlcs) catalog_.clear();
  }
  Error prepare() override { return {}; }
  void declare_app_id(std::string_view id) override { app_.app_id = std::string(id); }
  Result entitlement(std::stop_token) override { return {}; }
  User user() const { return {settings_.user_id, settings_.alias, settings_.display_name}; }
  Result logged_in_user(std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    return {{}, user(), {}};
  }
  Result access_token(std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    return {{}, user(), "offline"};
  }
  Result user_proof(std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    return {{}, {}, "offline"};
  }
  // A local heartbeat: nothing is sent, but presence updates complete and the
  // game keeps calling them normally.
  Result heartbeat(std::string_view, std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    return {{}, {}, "3600"};
  }
  // Offline mode owns every add-on the install's catalog lists (unless the
  // settings turn that off): each answers as a durable, unexpired purchase, so
  // games unlock their DLC without Meta. The whole list is one page; there is
  // no next page. Store offers (names and prices) exist only on Meta's servers
  // and stay an empty, successful list.
  Model purchase_array() const {
    Model array{"PurchaseArray"};
    const auto grant = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    for (const auto &addon : catalog_) {
      std::uint64_t numeric = 0;
      if (!addon.iap_id.empty())
        std::from_chars(addon.iap_id.data(),
                        addon.iap_id.data() + addon.iap_id.size(), numeric);
      array.elements.push_back({"Purchase",
                                {{"PurchaseID", numeric},
                                 {"PurchaseStrID", addon.iap_id.empty() ? addon.sku : addon.iap_id},
                                 {"GrantTime", std::uint64_t(grant)},
                                 {"ExpirationTime", std::uint64_t(0)},
                                 {"DeveloperPayload", std::string()},
                                 {"ReportingId", std::string()},
                                 {"SKU", addon.sku},
                                 // DURABLE, as OVR_IAP.h's purchase types number them.
                                 {"Type", std::int32_t(1)}}});
    }
    return array;
  }
  Result service(std::string_view name, const RequestArgs& args,
                 std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    if (args.error) return {args.error};
    if (name == "ovr_User_Get") {
      Result r;
      r.model = user_model(settings_.user_id, settings_.alias, settings_.display_name);
      return r;
    }
    if (name == "ovr_User_GetOrgScopedID") {
      Result r;
      r.model = {"OrgScopedID", {{"ID", settings_.user_id}}};
      return r;
    }
    if (name == "ovr_UserAgeCategory_Get") {
      Result r;
      // AD: an adult account, so offline play is not age-gated.
      r.model = {"UserAccountAgeCategory", {{"AgeCategory", std::int32_t(3)}}};
      return r;
    }
    // The install's catalog add-ons answer as owned and unlocked; with an
    // empty catalog the list stays empty and successful, so games still start.
    if (name == "ovr_IAP_GetViewerPurchases" ||
        name == "ovr_IAP_GetViewerPurchasesDurableCache") {
      Result r;
      r.model = purchase_array();
      return r;
    }
    if (name == "ovr_IAP_GetNextPurchaseArrayPage" ||
        name == "ovr_IAP_GetProductsBySKU" ||
        name == "ovr_IAP_GetNextProductArrayPage") {
      // One page holds the whole list, so there is no next page; offers need
      // Meta's servers and answer empty.
      Result r;
      r.model = name == "ovr_IAP_GetNextPurchaseArrayPage" ? Model{"PurchaseArray"}
                                                           : Model{"ProductArray"};
      return r;
    }
    if (name == "ovr_IAP_ConsumePurchase") return {};
    // Checkout needs Meta's payment UI, exactly as on a standalone device.
    return {unsupported_operation(name)};
  }
  HttpResponse graph_request(HttpRequest request, std::stop_token stop) override {
    if (stop.stop_requested()) return {0, {}, failure(ErrorCode::cancelled)};
    return offline_graph_response(request, settings_);
  }

 private:
  AppIdentity app_;
  std::vector<CatalogAddon> catalog_;
  OfflineSettings settings_;
};
}  // namespace

OfflineSettings offline_settings(const std::function<const char*(const char*)>& get) {
  OfflineSettings out;
  auto value = [&](const char* name) -> std::string_view {
    const char* text = get(name);
    return text ? std::string_view(text) : std::string_view();
  };
  if (auto id = value("VENTURE_OFFLINE_USER_ID"); !id.empty()) {
    Id parsed = 0;
    auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), parsed);
    if (error == std::errc{} && end == id.data() + id.size() && parsed && valid_id(id))
      out.user_id = parsed;
    else
      out.problems.push_back("VENTURE_OFFLINE_USER_ID must be a nonzero number of digits");
  }
  if (auto alias = value("VENTURE_OFFLINE_USER_ALIAS"); !alias.empty()) {
    if (printable_name(alias)) out.alias = std::string(alias);
    else out.problems.push_back("VENTURE_OFFLINE_USER_ALIAS must be 1 to 64 printable ASCII characters");
  }
  if (auto name = value("VENTURE_OFFLINE_USER_NAME"); !name.empty()) {
    if (printable_name(name)) out.display_name = std::string(name);
    else out.problems.push_back("VENTURE_OFFLINE_USER_NAME must be 1 to 64 printable ASCII characters");
  }
  if (auto dlcs = value("VENTURE_OFFLINE_OWN_DLCS"); !dlcs.empty()) {
    if (dlcs == "0") out.own_dlcs = false;
    else if (dlcs != "1") out.problems.push_back("VENTURE_OFFLINE_OWN_DLCS must be 0 or 1");
  }
  return out;
}

HttpResponse offline_graph_response(const HttpRequest& request, const OfflineSettings& settings) {
  const auto& endpoint = request.endpoint;
  if (endpoint == "identity-age")
    return {200, R"({"age_category":"UNKNOWN"})", {}};
  if (endpoint == "identity-user") {
    // The configured local profile, so a game that reads the user through
    // Graph sees the same name the ovr_User_Get service gives it.
    Json body{{"id", request.id},
              {"alias", settings.alias},
              {"presence_status", "UNKNOWN"},
              {"org_scoped_id", request.id}};
    return {200, body.dump(), {}};
  }
  if (endpoint == "leaderboard-entries")
    return {200, R"({"data":[],"summary":{"total_count":0}})", {}};
  if (endpoint == "leaderboard-write")
    return {200, R"({"did_update":true,"updated_challenge_ids":[]})", {}};
  if (endpoint == "achievement-write") {
    Json body{{"api_name", ""}, {"just_unlocked", false}};
    for (const auto& [key, value] : request.parameters)
      if (key == "api_name") {
        body["api_name"] = value;
        break;
      }
    return {200, body.dump(), {}};
  }
  if (endpoint == "social-send-invites") return {200, R"({"invites":[]})", {}};
  if (endpoint == "iap-consume") return {200, R"({})", {}};
  return {200, R"({"data":[]})", {}};
}

std::shared_ptr<Provider> offline_provider(AppIdentity app,
                                           std::vector<CatalogAddon> catalog,
                                           OfflineSettings settings) {
  return std::make_shared<Offline>(std::move(app), std::move(catalog), std::move(settings));
}
}  // namespace venture::ovrplatform
