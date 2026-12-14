#pragma once

#include "../../../src/platform_backend.h"

#include <gio/gio.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace huxerui::location::detail {

inline guint32 MapGeoClueAccuracyLevel(LocationAccuracy accuracy) {
  switch (accuracy) {
    case LocationAccuracy::LowPower: return 5;
    case LocationAccuracy::Balanced: return 6;
    case LocationAccuracy::High:
    case LocationAccuracy::Navigation: return 8;
  }
  return 6;
}

inline guint32 MapPortalAccuracyLevel(LocationAccuracy accuracy) {
  switch (accuracy) {
    case LocationAccuracy::LowPower: return 3;
    case LocationAccuracy::Balanced: return 4;
    case LocationAccuracy::High:
    case LocationAccuracy::Navigation: return 5;
  }
  return 4;
}

inline std::optional<LocationFix> ParseLinuxLocationDict(GVariant* dict) {
  if (!dict) return std::nullopt;
  GVariantDict reader;
  g_variant_dict_init(&reader, dict);

  double lat = std::numeric_limits<double>::quiet_NaN();
  double lon = std::numeric_limits<double>::quiet_NaN();
  const bool has_lat = g_variant_dict_lookup(&reader, "Latitude", "d", &lat) != FALSE;
  const bool has_lon = g_variant_dict_lookup(&reader, "Longitude", "d", &lon) != FALSE;

  LocationFix fix;
  fix.coordinate = {lat, lon};

  double value = 0.0;
  if (g_variant_dict_lookup(&reader, "Accuracy", "d", &value) && value >= 0.0) {
    fix.horizontal_accuracy_metres = value;
  }
  if (g_variant_dict_lookup(&reader, "Altitude", "d", &value) && std::isfinite(value) && value > -1e300) {
    fix.altitude_metres = value;
    fix.altitude_reference = AltitudeReference::MeanSeaLevel;
  }
  if (g_variant_dict_lookup(&reader, "Speed", "d", &value) && value >= 0.0) {
    fix.speed_mps = value;
  }
  if (g_variant_dict_lookup(&reader, "Heading", "d", &value) && value >= 0.0) {
    fix.course_degrees = value;
  }

  guint64 sec = 0;
  guint64 usec = 0;
  if (g_variant_dict_lookup(&reader, "Timestamp", "(tt)", &sec, &usec) && sec > 0) {
    const auto total_us = static_cast<std::int64_t>(sec) * 1'000'000 + static_cast<std::int64_t>(usec);
    fix.timestamp = std::chrono::system_clock::time_point(std::chrono::microseconds(total_us));
  }
  fix.observed_at = std::chrono::steady_clock::now();
  fix.accuracy_level = LocationAccuracyLevel::Unknown;

  g_variant_dict_clear(&reader);
  if (!has_lat || !has_lon) return std::nullopt;
  return SanitizeFix(std::move(fix));
}

} // namespace huxerui::location::detail
