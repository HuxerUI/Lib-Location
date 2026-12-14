#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>

#include "../../../src/platform_backend.h"

#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>

namespace huxerui::location::detail {
namespace {

using Code = LocationErrorCode;

bool HasInfoString(NSString* key) {
  id value = [NSBundle.mainBundle objectForInfoDictionaryKey:key];
  return [value isKindOfClass:NSString.class] &&
         [(NSString*)value stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length > 0;
}

bool HasForegroundUsageDescription() {
  return HasInfoString(@"NSLocationWhenInUseUsageDescription") ||
         HasInfoString(@"NSLocationAlwaysAndWhenInUseUsageDescription");
}

bool HasBackgroundLocationMode() {
  id modes = [NSBundle.mainBundle objectForInfoDictionaryKey:@"UIBackgroundModes"];
  if (![modes isKindOfClass:NSArray.class]) return false;
  for (id item in (NSArray*)modes) {
    if ([item isKindOfClass:NSString.class] && [(NSString*)item isEqualToString:@"location"]) {
      return true;
    }
  }
  return false;
}

CLLocationAccuracy MapDesiredAccuracy(LocationAccuracy accuracy) {
  switch (accuracy) {
    case LocationAccuracy::LowPower: return kCLLocationAccuracyKilometer;
    case LocationAccuracy::Balanced: return kCLLocationAccuracyHundredMeters;
    case LocationAccuracy::High: return kCLLocationAccuracyBest;
    case LocationAccuracy::Navigation: return kCLLocationAccuracyBestForNavigation;
  }
  return kCLLocationAccuracyHundredMeters;
}

CLAuthorizationStatus ReadAuthorizationStatus(CLLocationManager* manager) {
  if (@available(iOS 14.0, *)) {
    return manager.authorizationStatus;
  }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  return [CLLocationManager authorizationStatus];
#pragma clang diagnostic pop
}

LocationAccuracyLevel ReadAccuracyLevel(CLLocationManager* manager) {
  if (@available(iOS 14.0, *)) {
    return manager.accuracyAuthorization == CLAccuracyAuthorizationReducedAccuracy
               ? LocationAccuracyLevel::Approximate
               : LocationAccuracyLevel::Precise;
  }
  return LocationAccuracyLevel::Precise;
}

LocationAccess MapAccess(CLLocationManager* manager) {
  switch (ReadAuthorizationStatus(manager)) {
    case kCLAuthorizationStatusNotDetermined: return LocationAccess::NotDetermined;
    case kCLAuthorizationStatusRestricted: return LocationAccess::Restricted;
    case kCLAuthorizationStatusDenied: return LocationAccess::Denied;
    case kCLAuthorizationStatusAuthorizedAlways:
    case kCLAuthorizationStatusAuthorizedWhenInUse:
      return ReadAccuracyLevel(manager) == LocationAccuracyLevel::Approximate
                 ? LocationAccess::GrantedApproximate
                 : LocationAccess::GrantedPrecise;
  }
  return LocationAccess::Unknown;
}

LocationFix ConvertIosLocation(CLLocation* loc, LocationAccuracyLevel level) {
  LocationFix fix;
  fix.coordinate = {loc.coordinate.latitude, loc.coordinate.longitude};
  if (loc.horizontalAccuracy >= 0.0) {
    fix.horizontal_accuracy_metres = loc.horizontalAccuracy;
  }
  if (loc.verticalAccuracy >= 0.0) {
    fix.altitude_metres = loc.altitude;
    fix.altitude_reference = AltitudeReference::MeanSeaLevel;
    fix.vertical_accuracy_metres = loc.verticalAccuracy;
  }
  if (loc.speed >= 0.0) {
    fix.speed_mps = loc.speed;
  }
  if (@available(iOS 10.0, *)) {
    if (loc.speedAccuracy >= 0.0) {
      fix.speed_accuracy_mps = loc.speedAccuracy;
    }
  }
  if (loc.course >= 0.0) {
    fix.course_degrees = loc.course;
  }
  if (@available(iOS 13.4, *)) {
    if (loc.courseAccuracy >= 0.0) {
      fix.course_accuracy_degrees = loc.courseAccuracy;
    }
  }
  if (loc.timestamp != nil) {
    const double seconds = loc.timestamp.timeIntervalSince1970;
    if (std::isfinite(seconds)) {
      const auto micros = static_cast<std::int64_t>(std::llround(seconds * 1e6));
      fix.timestamp = std::chrono::system_clock::time_point(std::chrono::microseconds(micros));
    }
  }
  fix.observed_at = std::chrono::steady_clock::now();
  fix.accuracy_level = level;
  if (@available(iOS 15.0, *)) {
    if (loc.sourceInformation != nil) {
      fix.is_mock = loc.sourceInformation.isSimulatedBySoftware == YES;
    }
  }
  return fix;
}

LocationError MapIosError(NSError* error, Code fallback) {
  Code code = fallback;
  if ([error.domain isEqualToString:kCLErrorDomain]) {
    switch (error.code) {
      case kCLErrorDenied:
        code = Code::PermissionDenied;
        break;
      case kCLErrorLocationUnknown:
      case kCLErrorNetwork:
        code = Code::Unavailable;
        break;
      default:
        break;
    }
  }
  const char* text = error.localizedDescription.UTF8String;
  return text ? LocationError{code, text} : Error(code);
}

void RunOnMainSync(void (^block)(void)) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

void RunOnMainAsync(void (^block)(void)) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_async(dispatch_get_main_queue(), block);
  }
}

} // namespace
} // namespace huxerui::location::detail

@interface HuxerUIIosLocationDelegate : NSObject <CLLocationManagerDelegate>
@property(nonatomic, assign) BOOL oneShot;
@property(nonatomic, assign) BOOL allowBackground;
@end

@implementation HuxerUIIosLocationDelegate {
  std::mutex _mutex;
  BOOL _closed;
  huxerui::location::LocationCallback _callback;
}

- (instancetype)initWithCallback:(huxerui::location::LocationCallback)callback
                         oneShot:(BOOL)oneShot
                 allowBackground:(BOOL)allowBackground {
  self = [super init];
  if (self) {
    _callback = std::move(callback);
    _oneShot = oneShot;
    _allowBackground = allowBackground;
    _closed = NO;
  }
  return self;
}

- (void)invalidate {
  std::lock_guard lock(_mutex);
  _closed = YES;
  _callback = {};
}

- (void)emitResult:(huxerui::location::LocationResult<huxerui::location::LocationFix>)result
          terminal:(BOOL)terminal {
  huxerui::location::LocationCallback cb;
  {
    std::lock_guard lock(_mutex);
    if (_closed || !_callback) return;
    cb = _callback;
    if (terminal || _oneShot) {
      _closed = YES;
      _callback = {};
    }
  }
  cb(std::move(result));
}

- (void)locationManager:(CLLocationManager*)manager didUpdateLocations:(NSArray<CLLocation*>*)locations {
  CLLocation* latest = locations.lastObject;
  if (latest == nil || latest.horizontalAccuracy < 0.0) return;
  const auto level = huxerui::location::detail::ReadAccuracyLevel(manager);
  auto fix = huxerui::location::detail::ConvertIosLocation(latest, level);
  [self emitResult:huxerui::location::LocationResult<huxerui::location::LocationFix>::Success(std::move(fix))
          terminal:_oneShot];
}

- (void)locationManager:(CLLocationManager*)manager didFailWithError:(NSError*)error {
  (void)manager;
  if (!_oneShot && [error.domain isEqualToString:kCLErrorDomain] && error.code == kCLErrorLocationUnknown) {
    // CoreLocation recommends ignoring transient kCLErrorLocationUnknown during continuous updates.
    return;
  }
  auto mapped = huxerui::location::detail::MapIosError(error, huxerui::location::LocationErrorCode::ReadFailed);
  [self emitResult:huxerui::location::LocationResult<huxerui::location::LocationFix>::Failure(std::move(mapped))
          terminal:YES];
}

- (void)locationManagerDidChangeAuthorization:(CLLocationManager*)manager {
  const auto status = huxerui::location::detail::ReadAuthorizationStatus(manager);
  if (status == kCLAuthorizationStatusDenied || status == kCLAuthorizationStatusRestricted) {
    [self emitResult:huxerui::location::LocationResult<huxerui::location::LocationFix>::Failure(
                         huxerui::location::detail::Error(huxerui::location::LocationErrorCode::PermissionDenied))
            terminal:YES];
  } else if (_allowBackground && status != kCLAuthorizationStatusAuthorizedAlways) {
    [self emitResult:huxerui::location::LocationResult<huxerui::location::LocationFix>::Failure(
                         huxerui::location::detail::Error(huxerui::location::LocationErrorCode::PermissionRequired,
                                                          "iOS background location requires Always authorization."))
            terminal:YES];
  }
}

@end

namespace huxerui::location::detail {
namespace {

class IosBackend final : public PlatformBackend {
public:
  LocationResult<LocationCapabilities> QueryCapabilities() override {
    __block LocationCapabilities caps;
    caps.supports_last_known = true;
    caps.supports_background = true;
    caps.supports_precise_toggle = true;

    RunOnMainSync(^{
      const BOOL enabled = [CLLocationManager locationServicesEnabled];
      CLLocationManager* manager = [[CLLocationManager alloc] init];
      caps.availability = enabled ? LocationAvailability::Available : LocationAvailability::ServiceDisabled;
      caps.access = MapAccess(manager);
    });
    return LocationResult<LocationCapabilities>::Success(caps);
  }

  StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) override {
    if (!HasForegroundUsageDescription()) {
      completion(LocationResult<std::optional<LocationFix>>::Failure(
          Error(Code::ConfigurationMissing,
                "Missing NSLocationWhenInUseUsageDescription in Info.plist.")));
      return {};
    }

    __block std::optional<LocationFix> cached;
    RunOnMainSync(^{
      CLLocationManager* manager = [[CLLocationManager alloc] init];
      CLLocation* loc = manager.location;
      if (loc != nil && loc.horizontalAccuracy >= 0.0) {
        cached = ConvertIosLocation(loc, ReadAccuracyLevel(manager));
      }
    });
    completion(LocationResult<std::optional<LocationFix>>::Success(std::move(cached)));
    return {};
  }

  StopAcquisition RequestCurrent(
      const CurrentLocationOptions& options,
      std::function<void(LocationResult<LocationFix>)> completion) override {
    if (!HasForegroundUsageDescription()) {
      completion(LocationResult<LocationFix>::Failure(
          Error(Code::ConfigurationMissing,
                "Missing NSLocationWhenInUseUsageDescription in Info.plist.")));
      return {};
    }

    struct RequestHolder {
      CLLocationManager* manager = nil;
      HuxerUIIosLocationDelegate* delegate = nil;
    };
    auto holder = std::make_shared<RequestHolder>();
    auto completed = std::make_shared<std::atomic<bool>>(false);

    auto complete_once = [completed, holder, completion = std::move(completion)](
                             LocationResult<LocationFix> result) mutable {
      if (completed->exchange(true)) return;
      RunOnMainAsync(^{
        if (holder->delegate != nil) {
          [holder->delegate invalidate];
          holder->delegate = nil;
        }
        if (holder->manager != nil) {
          [holder->manager stopUpdatingLocation];
          holder->manager.delegate = nil;
          holder->manager = nil;
        }
      });
      completion(std::move(result));
    };

    __block std::optional<LocationFix> fresh_cached;
    RunOnMainSync(^{
      CLLocationManager* manager = [[CLLocationManager alloc] init];
      if (options.max_age.count() > 0 && manager.location != nil && manager.location.horizontalAccuracy >= 0.0 &&
          manager.location.timestamp != nil) {
        const double age_ms = -[manager.location.timestamp timeIntervalSinceNow] * 1000.0;
        if (std::isfinite(age_ms) && age_ms >= 0.0 && age_ms <= static_cast<double>(options.max_age.count())) {
          fresh_cached = ConvertIosLocation(manager.location, ReadAccuracyLevel(manager));
          return;
        }
      }

      holder->manager = manager;
      holder->delegate = [[HuxerUIIosLocationDelegate alloc]
          initWithCallback:complete_once
                   oneShot:YES
           allowBackground:NO];
      manager.desiredAccuracy = MapDesiredAccuracy(options.accuracy);
      manager.delegate = holder->delegate;
      [manager requestLocation];
    });

    if (fresh_cached) {
      complete_once(LocationResult<LocationFix>::Success(std::move(*fresh_cached)));
      return {};
    }

    return [completed, holder] {
      if (completed->exchange(true)) return;
      RunOnMainAsync(^{
        if (holder->delegate != nil) {
          [holder->delegate invalidate];
          holder->delegate = nil;
        }
        if (holder->manager != nil) {
          [holder->manager stopUpdatingLocation];
          holder->manager.delegate = nil;
          holder->manager = nil;
        }
      });
    };
  }

  LocationResult<StopAcquisition> StartUpdates(const StreamConfig& config, LocationCallback receiver) override {
    if (!HasForegroundUsageDescription()) {
      return LocationResult<StopAcquisition>::Failure(
          Error(Code::ConfigurationMissing,
                "Missing NSLocationWhenInUseUsageDescription in Info.plist."));
    }
    if (config.allow_background && !HasBackgroundLocationMode()) {
      return LocationResult<StopAcquisition>::Failure(
          Error(Code::ConfigurationMissing,
                "iOS background location requires UIBackgroundModes to include 'location'."));
    }

    struct StreamHolder {
      CLLocationManager* manager = nil;
      HuxerUIIosLocationDelegate* delegate = nil;
    };
    auto holder = std::make_shared<StreamHolder>();
    __block std::optional<LocationError> start_error;

    RunOnMainSync(^{
      CLLocationManager* manager = [[CLLocationManager alloc] init];
      if (config.allow_background) {
        const auto status = ReadAuthorizationStatus(manager);
        if (status != kCLAuthorizationStatusAuthorizedAlways) {
          start_error = Error(status == kCLAuthorizationStatusDenied || status == kCLAuthorizationStatusRestricted
                                  ? Code::PermissionDenied
                                  : Code::PermissionRequired,
                              "iOS background location requires Always authorization.");
          return;
        }
      }

      holder->manager = manager;
      holder->delegate = [[HuxerUIIosLocationDelegate alloc]
          initWithCallback:std::move(receiver)
                   oneShot:NO
           allowBackground:config.allow_background ? YES : NO];
      manager.desiredAccuracy = MapDesiredAccuracy(config.accuracy);
      manager.distanceFilter =
          config.min_distance_metres > 0.0 ? config.min_distance_metres : kCLDistanceFilterNone;
      manager.allowsBackgroundLocationUpdates = config.allow_background ? YES : NO;
      manager.pausesLocationUpdatesAutomatically = config.allow_background ? NO : YES;
      if (@available(iOS 11.0, *)) {
        manager.showsBackgroundLocationIndicator = config.allow_background ? YES : NO;
      }
      manager.delegate = holder->delegate;
      [manager startUpdatingLocation];
    });

    if (start_error) {
      return LocationResult<StopAcquisition>::Failure(std::move(*start_error));
    }

    return LocationResult<StopAcquisition>::Success([holder] {
      RunOnMainAsync(^{
        if (holder->delegate != nil) {
          [holder->delegate invalidate];
          holder->delegate = nil;
        }
        if (holder->manager != nil) {
          [holder->manager stopUpdatingLocation];
          holder->manager.delegate = nil;
          holder->manager = nil;
        }
      });
    });
  }
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<IosBackend>();
}

} // namespace huxerui::location::detail
