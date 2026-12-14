#include "location_test_runtime.h"

#include <huxerui/location.h>

#include <emscripten.h>

#include <cmath>
#include <iostream>
#include <optional>
#include <vector>

namespace huxerui::location {
namespace {

using testing::Check;
using testing::TestRuntime;

EM_JS(void, SetupWebMockEnvironment, (), {
  const state = {
    secure: true,
    hasGeolocation: true,
    nextWatchId: 100,
    watches: new Map(),
    pendingCurrent: null,
    clearedWatches: [],
    lastCurrentOptions: null,
    lastWatchOptions: null,
  };
  globalThis.__huxeruiLocMock = state;
  Module.huxeruiLocPermInit = true;
  Module.huxeruiLocPermState = 2; // PromptOnUse

  Object.defineProperty(globalThis, "isSecureContext", {
    configurable: true,
    get() { return state.secure; },
  });

  const geo = {
    getCurrentPosition(success, error, options) {
      state.lastCurrentOptions = options;
      state.pendingCurrent = { success, error };
    },
    watchPosition(success, error, options) {
      state.lastWatchOptions = options;
      const id = state.nextWatchId++;
      state.watches.set(id, { success, error });
      return id;
    },
    clearWatch(id) {
      state.watches.delete(id);
      state.clearedWatches.push(id);
    },
  };

  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    get() {
      return state.hasGeolocation ? { geolocation: geo } : {};
    },
  });
});

EM_JS(void, SetWebMockSecure, (int secure), {
  globalThis.__huxeruiLocMock.secure = !!secure;
});

EM_JS(void, SetWebMockHasGeolocation, (int present), {
  globalThis.__huxeruiLocMock.hasGeolocation = !!present;
});

EM_JS(void, SetWebMockPermState, (int state), {
  Module.huxeruiLocPermState = state;
});

EM_JS(void, FireWebMockCurrentFix, (double lat, double lon, double acc, double alt, double speed, double heading), {
  const pending = globalThis.__huxeruiLocMock.pendingCurrent;
  globalThis.__huxeruiLocMock.pendingCurrent = null;
  if (!pending) return;
  pending.success({
    coords: {
      latitude: lat,
      longitude: lon,
      accuracy: acc,
      altitude: alt,
      altitudeAccuracy: 3.5,
      speed: speed,
      heading: heading,
    },
    timestamp: 1700000000000,
  });
});

EM_JS(void, FireWebMockCurrentError, (int code), {
  const pending = globalThis.__huxeruiLocMock.pendingCurrent;
  globalThis.__huxeruiLocMock.pendingCurrent = null;
  if (!pending) return;
  pending.error({ code });
});

EM_JS(void, FireWebMockWatchFix, (double lat, double lon), {
  for (const [, entry] of globalThis.__huxeruiLocMock.watches) {
    entry.success({
      coords: {
        latitude: lat,
        longitude: lon,
        accuracy: 8.0,
        altitude: null,
        altitudeAccuracy: null,
        speed: null,
        heading: null,
      },
      timestamp: 1700000001000,
    });
  }
});

EM_JS(void, FireWebMockWatchError, (int code), {
  for (const [, entry] of globalThis.__huxeruiLocMock.watches) {
    entry.error({ code });
  }
});

EM_JS(int, GetWebMockClearedWatchCount, (), {
  return globalThis.__huxeruiLocMock.clearedWatches.length;
});

EM_JS(int, GetWebMockLastHighAccuracy, (), {
  const opts = globalThis.__huxeruiLocMock.lastCurrentOptions;
  return opts && opts.enableHighAccuracy ? 1 : 0;
});

Application MakeWebApp() {
  return Application{
      []() -> View { return Text("Web Location Test"); },
      {.application_hooks = {huxerui::location::Install}},
  };
}

void RunAllWebTests() {
  SetupWebMockEnvironment();
  const auto app = MakeWebApp();
  TestRuntime runtime(app);
  auto service = UseLocation();
  auto tasks = UseApplicationTaskScope();

  // Secure context with PromptOnUse
  auto caps = service.GetCapabilities();
  Check(caps.Succeeded(), "Web GetCapabilities should succeed.");
  Check(caps->availability == LocationAvailability::Available, "Secure Web context must be Available.");
  Check(caps->access == LocationAccess::PromptOnUse, "Default Web permission must be PromptOnUse.");
  Check(!caps->supports_last_known && !caps->supports_background && !caps->supports_precise_toggle,
        "Web capability flags mismatch.");

  // Insecure context
  SetWebMockSecure(0);
  caps = service.GetCapabilities();
  Check(caps.Succeeded() && caps->availability == LocationAvailability::Unavailable,
        "Insecure Web context must report Unavailable.");
  SetWebMockSecure(1);

  // Missing navigator.geolocation
  SetWebMockHasGeolocation(0);
  caps = service.GetCapabilities();
  Check(caps.Succeeded() && caps->availability == LocationAvailability::UnsupportedPlatform,
        "Missing navigator.geolocation must report UnsupportedPlatform.");
  SetWebMockHasGeolocation(1);

  // Background rejected synchronously
  auto bg = service.Subscribe([](LocationResult<LocationFix>) {}, {.allow_background = true});
  Check(!bg.Succeeded() && bg.Error().code == LocationErrorCode::UnsupportedConfiguration,
        "Web must reject allow_background synchronously.");

  // GetLastKnownAsync returns nullopt on Web
  std::optional<LocationResult<std::optional<LocationFix>>> last_known;
  tasks.Launch([&, service]() -> Task<void> {
    last_known = co_await service.GetLastKnownAsync();
  });
  runtime.Pump();
  Check(last_known && last_known->Succeeded() && !last_known->Value().has_value(),
        "Web GetLastKnownAsync must yield nullopt.");

  // One-shot GetCurrentAsync success with High accuracy
  std::optional<LocationResult<LocationFix>> current;
  tasks.Launch([&, service]() -> Task<void> {
    current = co_await service.GetCurrentAsync({.accuracy = LocationAccuracy::High,
                                                .timeout = std::chrono::seconds{10},
                                                .max_age = std::chrono::seconds{5}});
  });
  runtime.Pump();
  Check(GetWebMockLastHighAccuracy() == 1, "High accuracy must set enableHighAccuracy=true.");
  FireWebMockCurrentFix(31.2304, 121.4737, 6.5, 25.0, 2.5, 180.0);
  runtime.Pump();
  Check(current && current->Succeeded(), "Web GetCurrentAsync must deliver fix.");
  Check(std::abs(current->Value().coordinate.latitude - 31.2304) < 1e-6, "Web latitude mismatch.");
  Check(current->Value().altitude_reference == AltitudeReference::Wgs84Ellipsoid,
        "Web altitude datum must be Wgs84Ellipsoid.");
  Check(current->Value().course_degrees && std::abs(*current->Value().course_degrees - 180.0) < 1e-6,
        "Web course mismatch.");

  // One-shot permission denied error mapping
  current.reset();
  tasks.Launch([&, service]() -> Task<void> {
    current = co_await service.GetCurrentAsync();
  });
  runtime.Pump();
  FireWebMockCurrentError(1);
  runtime.Pump();
  Check(current && !current->Succeeded() && current->Error().code == LocationErrorCode::PermissionDenied,
        "PERMISSION_DENIED (1) must map to PermissionDenied.");

  // One-shot cancellation suppresses late callback
  current.reset();
  auto req = tasks.Launch([&, service]() -> Task<void> {
    current = co_await service.GetCurrentAsync();
  });
  runtime.Pump();
  req.Cancel();
  FireWebMockCurrentFix(10.0, 20.0, 5.0, 0.0, 0.0, 0.0);
  runtime.Pump();
  Check(!current.has_value(), "Canceled Web one-shot request must not deliver.");

  // Continuous watchPosition: transient timeout ignored, fix delivered, permission denied terminates, clearWatch called
  SetWebMockPermState(1); // Granted
  std::vector<LocationResult<LocationFix>> updates;
  auto sub = service.Subscribe(
      [&](LocationResult<LocationFix> res) { updates.push_back(std::move(res)); },
      {.accuracy = LocationAccuracy::Balanced, .min_interval = std::chrono::milliseconds{0}});
  Check(sub.Succeeded(), "Web watchPosition subscription should admit.");
  runtime.Pump();

  FireWebMockWatchError(3); // Transient TIMEOUT must be ignored during continuous watch
  runtime.Pump();
  Check(updates.empty(), "Transient Web TIMEOUT must not terminate watchPosition.");

  FireWebMockWatchFix(39.9042, 116.4074);
  runtime.Pump();
  Check(updates.size() == 1 && updates[0].Succeeded(), "Web watchPosition must deliver fix.");

  sub->Stop();
  runtime.Pump();
  Check(GetWebMockClearedWatchCount() >= 1, "Subscription::Stop() must invoke navigator.geolocation.clearWatch.");

  // Terminal error during watchPosition
  updates.clear();
  auto sub2 = service.Subscribe([&](LocationResult<LocationFix> res) { updates.push_back(std::move(res)); });
  Check(sub2.Succeeded(), "Second Web watch subscription should admit.");
  runtime.Pump();
  FireWebMockWatchError(1);
  runtime.Pump();
  Check(updates.size() == 1 && !updates[0].Succeeded() &&
            updates[0].Error().code == LocationErrorCode::PermissionDenied,
        "PERMISSION_DENIED during watchPosition must terminate with PermissionDenied.");
}

} // namespace
} // namespace huxerui::location

extern "C" {

EMSCRIPTEN_KEEPALIVE int huxerui_location_run_web_tests() {
  try {
    huxerui::location::RunAllWebTests();
    std::cout << "All Lib-Location Web platform tests passed.\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "Web test failed: " << error.what() << "\n";
    return 1;
  }
}

} // extern "C"
