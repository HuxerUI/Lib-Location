#include "../../../src/platform_backend.h"

#include <emscripten.h>

#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace huxerui::location::detail {
namespace {

using Code = LocationErrorCode;

// Web permission cache values aligned with EM_JS helpers below.
enum WebPermState : int {
  PermUnknown = 0,
  PermGranted = 1,
  PermPrompt = 2,
  PermDenied = 3,
};

EM_JS(int, ProbeWebGeolocation, (), {
  if (!globalThis.isSecureContext) return 2; // Insecure context -> Unavailable
  if (!globalThis.navigator || !navigator.geolocation) return 1; // Unsupported
  return 0; // Ready
});

EM_JS(void, InitWebPermissionObserver, (), {
  if (Module.huxeruiLocPermInit) return;
  Module.huxeruiLocPermInit = true;
  Module.huxeruiLocPermState = 2; // Default PromptOnUse
  if (!globalThis.navigator || !navigator.permissions || typeof navigator.permissions.query !== "function") {
    return;
  }
  try {
    navigator.permissions.query({ name: "geolocation" }).then(status => {
      const sync = () => {
        if (status.state === "granted") Module.huxeruiLocPermState = 1;
        else if (status.state === "denied") Module.huxeruiLocPermState = 3;
        else Module.huxeruiLocPermState = 2;
      };
      sync();
      status.onchange = sync;
    }).catch(() => {});
  } catch (_) {}
});

EM_JS(int, ReadWebPermissionState, (), {
  return Module.huxeruiLocPermState || 2;
});

EM_JS(void, StartWebCurrentPosition, (int id, int high_accuracy, double timeout_ms, double max_age_ms), {
  const active = Module.huxeruiLocOneShots || (Module.huxeruiLocOneShots = new Set());
  active.add(id);
  const options = {
    enableHighAccuracy: !!high_accuracy,
    timeout: timeout_ms > 0 ? timeout_ms : 15000,
    maximumAge: max_age_ms >= 0 ? max_age_ms : 0,
  };
  try {
    navigator.geolocation.getCurrentPosition(
      pos => {
        if (!active.delete(id)) return;
        const c = pos.coords;
        Module._huxerui_web_location_one_shot_fix(
          id,
          c.latitude,
          c.longitude,
          c.accuracy != null ? c.accuracy : -1,
          c.altitude != null ? 1 : 0,
          c.altitude != null ? c.altitude : 0,
          c.altitudeAccuracy != null ? c.altitudeAccuracy : -1,
          c.speed != null ? c.speed : -1,
          c.heading != null ? c.heading : -1,
          pos.timestamp || 0
        );
      },
      err => {
        if (!active.delete(id)) return;
        Module._huxerui_web_location_one_shot_error(id, err ? err.code : 2);
      },
      options
    );
  } catch (_) {
    active.delete(id);
    Module._huxerui_web_location_one_shot_error(id, 2);
  }
});

EM_JS(void, CancelWebCurrentPosition, (int id), {
  const active = Module.huxeruiLocOneShots;
  if (active) active.delete(id);
});

EM_JS(int, StartWebWatchPosition, (int id, int high_accuracy), {
  const watches = Module.huxeruiLocWatches || (Module.huxeruiLocWatches = new Map());
  const options = {
    enableHighAccuracy: !!high_accuracy,
    maximumAge: 0,
  };
  try {
    const watchId = navigator.geolocation.watchPosition(
      pos => {
        if (!watches.has(id)) return;
        const c = pos.coords;
        Module._huxerui_web_location_stream_fix(
          id,
          c.latitude,
          c.longitude,
          c.accuracy != null ? c.accuracy : -1,
          c.altitude != null ? 1 : 0,
          c.altitude != null ? c.altitude : 0,
          c.altitudeAccuracy != null ? c.altitudeAccuracy : -1,
          c.speed != null ? c.speed : -1,
          c.heading != null ? c.heading : -1,
          pos.timestamp || 0
        );
      },
      err => {
        if (!watches.has(id)) return;
        const code = err ? err.code : 2;
        if (code === 3) return; // Ignore transient TIMEOUT during continuous watching
        Module._huxerui_web_location_stream_error(id, code);
      },
      options
    );
    watches.set(id, watchId);
    return 0;
  } catch (_) {
    return 1;
  }
});

EM_JS(void, StopWebWatchPosition, (int id), {
  const watches = Module.huxeruiLocWatches;
  if (!watches || !watches.has(id)) return;
  const watchId = watches.get(id);
  watches.delete(id);
  try {
    navigator.geolocation.clearWatch(watchId);
  } catch (_) {}
});

std::map<int, std::function<void(LocationResult<LocationFix>)>> one_shot_callbacks;
std::map<int, LocationCallback> stream_callbacks;
int next_web_id = 1;

LocationFix MakeWebFix(
    double lat, double lon, double hacc,
    int has_alt, double alt, double vacc,
    double speed, double course, double timestamp_ms) {
  LocationFix fix;
  fix.coordinate = {lat, lon};
  if (std::isfinite(hacc) && hacc >= 0.0) fix.horizontal_accuracy_metres = hacc;
  if (has_alt && std::isfinite(alt)) {
    fix.altitude_metres = alt;
    fix.altitude_reference = AltitudeReference::Wgs84Ellipsoid;
  }
  if (std::isfinite(vacc) && vacc >= 0.0) fix.vertical_accuracy_metres = vacc;
  if (std::isfinite(speed) && speed >= 0.0) fix.speed_mps = speed;
  if (std::isfinite(course) && course >= 0.0) fix.course_degrees = course;
  if (std::isfinite(timestamp_ms) && timestamp_ms > 0.0) {
    fix.timestamp = std::chrono::system_clock::time_point(
        std::chrono::milliseconds(static_cast<std::int64_t>(std::llround(timestamp_ms))));
  }
  fix.observed_at = std::chrono::steady_clock::now();
  fix.accuracy_level = LocationAccuracyLevel::Unknown;
  return fix;
}

LocationError MapWebError(int code) {
  switch (code) {
    case 1: return Error(Code::PermissionDenied, "Browser geolocation permission was denied.");
    case 3: return Error(Code::Timeout, "Browser geolocation request timed out.");
    case 2:
    default:
      return Error(Code::Unavailable, "Browser geolocation position is unavailable.");
  }
}

class WebBackend final : public PlatformBackend {
public:
  WebBackend() { InitWebPermissionObserver(); }

  LocationResult<LocationCapabilities> QueryCapabilities() override {
    LocationCapabilities caps;
    caps.supports_last_known = false;
    caps.supports_background = false;
    caps.supports_precise_toggle = false;

    const int probe = ProbeWebGeolocation();
    if (probe == 1) {
      caps.availability = LocationAvailability::UnsupportedPlatform;
      caps.access = LocationAccess::Unknown;
      return LocationResult<LocationCapabilities>::Success(caps);
    }
    if (probe == 2) {
      caps.availability = LocationAvailability::Unavailable;
      caps.access = LocationAccess::Denied;
      return LocationResult<LocationCapabilities>::Success(caps);
    }

    caps.availability = LocationAvailability::Available;
    switch (ReadWebPermissionState()) {
      case PermGranted: caps.access = LocationAccess::GrantedPrecise; break;
      case PermDenied: caps.access = LocationAccess::Denied; break;
      case PermPrompt:
      default:
        caps.access = LocationAccess::PromptOnUse;
        break;
    }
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
    const int id = next_web_id++;
    one_shot_callbacks[id] = std::move(completion);
    const int high_accuracy =
        (options.accuracy == LocationAccuracy::High || options.accuracy == LocationAccuracy::Navigation) ? 1 : 0;
    StartWebCurrentPosition(id, high_accuracy, static_cast<double>(options.timeout.count()),
                            static_cast<double>(options.max_age.count()));
    return [id] {
      one_shot_callbacks.erase(id);
      CancelWebCurrentPosition(id);
    };
  }

  LocationResult<StopAcquisition> StartUpdates(const StreamConfig& config, LocationCallback receiver) override {
    if (config.allow_background) {
      return LocationResult<StopAcquisition>::Failure(Error(Code::UnsupportedConfiguration));
    }
    const int id = next_web_id++;
    stream_callbacks[id] = std::move(receiver);
    const int high_accuracy =
        (config.accuracy == LocationAccuracy::High || config.accuracy == LocationAccuracy::Navigation) ? 1 : 0;
    if (StartWebWatchPosition(id, high_accuracy) != 0) {
      stream_callbacks.erase(id);
      return LocationResult<StopAcquisition>::Failure(Error(Code::StartFailed));
    }
    return LocationResult<StopAcquisition>::Success([id] {
      stream_callbacks.erase(id);
      StopWebWatchPosition(id);
    });
  }
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<WebBackend>();
}

} // namespace huxerui::location::detail

extern "C" {

EMSCRIPTEN_KEEPALIVE void huxerui_web_location_one_shot_fix(
    int id, double lat, double lon, double hacc,
    int has_alt, double alt, double vacc,
    double speed, double course, double timestamp_ms) {
  auto found = huxerui::location::detail::one_shot_callbacks.find(id);
  if (found == huxerui::location::detail::one_shot_callbacks.end()) return;
  auto cb = std::move(found->second);
  huxerui::location::detail::one_shot_callbacks.erase(found);
  cb(huxerui::location::LocationResult<huxerui::location::LocationFix>::Success(
      huxerui::location::detail::MakeWebFix(lat, lon, hacc, has_alt, alt, vacc, speed, course, timestamp_ms)));
}

EMSCRIPTEN_KEEPALIVE void huxerui_web_location_one_shot_error(int id, int code) {
  auto found = huxerui::location::detail::one_shot_callbacks.find(id);
  if (found == huxerui::location::detail::one_shot_callbacks.end()) return;
  auto cb = std::move(found->second);
  huxerui::location::detail::one_shot_callbacks.erase(found);
  cb(huxerui::location::LocationResult<huxerui::location::LocationFix>::Failure(
      huxerui::location::detail::MapWebError(code)));
}

EMSCRIPTEN_KEEPALIVE void huxerui_web_location_stream_fix(
    int id, double lat, double lon, double hacc,
    int has_alt, double alt, double vacc,
    double speed, double course, double timestamp_ms) {
  auto found = huxerui::location::detail::stream_callbacks.find(id);
  if (found == huxerui::location::detail::stream_callbacks.end()) return;
  auto cb = found->second;
  cb(huxerui::location::LocationResult<huxerui::location::LocationFix>::Success(
      huxerui::location::detail::MakeWebFix(lat, lon, hacc, has_alt, alt, vacc, speed, course, timestamp_ms)));
}

EMSCRIPTEN_KEEPALIVE void huxerui_web_location_stream_error(int id, int code) {
  auto found = huxerui::location::detail::stream_callbacks.find(id);
  if (found == huxerui::location::detail::stream_callbacks.end()) return;
  auto cb = std::move(found->second);
  huxerui::location::detail::stream_callbacks.erase(found);
  huxerui::location::detail::StopWebWatchPosition(id);
  cb(huxerui::location::LocationResult<huxerui::location::LocationFix>::Failure(
      huxerui::location::detail::MapWebError(code)));
}

} // extern "C"
