#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <huxerui/location.h>

namespace huxerui::location::detail {

using StopAcquisition = std::function<void()>;

/// Aggregated stream configuration passed from the shared service to the platform backend.
struct StreamConfig {
  LocationAccuracy accuracy = LocationAccuracy::Balanced;
  std::chrono::milliseconds min_interval{5000};
  double min_distance_metres = 0.0;
  bool allow_background = false;

  bool operator==(const StreamConfig&) const = default;
};

LocationError Error(LocationErrorCode code);
LocationError Error(LocationErrorCode code, std::string message);

bool ValidAccuracy(LocationAccuracy accuracy) noexcept;
bool ValidCoordinate(Coordinate coordinate) noexcept;
double HaversineDistanceMetres(Coordinate from, Coordinate to) noexcept;
std::optional<LocationFix> SanitizeFix(LocationFix fix) noexcept;

/// Application-owned location adapter. QueryCapabilities, RequestLastKnown, RequestCurrent, StartUpdates,
/// and cancellation closures are invoked on the application thread. Callbacks may fire on any platform queue
/// and must not retain a strong reference to the application Service.
class PlatformBackend {
public:
  virtual ~PlatformBackend() = default;

  virtual LocationResult<LocationCapabilities> QueryCapabilities() = 0;

  virtual StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) = 0;

  virtual StopAcquisition RequestCurrent(
      const CurrentLocationOptions& options,
      std::function<void(LocationResult<LocationFix>)> completion) = 0;

  virtual LocationResult<StopAcquisition> StartUpdates(
      const StreamConfig& config,
      LocationCallback receiver) = 0;
};

using PlatformFactory = std::function<std::shared_ptr<PlatformBackend>(Runtime&)>;

void InstallService(ApplicationContext& context, PlatformFactory factory);

/// Creates the selected platform adapter, or the unsupported adapter on unimplemented targets.
std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime& runtime);

} // namespace huxerui::location::detail
