#include "location_linux_parse.h"

#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace huxerui::location::detail {
namespace {

using Code = LocationErrorCode;

constexpr auto geoclue_service = "org.freedesktop.GeoClue2";
constexpr auto geoclue_manager_path = "/org/freedesktop/GeoClue2/Manager";
constexpr auto geoclue_manager_iface = "org.freedesktop.GeoClue2.Manager";
constexpr auto geoclue_client_iface = "org.freedesktop.GeoClue2.Client";
constexpr auto geoclue_location_iface = "org.freedesktop.GeoClue2.Location";

constexpr auto portal_service = "org.freedesktop.portal.Desktop";
constexpr auto portal_path = "/org/freedesktop/portal/desktop";
constexpr auto portal_location_iface = "org.freedesktop.portal.Location";
constexpr auto portal_request_iface = "org.freedesktop.portal.Request";
constexpr auto portal_session_iface = "org.freedesktop.portal.Session";

constexpr auto dbus_properties_iface = "org.freedesktop.DBus.Properties";
constexpr int dbus_timeout_ms = 5000;

struct GErrorGuard {
  GError* value = nullptr;
  ~GErrorGuard() { g_clear_error(&value); }

  bool Denied() const {
    return value && (g_error_matches(value, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED) ||
                     g_error_matches(value, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED));
  }

  bool Missing() const {
    return value && (g_error_matches(value, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) ||
                     g_error_matches(value, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
                     g_error_matches(value, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
                     g_error_matches(value, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED));
  }

  LocationError ToLocationError(Code fallback) const {
    Code code = Denied() ? Code::PermissionDenied : Missing() ? Code::Unavailable : fallback;
    auto err = Error(code);
    if (value && value->message) {
      err.message += " ";
      err.message += value->message;
    }
    return err;
  }
};

struct GObjectUnref {
  void operator()(void* ptr) const {
    if (ptr) g_object_unref(ptr);
  }
};

using ConnectionPtr = std::unique_ptr<GDBusConnection, GObjectUnref>;
using CancellablePtr = std::unique_ptr<GCancellable, GObjectUnref>;
using VariantPtr = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

bool IsSandboxed() {
  if (const char* force = std::getenv("HUXERUI_LOCATION_USE_PORTAL"); force && std::string_view(force) == "1") {
    return true;
  }
  if (access("/.flatpak-info", F_OK) == 0) return true;
  if (const char* flatpak = std::getenv("FLATPAK_ID"); flatpak && *flatpak) return true;
  if (const char* snap = std::getenv("SNAP"); snap && *snap) return true;
  return false;
}

std::string DeriveDesktopId() {
  if (const char* env_id = std::getenv("HUXERUI_DESKTOP_ID"); env_id && *env_id) {
    return env_id;
  }
  if (const char* flatpak = std::getenv("FLATPAK_ID"); flatpak && *flatpak) {
    return flatpak;
  }
  std::error_code ec;
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !exe.empty()) {
    const auto name = exe.filename().string();
    if (!name.empty()) return name;
  }
  return "org.huxerui.app";
}

bool NameAvailableOnBus(GBusType bus_type, const char* bus_name) {
  GErrorGuard err;
  ConnectionPtr conn(g_bus_get_sync(bus_type, nullptr, &err.value));
  if (!conn) return false;

  VariantPtr reply(
      g_dbus_connection_call_sync(conn.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                  "org.freedesktop.DBus", "NameHasOwner",
                                  g_variant_new("(s)", bus_name), G_VARIANT_TYPE("(b)"),
                                  G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &err.value),
      g_variant_unref);
  if (reply) {
    gboolean owned = FALSE;
    g_variant_get(reply.get(), "(b)", &owned);
    if (owned) return true;
  }

  g_clear_error(&err.value);
  VariantPtr activatable(
      g_dbus_connection_call_sync(conn.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                  "org.freedesktop.DBus", "ListActivatableNames",
                                  nullptr, G_VARIANT_TYPE("(as)"),
                                  G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &err.value),
      g_variant_unref);
  if (!activatable) return false;

  GVariantIter* iter = nullptr;
  g_variant_get(activatable.get(), "(as)", &iter);
  const gchar* name = nullptr;
  bool found = false;
  while (g_variant_iter_loop(iter, "&s", &name)) {
    if (name && std::string_view(name) == bus_name) {
      found = true;
      break;
    }
  }
  g_variant_iter_free(iter);
  return found;
}

struct SessionBase {
  std::mutex mutex;
  bool stopped = false;
  bool one_shot = false;
  LocationCallback callback;
  GMainContext* context = nullptr;
  GMainLoop* loop = nullptr;
  CancellablePtr cancellable;
  std::thread worker;

  SessionBase(LocationCallback cb, bool single)
      : one_shot(single), callback(std::move(cb)), cancellable(g_cancellable_new()) {}

  void Emit(LocationResult<LocationFix> result, bool terminal) {
    LocationCallback cb;
    {
      std::lock_guard lock(mutex);
      if (stopped || !callback) return;
      cb = callback;
      if (terminal || one_shot) {
        stopped = true;
        callback = {};
        if (loop) g_main_loop_quit(loop);
      }
    }
    cb(std::move(result));
  }

  void StopAndJoin() {
    {
      std::lock_guard lock(mutex);
      stopped = true;
      callback = {};
      if (cancellable) g_cancellable_cancel(cancellable.get());
      if (loop) g_main_loop_quit(loop);
    }
    if (worker.joinable()) {
      if (worker.get_id() == std::this_thread::get_id()) {
        worker.detach();
      } else {
        worker.join();
      }
    }
  }
};

void RunPortalSession(const std::shared_ptr<SessionBase>& session, StreamConfig config) {
  GMainContext* ctx = g_main_context_new();
  g_main_context_push_thread_default(ctx);
  GMainLoop* loop = g_main_loop_new(ctx, FALSE);
  {
    std::lock_guard lock(session->mutex);
    session->context = ctx;
    session->loop = loop;
    if (session->stopped) {
      g_main_loop_unref(loop);
      g_main_context_pop_thread_default(ctx);
      g_main_context_unref(ctx);
      return;
    }
  }

  GErrorGuard err;
  ConnectionPtr conn(g_bus_get_sync(G_BUS_TYPE_SESSION, session->cancellable.get(), &err.value));
  if (!conn) {
    session->Emit(LocationResult<LocationFix>::Failure(err.ToLocationError(Code::Unavailable)), true);
  } else {
    static std::atomic<std::uint64_t> token_seq{1};
    const auto token = "huxerui_loc_" + std::to_string(getpid()) + "_" + std::to_string(token_seq++);

    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts, "{sv}", "session_handle_token", g_variant_new_string(token.c_str()));
    g_variant_builder_add(&opts, "{sv}", "distance-threshold",
                          g_variant_new_uint32(static_cast<guint32>(std::max(0.0, config.min_distance_metres))));
    g_variant_builder_add(&opts, "{sv}", "time-threshold",
                          g_variant_new_uint32(static_cast<guint32>(std::max<std::int64_t>(0, config.min_interval.count() / 1000))));
    g_variant_builder_add(&opts, "{sv}", "accuracy", g_variant_new_uint32(MapPortalAccuracyLevel(config.accuracy)));

    VariantPtr created(
        g_dbus_connection_call_sync(conn.get(), portal_service, portal_path, portal_location_iface,
                                    "CreateSession", g_variant_new("(a{sv})", &opts), G_VARIANT_TYPE("(o)"),
                                    G_DBUS_CALL_FLAGS_NONE, dbus_timeout_ms, session->cancellable.get(), &err.value),
        g_variant_unref);
    if (!created) {
      session->Emit(LocationResult<LocationFix>::Failure(err.ToLocationError(Code::StartFailed)), true);
    } else {
      const gchar* session_path_raw = nullptr;
      g_variant_get(created.get(), "(&o)", &session_path_raw);
      std::string session_path = session_path_raw ? session_path_raw : "";

      struct PortalContext {
        std::shared_ptr<SessionBase> session;
        std::string session_path;
      };
      auto pctx = std::make_unique<PortalContext>(PortalContext{session, session_path});

      const guint loc_sub = g_dbus_connection_signal_subscribe(
          conn.get(), portal_service, portal_location_iface, "LocationUpdated", portal_path, nullptr,
          G_DBUS_SIGNAL_FLAGS_NONE,
          [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
             gpointer user_data) {
            auto* ctx_ptr = static_cast<PortalContext*>(user_data);
            const gchar* path = nullptr;
            GVariant* dict = nullptr;
            g_variant_get(params, "(&o@a{sv})", &path, &dict);
            VariantPtr dict_guard(dict, g_variant_unref);
            if (!path || ctx_ptr->session_path != path) return;
            if (auto fix = ParseLinuxLocationDict(dict_guard.get())) {
              ctx_ptr->session->Emit(LocationResult<LocationFix>::Success(std::move(*fix)), false);
            }
          },
          pctx.get(), nullptr);

      GVariantBuilder start_opts;
      g_variant_builder_init(&start_opts, G_VARIANT_TYPE_VARDICT);
      const auto req_token = token + "_req";
      g_variant_builder_add(&start_opts, "{sv}", "handle_token", g_variant_new_string(req_token.c_str()));

      VariantPtr started(
          g_dbus_connection_call_sync(conn.get(), portal_service, portal_path, portal_location_iface,
                                      "Start", g_variant_new("(osa{sv})", session_path.c_str(), "", &start_opts),
                                      G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, dbus_timeout_ms,
                                      session->cancellable.get(), &err.value),
          g_variant_unref);

      guint resp_sub = 0;
      if (!started) {
        session->Emit(LocationResult<LocationFix>::Failure(err.ToLocationError(Code::StartFailed)), true);
      } else {
        const gchar* req_path = nullptr;
        g_variant_get(started.get(), "(&o)", &req_path);
        if (req_path && *req_path) {
          resp_sub = g_dbus_connection_signal_subscribe(
              conn.get(), portal_service, portal_request_iface, "Response", req_path, nullptr,
              G_DBUS_SIGNAL_FLAGS_NONE,
              [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
                 gpointer user_data) {
                auto* ctx_ptr = static_cast<PortalContext*>(user_data);
                guint32 response = 0;
                GVariant* results = nullptr;
                g_variant_get(params, "(u@a{sv})", &response, &results);
                if (results) g_variant_unref(results);
                if (response == 1) {
                  ctx_ptr->session->Emit(
                      LocationResult<LocationFix>::Failure(Error(Code::PermissionDenied)), true);
                } else if (response != 0) {
                  ctx_ptr->session->Emit(
                      LocationResult<LocationFix>::Failure(Error(Code::Unavailable)), true);
                }
              },
              pctx.get(), nullptr);
        }
        g_main_loop_run(loop);
      }

      if (resp_sub) g_dbus_connection_signal_unsubscribe(conn.get(), resp_sub);
      if (loc_sub) g_dbus_connection_signal_unsubscribe(conn.get(), loc_sub);
      if (!session_path.empty()) {
        GErrorGuard close_err;
        VariantPtr closed(
            g_dbus_connection_call_sync(conn.get(), portal_service, session_path.c_str(), portal_session_iface,
                                        "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr,
                                        &close_err.value),
            g_variant_unref);
      }
    }
  }

  {
    std::lock_guard lock(session->mutex);
    session->loop = nullptr;
    session->context = nullptr;
  }
  g_main_loop_unref(loop);
  g_main_context_pop_thread_default(ctx);
  g_main_context_unref(ctx);
}

void RunGeoClueSession(const std::shared_ptr<SessionBase>& session, StreamConfig config) {
  GMainContext* ctx = g_main_context_new();
  g_main_context_push_thread_default(ctx);
  GMainLoop* loop = g_main_loop_new(ctx, FALSE);
  {
    std::lock_guard lock(session->mutex);
    session->context = ctx;
    session->loop = loop;
    if (session->stopped) {
      g_main_loop_unref(loop);
      g_main_context_pop_thread_default(ctx);
      g_main_context_unref(ctx);
      return;
    }
  }

  GErrorGuard err;
  ConnectionPtr conn(g_bus_get_sync(G_BUS_TYPE_SYSTEM, session->cancellable.get(), &err.value));
  if (!conn) {
    session->Emit(LocationResult<LocationFix>::Failure(err.ToLocationError(Code::Unavailable)), true);
  } else {
    VariantPtr client_reply(
        g_dbus_connection_call_sync(conn.get(), geoclue_service, geoclue_manager_path, geoclue_manager_iface,
                                    "GetClient", nullptr, G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
                                    dbus_timeout_ms, session->cancellable.get(), &err.value),
        g_variant_unref);
    if (!client_reply) {
      session->Emit(LocationResult<LocationFix>::Failure(err.ToLocationError(Code::StartFailed)), true);
    } else {
      const gchar* client_path_raw = nullptr;
      g_variant_get(client_reply.get(), "(&o)", &client_path_raw);
      std::string client_path = client_path_raw ? client_path_raw : "";

      auto set_prop = [&](const char* prop, GVariant* value) -> bool {
        GErrorGuard prop_err;
        VariantPtr r(g_dbus_connection_call_sync(
                         conn.get(), geoclue_service, client_path.c_str(), dbus_properties_iface, "Set",
                         g_variant_new("(ssv)", geoclue_client_iface, prop, value), nullptr,
                         G_DBUS_CALL_FLAGS_NONE, dbus_timeout_ms, session->cancellable.get(), &prop_err.value),
                     g_variant_unref);
        return static_cast<bool>(r);
      };

      const auto desktop_id = DeriveDesktopId();
      set_prop("DesktopId", g_variant_new_string(desktop_id.c_str()));
      set_prop("RequestedAccuracyLevel", g_variant_new_uint32(MapGeoClueAccuracyLevel(config.accuracy)));
      set_prop("DistanceThreshold",
               g_variant_new_uint32(static_cast<guint32>(std::max(0.0, config.min_distance_metres))));
      set_prop("TimeThreshold",
               g_variant_new_uint32(static_cast<guint32>(std::max<std::int64_t>(0, config.min_interval.count() / 1000))));

      struct GeoClueContext {
        std::shared_ptr<SessionBase> session;
        GDBusConnection* conn;
      };
      auto gctx = std::make_unique<GeoClueContext>(GeoClueContext{session, conn.get()});

      const guint loc_sub = g_dbus_connection_signal_subscribe(
          conn.get(), geoclue_service, geoclue_client_iface, "LocationUpdated", client_path.c_str(), nullptr,
          G_DBUS_SIGNAL_FLAGS_NONE,
          [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
             gpointer user_data) {
            auto* ctx_ptr = static_cast<GeoClueContext*>(user_data);
            const gchar* old_loc = nullptr;
            const gchar* new_loc = nullptr;
            g_variant_get(params, "(&o&o)", &old_loc, &new_loc);
            if (!new_loc || !*new_loc || std::string_view(new_loc) == "/") return;

            GErrorGuard props_err;
            VariantPtr props(
                g_dbus_connection_call_sync(ctx_ptr->conn, geoclue_service, new_loc, dbus_properties_iface,
                                            "GetAll", g_variant_new("(s)", geoclue_location_iface),
                                            G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, dbus_timeout_ms,
                                            ctx_ptr->session->cancellable.get(), &props_err.value),
                g_variant_unref);
            if (!props) return;
            GVariant* dict = nullptr;
            g_variant_get(props.get(), "(@a{sv})", &dict);
            VariantPtr dict_guard(dict, g_variant_unref);
            if (auto fix = ParseLinuxLocationDict(dict_guard.get())) {
              ctx_ptr->session->Emit(LocationResult<LocationFix>::Success(std::move(*fix)), false);
            }
          },
          gctx.get(), nullptr);

      VariantPtr started(
          g_dbus_connection_call_sync(conn.get(), geoclue_service, client_path.c_str(), geoclue_client_iface,
                                      "Start", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, dbus_timeout_ms,
                                      session->cancellable.get(), &err.value),
          g_variant_unref);
      if (!started) {
        session->Emit(LocationResult<LocationFix>::Failure(err.ToLocationError(Code::StartFailed)), true);
      } else {
        g_main_loop_run(loop);
        GErrorGuard stop_err;
        VariantPtr stopped(
            g_dbus_connection_call_sync(conn.get(), geoclue_service, client_path.c_str(), geoclue_client_iface,
                                        "Stop", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr,
                                        &stop_err.value),
            g_variant_unref);
      }

      if (loc_sub) g_dbus_connection_signal_unsubscribe(conn.get(), loc_sub);
      if (!client_path.empty()) {
        GErrorGuard del_err;
        VariantPtr deleted(
            g_dbus_connection_call_sync(conn.get(), geoclue_service, geoclue_manager_path, geoclue_manager_iface,
                                        "DeleteClient", g_variant_new("(o)", client_path.c_str()), nullptr,
                                        G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &del_err.value),
            g_variant_unref);
      }
    }
  }

  {
    std::lock_guard lock(session->mutex);
    session->loop = nullptr;
    session->context = nullptr;
  }
  g_main_loop_unref(loop);
  g_main_context_pop_thread_default(ctx);
  g_main_context_unref(ctx);
}

class LinuxBackend final : public PlatformBackend {
public:
  LocationResult<LocationCapabilities> QueryCapabilities() override {
    LocationCapabilities caps;
    caps.supports_last_known = false;
    caps.supports_background = false;
    caps.supports_precise_toggle = false;

    const bool prefer_portal = IsSandboxed();
    if (prefer_portal && NameAvailableOnBus(G_BUS_TYPE_SESSION, portal_service)) {
      caps.availability = LocationAvailability::Available;
      caps.access = LocationAccess::PromptOnUse;
      return LocationResult<LocationCapabilities>::Success(caps);
    }

    if (NameAvailableOnBus(G_BUS_TYPE_SYSTEM, geoclue_service)) {
      caps.availability = LocationAvailability::Available;
      caps.access = LocationAccess::PromptOnUse;
      return LocationResult<LocationCapabilities>::Success(caps);
    }

    if (!prefer_portal && NameAvailableOnBus(G_BUS_TYPE_SESSION, portal_service)) {
      caps.availability = LocationAvailability::Available;
      caps.access = LocationAccess::PromptOnUse;
      return LocationResult<LocationCapabilities>::Success(caps);
    }

    caps.availability = LocationAvailability::Unavailable;
    caps.access = LocationAccess::Unknown;
    return LocationResult<LocationCapabilities>::Success(caps);
  }

  StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) override {
    completion(LocationResult<std::optional<LocationFix>>::Success(std::nullopt));
    return {};
  }

  StopAcquisition RequestCurrent(
      const CurrentLocationOptions& options,
      std::function<void(LocationResult<LocationFix>)> completion) override {
    StreamConfig config{
        .accuracy = options.accuracy,
        .min_interval = std::chrono::milliseconds{0},
        .min_distance_metres = 0.0,
        .allow_background = false,
    };
    return LaunchSession(config, std::move(completion), /*one_shot=*/true);
  }

  LocationResult<StopAcquisition> StartUpdates(const StreamConfig& config, LocationCallback receiver) override {
    if (config.allow_background) {
      return LocationResult<StopAcquisition>::Failure(Error(Code::UnsupportedConfiguration));
    }
    return LocationResult<StopAcquisition>::Success(
        LaunchSession(config, std::move(receiver), /*one_shot=*/false));
  }

private:
  bool ShouldUsePortal() const {
    if (IsSandboxed()) return true;
    return !NameAvailableOnBus(G_BUS_TYPE_SYSTEM, geoclue_service) &&
           NameAvailableOnBus(G_BUS_TYPE_SESSION, portal_service);
  }

  StopAcquisition LaunchSession(StreamConfig config, LocationCallback callback, bool one_shot) {
    auto session = std::make_shared<SessionBase>(std::move(callback), one_shot);
    const bool use_portal = ShouldUsePortal();
    session->worker = std::thread([session, config, use_portal] {
      if (use_portal) {
        RunPortalSession(session, config);
      } else {
        RunGeoClueSession(session, config);
      }
    });
    return [session] { session->StopAndJoin(); };
  }
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<LinuxBackend>();
}

} // namespace huxerui::location::detail
