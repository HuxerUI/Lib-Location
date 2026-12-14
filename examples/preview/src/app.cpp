#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include <huxerui/huxerui.h>
#include <huxerui/location.h>

using namespace huxerui;
using namespace huxerui::location;

namespace {

std::string_view AvailabilityText(LocationAvailability availability) {
  switch (availability) {
    case LocationAvailability::Available: return "Available";
    case LocationAvailability::ServiceDisabled: return "Location services disabled";
    case LocationAvailability::Unavailable: return "Unavailable";
    case LocationAvailability::Unknown: return "Unknown";
    case LocationAvailability::UnsupportedPlatform: return "Unsupported platform";
  }
  return "Unknown";
}

std::string_view AccessText(LocationAccess access) {
  switch (access) {
    case LocationAccess::GrantedPrecise: return "Granted (Precise)";
    case LocationAccess::GrantedApproximate: return "Granted (Approximate)";
    case LocationAccess::NotDetermined: return "Not determined";
    case LocationAccess::PromptOnUse: return "Prompt on use";
    case LocationAccess::Denied: return "Denied";
    case LocationAccess::Restricted: return "Restricted";
    case LocationAccess::Unknown: return "Unknown";
  }
  return "Unknown";
}

std::string_view PermissionStatusText(PermissionStatus status) {
  switch (status) {
    case PermissionStatus::NotDetermined: return "Not determined";
    case PermissionStatus::Granted: return "Permission granted";
    case PermissionStatus::Denied: return "Permission denied";
    case PermissionStatus::PermanentlyDenied: return "Permanently denied (open App Settings)";
    case PermissionStatus::Restricted: return "Restricted by system policy";
    case PermissionStatus::Unavailable: return "Permission API unavailable on this host";
    case PermissionStatus::Provisional: return "Provisional permission granted";
    case PermissionStatus::Limited: return "Approximate permission granted";
    case PermissionStatus::SystemDisabled: return "System location switch is off (open System Settings)";
  }
  return "Unknown permission status";
}

std::string FormatFix(const LocationFix& fix) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(6)
      << fix.coordinate.latitude << ", " << fix.coordinate.longitude << " (WGS-84)";
  if (fix.horizontal_accuracy_metres) {
    out << std::setprecision(1) << " · ±" << *fix.horizontal_accuracy_metres << " m";
  }
  if (fix.altitude_metres) {
    out << std::setprecision(1) << "\nAltitude: " << *fix.altitude_metres << " m";
    if (fix.altitude_reference == AltitudeReference::Wgs84Ellipsoid) out << " (WGS-84 ellipsoid)";
    else if (fix.altitude_reference == AltitudeReference::MeanSeaLevel) out << " (MSL)";
  }
  if (fix.speed_mps) {
    out << std::setprecision(2) << "\nSpeed: " << *fix.speed_mps << " m/s";
  }
  if (fix.course_degrees) {
    out << std::setprecision(1) << " · Course: " << *fix.course_degrees << "°";
  }
  return out.str();
}

struct PreviewModel {
  State<std::string> capabilities{"Checking capabilities..."};
  State<std::string> status{"Idle"};
  State<std::string> fix_text{""};
  State<bool> watching{false};
  bool supports_precise_toggle = false;
  Subscription subscription;
  TaskHandle active_request;

  void StopWatch() {
    subscription.Stop();
    watching = false;
    status = "Stopped";
  }
};

} // namespace

View App() {
  const auto service = UseLocation();
  const auto app = UseApplication();
  const auto tasks = UseApplicationTaskScope();
  const auto model_state = UseState(std::shared_ptr<PreviewModel>{});

  auto refresh_caps = [service](const std::shared_ptr<PreviewModel>& model) {
    const auto caps = service.GetCapabilities();
    if (!caps.Succeeded()) {
      model->capabilities = caps.Error().message;
      return;
    }
    model->supports_precise_toggle = caps->supports_precise_toggle;
    std::ostringstream out;
    out << AvailabilityText(caps->availability) << " · " << AccessText(caps->access)
        << " · LastKnown: " << (caps->supports_last_known ? "Yes" : "No")
        << " · Background: " << (caps->supports_background ? "Yes" : "No");
    model->capabilities = out.str();
  };

  Lifecycle([model_state, refresh_caps] {
    auto model = std::make_shared<PreviewModel>();
    refresh_caps(model);
    model_state = model;
    return [model] {
      model->active_request.Cancel();
      model->StopWatch();
    };
  });

  app.OnLifecycleChanged([model_state, refresh_caps](ApplicationLifecycleState state) {
    const std::shared_ptr<PreviewModel> current = model_state;
    if (state == ApplicationLifecycleState::Active && current) {
      refresh_caps(current);
    }
  });

  const std::shared_ptr<PreviewModel> model = model_state;
  if (!model) return Text("Loading Location Preview...");

  const std::string caps_text = model->capabilities;
  const std::string status_text = model->status;
  const std::string fix_text = model->fix_text;
  const bool is_watching = model->watching;

  return Column {
    TopAppBar("Location Preview"),
    ScrollView(Column {
      Text("Capabilities", TextRole::Title),
      Text(caps_text, TextRole::Label).With(Foreground(UseTheme().colors.on_surface_variant)),
      Row {
        Button("Refresh").OnClick([model, refresh_caps] { refresh_caps(model); }),
        Button("Request Permission").OnClick([app, tasks, model, refresh_caps] {
          tasks.Launch([app, model, refresh_caps]() -> Task<void> {
            const Permission target =
                model->supports_precise_toggle ? Permission::PreciseLocation : Permission::Location;
            model->status = target == Permission::PreciseLocation
                                ? "Requesting Permission::PreciseLocation..."
                                : "Requesting Permission::Location...";
            auto result = co_await app.RequestPermissionAsync(target);
            if (result == PermissionStatus::Unavailable && target == Permission::PreciseLocation) {
              result = co_await app.RequestPermissionAsync(Permission::Location);
            }
            model->status = std::string(PermissionStatusText(result));
            refresh_caps(model);
          });
        }),
      }.With(Spacing(10.0F)),
      Row {
        Button("System Location Settings").OnClick([app, tasks, model] {
          tasks.Launch([app, model]() -> Task<void> {
            const bool opened =
                co_await app.OpenPermissionSettingsAsync(Permission::Location, PermissionSettingsTarget::System);
            model->status = opened ? "Opened system location settings." : "System location settings unavailable.";
          });
        }),
        Button("App Settings").OnClick([app, tasks, model] {
          tasks.Launch([app, model]() -> Task<void> {
            const bool opened =
                co_await app.OpenPermissionSettingsAsync(Permission::Location, PermissionSettingsTarget::Application);
            model->status = opened ? "Opened application settings." : "Application settings unavailable.";
          });
        }),
      }.With(Spacing(10.0F)),
      Row {
        Button("Last Known").OnClick([service, tasks, model] {
          model->active_request.Cancel();
          model->status = "Reading last known position...";
          model->active_request = tasks.Launch([service, model]() -> Task<void> {
            const auto res = co_await service.GetLastKnownAsync();
            if (!res.Succeeded()) {
              model->status = res.Error().message;
            } else if (!res.Value().has_value()) {
              model->status = "No cached last-known position available.";
            } else {
              model->status = "Last known fix received.";
              model->fix_text = FormatFix(*res.Value());
            }
          });
        }),
        Button("Get Current").OnClick([service, tasks, model] {
          model->active_request.Cancel();
          model->status = "Acquiring current position...";
          model->active_request = tasks.Launch([service, model]() -> Task<void> {
            const auto res = co_await service.GetCurrentAsync({.accuracy = LocationAccuracy::High});
            if (!res.Succeeded()) {
              model->status = res.Error().message;
            } else {
              model->status = "Current fix acquired.";
              model->fix_text = FormatFix(res.Value());
            }
          });
        }),
        Button(is_watching ? "Stop Updates" : "Start Updates").OnClick([service, model, is_watching] {
          if (is_watching) {
            model->StopWatch();
            return;
          }
          model->status = "Subscribing to continuous updates...";
          auto sub = service.Subscribe(
              [model](LocationResult<LocationFix> res) {
                if (!res.Succeeded()) {
                  model->watching = false;
                  model->status = res.Error().message;
                  return;
                }
                model->status = "Live update received.";
                model->fix_text = FormatFix(res.Value());
              },
              {.accuracy = LocationAccuracy::High,
               .min_interval = std::chrono::milliseconds{2000},
               .min_distance_metres = 5.0});
          if (!sub.Succeeded()) {
            model->status = sub.Error().message;
            model->watching = false;
          } else {
            model->subscription = std::move(sub).Value();
            model->watching = true;
          }
        }),
      }.With(Spacing(10.0F)),
      Text(status_text, TextRole::Label),
      fix_text.empty() ? View{} : Text(fix_text),
    }.With(Padding(16.0F), Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch))).With(Grow()),
  }.With(CrossAlign(CrossAxisAlignment::Stretch), Background(UseTheme().colors.background));
}

const Application application{
    App,
    {
        .window = {.title = "Location Preview"},
        .application_hooks = {huxerui::location::Install},
    }
};
