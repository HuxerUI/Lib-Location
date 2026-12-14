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

Application MakeIosApp() {
  return Application{
      []() -> View { return Text("iOS Location Test"); },
      {.application_hooks = {huxerui::location::Install}},
  };
}

void TestIosCapabilitiesAndConfiguration() {
  const auto app = MakeIosApp();
  TestRuntime runtime(app);
  auto service = UseLocation();

  const auto caps = service.GetCapabilities();
  Check(caps.Succeeded(), "iOS GetCapabilities should succeed.");
  Check(caps->supports_last_known, "iOS backend must support last-known reads.");
  Check(caps->supports_background, "iOS backend must support background location.");
  Check(caps->supports_precise_toggle, "iOS backend must support precise accuracy toggle.");
  Check(caps->availability == LocationAvailability::Available ||
            caps->availability == LocationAvailability::ServiceDisabled,
        "iOS availability must reflect locationServicesEnabled.");

  id when_in_use = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSLocationWhenInUseUsageDescription"];
  id always_usage = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSLocationAlwaysAndWhenInUseUsageDescription"];
  const bool has_usage =
      ([when_in_use isKindOfClass:NSString.class] && [(NSString*)when_in_use length] > 0) ||
      ([always_usage isKindOfClass:NSString.class] && [(NSString*)always_usage length] > 0);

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
          "Missing Info.plist usage description must fail with ConfigurationMissing.");
  }

  auto sub = service.Subscribe([](LocationResult<LocationFix>) {}, {.accuracy = LocationAccuracy::Balanced});
  Check(sub.Succeeded(), "iOS foreground subscription admission should succeed.");
  sub->Stop();
  runtime.Pump();
}

} // namespace
} // namespace huxerui::location

int main() {
  @autoreleasepool {
    using namespace huxerui::location;
    TestIosCapabilitiesAndConfiguration();
    std::cout << "All Lib-Location iOS platform tests passed.\n";
  }
  return 0;
}
