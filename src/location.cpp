#include "platform_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <numbers>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <huxerui/platform_registry.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace huxerui::location::detail {

namespace {

constexpr char platform_module[] = "location/Platform";
constexpr double earth_mean_radius_metres = 6'371'008.8;

int AccuracyRank(LocationAccuracy accuracy) noexcept {
  switch (accuracy) {
    case LocationAccuracy::LowPower: return 0;
    case LocationAccuracy::Balanced: return 1;
    case LocationAccuracy::High: return 2;
    case LocationAccuracy::Navigation: return 3;
  }
  return -1;
}

std::optional<LocationErrorCode> PreflightRuntimeError(
    const LocationCapabilities& capabilities,
    bool require_precise,
    bool allow_missing_last_known = false) {
  if (capabilities.availability == LocationAvailability::UnsupportedPlatform)
    return LocationErrorCode::UnsupportedPlatform;
  if (capabilities.availability == LocationAvailability::ServiceDisabled)
    return LocationErrorCode::ServiceDisabled;
  if (capabilities.availability == LocationAvailability::Unavailable)
    return LocationErrorCode::Unavailable;

  switch (capabilities.access) {
    case LocationAccess::Denied:
    case LocationAccess::Restricted:
      return LocationErrorCode::PermissionDenied;
    case LocationAccess::NotDetermined:
      return LocationErrorCode::PermissionRequired;
    case LocationAccess::GrantedApproximate:
      if (require_precise) return LocationErrorCode::ReducedAccuracy;
      break;
    case LocationAccess::GrantedPrecise:
    case LocationAccess::PromptOnUse:
    case LocationAccess::Unknown:
      break;
  }
  (void)allow_missing_last_known;
  return std::nullopt;
}

struct PendingStreamDelivery {
  std::optional<LocationFix> latest;
  std::optional<LocationError> error;
};

/// Thread-safe bounded mailbox separating platform callback threads from the application thread.
class StreamMailbox {
public:
  explicit StreamMailbox(std::function<void()> schedule) : schedule_(std::move(schedule)) {}

  void Open(std::uint64_t generation) {
    std::lock_guard lock(mutex_);
    slots_[generation] = Slot{};
  }

  bool Completed(std::uint64_t generation) const {
    std::lock_guard lock(mutex_);
    const auto found = slots_.find(generation);
    return found == slots_.end() || found->second.completed;
  }

  void Close(std::uint64_t generation) {
    std::lock_guard lock(mutex_);
    slots_.erase(generation);
  }

  void Submit(std::uint64_t generation, LocationResult<LocationFix> result) {
    bool should_schedule = false;
    {
      std::lock_guard lock(mutex_);
      const auto found = slots_.find(generation);
      if (found == slots_.end() || found->second.completed) return;
      auto& slot = found->second;
      if (!result.Succeeded()) {
        slot.pending = PendingStreamDelivery{.error = std::move(result).Error()};
        slot.completed = true;
      } else {
        auto sanitized = SanitizeFix(std::move(result).Value());
        if (!sanitized) return;
        slot.pending.latest = std::move(*sanitized);
      }
      should_schedule = !std::exchange(drain_pending_, true);
    }
    if (should_schedule) schedule_();
  }

  std::vector<std::pair<std::uint64_t, PendingStreamDelivery>> Drain() {
    std::lock_guard lock(mutex_);
    drain_pending_ = false;
    std::vector<std::pair<std::uint64_t, PendingStreamDelivery>> ready;
    for (auto& [generation, slot] : slots_) {
      if (slot.pending.error || slot.pending.latest) {
        ready.emplace_back(generation, std::exchange(slot.pending, {}));
      }
    }
    return ready;
  }

private:
  struct Slot {
    PendingStreamDelivery pending;
    bool completed = false;
  };

  std::function<void()> schedule_;
  mutable std::mutex mutex_;
  std::map<std::uint64_t, Slot> slots_;
  bool drain_pending_ = false;
};

struct Subscriber {
  WatchOptions options;
  std::shared_ptr<LocationCallback> callback;
  std::uint64_t generation = 0;
  bool admission_error_pending = false;

  bool has_delivered = false;
  Coordinate last_coordinate{};
  std::chrono::steady_clock::time_point last_observed{};
  std::chrono::system_clock::time_point last_timestamp{};
};

struct ActiveStream {
  std::uint64_t generation = 0;
  StreamConfig config;
  StopAcquisition stop;
};

bool AcceptFixForSubscriber(Subscriber& subscriber, const LocationFix& fix) {
  if (!subscriber.has_delivered) {
    subscriber.has_delivered = true;
    subscriber.last_coordinate = fix.coordinate;
    subscriber.last_observed = fix.observed_at;
    subscriber.last_timestamp = fix.timestamp;
    return true;
  }

  if (fix.timestamp != std::chrono::system_clock::time_point{} &&
      subscriber.last_timestamp != std::chrono::system_clock::time_point{} &&
      fix.timestamp < subscriber.last_timestamp) {
    return false;
  }

  if (subscriber.options.min_interval.count() > 0 &&
      (fix.observed_at - subscriber.last_observed) < subscriber.options.min_interval) {
    return false;
  }

  if (subscriber.options.min_distance_metres > 0.0 &&
      HaversineDistanceMetres(subscriber.last_coordinate, fix.coordinate) < subscriber.options.min_distance_metres) {
    return false;
  }

  subscriber.last_coordinate = fix.coordinate;
  subscriber.last_observed = fix.observed_at;
  if (fix.timestamp != std::chrono::system_clock::time_point{}) {
    subscriber.last_timestamp = fix.timestamp;
  }
  return true;
}

} // namespace

LocationError Error(LocationErrorCode code) {
  switch (code) {
    case LocationErrorCode::InvalidArgument: return {code, "Invalid location argument."};
    case LocationErrorCode::Closed: return {code, "The application location service has closed."};
    case LocationErrorCode::QueryFailed: return {code, "The platform location capability query failed."};
    case LocationErrorCode::UnsupportedPlatform: return {code, "Location services are unsupported on this platform."};
    case LocationErrorCode::UnsupportedConfiguration:
      return {code, "The requested location configuration is unsupported on this platform."};
    case LocationErrorCode::ServiceDisabled: return {code, "System location services are disabled."};
    case LocationErrorCode::Unavailable: return {code, "Location services are currently unavailable."};
    case LocationErrorCode::PermissionRequired: return {code, "Location authorization must be requested first."};
    case LocationErrorCode::PermissionDenied: return {code, "Location access was denied or restricted."};
    case LocationErrorCode::ReducedAccuracy:
      return {code, "Precise location was requested, but only approximate access is granted."};
    case LocationErrorCode::ConfigurationMissing:
      return {code, "Required platform location declarations or usage descriptions are missing."};
    case LocationErrorCode::Timeout: return {code, "The location request timed out before receiving a fix."};
    case LocationErrorCode::StartFailed: return {code, "The platform could not start location acquisition."};
    case LocationErrorCode::ReadFailed: return {code, "The platform encountered an error while acquiring location."};
  }
  return {code, "Unknown location error."};
}

LocationError Error(LocationErrorCode code, std::string message) {
  if (message.empty()) return Error(code);
  return {code, std::move(message)};
}

bool ValidAccuracy(LocationAccuracy accuracy) noexcept {
  return AccuracyRank(accuracy) >= 0;
}

bool ValidCoordinate(Coordinate coordinate) noexcept {
  return std::isfinite(coordinate.latitude) && std::isfinite(coordinate.longitude) &&
         coordinate.latitude >= -90.0 && coordinate.latitude <= 90.0 &&
         coordinate.longitude >= -180.0 && coordinate.longitude <= 180.0;
}

double HaversineDistanceMetres(Coordinate from, Coordinate to) noexcept {
  constexpr double deg_to_rad = std::numbers::pi / 180.0;
  const double lat1 = from.latitude * deg_to_rad;
  const double lat2 = to.latitude * deg_to_rad;
  const double dlat = (to.latitude - from.latitude) * deg_to_rad;
  const double dlon = (to.longitude - from.longitude) * deg_to_rad;
  const double sin_dlat = std::sin(dlat * 0.5);
  const double sin_dlon = std::sin(dlon * 0.5);
  const double h = sin_dlat * sin_dlat + std::cos(lat1) * std::cos(lat2) * sin_dlon * sin_dlon;
  const double clamped = std::clamp(h, 0.0, 1.0);
  return 2.0 * earth_mean_radius_metres * std::asin(std::sqrt(clamped));
}

std::optional<LocationFix> SanitizeFix(LocationFix fix) noexcept {
  if (!ValidCoordinate(fix.coordinate)) return std::nullopt;

  auto clean_non_negative = [](std::optional<double>& value) {
    if (value && (!std::isfinite(*value) || *value < 0.0)) value.reset();
  };
  clean_non_negative(fix.horizontal_accuracy_metres);
  clean_non_negative(fix.vertical_accuracy_metres);
  clean_non_negative(fix.speed_mps);
  clean_non_negative(fix.speed_accuracy_mps);
  clean_non_negative(fix.course_accuracy_degrees);

  if (fix.altitude_metres && !std::isfinite(*fix.altitude_metres)) {
    fix.altitude_metres.reset();
    fix.altitude_reference = AltitudeReference::Unknown;
    fix.vertical_accuracy_metres.reset();
  }
  if (!fix.altitude_metres) {
    fix.altitude_reference = AltitudeReference::Unknown;
  }

  if (fix.course_degrees) {
    if (!std::isfinite(*fix.course_degrees) || *fix.course_degrees < 0.0) {
      fix.course_degrees.reset();
      fix.course_accuracy_degrees.reset();
    } else {
      double normalized = std::fmod(*fix.course_degrees, 360.0);
      if (normalized < 0.0) normalized += 360.0;
      if (normalized >= 360.0) normalized = 0.0;
      fix.course_degrees = normalized;
    }
  }

  if (fix.observed_at == std::chrono::steady_clock::time_point{}) {
    fix.observed_at = std::chrono::steady_clock::now();
  }
  if (fix.timestamp == std::chrono::system_clock::time_point{}) {
    fix.timestamp = std::chrono::system_clock::now();
  }

  return fix;
}

#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__) && !defined(_WIN32) && !defined(__linux__) && \
    !(defined(__APPLE__) && (TARGET_OS_IOS || TARGET_OS_OSX))
namespace {
class UnsupportedBackend final : public PlatformBackend {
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
  return std::make_shared<UnsupportedBackend>();
}
#endif

class Service final : public std::enable_shared_from_this<Service> {
public:
  explicit Service(TaskScope tasks) : tasks_(std::move(tasks)), thread_(std::this_thread::get_id()) {}

  ~Service() {
    CloseActiveStream();
    std::map<std::uint64_t, StopAcquisition> pending;
    pending.swap(in_flight_requests_);
    for (auto& [id, cancel] : pending) {
      if (cancel) cancel();
    }
  }

  void Initialize() {
    mailbox_ = std::make_shared<StreamMailbox>([tasks = tasks_, weak = weak_from_this()] {
      tasks.Post([weak] {
        if (auto service = weak.lock()) service->Drain();
      });
    });
  }

  LocationResult<LocationCapabilities> QueryCapabilities() {
    RequireThread();
    try {
      EnsureBackend();
      return backend_->QueryCapabilities();
    } catch (const std::exception& failure) {
      return LocationResult<LocationCapabilities>::Failure(
          {LocationErrorCode::QueryFailed, failure.what()});
    }
  }

  LocationResult<Subscription> Admit(LocationCallback callback, WatchOptions options) {
    RequireThread();
    if (!callback || !ValidAccuracy(options.accuracy) || options.min_interval.count() < 0 ||
        !std::isfinite(options.min_distance_metres) || options.min_distance_metres < 0.0) {
      return LocationResult<Subscription>::Failure(Error(LocationErrorCode::InvalidArgument));
    }

    const auto capabilities = QueryCapabilities();
    if (capabilities.Succeeded()) {
      const auto& caps = capabilities.Value();
      if (caps.availability == LocationAvailability::UnsupportedPlatform) {
        return LocationResult<Subscription>::Failure(Error(LocationErrorCode::UnsupportedPlatform));
      }
      if (options.allow_background && !caps.supports_background) {
        return LocationResult<Subscription>::Failure(Error(LocationErrorCode::UnsupportedConfiguration));
      }
    }

    const auto id = next_id_++;
    auto& subscriber = subscribers_
                           .emplace(id, Subscriber{.options = options,
                                                   .callback = std::make_shared<LocationCallback>(std::move(callback))})
                           .first->second;

    const auto preflight = capabilities.Succeeded()
                               ? PreflightRuntimeError(capabilities.Value(), options.require_precise)
                               : std::nullopt;
    if (preflight) {
      subscriber.admission_error_pending = true;
      tasks_.Post([weak = weak_from_this(), id, error = Error(*preflight)] {
        if (auto service = weak.lock()) service->FailSubscriber(id, error);
      });
    } else {
      ScheduleReconcile();
    }

    return LocationResult<Subscription>::Success(Subscription(weak_from_this(), id));
  }

  void Remove(std::uint64_t id) noexcept {
    if (std::this_thread::get_id() != thread_) std::terminate();
    const auto found = subscribers_.find(id);
    if (found == subscribers_.end()) return;
    subscribers_.erase(found);
    if (active_ && std::ranges::none_of(subscribers_, [gen = active_->generation](const auto& entry) {
          return entry.second.generation == gen;
        })) {
      CloseActiveStream();
    }
    ScheduleReconcile();
  }

  void OnLifecycle(ApplicationLifecycleState state) {
    const bool background = state == ApplicationLifecycleState::Background;
    if (background == background_) return;
    background_ = background;
    if (background) {
      // Foreground-only subscribers pause immediately in Background.
      for (auto& [id, subscriber] : subscribers_) {
        if (!subscriber.options.allow_background) {
          subscriber.generation = 0;
          subscriber.has_delivered = false;
        }
      }
    }
    Reconcile();
  }

  StopAcquisition StartLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) {
    RequireThread();
    const auto capabilities = QueryCapabilities();
    if (!capabilities.Succeeded()) {
      completion(LocationResult<std::optional<LocationFix>>::Failure(capabilities.Error()));
      return {};
    }
    if (const auto err = PreflightRuntimeError(capabilities.Value(), /*require_precise=*/false)) {
      completion(LocationResult<std::optional<LocationFix>>::Failure(Error(*err)));
      return {};
    }
    if (!capabilities.Value().supports_last_known) {
      completion(LocationResult<std::optional<LocationFix>>::Success(std::nullopt));
      return {};
    }

    const auto req_id = next_request_id_++;
    auto settled = std::make_shared<std::atomic<bool>>(false);
    auto weak = weak_from_this();

    auto finish = [weak, req_id, settled, completion = std::move(completion)](
                      LocationResult<std::optional<LocationFix>> result) mutable {
      if (settled->exchange(true)) return;
      if (result.Succeeded() && result.Value().has_value()) {
        auto sanitized = SanitizeFix(std::move(*result.Value()));
        result = LocationResult<std::optional<LocationFix>>::Success(std::move(sanitized));
      }
      if (auto service = weak.lock()) {
        service->tasks_.Post([weak, req_id] {
          if (auto s = weak.lock()) s->in_flight_requests_.erase(req_id);
        });
      }
      completion(std::move(result));
    };

    try {
      auto stop = backend_->RequestLastKnown(std::move(finish));
      if (!settled->load()) {
        in_flight_requests_[req_id] = stop;
      }
      return [weak, req_id, settled] {
        if (settled->exchange(true)) return;
        if (auto service = weak.lock()) {
          service->CancelRequestOnAppThread(req_id);
        }
      };
    } catch (const std::exception& failure) {
      if (!settled->exchange(true)) {
        completion(LocationResult<std::optional<LocationFix>>::Failure(
            {LocationErrorCode::ReadFailed, failure.what()}));
      }
      return {};
    }
  }

  StopAcquisition StartCurrent(
      CurrentLocationOptions options,
      std::function<void(LocationResult<LocationFix>)> completion) {
    RequireThread();
    if (!ValidAccuracy(options.accuracy) || options.timeout.count() <= 0 || options.max_age.count() < 0) {
      completion(LocationResult<LocationFix>::Failure(Error(LocationErrorCode::InvalidArgument)));
      return {};
    }

    const auto capabilities = QueryCapabilities();
    if (!capabilities.Succeeded()) {
      completion(LocationResult<LocationFix>::Failure(capabilities.Error()));
      return {};
    }
    if (const auto err = PreflightRuntimeError(capabilities.Value(), options.require_precise)) {
      completion(LocationResult<LocationFix>::Failure(Error(*err)));
      return {};
    }

    const auto req_id = next_request_id_++;
    struct RequestState {
      std::atomic<bool> settled{false};
      TaskHandle timeout_timer;
    };
    auto state = std::make_shared<RequestState>();
    auto weak = weak_from_this();

    auto complete_once = [weak, req_id, state, require_precise = options.require_precise,
                          completion = std::move(completion)](LocationResult<LocationFix> result) mutable {
      if (state->settled.exchange(true)) return;
      if (result.Succeeded()) {
        auto sanitized = SanitizeFix(std::move(result).Value());
        if (!sanitized) {
          result = LocationResult<LocationFix>::Failure(Error(LocationErrorCode::ReadFailed,
                                                              "Platform returned an invalid location coordinate."));
        } else if (require_precise && sanitized->accuracy_level == LocationAccuracyLevel::Approximate) {
          result = LocationResult<LocationFix>::Failure(Error(LocationErrorCode::ReducedAccuracy));
        } else {
          result = LocationResult<LocationFix>::Success(std::move(*sanitized));
        }
      }
      if (auto service = weak.lock()) {
        service->tasks_.Post([weak, req_id, state] {
          state->timeout_timer.Cancel();
          if (auto s = weak.lock()) s->in_flight_requests_.erase(req_id);
        });
      }
      completion(std::move(result));
    };

    try {
      auto stop = backend_->RequestCurrent(options, complete_once);
      if (!state->settled.load()) {
        in_flight_requests_[req_id] = std::move(stop);
        state->timeout_timer = tasks_.Launch([weak, req_id, state, timeout = options.timeout,
                                              complete_once]() mutable -> Task<void> {
          co_await Delay(timeout);
          if (state->settled.load()) co_return;
          if (auto service = weak.lock()) {
            service->CancelRequestOnAppThread(req_id);
          }
          complete_once(LocationResult<LocationFix>::Failure(Error(LocationErrorCode::Timeout)));
        });
      }
      return [weak, req_id, state] {
        if (state->settled.exchange(true)) return;
        if (auto service = weak.lock()) {
          if (std::this_thread::get_id() == service->thread_) {
            state->timeout_timer.Cancel();
            service->CancelRequestOnAppThread(req_id);
          } else {
            service->tasks_.Post([weak, req_id, state] {
              state->timeout_timer.Cancel();
              if (auto s = weak.lock()) s->CancelRequestOnAppThread(req_id);
            });
          }
        }
      };
    } catch (const std::exception& failure) {
      if (!state->settled.exchange(true)) {
        completion(LocationResult<LocationFix>::Failure({LocationErrorCode::StartFailed, failure.what()}));
      }
      return {};
    }
  }

private:
  void RequireThread() const {
    if (std::this_thread::get_id() != thread_) {
      throw std::logic_error("Location service operations require the application thread.");
    }
  }

  void EnsureBackend() {
    if (!backend_) {
      backend_ = OpenPlatformModule<std::shared_ptr<PlatformBackend>>(platform_module);
    }
  }

  void CancelRequestOnAppThread(std::uint64_t req_id) {
    auto entry = in_flight_requests_.extract(req_id);
    if (!entry.empty() && entry.mapped()) {
      entry.mapped()();
    }
  }

  void ScheduleReconcile() {
    if (reconcile_pending_) return;
    reconcile_pending_ = true;
    tasks_.Post([weak = weak_from_this()] {
      if (auto service = weak.lock()) {
        service->reconcile_pending_ = false;
        service->Reconcile();
      }
    });
  }

  std::vector<std::uint64_t> EligibleSubscribers() const {
    std::vector<std::uint64_t> ids;
    for (const auto& [id, subscriber] : subscribers_) {
      if (subscriber.admission_error_pending) continue;
      if (background_ && !subscriber.options.allow_background) continue;
      ids.push_back(id);
    }
    return ids;
  }

  std::vector<std::uint64_t> GenerationMembers(std::uint64_t generation) const {
    std::vector<std::uint64_t> ids;
    for (const auto& [id, subscriber] : subscribers_) {
      if (subscriber.generation == generation) ids.push_back(id);
    }
    return ids;
  }

  StreamConfig AggregateConfig(const std::vector<std::uint64_t>& ids) const {
    const auto& first = subscribers_.at(ids.front()).options;
    StreamConfig config{
        .accuracy = first.accuracy,
        .min_interval = first.min_interval,
        .min_distance_metres = first.min_distance_metres,
        .allow_background = first.allow_background,
    };
    for (std::size_t i = 1; i < ids.size(); ++i) {
      const auto& opt = subscribers_.at(ids[i]).options;
      if (AccuracyRank(opt.accuracy) > AccuracyRank(config.accuracy)) config.accuracy = opt.accuracy;
      config.min_interval = std::min(config.min_interval, opt.min_interval);
      config.min_distance_metres = std::min(config.min_distance_metres, opt.min_distance_metres);
      config.allow_background = config.allow_background || opt.allow_background;
    }
    return config;
  }

  void Reconcile() {
    OnLifecycleStateSync();
    auto ids = EligibleSubscribers();
    if (ids.empty()) {
      CloseActiveStream();
      return;
    }

    const auto desired = AggregateConfig(ids);
    if (active_) {
      if (!mailbox_->Completed(active_->generation) && active_->config == desired) {
        for (auto id : ids) subscribers_.at(id).generation = active_->generation;
        return;
      }
      CloseActiveStream();
    }

    const auto capabilities = QueryCapabilities();
    if (!capabilities.Succeeded()) {
      const auto error = LocationError{LocationErrorCode::StartFailed, capabilities.Error().message};
      for (auto id : ids) FailSubscriber(id, error);
      return;
    }

    // Fail any subscriber that cannot run under the observed capabilities.
    std::vector<std::uint64_t> remaining;
    for (auto id : ids) {
      const auto found = subscribers_.find(id);
      if (found == subscribers_.end()) continue;
      if (found->second.options.allow_background && !capabilities.Value().supports_background) {
        FailSubscriber(id, Error(LocationErrorCode::UnsupportedConfiguration));
        continue;
      }
      if (const auto err = PreflightRuntimeError(capabilities.Value(), found->second.options.require_precise)) {
        FailSubscriber(id, Error(*err));
        continue;
      }
      remaining.push_back(id);
    }
    if (remaining.empty()) return;

    const auto final_config = AggregateConfig(remaining);
    const auto generation = next_generation_++;
    for (auto id : remaining) subscribers_.at(id).generation = generation;

    mailbox_->Open(generation);
    active_ = ActiveStream{.generation = generation, .config = final_config, .stop = {}};

    auto receiver = [weak = std::weak_ptr<StreamMailbox>(mailbox_), generation](LocationResult<LocationFix> result) {
      if (auto mailbox = weak.lock()) mailbox->Submit(generation, std::move(result));
    };

    auto start_result = LocationResult<StopAcquisition>::Failure(Error(LocationErrorCode::StartFailed));
    try {
      start_result = backend_->StartUpdates(final_config, std::move(receiver));
    } catch (const std::exception& failure) {
      start_result = LocationResult<StopAcquisition>::Failure({LocationErrorCode::StartFailed, failure.what()});
    }

    if (start_result.Succeeded()) {
      if (active_ && active_->generation == generation) {
        active_->stop = std::move(start_result).Value();
      } else if (auto stop = std::move(start_result).Value()) {
        stop();
      }
    } else {
      CloseActiveStream();
      FailGeneration(generation, start_result.Error());
    }
  }

  void OnLifecycleStateSync() {
    const bool background = UseApplication().LifecycleState() == ApplicationLifecycleState::Background;
    if (background != background_) {
      background_ = background;
      if (background_) {
        for (auto& [id, subscriber] : subscribers_) {
          if (!subscriber.options.allow_background) {
            subscriber.generation = 0;
            subscriber.has_delivered = false;
          }
        }
      }
    }
  }

  void CloseActiveStream() noexcept {
    if (!active_) return;
    auto current = std::move(*active_);
    active_.reset();
    mailbox_->Close(current.generation);
    if (current.stop) current.stop();
  }

  void Drain() {
    auto ready = mailbox_->Drain();
    OnLifecycleStateSync();
    for (auto& [generation, delivery] : ready) {
      auto ids = GenerationMembers(generation);
      for (auto id : ids) {
        const auto found = subscribers_.find(id);
        if (found == subscribers_.end() || found->second.generation != generation) continue;
        if (background_ && !found->second.options.allow_background) continue;

        if (delivery.error) {
          FailSubscriber(id, *delivery.error);
          continue;
        }
        if (!delivery.latest) continue;

        if (found->second.options.require_precise &&
            delivery.latest->accuracy_level == LocationAccuracyLevel::Approximate) {
          FailSubscriber(id, Error(LocationErrorCode::ReducedAccuracy));
          continue;
        }

        if (AcceptFixForSubscriber(found->second, *delivery.latest)) {
          auto callback = found->second.callback;
          (*callback)(LocationResult<LocationFix>::Success(*delivery.latest));
        }
      }
    }
  }

  void FailSubscriber(std::uint64_t id, LocationError error) {
    const auto found = subscribers_.find(id);
    if (found == subscribers_.end()) return;
    auto callback = found->second.callback;
    Remove(id);
    (*callback)(LocationResult<LocationFix>::Failure(std::move(error)));
  }

  void FailGeneration(std::uint64_t generation, const LocationError& error) {
    for (auto id : GenerationMembers(generation)) FailSubscriber(id, error);
  }

  TaskScope tasks_;
  std::thread::id thread_;
  std::shared_ptr<StreamMailbox> mailbox_;
  std::shared_ptr<PlatformBackend> backend_;
  std::map<std::uint64_t, Subscriber> subscribers_;
  std::optional<ActiveStream> active_;
  std::map<std::uint64_t, StopAcquisition> in_flight_requests_;
  std::uint64_t next_id_ = 1;
  std::uint64_t next_generation_ = 1;
  std::uint64_t next_request_id_ = 1;
  bool background_ = false;
  bool reconcile_pending_ = false;
};

Task<LocationResult<std::optional<LocationFix>>> RunLastKnown(std::weak_ptr<Service> weak) {
  co_return co_await AwaitCallback<LocationResult<std::optional<LocationFix>>>(
      [weak](auto completion) -> StopAcquisition {
        if (auto service = weak.lock()) {
          return service->StartLastKnown([completion](auto result) { completion.Complete(std::move(result)); });
        }
        completion.Complete(LocationResult<std::optional<LocationFix>>::Failure(Error(LocationErrorCode::Closed)));
        return {};
      });
}

Task<LocationResult<LocationFix>> RunCurrent(std::weak_ptr<Service> weak, CurrentLocationOptions options) {
  co_return co_await AwaitCallback<LocationResult<LocationFix>>(
      [weak, options](auto completion) -> StopAcquisition {
        if (auto service = weak.lock()) {
          return service->StartCurrent(options, [completion](auto result) { completion.Complete(std::move(result)); });
        }
        completion.Complete(LocationResult<LocationFix>::Failure(Error(LocationErrorCode::Closed)));
        return {};
      });
}

void InstallService(ApplicationContext& context, PlatformFactory factory) {
  context.RegisterPlatformModule<std::shared_ptr<PlatformBackend>>(platform_module, std::move(factory));
  auto service = std::make_shared<Service>(UseApplicationTaskScope());
  service->Initialize();
  context.Provide(service);
  context.OnLifecycleChanged([weak = std::weak_ptr<Service>(service)](ApplicationLifecycleState state) {
    if (auto current = weak.lock()) current->OnLifecycle(state);
  });
}

} // namespace huxerui::location::detail

namespace huxerui::location {

Subscription::Subscription(std::weak_ptr<detail::Service> service, std::uint64_t id)
    : service_(std::move(service)), id_(id) {}

Subscription::~Subscription() { Stop(); }

Subscription::Subscription(Subscription&& other) noexcept
    : service_(std::move(other.service_)), id_(std::exchange(other.id_, 0)) {}

Subscription& Subscription::operator=(Subscription&& other) noexcept {
  if (this == &other) return *this;
  Stop();
  service_ = std::move(other.service_);
  id_ = std::exchange(other.id_, 0);
  return *this;
}

void Subscription::Stop() noexcept {
  const auto id = std::exchange(id_, 0);
  if (id != 0) {
    if (auto service = service_.lock()) service->Remove(id);
    service_.reset();
  }
}

LocationResult<LocationCapabilities> LocationService::GetCapabilities() const {
  if (auto service = service_.lock()) return service->QueryCapabilities();
  return LocationResult<LocationCapabilities>::Failure(detail::Error(LocationErrorCode::Closed));
}

Task<LocationResult<std::optional<LocationFix>>> LocationService::GetLastKnownAsync() const {
  return detail::RunLastKnown(service_);
}

Task<LocationResult<LocationFix>> LocationService::GetCurrentAsync(CurrentLocationOptions options) const {
  return detail::RunCurrent(service_, options);
}

LocationResult<Subscription> LocationService::Subscribe(LocationCallback on_update, WatchOptions options) const {
  if (auto service = service_.lock()) return service->Admit(std::move(on_update), options);
  return LocationResult<Subscription>::Failure(detail::Error(LocationErrorCode::Closed));
}

void Install(ApplicationContext& context) {
  detail::InstallService(context, detail::CreatePlatformBackend);
}

LocationService UseLocation() {
  return LocationService(UseService<detail::Service>());
}

} // namespace huxerui::location
