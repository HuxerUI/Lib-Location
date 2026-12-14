#include "location_test_runtime.h"

#include <huxerui/location.h>

#include <iostream>
#include <optional>
#include <thread>

namespace huxerui::location {
namespace {

using testing::Check;
using testing::TestRuntime;

Application MakeWindowsApp() {
  return Application{
      []() -> View { return Text("Windows Location Test"); },
      {.application_hooks = {huxerui::location::Install}},
  };
}

void TestWindowsCapabilitiesAndAdmission() {
  const auto app = MakeWindowsApp();
  TestRuntime runtime(app);
  auto service = UseLocation();

  const auto caps = service.GetCapabilities();
  Check(caps.Succeeded(), "Windows GetCapabilities should succeed.");
  Check(!caps->supports_last_known, "Windows backend must report supports_last_known == false.");
  Check(!caps->supports_background, "Windows backend must report supports_background == false.");
  Check(!caps->supports_precise_toggle, "Windows backend must report supports_precise_toggle == false.");

#if defined(HUXERUI_WINDOWS_7_COMPAT)
  Check(caps->availability == LocationAvailability::UnsupportedPlatform,
        "Windows 7 compatibility build must report UnsupportedPlatform.");
#else
  Check(caps->availability != LocationAvailability::UnsupportedPlatform,
        "Windows 10/11 WinRT build must implement the location backend.");
#endif

  const auto bg = service.Subscribe([](LocationResult<LocationFix>) {}, {.allow_background = true});
  Check(!bg.Succeeded(), "Windows must reject allow_background synchronously.");
#if defined(HUXERUI_WINDOWS_7_COMPAT)
  Check(bg.Error().code == LocationErrorCode::UnsupportedPlatform,
        "Windows 7 compatibility build must return UnsupportedPlatform.");
#else
  Check(bg.Error().code == LocationErrorCode::UnsupportedConfiguration,
        "Windows must return UnsupportedConfiguration for allow_background.");
#endif
}

void TestWindowsLastKnownAndCancellation() {
  const auto app = MakeWindowsApp();
  TestRuntime runtime(app);
  auto service = UseLocation();
  auto tasks = UseApplicationTaskScope();

  std::optional<LocationResult<std::optional<LocationFix>>> last_known;
  tasks.Launch([&, service]() -> Task<void> {
    last_known = co_await service.GetLastKnownAsync();
  });
  runtime.Pump();
  Check(last_known.has_value(), "GetLastKnownAsync must settle on Windows.");
  if (last_known->Succeeded()) {
    Check(!last_known->Value().has_value(), "Windows GetLastKnownAsync must yield nullopt.");
  } else {
    const auto code = last_known->Error().code;
    Check(code == LocationErrorCode::ServiceDisabled || code == LocationErrorCode::PermissionRequired ||
              code == LocationErrorCode::PermissionDenied || code == LocationErrorCode::Unavailable ||
              code == LocationErrorCode::UnsupportedPlatform,
          "Unexpected Windows GetLastKnownAsync error code.");
  }

  auto handle = tasks.Launch([service]() -> Task<void> {
    (void)co_await service.GetCurrentAsync({.accuracy = LocationAccuracy::Balanced,
                                            .timeout = std::chrono::seconds{5}});
  });
  runtime.Pump();
  handle.Cancel();
  runtime.Pump();

  auto sub = service.Subscribe([](LocationResult<LocationFix>) {},
                               {.accuracy = LocationAccuracy::LowPower,
                                .min_interval = std::chrono::seconds{2},
                                .min_distance_metres = 25.0});
#if !defined(HUXERUI_WINDOWS_7_COMPAT)
  Check(sub.Succeeded(), "Windows foreground subscription admission should succeed.");
  runtime.Pump();
  sub->Stop();
  runtime.Pump();
#else
  Check(!sub.Succeeded() && sub.Error().code == LocationErrorCode::UnsupportedPlatform,
        "Windows 7 build must reject subscription admission.");
#endif

  bool threw_off_thread = false;
  std::thread worker([&] {
    try {
      (void)service.GetCapabilities();
    } catch (const std::logic_error&) {
      threw_off_thread = true;
    }
  });
  worker.join();
  Check(threw_off_thread, "Calling GetCapabilities off the application thread must throw std::logic_error.");
}

} // namespace
} // namespace huxerui::location

int main() {
  using namespace huxerui::location;
  TestWindowsCapabilitiesAndAdmission();
  TestWindowsLastKnownAndCancellation();
  std::cout << "All Lib-Location Windows platform tests passed.\n";
  return 0;
}
