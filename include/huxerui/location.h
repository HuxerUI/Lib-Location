#pragma once

/// @file
/// @brief Cross-platform device location capabilities, cached reads, one-shot fixes, and continuous subscriptions.
///
/// Include <huxerui/location.h> and link HuxerUI::Location, or import Location in an mcpp project. Register Install()
/// once through AppOptions::application_hooks before obtaining a service handle with UseLocation(). Call service
/// methods and manage Subscriptions on the application thread outside composition.
///
/// All horizontal coordinates use WGS-84 (EPSG:4326) degrees. Applications own platform declarations, privacy usage
/// descriptions, background modes, and interactive authorization flows through HuxerUI Core's
/// UseApplication().CheckPermissionAsync(), RequestPermissionAsync(), and OpenPermissionSettingsAsync().
/// Registering Install() or calling GetCapabilities() never starts location hardware or displays a permission prompt.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <huxerui/app.h>
#include <huxerui/data.h>
#include <huxerui/task.h>

namespace huxerui::location {

/// @brief Accuracy and power intent for a one-shot request or continuous location subscription.
///
/// The active platform backend maps each level to its closest native accuracy and power priority. Actual horizontal
/// precision also depends on hardware, signal conditions, and current authorization (approximate vs. precise).
enum class LocationAccuracy {
  /// City or neighborhood scale (~1 to 3 km), preferring cell, Wi-Fi, or IP sources for minimal power consumption.
  LowPower,
  /// Hundred-metre scale (~100 m), balancing horizontal precision and battery usage.
  Balanced,
  /// Ten-metre scale (~10 m), enabling GNSS and fused high-accuracy positioning.
  High,
  /// Highest available real-time accuracy for navigation and continuous track recording, with higher power usage.
  Navigation,
};

/// @brief Effective accuracy authorization under which a location fix was produced.
enum class LocationAccuracyLevel {
  /// The platform did not report whether the fix used approximate or precise authorization.
  Unknown,
  /// The fix was produced under approximate or reduced-accuracy authorization.
  Approximate,
  /// The fix was produced under full or precise authorization.
  Precise,
};

/// @brief Vertical reference datum for LocationFix::altitude_metres.
///
/// Platforms differ in whether reported altitude is measured above the WGS-84 ellipsoid or above mean sea level.
/// Inspect this field before combining altitudes across platforms or comparing them with barometric readings.
enum class AltitudeReference {
  /// No vertical reference datum was reported, or altitude_metres is absent.
  Unknown,
  /// Height in metres above the WGS-84 reference ellipsoid (Android default, W3C Geolocation, WinRT Ellipsoid).
  Wgs84Ellipsoid,
  /// Orthometric height in metres above mean sea level / geoid (CoreLocation default, GeoClue2, WinRT Geoid).
  MeanSeaLevel,
};

/// @brief Backend support and current service availability, independent of authorization.
enum class LocationAvailability {
  /// A platform location backend is implemented and system location services are enabled.
  Available,
  /// The system-wide location switch is currently turned off.
  ServiceDisabled,
  /// Location acquisition is currently unavailable (for example, missing system daemon or insecure Web context).
  Unavailable,
  /// Availability cannot be established without initiating acquisition.
  Unknown,
  /// This platform target or compatibility build does not implement a location backend.
  UnsupportedPlatform,
};

/// @brief Read-only authorization state observed during a capability query.
///
/// This snapshot does not trigger prompts or replace HuxerUI Core's permission APIs. Drive interactive requests
/// through UseApplication().RequestPermissionAsync() and OpenPermissionSettingsAsync() with Permission::Location,
/// Permission::PreciseLocation, and Permission::BackgroundLocation.
enum class LocationAccess {
  /// Foreground precise location authorization is granted.
  GrantedPrecise,
  /// Only foreground approximate or coarse location authorization is granted.
  GrantedApproximate,
  /// The user has not yet made an authorization decision.
  NotDetermined,
  /// The host prompts when acquisition starts rather than exposing a separate permission request API (Web, Linux portal).
  PromptOnUse,
  /// Access is denied or permanently denied.
  Denied,
  /// Access is restricted by operating-system policy, parental controls, or device management.
  Restricted,
  /// Authorization could not be determined prior to acquisition.
  Unknown,
};

/// @brief Snapshot of location backend support, availability, and current access before acquisition.
///
/// Obtain through LocationService::GetCapabilities(). Modifying a returned copy does not configure the service.
/// Availability and authorization can change between a capability query and a subsequent location request.
struct LocationCapabilities {
  /// Backend support and system location switch status, independent of access.
  LocationAvailability availability = LocationAvailability::Unknown;
  /// Current read-only authorization state observed by the platform backend.
  LocationAccess access = LocationAccess::Unknown;
  /// Whether LocationService::GetLastKnownAsync() can read a platform-cached fix without waking positioning hardware.
  bool supports_last_known = false;
  /// Whether LocationService::Subscribe() accepts WatchOptions::allow_background on this platform.
  bool supports_background = false;
  /// Whether the platform distinguishes approximate and precise authorization grants.
  bool supports_precise_toggle = false;

  bool operator==(const LocationCapabilities&) const = default;
};

/// @brief Geographic coordinate expressed in WGS-84 (EPSG:4326) degrees.
///
/// @code{.cpp}
/// const huxerui::location::Coordinate shanghai{31.2304, 121.4737};
/// @endcode
struct Coordinate {
  /// Latitude in degrees within [-90.0, 90.0]; positive north, negative south.
  double latitude = 0.0;
  /// Longitude in degrees within [-180.0, 180.0]; positive east, negative west.
  double longitude = 0.0;

  bool operator==(const Coordinate&) const = default;
};

/// @brief A geographic position fix produced by the platform location provider.
///
/// Optional measurements are absent rather than using negative sentinel values when unavailable from the platform.
/// Horizontal coordinates are always validated to be finite WGS-84 values before delivery.
struct LocationFix {
  /// Horizontal position in WGS-84 degrees.
  Coordinate coordinate;
  /// Estimated horizontal uncertainty radius in metres (>= 0, approximately 68% confidence), when supplied.
  std::optional<double> horizontal_accuracy_metres;

  /// Altitude in metres relative to altitude_reference, when supplied.
  std::optional<double> altitude_metres;
  /// Vertical datum for altitude_metres, or AltitudeReference::Unknown when altitude is absent or unspecified.
  AltitudeReference altitude_reference = AltitudeReference::Unknown;
  /// Estimated vertical uncertainty in metres (>= 0), when supplied.
  std::optional<double> vertical_accuracy_metres;

  /// Ground speed in metres per second (>= 0), when supplied.
  std::optional<double> speed_mps;
  /// Estimated speed uncertainty in metres per second (>= 0), when supplied.
  std::optional<double> speed_accuracy_mps;

  /// Direction of travel over ground in [0.0, 360.0) degrees clockwise from true north, when supplied.
  /// Device compass heading belongs to Lib-Sensors rather than LocationFix.
  std::optional<double> course_degrees;
  /// Estimated course uncertainty in degrees (>= 0), when supplied.
  std::optional<double> course_accuracy_degrees;

  /// Source-reported UTC acquisition time. Falls back to system clock arrival time if the provider supplies none.
  std::chrono::system_clock::time_point timestamp{};
  /// Monotonic clock timestamp recorded when the adapter observed the fix; used for throttling and deduplication.
  std::chrono::steady_clock::time_point observed_at{};

  /// Effective precision authorization active when this fix was produced.
  LocationAccuracyLevel accuracy_level = LocationAccuracyLevel::Unknown;
  /// True when the platform identifies the fix as simulated/mocked, false when confirmed real, empty when unknown.
  std::optional<bool> is_mock;

  bool operator==(const LocationFix&) const = default;
};

/// @brief Request configuration for one LocationService::GetCurrentAsync() call.
///
/// Options are validated when the returned Task starts executing. Invalid values yield
/// LocationErrorCode::InvalidArgument without starting hardware.
/// @code{.cpp}
/// using namespace std::chrono_literals;
/// const huxerui::location::CurrentLocationOptions options{
///     .accuracy = huxerui::location::LocationAccuracy::High,
///     .timeout = 10s,
///     .max_age = 30s,
///     .require_precise = true,
/// };
/// @endcode
struct CurrentLocationOptions {
  /// Desired accuracy and power profile.
  LocationAccuracy accuracy = LocationAccuracy::Balanced;
  /// Positive deadline measured from Task execution start. Zero or negative values fail with InvalidArgument.
  std::chrono::milliseconds timeout{15000};
  /// Maximum acceptable age of a cached fix (>= 0). Zero requests a fresh fix. Negative values fail with InvalidArgument.
  std::chrono::milliseconds max_age{0};
  /// When true, approximate-only authorization or an approximate fix fails with LocationErrorCode::ReducedAccuracy.
  bool require_precise = false;

  bool operator==(const CurrentLocationOptions&) const = default;
};

/// @brief Stream configuration for LocationService::Subscribe().
///
/// Multiple concurrent subscriptions share a single underlying platform stream aggregated by highest accuracy,
/// shortest min_interval, smallest min_distance_metres, and logical OR of allow_background, while each subscriber
/// receives independently filtered updates.
/// @code{.cpp}
/// using namespace std::chrono_literals;
/// const huxerui::location::WatchOptions options{
///     .accuracy = huxerui::location::LocationAccuracy::High,
///     .min_interval = 2s,
///     .min_distance_metres = 10.0,
/// };
/// @endcode
struct WatchOptions {
  /// Desired accuracy and power profile.
  LocationAccuracy accuracy = LocationAccuracy::Balanced;
  /// Minimum monotonic interval between delivered updates (>= 0). Zero delivers every fix passing displacement checks.
  std::chrono::milliseconds min_interval{5000};
  /// Minimum WGS-84 great-circle displacement in metres before delivering the next update (>= 0, finite).
  double min_distance_metres = 0.0;
  /// Keep receiving updates while the application is in Background. Requires platform support
  /// (LocationCapabilities::supports_background), host background declarations, and Permission::BackgroundLocation.
  /// When false, updates pause automatically in Background and resume on return to foreground.
  bool allow_background = false;
  /// When true, approximate-only authorization or an approximate fix terminates the subscription with ReducedAccuracy.
  bool require_precise = false;

  bool operator==(const WatchOptions&) const = default;
};

/// @brief Portable error categories for capability queries, cached lookups, one-shot fixes, and subscriptions.
///
/// Task cancellation is not an error category; canceling an awaiting Task suppresses completion.
enum class LocationErrorCode {
  /// An option, timeout, threshold, accuracy enum, or callback argument violated its contract.
  InvalidArgument,
  /// The application location service has shut down with its owning Runtime.
  Closed,
  /// A platform capability query failed unexpectedly.
  QueryFailed,
  /// No location backend is implemented for this target platform or compatibility build.
  UnsupportedPlatform,
  /// The platform backend does not support a requested configuration, such as WatchOptions::allow_background.
  UnsupportedConfiguration,
  /// System-wide location services are disabled.
  ServiceDisabled,
  /// No usable position source is currently available (missing daemon, insecure Web context, or no enabled provider).
  Unavailable,
  /// Authorization has not yet been granted; request it through UseApplication().RequestPermissionAsync().
  PermissionRequired,
  /// Authorization was denied or restricted by user choice or operating-system policy.
  PermissionDenied,
  /// require_precise was set, but the application only holds approximate location authorization.
  ReducedAccuracy,
  /// Required host declarations (AndroidManifest permissions, Info.plist usage descriptions, or background modes) are missing.
  ConfigurationMissing,
  /// A one-shot GetCurrentAsync() request reached its deadline before producing a valid fix.
  Timeout,
  /// The platform backend failed to start location acquisition.
  StartFailed,
  /// An unrecoverable platform error occurred while acquiring or reading location updates.
  ReadFailed,
};

/// @brief Operational failure carrying a portable category and diagnostic text for logs.
struct LocationError {
  /// Portable error category suitable for programmatic application logic.
  LocationErrorCode code = LocationErrorCode::ReadFailed;
  /// Human-readable diagnostic message; wording may vary across platforms and releases.
  std::string message;

  bool operator==(const LocationError&) const = default;
};

/// @brief Owned result of a location operation, holding either a success value or a LocationError.
///
/// Check Succeeded() before calling Value() or Error(). Accessors borrow the stored value; move the result to transfer
/// ownership of move-only types such as Subscription.
/// @tparam T Owned success payload type.
template <class T> using LocationResult = huxerui::Result<T, LocationError>;

/// @brief Callback invoked on the application thread with an accepted LocationFix or one terminal LocationError.
using LocationCallback = std::function<void(LocationResult<LocationFix>)>;

namespace detail {
class Service;
} // namespace detail

/// @brief Move-only RAII handle owning an admitted continuous location subscription.
///
/// Construct empty handles freely and assign admitted handles returned by LocationService::Subscribe().
/// All operations and destruction of a live handle must occur on the application thread. Destruction, move assignment,
/// or calling Stop() ends delivery immediately and suppresses callbacks already queued for dispatch. A terminal error
/// or Runtime shutdown retires the subscription automatically.
/// @see LocationService::Subscribe()
class Subscription {
public:
  Subscription() = default;
  ~Subscription();
  Subscription(Subscription&& other) noexcept;
  Subscription& operator=(Subscription&& other) noexcept;
  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;

  /// @brief Stops delivery immediately and releases this subscription's claim on the underlying location stream.
  ///
  /// Safe to call repeatedly, on an empty handle, or from inside the subscription's own callback. Suppresses any
  /// pending callbacks that have not yet been invoked.
  /// @pre Must be called on the application thread if the subscription is still live.
  void Stop() noexcept;

private:
  Subscription(std::weak_ptr<detail::Service> service, std::uint64_t id);

  std::weak_ptr<detail::Service> service_;
  std::uint64_t id_ = 0;
  friend class detail::Service;
};

/// @brief Lightweight application-thread handle to the installed location service.
///
/// Obtain with UseLocation() after registering Install() in AppOptions::application_hooks. Handles hold a weak
/// reference to the application service; after Runtime shutdown, queries and subscriptions fail with
/// LocationErrorCode::Closed. Calling methods off the application thread throws std::logic_error.
///
/// @code{.cpp}
/// using namespace huxerui;
/// using namespace huxerui::location;
///
/// const auto location = UseLocation();
/// const auto tasks = UseApplicationTaskScope();
/// tasks.Launch([location]() -> Task<void> {
///   const auto result = co_await location.GetCurrentAsync({.accuracy = LocationAccuracy::Balanced});
///   if (result.Succeeded()) {
///     const auto& coord = result->coordinate;
///     (void)coord;
///   }
/// });
/// @endcode
/// @see Install(), UseLocation(), Subscription
class LocationService {
public:
  /// @brief Queries platform capabilities and current read-only authorization without prompting or waking hardware.
  ///
  /// Unsupported platforms and disabled system location switches are reported as successful LocationCapabilities
  /// snapshots rather than query errors.
  /// @return LocationResult containing LocationCapabilities on success, or LocationError (Closed or QueryFailed) on failure.
  /// @pre Call on the application thread outside composition.
  /// @throws std::logic_error If called off the application thread.
  LocationResult<LocationCapabilities> GetCapabilities() const;

  /// @brief Reads the platform's last known cached position without starting positioning hardware.
  ///
  /// On platforms where LocationCapabilities::supports_last_known is false (Windows, Linux, Web), or when no cached fix
  /// is available, the returned Task succeeds with std::nullopt.
  /// @return Lazy Task yielding a LocationResult with an optional LocationFix on success, or LocationError on failure
  /// (such as Closed, UnsupportedPlatform, ServiceDisabled, PermissionRequired, PermissionDenied, or ConfigurationMissing).
  /// Canceling the Task requests native cancellation and suppresses result delivery.
  /// @pre Create and await the Task on the application thread outside composition.
  /// @throws std::logic_error If executed off the application thread.
  Task<LocationResult<std::optional<LocationFix>>> GetLastKnownAsync() const;

  /// @brief Acquires a single WGS-84 location fix subject to accuracy, freshness, and timeout options.
  ///
  /// The returned Task is lazy and starts acquisition only when awaited. Both platform-native timeouts and a library
  /// safety deadline enforce options.timeout. On hosts with LocationAccess::PromptOnUse (Web and sandboxed Linux),
  /// executing this Task may trigger the host's permission prompt.
  /// @param options Desired accuracy profile, positive timeout, non-negative max_age, and precision requirement.
  /// @return Lazy Task yielding a LocationResult with a validated LocationFix on success, or LocationError on failure
  /// (including InvalidArgument, Closed, ServiceDisabled, PermissionRequired, PermissionDenied, ReducedAccuracy,
  /// ConfigurationMissing, Unavailable, Timeout, StartFailed, or ReadFailed). Canceling the Task cancels the underlying
  /// platform request and suppresses result delivery.
  /// @pre Create and await the Task on the application thread outside composition.
  /// @throws std::logic_error If executed off the application thread.
  Task<LocationResult<LocationFix>> GetCurrentAsync(CurrentLocationOptions options = {}) const;

  /// @brief Admits a continuous location subscription delivering updates on the application thread.
  ///
  /// Uses a two-stage error boundary:
  /// - Synchronous return failures report admission errors: InvalidArgument, Closed, UnsupportedPlatform, and
  ///   UnsupportedConfiguration (for example, allow_background on a platform where supports_background is false).
  /// - Runtime failures (ServiceDisabled, Unavailable, PermissionRequired, PermissionDenied, ReducedAccuracy,
  ///   ConfigurationMissing, StartFailed, ReadFailed) are delivered once asynchronously through on_update and retire
  ///   the subscription. Transient signal loss (such as CoreLocation kCLErrorLocationUnknown) does not end the stream.
  ///
  /// @param on_update Non-empty callback invoked on the application thread for each accepted fix or one terminal error.
  /// @param options Accuracy profile, throttling interval, displacement filter, background policy, and precision check.
  /// @return LocationResult owning a live Subscription on admission, or a synchronous admission LocationError.
  /// Retain the returned Subscription for as long as updates are needed.
  /// @pre Call on the application thread outside composition.
  /// @throws std::logic_error If called off the application thread.
  /// @code{.cpp}
  /// auto sub = location.Subscribe(
  ///     [](LocationResult<LocationFix> update) {
  ///       if (!update.Succeeded()) return;
  ///       const auto& coord = update->coordinate;
  ///       (void)coord;
  ///     },
  ///     {.accuracy = LocationAccuracy::High, .min_interval = std::chrono::seconds{2}, .min_distance_metres = 5.0});
  /// @endcode
  LocationResult<Subscription> Subscribe(LocationCallback on_update, WatchOptions options = {}) const;

private:
  explicit LocationService(std::weak_ptr<detail::Service> service) : service_(std::move(service)) {}

  std::weak_ptr<detail::Service> service_;
  friend LocationService UseLocation();
};

/// @brief Installs the application location service and registers the current platform's backend factory.
///
/// Platform resources are opened lazily on the first capability query or location request. Installing the library
/// never starts positioning hardware or displays an authorization prompt.
/// @param context Borrowed application installation context; not retained after this function returns.
/// @pre Register once in AppOptions::application_hooks before calling UseLocation().
/// @code{.cpp}
/// const huxerui::Application application{
///     App,
///     {.application_hooks = {huxerui::location::Install}},
/// };
/// @endcode
void Install(ApplicationContext& context);

/// @brief Retrieves a lightweight handle to the current application's installed location service.
///
/// Callable during composition or from application-thread handlers. Service methods on the returned handle must still
/// be invoked outside composition on the application thread.
/// @return A LocationService handle bound weakly to the current Runtime's location service.
/// @pre Install() must have been registered in AppOptions::application_hooks for the active application.
/// @throws std::logic_error If Install() was not registered or no active application context exists.
LocationService UseLocation();

} // namespace huxerui::location
