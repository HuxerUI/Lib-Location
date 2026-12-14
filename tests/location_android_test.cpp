#include "location_test_runtime.h"
#include "platform_backend.h"

#include <huxerui/location.h>

#include <iostream>

namespace huxerui::location {
namespace {

using testing::Check;
using testing::TestRuntime;

struct AndroidContractBackend final : detail::PlatformBackend {
  LocationCapabilities caps{
      .availability = LocationAvailability::Available,
      .access = LocationAccess::GrantedPrecise,
      .supports_last_known = true,
      .supports_background = true,
      .supports_precise_toggle = true,
  };

  LocationResult<LocationCapabilities> QueryCapabilities() override {
    return LocationResult<LocationCapabilities>::Success(caps);
  }

  detail::StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) override {
    LocationFix fix;
    fix.coordinate = {31.2304, 121.4737};
    fix.altitude_metres = 32.0;
    fix.altitude_reference = AltitudeReference::Wgs84Ellipsoid;
    fix.accuracy_level = LocationAccuracyLevel::Precise;
    fix.is_mock = false;
    completion(LocationResult<std::optional<LocationFix>>::Success(fix));
    return {};
  }

  detail::StopAcquisition RequestCurrent(
      const CurrentLocationOptions&,
      std::function<void(LocationResult<LocationFix>)> completion) override {
    LocationFix fix;
    fix.coordinate = {39.9042, 116.4074};
    fix.altitude_metres = 50.0;
    fix.altitude_reference = AltitudeReference::Wgs84Ellipsoid;
    fix.accuracy_level = LocationAccuracyLevel::Precise;
    fix.is_mock = false;
    completion(LocationResult<LocationFix>::Success(fix));
    return {};
  }

  LocationResult<detail::StopAcquisition> StartUpdates(const detail::StreamConfig&, LocationCallback) override {
    return LocationResult<detail::StopAcquisition>::Success([] {});
  }
};

void TestAndroidServiceContract() {
  auto backend = std::make_shared<AndroidContractBackend>();
  const Application app{
      []() -> View { return Text("Android Location Test"); },
      {
          .application_hooks = {[backend](ApplicationContext& context) {
            detail::InstallService(context, [backend](Runtime&) { return backend; });
          }},
      },
  };

  TestRuntime runtime(app);
  auto service = UseLocation();
  const auto caps = service.GetCapabilities();
  Check(caps.Succeeded() && caps->supports_last_known && caps->supports_background && caps->supports_precise_toggle,
        "Android capability flags must all be supported.");

  auto bg = service.Subscribe([](LocationResult<LocationFix>) {},
                              {.accuracy = LocationAccuracy::High, .allow_background = true});
  Check(bg.Succeeded(), "Android background subscription should admit.");
  runtime.Pump();
  bg->Stop();
  runtime.Pump();
}

} // namespace
} // namespace huxerui::location

int main() {
  huxerui::location::TestAndroidServiceContract();
  std::cout << "All Lib-Location Android native tests passed.\n";
  return 0;
}
