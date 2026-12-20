#include "common/log.h"
#include "common/meta/store.h"
#include "common/paths.h"
#include "core/address_space.h"
#include "core/linker.h"
#include "core/process.h"
#include "hle/ovrplatform/asset_service.h"
#include "hle/ovrplatform/broker.h"
#include "hle/ovrplatform/emulated.h"
#include "hle/ovrplatform/offline_provider.h"
#include "hle/ovrplatform/hle.h"
#include "hle/ovrplatform/progression.h"
#include "common/environment.h"
#include <set>

namespace venture::ovrplatform {
void register_a32_adapters(std::span<const Export> extra);
std::unique_ptr<Session> make_runtime_session(const AppIdentity& app) {
  return make_runtime_session(app, {}, {});
}
std::unique_ptr<Session> make_runtime_session(
    const AppIdentity& app, const std::filesystem::path& install,
    std::shared_ptr<PipeChannel> channel) {
  auto http = meta_http_transport();
  const bool offline = process_config().platform_offline ||
                       process_config().account_key == "local";
  // The offline profile's identity and DLC rules, read once from the launch
  // environment. Only an offline launch uses them.
  OfflineSettings settings;
  if (offline)
    settings = offline_settings([](const char* name) { return environment::getenv(name); });
  // Offline mode owns the install's own catalog: its add-ons answer as
  // purchased to the game's purchase queries, and the asset service lists
  // them without a Meta read. A plan the runtime cannot read leaves both
  // answers empty, as before. With the DLC rule off, both stay empty.
  std::vector<CatalogAddon> catalog;
  std::set<std::string> owned;
  if (offline && settings.own_dlcs && !install.empty())
    try {
      auto plan = meta::parse_plan(paths::read_json(install / "plan.json"));
      for (const auto& file : plan.files) {
        if (file.sku.empty() || !owned.insert(file.sku).second)
          continue;
        catalog.push_back({file.sku, file.iap_id});
      }
    } catch (...) {
    }
  std::shared_ptr<Provider> provider;
  if (offline) {
    for (const auto& problem : settings.problems)
      log::warn("accounts", "Offline setting ignored: {}", problem);
    log::info("accounts", "Offline mode: local user id={} name={}, DLC {}",
              settings.user_id, settings.display_name, settings.own_dlcs ? "owned" : "off");
    provider = offline_provider(app, std::move(catalog), std::move(settings));
  } else if (channel) {
    provider = brokered_provider(app, process_config().account_key, channel, http);
  } else {
    provider = owned_library_provider(app, runtime_secret_store(process_config().account_key), http);
    log::warn("accounts",
              "CLI credential fallback: the launching account's profile token is "
              "readable by game code. Use the launcher for credential isolation.");
  }
  auto session = make_runtime_session(app, provider);
  if (!install.empty()) {
    auto state = paths::data_dir() / "accounts" / process_config().account_key /
                 "platform" / app.app_id / "language.json";
    // Offline: every catalogued add-on counts as owned, so the game's asset
    // list keeps its DLC, and no Meta read happens; an unreadable plan keeps
    // gated content hidden, as a failed online read would. Online this reads
    // the account's real purchases.
    AssetOwnershipReader ownership =
        offline
            ? [owned](std::stop_token) { return AssetOwnership{Error{}, owned}; }
            : asset_ownership_reader(provider, http);
    register_asset_handlers(
        *session, std::make_shared<AssetService>(
                      app, install, process_config().guest_obb_dir(),
                      std::move(ownership), channel, state,
                      process_config().obb_dir));
  }
  return session;
}
std::unique_ptr<Session> make_runtime_session(
    const AppIdentity& app, std::shared_ptr<Provider> provider) {
  Memory memory{
      [](std::size_t size) {
        return AddressSpace::get().allocate(size, kProtRead | kProtWrite,
                                            "[ovrplatform]");
      },
      [](Handle address) { AddressSpace::get().free(address); },
  };
  auto session = std::make_unique<Session>(
      app, std::move(provider),
      std::move(memory));
  register_emulated_handlers(*session, app,
                             paths::data_dir() / "accounts" / process_config().account_key / "platform" / app.app_id);
  ProgressionPolicy policy;
  policy.leaderboard_writes = process_config().platform_leaderboard_writes;
  register_progression_handlers(*session, policy);
  const auto& config = process_config();
  register_cloud_storage_handler(*session, config.guest_external_files_dir() + "/cloud/data",
                                 config.data_dir.empty() ? std::filesystem::path{}
                                     : config.data_dir / "external-data" / "files" / "cloud" / "data");
  return session;
}
std::shared_ptr<HleLibrary> make_library(Session& session, std::span<const Export> extra) {
  const bool a32 = process_config().isa() == GuestIsa::a32;
  if (a32) register_a32_adapters(extra);
  auto library = std::make_shared<HleLibrary>(
      "libovrplatformloader.so",
      std::vector<std::string>{"ovrplatformloader", "ovrplatformloader.so",
                               "libovrplatformloader", "ovrplatform",
                               "libovrplatform.so"});
  // Meta's loader under any file name (Tomahawk's libovr_custom.so in Wizherd)
  // is the same C API; mapped, it fails to find the Quest platform driver.
  library->set_identity({"ovr_PlatformInitializeAndroid", "ovr_PopMessage",
                         "ovr_FreeMessage", "ovr_Message_GetType"});
  // Each copy binds its own entry points (A32 copies keep the shared slot:
  // its adapters dispatch by the slot's export table).
  if (!a32)
    library->set_copy_factory([&session](const HleLibrary& slot, const std::string& soname) {
      return make_loader_copy(session, slot, soname);
    });
  for (const auto& entry : exports())
    library->add_function(entry.name,
                          hle::make_thunk(library->soname(), entry.name,
                                          entry.handler, &session));
  for (const auto& entry : extra)
      library->add_function(entry.name,
                            hle::make_thunk(library->soname(), entry.name,
                                            entry.handler, &session));
  return library;
}
void register_library(Session& session, std::span<const Export> extra) {
  Linker::get().register_hle_library(make_library(session, extra));
}
}  // namespace venture::ovrplatform
