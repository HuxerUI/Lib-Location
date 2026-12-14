#include "location_test_runtime.h"
#include "platform_backend.h"

#include <cmath>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace huxerui::location {
namespace {

using testing::Check;
using testing::TestRuntime;

struct FakeBackend final : detail::PlatformBackend {
  LocationCapabilities capabilities{
      .availability = LocationAvailability::Available,
      .access = LocationAccess::GrantedPrecise,
      .supports_last_known = true,
      .supports_background = true,
      .supports_precise_toggle = true,
  };

  int query_calls = 0;
  int last_known_calls = 0;
  int last_known_cancels = 0;
  int current_calls = 0;
  int current_cancels = 0;
  int stream_starts = 0;
  int stream_stops = 0;

  std::optional<LocationFix> last_known_value;
  bool defer_current = false;
  std::optional<LocationFix> immediate_current_fix;
  std::function<void(LocationResult<LocationFix>)> pending_current_cb;
  CurrentLocationOptions last_current_options{};

  detail::StreamConfig last_stream_config{};
  LocationCallback active_stream_receiver;
  bool fail_next_start = false;

  LocationResult<LocationCapabilities> QueryCapabilities() override {
    ++query_calls;
    return LocationResult<LocationCapabilities>::Success(capabilities);
  }

  detail::StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) override {
    ++last_known_calls;
    completion(LocationResult<std::optional<LocationFix>>::Success(last_known_value));
    return [this] { ++last_known_cancels; };
  }

  detail::StopAcquisition RequestCurrent(
      const CurrentLocationOptions& options,
      std::function<void(LocationResult<LocationFix>)> completion) override {
    ++current_calls;
    last_current_options = options;
    if (!defer_current && immediate_current_fix) {
      completion(LocationResult<LocationFix>::Success(*immediate_current_fix));
      return {};
    }
    pending_current_cb = std::move(completion);
    return [this] {
      ++current_cancels;
      pending_current_cb = {};
    };
  }

  LocationResult<detail::StopAcquisition> StartUpdates(
      const detail::StreamConfig& config,
      LocationCallback receiver) override {
    ++stream_starts;
    last_stream_config = config;
    if (fail_next_start) {
      fail_next_start = false;
      return LocationResult<detail::StopAcquisition>::Failure(detail::Error(LocationErrorCode::StartFailed));
    }
    active_stream_receiver = std::move(receiver);
    return LocationResult<detail::StopAcquisition>::Success([this] {
      ++stream_stops;
      active_stream_receiver = {};
    });
  }
};

Application MakeTestApp(const std::shared_ptr<FakeBackend>& backend) {
  return Application{
      []() -> View { return Text("Location Contract Test"); },
      {
          .application_hooks = {[backend](ApplicationContext& context) {
            detail::InstallService(context, [backend](Runtime&) { return backend; });
          }},
      },
  };
}

LocationFix MakeFix(double lat, double lon,
                    std::chrono::steady_clock::time_point observed = std::chrono::steady_clock::now(),
                    LocationAccuracyLevel level = LocationAccuracyLevel::Precise) {
  LocationFix fix;
  fix.coordinate = {lat, lon};
  fix.horizontal_accuracy_metres = 5.0;
  fix.altitude_metres = 42.0;
  fix.altitude_reference = AltitudeReference::Wgs84Ellipsoid;
  fix.speed_mps = 1.5;
  fix.course_degrees = 90.0;
  fix.timestamp = std::chrono::system_clock::now();
  fix.observed_at = observed;
  fix.accuracy_level = level;
  fix.is_mock = false;
  return fix;
}

void TestValidationAndSyncAdmissionErrors() {
  auto backend = std::make_shared<FakeBackend>();
  backend->capabilities.supports_background = false;
  const auto app = MakeTestApp(backend);
  TestRuntime runtime(app);

  auto service = UseLocation();
  auto caps = service.GetCapabilities();
  Check(caps.Succeeded() && caps->availability == LocationAvailability::Available,
        "GetCapabilities should succeed.");

  // Empty callback
  auto r1 = service.Subscribe({});
  Check(!r1.Succeeded() && r1.Error().code == LocationErrorCode::InvalidArgument,
        "Empty callback must fail synchronously with InvalidArgument.");

  // Negative interval
  auto r2 = service.Subscribe([](LocationResult<LocationFix>) {}, {.min_interval = std::chrono::milliseconds{-1}});
  Check(!r2.Succeeded() && r2.Error().code == LocationErrorCode::InvalidArgument,
        "Negative min_interval must fail synchronously.");

  // NaN distance
  auto r3 = service.Subscribe([](LocationResult<LocationFix>) {},
                              {.min_distance_metres = std::numeric_limits<double>::quiet_NaN()});
  Check(!r3.Succeeded() && r3.Error().code == LocationErrorCode::InvalidArgument,
        "NaN min_distance_metres must fail synchronously.");

  // Unsupported background configuration
  auto r4 = service.Subscribe([](LocationResult<LocationFix>) {}, {.allow_background = true});
  Check(!r4.Succeeded() && r4.Error().code == LocationErrorCode::UnsupportedConfiguration,
        "allow_background on platform without supports_background must fail synchronously.");

  // Unsupported platform
  backend->capabilities.availability = LocationAvailability::UnsupportedPlatform;
  auto r5 = service.Subscribe([](LocationResult<LocationFix>) {});
  Check(!r5.Succeeded() && r5.Error().code == LocationErrorCode::UnsupportedPlatform,
        "UnsupportedPlatform must fail synchronously.");
}

void TestAsyncErrorBoundaryAndPromptOnUse() {
  auto backend = std::make_shared<FakeBackend>();
  backend->capabilities.access = LocationAccess::Denied;
  const auto app = MakeTestApp(backend);
  TestRuntime runtime(app);

  auto service = UseLocation();
  std::optional<LocationErrorCode> received_error;
  auto sub = service.Subscribe([&](LocationResult<LocationFix> res) {
    if (!res.Succeeded()) received_error = res.Error().code;
  });
  Check(sub.Succeeded(), "PermissionDenied should be admitted and delivered asynchronously.");
  Check(!received_error.has_value(), "Error must not fire synchronously during Subscribe.");
  runtime.Pump();
  Check(received_error == LocationErrorCode::PermissionDenied, "Expected async PermissionDenied.");
  Check(backend->stream_starts == 0, "Backend should not start when preflight reports Denied.");

  // PromptOnUse must proceed to backend (Web / Linux Portal contract)
  backend->capabilities.access = LocationAccess::PromptOnUse;
  int fixes = 0;
  auto sub2 = service.Subscribe([&](LocationResult<LocationFix> res) {
    if (res.Succeeded()) ++fixes;
  });
  Check(sub2.Succeeded(), "PromptOnUse subscription should succeed.");
  runtime.Pump();
  Check(backend->stream_starts == 1, "PromptOnUse must start backend stream.");
  backend->active_stream_receiver(LocationResult<LocationFix>::Success(MakeFix(31.2304, 121.4737)));
  runtime.Pump();
  Check(fixes == 1, "PromptOnUse stream should deliver fixes.");
}

void TestLastKnownAndOneShotCurrent() {
  auto backend = std::make_shared<FakeBackend>();
  backend->last_known_value = MakeFix(39.9042, 116.4074);
  backend->immediate_current_fix = MakeFix(39.9050, 116.4080);
  backend->immediate_current_fix->course_degrees = 450.0; // Should normalize to 90.0
  backend->immediate_current_fix->speed_mps = -5.0;       // Should sanitize to nullopt

  const auto app = MakeTestApp(backend);
  TestRuntime runtime(app);
  auto service = UseLocation();
  auto tasks = UseApplicationTaskScope();

  std::optional<LocationResult<std::optional<LocationFix>>> last_known_res;
  tasks.Launch([&, service]() -> Task<void> {
    last_known_res = co_await service.GetLastKnownAsync();
  });
  runtime.Pump();
  Check(last_known_res && last_known_res->Succeeded() && last_known_res->Value().has_value(),
        "GetLastKnownAsync should return cached fix.");

  // Unsupported last_known returns std::nullopt without error
  backend->capabilities.supports_last_known = false;
  last_known_res.reset();
  tasks.Launch([&, service]() -> Task<void> {
    last_known_res = co_await service.GetLastKnownAsync();
  });
  runtime.Pump();
  Check(last_known_res && last_known_res->Succeeded() && !last_known_res->Value().has_value(),
        "Unsupported last_known must resolve to nullopt.");

  // Immediate one-shot fix + sanitization
  std::optional<LocationResult<LocationFix>> current_res;
  tasks.Launch([&, service]() -> Task<void> {
    current_res = co_await service.GetCurrentAsync({.accuracy = LocationAccuracy::High});
  });
  runtime.Pump();
  Check(current_res && current_res->Succeeded(), "GetCurrentAsync should succeed.");
  Check(current_res->Value().course_degrees.has_value() &&
            std::abs(*current_res->Value().course_degrees - 90.0) < 1e-6,
        "course_degrees must normalize into [0, 360).");
  Check(!current_res->Value().speed_mps.has_value(), "Negative speed must be sanitized away.");

  // require_precise rejects Approximate fix
  backend->immediate_current_fix = MakeFix(39.9, 116.4, std::chrono::steady_clock::now(),
                                           LocationAccuracyLevel::Approximate);
  current_res.reset();
  tasks.Launch([&, service]() -> Task<void> {
    current_res = co_await service.GetCurrentAsync({.require_precise = true});
  });
  runtime.Pump();
  Check(current_res && !current_res->Succeeded() &&
            current_res->Error().code == LocationErrorCode::ReducedAccuracy,
        "require_precise must reject Approximate fixes with ReducedAccuracy.");

  // Task cancellation cancels native one-shot request
  backend->defer_current = true;
  auto handle = tasks.Launch([&, service]() -> Task<void> {
    (void)co_await service.GetCurrentAsync({.timeout = std::chrono::seconds{10}});
  });
  runtime.Pump();
  Check(backend->pending_current_cb != nullptr, "Deferred GetCurrentAsync should be in flight.");
  handle.Cancel();
  runtime.Pump();
  Check(backend->current_cancels == 1, "Canceling GetCurrentAsync Task must invoke backend cancel.");
}

void TestAggregationFilteringAndLifecycle() {
  auto backend = std::make_shared<FakeBackend>();
  const auto app = MakeTestApp(backend);
  TestRuntime runtime(app);
  auto service = UseLocation();

  int fg_count = 0;
  int bg_count = 0;

  auto sub_fg = service.Subscribe(
      [&](LocationResult<LocationFix> res) {
        Check(res.Succeeded(), "Foreground subscriber should not fail.");
        ++fg_count;
      },
      {.accuracy = LocationAccuracy::Balanced,
       .min_interval = std::chrono::milliseconds{5000},
       .min_distance_metres = 100.0,
       .allow_background = false});

  auto sub_bg = service.Subscribe(
      [&](LocationResult<LocationFix> res) {
        Check(res.Succeeded(), "Background subscriber should not fail.");
        ++bg_count;
      },
      {.accuracy = LocationAccuracy::High,
       .min_interval = std::chrono::milliseconds{1000},
       .min_distance_metres = 0.0,
       .allow_background = true});

  Check(sub_fg.Succeeded() && sub_bg.Succeeded(), "Both subscriptions must admit.");
  runtime.Pump();

  Check(backend->stream_starts == 1, "Two subscribers must share one backend stream.");
  Check(backend->last_stream_config.accuracy == LocationAccuracy::High, "Aggregated accuracy must be High.");
  Check(backend->last_stream_config.min_interval == std::chrono::milliseconds{1000},
        "Aggregated min_interval must be minimum.");
  Check(backend->last_stream_config.min_distance_metres == 0.0, "Aggregated distance must be minimum.");
  Check(backend->last_stream_config.allow_background, "Aggregated allow_background must be true.");

  const auto t0 = std::chrono::steady_clock::now();
  // First fix: delivered to both
  backend->active_stream_receiver(LocationResult<LocationFix>::Success(MakeFix(31.2304, 121.4737, t0)));
  runtime.Pump();
  Check(fg_count == 1 && bg_count == 1, "First fix must deliver to both subscribers.");

  // Second fix 2s later and 10m away: passes bg (1s, 0m), blocked by fg (5s, 100m)
  backend->active_stream_receiver(LocationResult<LocationFix>::Success(
      MakeFix(31.23049, 121.4737, t0 + std::chrono::seconds{2})));
  runtime.Pump();
  Check(fg_count == 1 && bg_count == 2, "Per-subscriber throttling must filter independently.");

  // Transition to Background: fg pauses, bg continues!
  runtime.SetLifecycle(ApplicationLifecycleState::Background);
  backend->active_stream_receiver(LocationResult<LocationFix>::Success(
      MakeFix(31.2400, 121.4737, t0 + std::chrono::seconds{10})));
  runtime.Pump();
  Check(fg_count == 1 && bg_count == 3, "Foreground-only subscriber must pause in Background.");

  // Stop background subscriber while in Background: native stream must stop completely.
  sub_bg->Stop();
  runtime.Pump();
  Check(backend->stream_stops >= 1 && !backend->active_stream_receiver,
        "Native stream must stop when only paused foreground subscribers remain in Background.");

  // Return to Active: foreground subscriber automatically resumes!
  runtime.SetLifecycle(ApplicationLifecycleState::Active);
  Check(backend->active_stream_receiver != nullptr, "Foreground subscriber must resume on Active.");
  Check(backend->last_stream_config.accuracy == LocationAccuracy::Balanced,
        "Resumed stream must reflect remaining subscriber's accuracy.");

  // Self-stop inside callback and shutdown Closed check
  Subscription* raw_fg = &sub_fg.Value();
  int self_stop_hits = 0;
  Subscription self_sub;
  auto res = service.Subscribe([&](LocationResult<LocationFix> r) {
    if (r.Succeeded()) {
      ++self_stop_hits;
      self_sub.Stop();
    }
  });
  Check(res.Succeeded(), "Self-stop subscriber should admit.");
  self_sub = std::move(res).Value();
  runtime.Pump();

  backend->active_stream_receiver(LocationResult<LocationFix>::Success(
      MakeFix(31.2500, 121.4737, t0 + std::chrono::seconds{20})));
  runtime.Pump();
  Check(self_stop_hits == 1, "Self-stopping callback should fire once.");
  raw_fg->Stop();
  runtime.Pump();

  runtime.Shutdown();
  const auto after_close = service.GetCapabilities();
  Check(!after_close.Succeeded() && after_close.Error().code == LocationErrorCode::Closed,
        "Closed service must report LocationErrorCode::Closed.");
}

void TestHaversineAndCoordinateValidation() {
  Check(detail::ValidCoordinate({31.2304, 121.4737}), "Valid Shanghai coordinate.");
  Check(!detail::ValidCoordinate({91.0, 0.0}), "Latitude > 90 invalid.");
  Check(!detail::ValidCoordinate({0.0, -181.0}), "Longitude < -180 invalid.");
  Check(!detail::ValidCoordinate({std::numeric_limits<double>::quiet_NaN(), 0.0}), "NaN invalid.");

  const double dist = detail::HaversineDistanceMetres({0.0, 0.0}, {1.0, 0.0});
  Check(dist > 111000.0 && dist < 111400.0, "Haversine 1-degree latitude distance check failed.");
}

void TestTimeoutAndThreadEnforcement() {
  auto backend = std::make_shared<FakeBackend>();
  backend->defer_current = true;
  const auto app = MakeTestApp(backend);
  TestRuntime runtime(app);
  auto service = UseLocation();
  auto tasks = UseApplicationTaskScope();

  std::optional<LocationResult<LocationFix>> current_res;
  tasks.Launch([&, service]() -> Task<void> {
    current_res = co_await service.GetCurrentAsync({.timeout = std::chrono::milliseconds{40}});
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (!current_res.has_value() && std::chrono::steady_clock::now() < deadline) {
    runtime.Pump();
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  Check(current_res && !current_res->Succeeded() && current_res->Error().code == LocationErrorCode::Timeout,
        "GetCurrentAsync must settle with Timeout when backend does not reply.");
  Check(backend->current_cancels == 1, "Timeout must cancel the pending backend one-shot request.");

  bool threw = false;
  std::thread off_thread([&] {
    try {
      (void)service.GetCapabilities();
    } catch (const std::logic_error&) {
      threw = true;
    }
  });
  off_thread.join();
  Check(threw, "Calling LocationService off the application thread must throw std::logic_error.");
}

} // namespace
} // namespace huxerui::location

int main() {
  using namespace huxerui::location;
  TestValidationAndSyncAdmissionErrors();
  TestAsyncErrorBoundaryAndPromptOnUse();
  TestLastKnownAndOneShotCurrent();
  TestAggregationFilteringAndLifecycle();
  TestHaversineAndCoordinateValidation();
  TestTimeoutAndThreadEnforcement();
  std::cout << "All Lib-Location contract tests passed.\n";
  return 0;
}
