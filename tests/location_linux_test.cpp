#include "location_linux_parse.h"
#include "location_test_runtime.h"

#include <huxerui/location.h>

#include <cmath>
#include <iostream>
#include <optional>

namespace huxerui::location {
namespace {

using testing::Check;
using testing::TestRuntime;

Application MakeLinuxApp() {
  return Application{
      []() -> View { return Text("Linux Location Test"); },
      {.application_hooks = {huxerui::location::Install}},
  };
}

void TestLinuxAccuracyMappings() {
  Check(detail::MapGeoClueAccuracyLevel(LocationAccuracy::LowPower) == 5, "GeoClue LowPower level.");
  Check(detail::MapGeoClueAccuracyLevel(LocationAccuracy::Balanced) == 6, "GeoClue Balanced level.");
  Check(detail::MapGeoClueAccuracyLevel(LocationAccuracy::High) == 8, "GeoClue High level.");
  Check(detail::MapGeoClueAccuracyLevel(LocationAccuracy::Navigation) == 8, "GeoClue Navigation level.");

  Check(detail::MapPortalAccuracyLevel(LocationAccuracy::LowPower) == 3, "Portal LowPower level.");
  Check(detail::MapPortalAccuracyLevel(LocationAccuracy::Balanced) == 4, "Portal Balanced level.");
  Check(detail::MapPortalAccuracyLevel(LocationAccuracy::High) == 5, "Portal High level.");
  Check(detail::MapPortalAccuracyLevel(LocationAccuracy::Navigation) == 5, "Portal Navigation level.");
}

void TestLinuxDictParsing() {
  GVariantBuilder builder;
  g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&builder, "{sv}", "Latitude", g_variant_new_double(31.2304));
  g_variant_builder_add(&builder, "{sv}", "Longitude", g_variant_new_double(121.4737));
  g_variant_builder_add(&builder, "{sv}", "Accuracy", g_variant_new_double(12.5));
  g_variant_builder_add(&builder, "{sv}", "Altitude", g_variant_new_double(18.0));
  g_variant_builder_add(&builder, "{sv}", "Speed", g_variant_new_double(4.2));
  g_variant_builder_add(&builder, "{sv}", "Heading", g_variant_new_double(275.0));
  g_variant_builder_add(&builder, "{sv}", "Timestamp",
                        g_variant_new("(tt)", static_cast<guint64>(1700000000), static_cast<guint64>(500000)));
  GVariant* dict = g_variant_ref_sink(g_variant_builder_end(&builder));

  const auto fix = detail::ParseLinuxLocationDict(dict);
  g_variant_unref(dict);

  Check(fix.has_value(), "Valid Linux D-Bus location dict must parse.");
  Check(std::abs(fix->coordinate.latitude - 31.2304) < 1e-6, "Parsed latitude mismatch.");
  Check(std::abs(fix->coordinate.longitude - 121.4737) < 1e-6, "Parsed longitude mismatch.");
  Check(fix->horizontal_accuracy_metres && std::abs(*fix->horizontal_accuracy_metres - 12.5) < 1e-6,
        "Parsed accuracy mismatch.");
  Check(fix->altitude_metres && std::abs(*fix->altitude_metres - 18.0) < 1e-6 &&
            fix->altitude_reference == AltitudeReference::MeanSeaLevel,
        "Parsed altitude and MSL datum mismatch.");
  Check(fix->speed_mps && std::abs(*fix->speed_mps - 4.2) < 1e-6, "Parsed speed mismatch.");
  Check(fix->course_degrees && std::abs(*fix->course_degrees - 275.0) < 1e-6, "Parsed heading mismatch.");

  GVariantBuilder invalid_builder;
  g_variant_builder_init(&invalid_builder, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&invalid_builder, "{sv}", "Latitude", g_variant_new_double(120.0));
  g_variant_builder_add(&invalid_builder, "{sv}", "Longitude", g_variant_new_double(10.0));
  GVariant* invalid_dict = g_variant_ref_sink(g_variant_builder_end(&invalid_builder));
  Check(!detail::ParseLinuxLocationDict(invalid_dict).has_value(), "Out-of-range coordinate must be rejected.");
  g_variant_unref(invalid_dict);
}

void TestLinuxBackendContract() {
  const auto app = MakeLinuxApp();
  TestRuntime runtime(app);
  auto service = UseLocation();

  const auto caps = service.GetCapabilities();
  Check(caps.Succeeded(), "Linux GetCapabilities should succeed.");
  Check(!caps->supports_last_known, "Linux backend must report supports_last_known == false.");
  Check(!caps->supports_background, "Linux backend must report supports_background == false.");
  Check(!caps->supports_precise_toggle, "Linux backend must report supports_precise_toggle == false.");
  Check(caps->availability == LocationAvailability::Available ||
            caps->availability == LocationAvailability::Unavailable,
        "Linux availability must be Available or Unavailable.");

  const auto bg = service.Subscribe([](LocationResult<LocationFix>) {}, {.allow_background = true});
  Check(!bg.Succeeded() && bg.Error().code == LocationErrorCode::UnsupportedConfiguration,
        "Linux must reject allow_background synchronously.");

  auto tasks = UseApplicationTaskScope();
  std::optional<LocationResult<std::optional<LocationFix>>> last_known;
  tasks.Launch([&, service]() -> Task<void> {
    last_known = co_await service.GetLastKnownAsync();
  });
  runtime.Pump();
  Check(last_known.has_value(), "Linux GetLastKnownAsync must settle.");
  if (last_known->Succeeded()) {
    Check(!last_known->Value().has_value(), "Linux GetLastKnownAsync must yield nullopt.");
  } else {
    Check(last_known->Error().code == LocationErrorCode::Unavailable,
          "Unavailable Linux daemon must report Unavailable.");
  }
}

} // namespace
} // namespace huxerui::location

int main() {
  using namespace huxerui::location;
  TestLinuxAccuracyMappings();
  TestLinuxDictParsing();
  TestLinuxBackendContract();
  std::cout << "All Lib-Location Linux platform tests passed.\n";
  return 0;
}
