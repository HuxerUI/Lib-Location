# Lib-Location

Lib-Location is a cross-platform C++20 location services library for [HuxerUI](https://github.com/HuxerUI/HuxerUI). It provides read-only capability snapshots, cached last-known position lookups, cancellable one-shot WGS-84 fixes, and lifecycle-aware continuous location subscriptions across Android, iOS and iPadOS, macOS, Windows, Linux, and Web.

Link `HuxerUI::Location` and include [`<huxerui/location.h>`](include/huxerui/location.h), or use `import Location;` in an mcpp project. All public types live in `huxerui::location`.

## Integration

Use the [HuxerUI SDK](https://github.com/HuxerUI/HuxerUI) and its toolchain for your target platform. The CMake integration requires CMake 3.20 or newer and C++20. The mcpp package targets C++23.

### CMake

Add **one** `huxerui_use_library` declaration after creating your application target (`my_app`). Pass the repository HTTPS URL and exactly one revision selector (`TAG` or `COMMIT`).

#### Git tag

Set `LIB_LOCATION_TAG` to a published [Lib-Location Git tag](https://github.com/HuxerUI/Lib-Location/tags) (such as `v0.1.0`) at configure time via `-DLIB_LOCATION_TAG=...`.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Location
    URL "https://github.com/HuxerUI/Lib-Location.git"
    TAG "${LIB_LOCATION_TAG}"
)
```

#### Git commit

Pin the full 40-character hexadecimal SHA of a published commit via `-DLIB_LOCATION_COMMIT=...` for reproducible builds.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Location
    URL "https://github.com/HuxerUI/Lib-Location.git"
    COMMIT "${LIB_LOCATION_COMMIT}"
)
```

`huxerui_use_library` links the library privately by default; add `PUBLIC` if your application exposes `huxerui::location` types in its own public headers.

### mcpp

Declare `Location` in your application's `mcpp.toml` and import the module from C++23 sources:

```toml
[dependencies]
Location = { git = "https://github.com/HuxerUI/Lib-Location.git", tag = "v0.1.0" }
```

```cpp
import Location;
```

## Quick start

Register `huxerui::location::Install` once in `AppOptions::application_hooks`. Obtain the handle through `UseLocation()`, request permissions through HuxerUI Core's `UseApplication()`, and start one-shot or continuous location operations outside composition.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/location.h>

#include <memory>
#include <string>

using namespace huxerui;
using namespace huxerui::location;

View App() {
  const auto location = UseLocation();
  const auto app = UseApplication();
  const auto tasks = UseApplicationTaskScope();
  const auto status = UseState(std::string{"Ready"});

  Lifecycle([location, status] {
    auto subscription = std::make_shared<Subscription>();
    const auto caps = location.GetCapabilities();
    if (caps.Succeeded() && caps->availability == LocationAvailability::Available &&
        (caps->access == LocationAccess::GrantedPrecise ||
         caps->access == LocationAccess::GrantedApproximate ||
         caps->access == LocationAccess::PromptOnUse)) {
      auto started = location.Subscribe(
          [status](LocationResult<LocationFix> update) {
            if (!update.Succeeded()) {
              status = update.Error().message;
              return;
            }
            const auto& c = update->coordinate;
            status = std::to_string(c.latitude) + ", " + std::to_string(c.longitude);
          },
          {.accuracy = LocationAccuracy::Balanced,
           .min_interval = std::chrono::seconds{5},
           .min_distance_metres = 10.0});
      if (started.Succeeded()) {
        *subscription = std::move(started).Value();
      } else {
        status = started.Error().message;
      }
    }
    return [subscription] { subscription->Stop(); };
  });

  return Column {
    Row {
      Button("Request Permission").OnClick([app, location, tasks, status] {
        tasks.Launch([app, location, status]() -> Task<void> {
          const auto caps = location.GetCapabilities();
          const Permission target =
              caps.Succeeded() && caps->supports_precise_toggle ? Permission::PreciseLocation : Permission::Location;
          auto grant = co_await app.RequestPermissionAsync(target);
          if (grant == PermissionStatus::Unavailable && target == Permission::PreciseLocation) {
            grant = co_await app.RequestPermissionAsync(Permission::Location);
          }
          status = grant == PermissionStatus::Granted ? "Location access granted"
                 : grant == PermissionStatus::Limited ? "Approximate access granted"
                 : grant == PermissionStatus::SystemDisabled ? "System location services are disabled"
                                                             : "Location permission not granted";
        });
      }),
      Button("Locate Once").OnClick([location, tasks, status] {
        tasks.Launch([location, status]() -> Task<void> {
          const auto fix = co_await location.GetCurrentAsync({
              .accuracy = LocationAccuracy::High,
              .timeout = std::chrono::seconds{15},
          });
          if (!fix.Succeeded()) {
            status = fix.Error().message;
          } else {
            status = std::to_string(fix->coordinate.latitude) + ", " +
                     std::to_string(fix->coordinate.longitude);
          }
        });
      }),
    }.With(Spacing(12.0F)),
    Text(status),
  }.With(Padding(16.0F), Spacing(12.0F));
}

const Application application{
    App,
    {.application_hooks = {huxerui::location::Install}},
};
```

## API and contracts

| Operation | Description |
| --- | --- |
| `GetCapabilities()` | Read backend availability, read-only authorization state, and support for last-known fixes, background updates, and precision toggles without prompting or waking hardware. |
| `GetLastKnownAsync()` | Lazy, cancellable `Task` reading the platform's last cached position without starting GNSS. Resolves to `std::nullopt` when unsupported or empty. |
| `GetCurrentAsync(options)` | Lazy, cancellable `Task` acquiring a single WGS-84 fix subject to `LocationAccuracy`, `timeout`, `max_age`, and `require_precise`. |
| `Subscribe(callback, options)` | Admits a continuous update stream returning a move-only `Subscription`. Multiple subscriptions share one aggregated platform stream and filter independently by `min_interval` and `min_distance_metres`. |
| `Subscription::Stop()` | Idempotently stops delivery and suppresses queued callbacks. Destruction and move assignment stop the owned subscription. |

- **Coordinate and altitude conventions**: All horizontal coordinates use **WGS-84 (EPSG:4326)**. Altitude carries an explicit `AltitudeReference` (`Wgs84Ellipsoid`, `MeanSeaLevel`, or `Unknown`). `timestamp` records the source UTC time; `observed_at` records monotonic arrival time.
- **Error boundary**: `Subscribe()` fails synchronously for invalid arguments, closed services, unsupported platforms, and unsupported configurations (such as `allow_background` where unsupported). System switches, authorization failures, missing declarations, and runtime read failures arrive once asynchronously via the callback and retire the subscription.
- **Lifecycle**: Foreground-only subscriptions (`allow_background = false`) pause automatically when the application enters `Background` and resume on return to foreground after re-checking capabilities.
- **Ecosystem boundaries**:
  - **HuxerUI Core**: Owns `Permission::Location`, `Permission::PreciseLocation`, and `Permission::BackgroundLocation` prompts and Settings deep links.
  - **Lib-Sensors**: Owns device compass heading (`Heading`, including `CLHeading`), barometric altitude, and motion/activity sensors. `LocationFix::course_degrees` reports ground-track travel bearing only.
  - **Lib-Map**: Owns native map views (AMap / Baidu); regional datum conversion (GCJ-02 / BD-09) stays outside `Lib-Location`.
  - **Pure positioning**: Online geocoding / reverse geocoding and background geofencing are intentionally out of scope.

## Platform support

| Platform | Native backend | Last known | Background | Precise toggle |
| --- | --- | :---: | :---: | :---: |
| **Android** | `FusedLocationProviderClient` (GMS) with automatic AOSP `LocationManager` fallback | Yes | Yes | Yes |
| **iOS / iPadOS** | Standalone Objective-C++ `CoreLocation` (`CLLocationManager`) | Yes | Yes | Yes |
| **macOS** | Standalone Objective-C++ `CoreLocation` (`CLLocationManager`) | Yes | No | Yes |
| **Windows** | C++/WinRT `Windows::Devices::Geolocation::Geolocator` | No | No | No |
| **Linux** | `GDBus` (`gio-2.0`): `org.freedesktop.portal.Location` in sandboxes, `org.freedesktop.GeoClue2` on desktop | No | No | No |
| **Web** | W3C Geolocation API (`navigator.geolocation`) and Permissions API | No | No | No |

### Host package requirements

- **Android** (API 23+): Declare `ACCESS_COARSE_LOCATION` and/or `ACCESS_FINE_LOCATION` in `AndroidManifest.xml`. Background updates on Android 10+ additionally require `ACCESS_BACKGROUND_LOCATION` (and a `foregroundServiceType="location"` foreground service for continuous background tracking). `play-services-location` is included by default; devices without Google Play Services or builds excluding `com.google.android.gms` automatically fall back to AOSP `LocationManager`.
- **iOS and iPadOS** (iOS 15+): Provide `NSLocationWhenInUseUsageDescription` in `Info.plist`. Background updates require `NSLocationAlwaysAndWhenInUseUsageDescription`, `UIBackgroundModes` containing `location`, and `Always` authorization.
- **macOS** (macOS 12+): Provide `NSLocationUsageDescription` in `Info.plist` (and the `com.apple.security.personal-information.location` entitlement if sandboxed).
- **Windows**: Requires Windows 10/11 C++/WinRT SDK (`runtimeobject`). Windows 7 compatibility builds (`HUXERUI_WINDOWS_7_COMPAT`) report `LocationAvailability::UnsupportedPlatform`.
- **Linux**: Requires `gio-2.0` (`GLib`/`GDBus`) development files. Flatpak/Snap sandboxes use `org.freedesktop.portal.Location` (`LocationAccess::PromptOnUse`); standard desktop sessions use `org.freedesktop.GeoClue2`.
- **Web**: Requires a secure context (`https://` or `localhost`) and browser Geolocation support. First acquisition triggers the browser permission prompt (`LocationAccess::PromptOnUse`).

## Preview and tests

Run the [Location Preview](examples/preview) application on any platform supported by your installed HuxerUI SDK:

```sh
cd examples/preview
huxerui run windows --config debug
```

### Automated tests

Enable `HUXERUI_LOCATION_BUILD_TESTS=ON` from the library root to build and run the core contract suite together with the current platform's backend test suite:

```sh
cmake -S . -B build/tests -G Ninja \
    -DHUXERUI_HOME=/path/to/huxerui-sdk \
    -DHUXERUI_LOCATION_BUILD_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Debug
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

Platform test coverage across all six targets:

- **Core contract** (`tests/location_contract.cpp`): Capability queries, validation, sync/async error boundaries, `PromptOnUse`, last-known and one-shot fixes, timeout and cancellation, multi-subscriber aggregation and per-subscriber throttling, `Background`/`Active` lifecycle, shutdown retirement, and Haversine math.
- **Windows** (`tests/location_windows_test.cpp`): WinRT `Geolocator` backend capabilities, unsupported background rejection, last-known contract, one-shot timeout/cancellation, and stream start/stop cleanup.
- **Android** (`platform/android/src/test/java/org/huxerui/lib/location/LocationBridgeTest.java` & `tests/location_android_test.cpp`): Dual-path GMS/AOSP bridge unit tests (`./gradlew testDebugUnitTest` inside `platform/android`) and Android NDK C++ contract tests.
- **iOS** (`tests/location_ios_test.mm`): Standalone `CoreLocation` capabilities, `Info.plist` and `UIBackgroundModes` configuration validation, and fix conversion.
- **macOS** (`tests/location_macos_test.mm`): Standalone macOS `CoreLocation` capabilities, background rejection, `NSLocationUsageDescription` validation, and fix conversion.
- **Linux** (`tests/location_linux_test.cpp`): D-Bus `GVariant` location dictionary parsing, accuracy mapping, sandbox/portal detection, and backend capability/background checks.
- **Web** (`tests/location_web_test.cpp`): Emscripten WebAssembly test suite exercising `location_web.cpp` against mocked `navigator.geolocation`, `navigator.permissions`, and `isSecureContext` under Node.js.

## Design document

See [docs/location-design.md](docs/location-design.md) for architecture notes, datum conventions, and platform backend details.

## License

Lib-Location is licensed under the [MIT License](LICENSE).
