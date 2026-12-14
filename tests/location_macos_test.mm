#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>

#include "location_test_runtime.h"

#include <huxerui/location.h>

#include <iostream>
#include <optional>

namespace huxerui::location {
namespace {

using testing::Check;
using testing::TestRuntime;

Application MakeMacApp() {
  return Application{
      []() -> View { return Text("macOS Location Test"); },
      {.application_hooks = {huxerui::location::Install}},
  };
}

void TestMacCapabilitiesAndConfiguration() {
  const auto app = MakeMacApp();
  TestRuntime runtime(app);
  auto service = UseLocation();

  const auto caps = service.GetCapabilities();
  Check(caps.Succeeded(), "macOS GetCapabilities should succeed.");
  Check(caps->supports_last_known, "macOS backend must support last-known reads.");
  Check(!caps->supports_background, "macOS backend must report supports_background == false.");
  Check(caps->supports_precise_toggle, "macOS backend must support precise accuracy toggle.");
  Check(caps->availability == LocationAvailability::Available ||
            caps->availability == LocationAvailability::ServiceDisabled,
        "macOS availability must reflect locationServicesEnabled.");

  const auto bg = service.Subscribe([](LocationResult<LocationFix>) {}, {.allow_background = true});
  Check(!bg.Succeeded() && bg.Error().code == LocationErrorCode::UnsupportedConfiguration,
        "macOS must reject allow_background synchronously.");

  id usage = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSLocationUsageDescription"];
  id when_in_use = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSLocationWhenInUseUsageDescription"];
  const bool has_usage =
      ([usage isKindOfClass:NSString.class] && [(NSString*)usage length] > 0) ||
      ([when_in_use isKindOfClass:NSString.class] && [(NSString*)when_in_use length] > 0);

  if (!has_usage && caps->availability == LocationAvailability::Available &&
      (caps->access == LocationAccess::GrantedPrecise || caps->access == LocationAccess::GrantedApproximate)) {
    auto tasks = UseApplicationTaskScope();
    std::optional<LocationResult<std::optional<LocationFix>>> last_known;
    tasks.Launch([&, service]() -> Task<void> {
      last_known = co_await service.GetLastKnownAsync();
    });
    runtime.Pump();
    Check(last_known && !last_known->Succeeded() &&
              last_known->Error().code == LocationErrorCode::ConfigurationMissing,
          "Missing macOS NSLocationUsageDescription must fail with ConfigurationMissing.");
  }

  auto sub = service.Subscribe([](LocationResult<LocationFix>) {}, {.accuracy = LocationAccuracy::LowPower});
  Check(sub.Succeeded(), "macOS foreground subscription admission should succeed.");
  sub->Stop();
  runtime.Pump();
}

} // namespace
} // namespace huxerui::location

int main() {
  @autoreleasepool {
    using namespace huxerui::location;
    TestMacCapabilitiesAndConfiguration();
    std::cout << "All Lib-Location macOS platform tests passed.\n";
  }
  return 0;
}
