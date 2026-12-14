#include "../../../src/platform_backend.h"

#if !defined(HUXERUI_WINDOWS_7_COMPAT) && __has_include(<winrt/windows.devices.geolocation.h>)

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>

#include <winrt/windows.devices.geolocation.h>
#include <winrt/windows.foundation.h>
#include <winrt/windows.foundation.metadata.h>
#if __has_include(<winrt/windows.security.authorization.appcapabilityaccess.h>)
#include <winrt/windows.security.authorization.appcapabilityaccess.h>
#define HUXERUI_LOCATION_HAS_WINRT_APP_CAPABILITY 1
#endif

namespace huxerui::location::detail {
namespace {

namespace geo = winrt::Windows::Devices::Geolocation;
namespace foundation = winrt::Windows::Foundation;
using Api = foundation::Metadata::ApiInformation;
using Code = LocationErrorCode;

LocationError PlatformError(const winrt::hresult_error& failure, Code fallback) {
  const auto hr = static_cast<std::uint32_t>(failure.code().value);
  if (hr == 0x80070005u) fallback = Code::PermissionDenied;
  else if (hr == 0x800705B4u) fallback = Code::Timeout;
  else if (hr == 0x8007048Fu || hr == 0x80070490u) fallback = Code::Unavailable;
  else if (hr == 0x80040154u) fallback = Code::UnsupportedPlatform;
  auto error = Error(fallback);
  const auto detail = winrt::to_string(failure.message());
  if (!detail.empty()) error.message += " " + detail;
  return error;
}

void ApplyAccuracy(const geo::Geolocator& locator, LocationAccuracy accuracy) {
  switch (accuracy) {
    case LocationAccuracy::LowPower:
      locator.DesiredAccuracy(geo::PositionAccuracy::Default);
      locator.DesiredAccuracyInMeters(1000u);
      break;
    case LocationAccuracy::Balanced:
      locator.DesiredAccuracy(geo::PositionAccuracy::Default);
      locator.DesiredAccuracyInMeters(100u);
      break;
    case LocationAccuracy::High:
      locator.DesiredAccuracy(geo::PositionAccuracy::High);
      locator.DesiredAccuracyInMeters(nullptr);
      break;
    case LocationAccuracy::Navigation:
      locator.DesiredAccuracy(geo::PositionAccuracy::High);
      locator.DesiredAccuracyInMeters(1u);
      break;
  }
}

AltitudeReference ConvertAltitudeReference(geo::AltitudeReferenceSystem ref) noexcept {
  switch (ref) {
    case geo::AltitudeReferenceSystem::Ellipsoid: return AltitudeReference::Wgs84Ellipsoid;
    case geo::AltitudeReferenceSystem::Geoid: return AltitudeReference::MeanSeaLevel;
    default: return AltitudeReference::Unknown;
  }
}

LocationFix ConvertPosition(const geo::Geoposition& position) {
  const auto coord = position.Coordinate();
  const auto point = coord.Point();
  const auto pos = point.Position();

  LocationFix fix;
  fix.coordinate = {pos.Latitude, pos.Longitude};
  fix.horizontal_accuracy_metres = coord.Accuracy();

  const auto alt_ref = ConvertAltitudeReference(point.AltitudeReferenceSystem());
  const auto alt_accuracy = coord.AltitudeAccuracy();
  if (alt_accuracy) {
    fix.altitude_metres = pos.Altitude;
    fix.altitude_reference = alt_ref;
    fix.vertical_accuracy_metres = alt_accuracy.Value();
  } else if (alt_ref != AltitudeReference::Unknown && std::isfinite(pos.Altitude)) {
    fix.altitude_metres = pos.Altitude;
    fix.altitude_reference = alt_ref;
  }

  if (const auto speed = coord.Speed()) {
    fix.speed_mps = speed.Value();
  }
  if (const auto heading = coord.Heading()) {
    fix.course_degrees = heading.Value();
  }

  fix.timestamp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
      winrt::clock::to_sys(coord.Timestamp()));
  fix.observed_at = std::chrono::steady_clock::now();
  fix.accuracy_level = LocationAccuracyLevel::Unknown;
  return fix;
}

LocationAccess QueryWindowsAccess() {
#if defined(HUXERUI_LOCATION_HAS_WINRT_APP_CAPABILITY)
  try {
    if (Api::IsTypePresent(L"Windows.Security.Authorization.AppCapabilityAccess.AppCapability")) {
      namespace access = winrt::Windows::Security::Authorization::AppCapabilityAccess;
      const auto capability = access::AppCapability::Create(L"location");
      switch (capability.CheckAccess()) {
        case access::AppCapabilityAccessStatus::Allowed:
          return LocationAccess::GrantedPrecise;
        case access::AppCapabilityAccessStatus::UserPromptRequired:
          return LocationAccess::NotDetermined;
        case access::AppCapabilityAccessStatus::DeniedByUser:
          return LocationAccess::Denied;
        case access::AppCapabilityAccessStatus::DeniedBySystem:
          return LocationAccess::Restricted;
        case access::AppCapabilityAccessStatus::NotDeclaredByApp:
        default:
          return LocationAccess::Unknown;
      }
    }
  } catch (...) {
  }
#endif
  return LocationAccess::Unknown;
}

class WindowsBackend final : public PlatformBackend {
public:
  LocationResult<LocationCapabilities> QueryCapabilities() override {
    try {
      if (!Api::IsTypePresent(L"Windows.Devices.Geolocation.Geolocator")) {
        return LocationResult<LocationCapabilities>::Success(
            LocationCapabilities{.availability = LocationAvailability::UnsupportedPlatform});
      }

      LocationCapabilities caps;
      caps.supports_last_known = false;
      caps.supports_background = false;
      caps.supports_precise_toggle = false;
      caps.access = QueryWindowsAccess();

      geo::Geolocator locator;
      switch (locator.LocationStatus()) {
        case geo::PositionStatus::Ready:
        case geo::PositionStatus::Initializing:
        case geo::PositionStatus::NoData:
          caps.availability = LocationAvailability::Available;
          break;
        case geo::PositionStatus::Disabled:
          if (caps.access == LocationAccess::Denied || caps.access == LocationAccess::Restricted) {
            caps.availability = LocationAvailability::Available;
          } else {
            caps.availability = LocationAvailability::ServiceDisabled;
          }
          break;
        case geo::PositionStatus::NotAvailable:
          caps.availability = LocationAvailability::Unavailable;
          break;
        case geo::PositionStatus::NotInitialized:
        default:
          caps.availability = LocationAvailability::Unknown;
          break;
      }
      return LocationResult<LocationCapabilities>::Success(caps);
    } catch (const winrt::hresult_error& failure) {
      return LocationResult<LocationCapabilities>::Failure(PlatformError(failure, Code::QueryFailed));
    }
  }

  StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) override {
    completion(LocationResult<std::optional<LocationFix>>::Success(std::nullopt));
    return {};
  }

  StopAcquisition RequestCurrent(
      const CurrentLocationOptions& options,
      std::function<void(LocationResult<LocationFix>)> completion) override {
    try {
      geo::Geolocator locator;
      ApplyAccuracy(locator, options.accuracy);

      const auto max_age = std::chrono::duration_cast<foundation::TimeSpan>(options.max_age);
      const auto timeout = std::chrono::duration_cast<foundation::TimeSpan>(options.timeout);

      struct State {
        std::atomic<bool> finished{false};
        foundation::IAsyncOperation<geo::Geoposition> op{nullptr};
      };
      auto state = std::make_shared<State>();
      auto op = locator.GetGeopositionAsync(max_age, timeout);
      state->op = op;

      op.Completed([state, completion = std::move(completion)](
                       const foundation::IAsyncOperation<geo::Geoposition>& async_op,
                       foundation::AsyncStatus status) mutable {
        if (state->finished.exchange(true)) return;
        if (status == foundation::AsyncStatus::Canceled) return;
        if (status == foundation::AsyncStatus::Completed) {
          try {
            completion(LocationResult<LocationFix>::Success(ConvertPosition(async_op.GetResults())));
          } catch (const winrt::hresult_error& failure) {
            completion(LocationResult<LocationFix>::Failure(PlatformError(failure, Code::ReadFailed)));
          }
          return;
        }
        try {
          async_op.GetResults();
          completion(LocationResult<LocationFix>::Failure(Error(Code::ReadFailed)));
        } catch (const winrt::hresult_error& failure) {
          completion(LocationResult<LocationFix>::Failure(PlatformError(failure, Code::ReadFailed)));
        }
      });

      return [state] {
        if (state->finished.exchange(true)) return;
        try {
          if (state->op) state->op.Cancel();
        } catch (...) {
        }
      };
    } catch (const winrt::hresult_error& failure) {
      completion(LocationResult<LocationFix>::Failure(PlatformError(failure, Code::StartFailed)));
      return {};
    }
  }

  LocationResult<StopAcquisition> StartUpdates(const StreamConfig& config, LocationCallback receiver) override {
    try {
      struct StreamState {
        std::mutex mutex;
        bool closed = false;
        geo::Geolocator locator{nullptr};
        winrt::event_token position_token{};
        winrt::event_token status_token{};
        LocationCallback receiver;
      };
      auto state = std::make_shared<StreamState>();
      state->locator = geo::Geolocator();
      state->receiver = std::move(receiver);

      ApplyAccuracy(state->locator, config.accuracy);
      const auto clamped_interval = std::min<std::int64_t>(
          config.min_interval.count(),
          static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()));
      state->locator.ReportInterval(static_cast<std::uint32_t>(std::max<std::int64_t>(0, clamped_interval)));
      state->locator.MovementThreshold(std::max(0.0, config.min_distance_metres));

      state->position_token = state->locator.PositionChanged(
          [state](const geo::Geolocator&, const geo::PositionChangedEventArgs& args) {
            LocationCallback cb;
            {
              std::lock_guard lock(state->mutex);
              if (state->closed) return;
              cb = state->receiver;
            }
            try {
              cb(LocationResult<LocationFix>::Success(ConvertPosition(args.Position())));
            } catch (const winrt::hresult_error& failure) {
              cb(LocationResult<LocationFix>::Failure(PlatformError(failure, Code::ReadFailed)));
            }
          });

      state->status_token = state->locator.StatusChanged(
          [state](const geo::Geolocator&, const geo::StatusChangedEventArgs& args) {
            std::optional<Code> terminal_code;
            switch (args.Status()) {
              case geo::PositionStatus::Disabled: {
                const auto access = QueryWindowsAccess();
                terminal_code = (access == LocationAccess::Denied || access == LocationAccess::Restricted)
                                    ? Code::PermissionDenied
                                    : Code::ServiceDisabled;
                break;
              }
              case geo::PositionStatus::NotAvailable:
                terminal_code = Code::Unavailable;
                break;
              case geo::PositionStatus::Ready:
              case geo::PositionStatus::Initializing:
              case geo::PositionStatus::NoData:
              case geo::PositionStatus::NotInitialized:
                break;
            }
            if (!terminal_code) return;
            LocationCallback cb;
            {
              std::lock_guard lock(state->mutex);
              if (state->closed) return;
              state->closed = true;
              cb = state->receiver;
            }
            cb(LocationResult<LocationFix>::Failure(Error(*terminal_code)));
          });

      return LocationResult<StopAcquisition>::Success([state] {
        std::lock_guard lock(state->mutex);
        state->closed = true;
        if (state->locator) {
          try {
            state->locator.PositionChanged(state->position_token);
            state->locator.StatusChanged(state->status_token);
          } catch (...) {
          }
          state->locator = nullptr;
        }
        state->receiver = {};
      });
    } catch (const winrt::hresult_error& failure) {
      return LocationResult<StopAcquisition>::Failure(PlatformError(failure, Code::StartFailed));
    }
  }
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<WindowsBackend>();
}

} // namespace huxerui::location::detail

#else

namespace huxerui::location::detail {
namespace {

class UnsupportedWindowsBackend final : public PlatformBackend {
public:
  LocationResult<LocationCapabilities> QueryCapabilities() override {
    return LocationResult<LocationCapabilities>::Success(
        LocationCapabilities{.availability = LocationAvailability::UnsupportedPlatform});
  }

  StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) override {
    completion(LocationResult<std::optional<LocationFix>>::Failure(Error(LocationErrorCode::UnsupportedPlatform)));
    return {};
  }

  StopAcquisition RequestCurrent(
      const CurrentLocationOptions&,
      std::function<void(LocationResult<LocationFix>)> completion) override {
    completion(LocationResult<LocationFix>::Failure(Error(LocationErrorCode::UnsupportedPlatform)));
    return {};
  }

  LocationResult<StopAcquisition> StartUpdates(const StreamConfig&, LocationCallback) override {
    return LocationResult<StopAcquisition>::Failure(Error(LocationErrorCode::UnsupportedPlatform));
  }
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<UnsupportedWindowsBackend>();
}

} // namespace huxerui::location::detail

#endif
