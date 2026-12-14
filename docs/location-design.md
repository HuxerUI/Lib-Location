# Lib-Location Design

`Lib-Location` is an opt-in HuxerUI C++20 library for cross-platform geographic positioning: capability snapshots, last-known cached fixes, cancellable one-shot fixes, and lifecycle-aware continuous location subscriptions.

## Ecosystem Boundaries

- **HuxerUI Core (`Permission::Location`, `PreciseLocation`, `BackgroundLocation`)**: Core owns interactive permission prompts and Settings deep links via `UseApplication().CheckPermissionAsync()`, `RequestPermissionAsync()`, and `OpenPermissionSettingsAsync()`. `Lib-Location` never prompts on registration or capability query. On hosts without a standalone permission transport (Web `navigator.geolocation` and sandboxed Linux `org.freedesktop.portal.Location`), `GetCapabilities()` reports `LocationAccess::PromptOnUse` so starting a location operation naturally triggers the host prompt.
- **`Lib-Sensors`**: Owns inertial sensors, barometric altitude, activity classification, and device compass heading (`Heading`, including `CLHeading`). `Lib-Location` provides geographic fixes and ground-track travel direction (`course_degrees`), never duplicating compass heading or barometric sensors.
- **`Lib-Map`**: Owns native map view rendering (`PlatformView` wrappers for AMap and Baidu SDKs in GCJ-02 and BD-09). `Lib-Location` stays strictly pure **WGS-84 (EPSG:4326)** with zero map vendor or network dependencies.
- **Pure positioning scope**: Geocoding / reverse geocoding (online network APIs with vendor quotas and regional schemas) and geofencing (background cold-launch activation) are intentionally excluded from v1.

## Coordinate, Altitude, and Time Conventions

- **Horizontal coordinates**: Always WGS-84 (`latitude` in `[-90, 90]`, `longitude` in `[-180, 180]`). Invalid or non-finite fixes are discarded before delivery.
- **Altitude datum**: Reported explicitly via `AltitudeReference` (`Wgs84Ellipsoid`, `MeanSeaLevel`, or `Unknown`) so consumers never confuse ellipsoidal heights (Android/Web) with orthometric sea-level heights (CoreLocation/GeoClue2).
- **Timestamps**: `timestamp` preserves the provider's UTC wall-clock acquisition time; `observed_at` records monotonic arrival time used for subscriber throttling and deduplication.

## Service Ownership, Admission, and Lifecycle

- Register `huxerui::location::Install` in `AppOptions::application_hooks` and acquire a lightweight `LocationService` handle via `UseLocation()`.
- `Subscribe()` uses a two-stage error boundary:
  - **Synchronous return**: `InvalidArgument`, `Closed`, `UnsupportedPlatform`, `UnsupportedConfiguration`.
  - **Asynchronous terminal callback**: `ServiceDisabled`, `Unavailable`, `PermissionRequired`, `PermissionDenied`, `ReducedAccuracy`, `ConfigurationMissing`, `StartFailed`, `ReadFailed`.
- Multiple active subscriptions share one platform stream aggregated by highest `LocationAccuracy`, shortest `min_interval`, smallest `min_distance_metres`, and logical OR of `allow_background`. Each subscriber receives independently filtered fixes (time + Haversine distance).
- Foreground-only subscriptions (`allow_background == false`) pause automatically when the application enters `Background` and resume on return to foreground after re-checking capabilities.

## Six-Platform Backend Architecture

| Platform | Implementation | Notes |
| :--- | :--- | :--- |
| **iOS / iPadOS** | `platform/ios/src/location_ios.mm` (`CoreLocation`) | Standalone ObjC++ ARC implementation; validates `Info.plist` keys, reports `CLAccuracyAuthorization`, supports `allowsBackgroundLocationUpdates` when configured. |
| **macOS** | `platform/macos/src/location_macos.mm` (`CoreLocation`) | Standalone ObjC++ ARC implementation separate from iOS; validates `NSLocationUsageDescription`, `supports_background = false`. |
| **Android** | `platform/android/src/main/cpp/location_android.cpp` + `LocationBridge.java` + `FusedLocationHelper.java` | Dual-path backend: uses Google Play Services `FusedLocationProviderClient` when present and available, with automatic fallback to AOSP `LocationManager` on non-GMS devices. |
| **Windows** | `platform/windows/src/location_windows.cpp` (`Windows::Devices::Geolocation::Geolocator`) | C++/WinRT backend on the application COM apartment; degrades to `UnsupportedPlatform` under `HUXERUI_WINDOWS_7_COMPAT`. |
| **Linux** | `platform/linux/src/location_linux.cpp` (`GDBus` / `gio-2.0`) | Automatically selects `org.freedesktop.portal.Location` inside Flatpak/Snap sandboxes and `org.freedesktop.GeoClue2` on standard desktop sessions. |
| **Web** | `platform/web/src/location_web.cpp` (Emscripten `EM_JS` + W3C Geolocation API) | Checks `isSecureContext` and Permissions API (`PromptOnUse` when `prompt`), supports `getCurrentPosition` and `watchPosition` with cancellation. |
