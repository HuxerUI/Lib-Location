package org.huxerui.lib.location;

import android.Manifest;
import android.annotation.SuppressLint;
import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Dual-path Android location bridge for HuxerUI::Location.
 * Combines Google Play Services FusedLocationProviderClient with AOSP LocationManager
 * (network and GPS providers) so devices without GMS or devices where GMS network location
 * is unreachable still obtain indoor and outdoor fixes reliably.
 */
public final class LocationBridge {

    static final int AVAIL_AVAILABLE = 0;
    static final int AVAIL_SERVICE_DISABLED = 1;
    static final int AVAIL_UNAVAILABLE = 2;

    static final int ACCESS_GRANTED_PRECISE = 0;
    static final int ACCESS_GRANTED_APPROXIMATE = 1;
    static final int ACCESS_NOT_DETERMINED = 2;
    static final int ACCESS_DENIED = 3;

    static final int ERR_SERVICE_DISABLED = 1;
    static final int ERR_UNAVAILABLE = 2;
    static final int ERR_PERMISSION_REQUIRED = 3;
    static final int ERR_PERMISSION_DENIED = 4;
    static final int ERR_CONFIG_MISSING = 5;
    static final int ERR_TIMEOUT = 6;
    static final int ERR_START_FAILED = 7;
    static final int ERR_READ_FAILED = 8;

    private static final long HIGH_ACCURACY_GRACE_MS = 2500L;
    private static final long STREAM_FALLBACK_WATCHDOG_MS = 2500L;

    private final Context appContext;
    private final long nativeHandle;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Map<Long, Runnable> activeOperations = new ConcurrentHashMap<>();

    public LocationBridge(Context context, long nativeHandle) {
        this.appContext = context.getApplicationContext();
        this.nativeHandle = nativeHandle;
    }

    private native void nativeOnLastKnownFix(
            long handle, long requestId, boolean hasValue,
            double lat, double lon,
            boolean hasHAcc, double hAcc,
            boolean hasAlt, double alt,
            boolean hasVAcc, double vAcc,
            boolean hasSpeed, double speed,
            boolean hasSpeedAcc, double speedAcc,
            boolean hasCourse, double course,
            boolean hasCourseAcc, double courseAcc,
            long timeMs, boolean precise, boolean hasMock, boolean isMock);

    private native void nativeOnLastKnownError(long handle, long requestId, int errorCode, String message);

    private native void nativeOnCurrentFix(
            long handle, long requestId,
            double lat, double lon,
            boolean hasHAcc, double hAcc,
            boolean hasAlt, double alt,
            boolean hasVAcc, double vAcc,
            boolean hasSpeed, double speed,
            boolean hasSpeedAcc, double speedAcc,
            boolean hasCourse, double course,
            boolean hasCourseAcc, double courseAcc,
            long timeMs, boolean precise, boolean hasMock, boolean isMock);

    private native void nativeOnCurrentError(long handle, long requestId, int errorCode, String message);

    private native void nativeOnStreamFix(
            long handle, long streamId,
            double lat, double lon,
            boolean hasHAcc, double hAcc,
            boolean hasAlt, double alt,
            boolean hasVAcc, double vAcc,
            boolean hasSpeed, double speed,
            boolean hasSpeedAcc, double speedAcc,
            boolean hasCourse, double course,
            boolean hasCourseAcc, double courseAcc,
            long timeMs, boolean precise, boolean hasMock, boolean isMock);

    private native void nativeOnStreamError(long handle, long streamId, int errorCode, String message);

    private boolean isDeclaredInManifest(String permission) {
        try {
            PackageInfo info = appContext.getPackageManager()
                    .getPackageInfo(appContext.getPackageName(), PackageManager.GET_PERMISSIONS);
            if (info == null || info.requestedPermissions == null) return false;
            for (String declared : info.requestedPermissions) {
                if (permission.equals(declared)) return true;
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    private boolean hasPermission(String permission) {
        return appContext.checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean hasFinePermission() {
        return hasPermission(Manifest.permission.ACCESS_FINE_LOCATION);
    }

    private boolean hasCoarsePermission() {
        return hasPermission(Manifest.permission.ACCESS_COARSE_LOCATION);
    }

    private boolean hasForegroundManifestDeclaration() {
        return isDeclaredInManifest(Manifest.permission.ACCESS_COARSE_LOCATION)
                || isDeclaredInManifest(Manifest.permission.ACCESS_FINE_LOCATION);
    }

    private boolean hasBackgroundManifestDeclaration() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return true;
        return isDeclaredInManifest(Manifest.permission.ACCESS_BACKGROUND_LOCATION);
    }

    private boolean hasBackgroundPermission() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            return hasFinePermission() || hasCoarsePermission();
        }
        return hasPermission(Manifest.permission.ACCESS_BACKGROUND_LOCATION);
    }

    private LocationManager locationManager() {
        return (LocationManager) appContext.getSystemService(Context.LOCATION_SERVICE);
    }

    private boolean isLocationEnabled(LocationManager manager) {
        if (manager == null) return false;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            return manager.isLocationEnabled();
        }
        return manager.isProviderEnabled(LocationManager.GPS_PROVIDER)
                || manager.isProviderEnabled(LocationManager.NETWORK_PROVIDER);
    }

    private boolean canUseFused() {
        try {
            return FusedLocationHelper.isAvailable(appContext);
        } catch (Throwable ignored) {
            return false;
        }
    }

    public int[] queryCapabilities() {
        LocationManager manager = locationManager();
        int availability;
        if (manager == null) {
            availability = AVAIL_UNAVAILABLE;
        } else if (!isLocationEnabled(manager)) {
            availability = AVAIL_SERVICE_DISABLED;
        } else {
            availability = AVAIL_AVAILABLE;
        }

        int access;
        if (hasFinePermission()) {
            access = ACCESS_GRANTED_PRECISE;
        } else if (hasCoarsePermission()) {
            access = ACCESS_GRANTED_APPROXIMATE;
        } else if (!hasForegroundManifestDeclaration()) {
            access = ACCESS_DENIED;
        } else {
            access = ACCESS_NOT_DETERMINED;
        }
        return new int[] { availability, access };
    }

    private boolean isMockLocation(Location loc) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            return loc.isMock();
        }
        @SuppressWarnings("deprecation")
        boolean mock = loc.isFromMockProvider();
        return mock;
    }

    private void dispatchFix(int kind, long id, Location loc) {
        boolean hasHAcc = loc.hasAccuracy();
        double hAcc = hasHAcc ? loc.getAccuracy() : -1.0;
        boolean hasAlt = loc.hasAltitude();
        double alt = hasAlt ? loc.getAltitude() : 0.0;
        boolean hasVAcc = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && loc.hasVerticalAccuracy();
        double vAcc = hasVAcc ? loc.getVerticalAccuracyMeters() : -1.0;
        boolean hasSpeed = loc.hasSpeed();
        double speed = hasSpeed ? loc.getSpeed() : -1.0;
        boolean hasSpeedAcc = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && loc.hasSpeedAccuracy();
        double speedAcc = hasSpeedAcc ? loc.getSpeedAccuracyMetersPerSecond() : -1.0;
        boolean hasCourse = loc.hasBearing();
        double course = hasCourse ? loc.getBearing() : -1.0;
        boolean hasCourseAcc = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && loc.hasBearingAccuracy();
        double courseAcc = hasCourseAcc ? loc.getBearingAccuracyDegrees() : -1.0;
        boolean precise = hasFinePermission();
        boolean isMock = isMockLocation(loc);

        if (kind == 0) {
            nativeOnLastKnownFix(nativeHandle, id, true,
                    loc.getLatitude(), loc.getLongitude(),
                    hasHAcc, hAcc, hasAlt, alt, hasVAcc, vAcc,
                    hasSpeed, speed, hasSpeedAcc, speedAcc,
                    hasCourse, course, hasCourseAcc, courseAcc,
                    loc.getTime(), precise, true, isMock);
        } else if (kind == 1) {
            nativeOnCurrentFix(nativeHandle, id,
                    loc.getLatitude(), loc.getLongitude(),
                    hasHAcc, hAcc, hasAlt, alt, hasVAcc, vAcc,
                    hasSpeed, speed, hasSpeedAcc, speedAcc,
                    hasCourse, course, hasCourseAcc, courseAcc,
                    loc.getTime(), precise, true, isMock);
        } else {
            nativeOnStreamFix(nativeHandle, id,
                    loc.getLatitude(), loc.getLongitude(),
                    hasHAcc, hAcc, hasAlt, alt, hasVAcc, vAcc,
                    hasSpeed, speed, hasSpeedAcc, speedAcc,
                    hasCourse, course, hasCourseAcc, courseAcc,
                    loc.getTime(), precise, true, isMock);
        }
    }

    private List<String> selectAospProviders(LocationManager manager, int accuracy) {
        List<String> providers = new ArrayList<>();
        if (accuracy >= 2) {
            if (manager.isProviderEnabled(LocationManager.GPS_PROVIDER)) {
                providers.add(LocationManager.GPS_PROVIDER);
            }
            if (manager.isProviderEnabled(LocationManager.NETWORK_PROVIDER)) {
                providers.add(LocationManager.NETWORK_PROVIDER);
            }
        } else {
            if (manager.isProviderEnabled(LocationManager.NETWORK_PROVIDER)) {
                providers.add(LocationManager.NETWORK_PROVIDER);
            }
            if (accuracy == 1 && manager.isProviderEnabled(LocationManager.GPS_PROVIDER)) {
                providers.add(LocationManager.GPS_PROVIDER);
            }
        }
        if (providers.isEmpty() && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S
                && manager.hasProvider(LocationManager.FUSED_PROVIDER)) {
            providers.add(LocationManager.FUSED_PROVIDER);
        }
        if (providers.isEmpty() && manager.isProviderEnabled(LocationManager.PASSIVE_PROVIDER)) {
            providers.add(LocationManager.PASSIVE_PROVIDER);
        }
        return providers;
    }

    @SuppressLint("MissingPermission")
    private Location readBestAospLastKnown(LocationManager manager) {
        if (manager == null) return null;
        Location best = null;
        for (String provider : manager.getProviders(true)) {
            try {
                Location candidate = manager.getLastKnownLocation(provider);
                if (candidate == null) continue;
                if (best == null || candidate.getTime() > best.getTime()) {
                    best = candidate;
                }
            } catch (SecurityException ignored) {
            }
        }
        return best;
    }

    private static Location pickFresher(Location a, Location b) {
        if (a == null) return b;
        if (b == null) return a;
        return b.getTime() > a.getTime() ? b : a;
    }

    public void requestLastKnown(long requestId) {
        if (!hasForegroundManifestDeclaration()) {
            nativeOnLastKnownError(nativeHandle, requestId, ERR_CONFIG_MISSING,
                    "AndroidManifest.xml is missing ACCESS_COARSE_LOCATION or ACCESS_FINE_LOCATION.");
            return;
        }
        if (!hasFinePermission() && !hasCoarsePermission()) {
            nativeOnLastKnownError(nativeHandle, requestId, ERR_PERMISSION_REQUIRED,
                    "Location permission is not granted.");
            return;
        }

        final LocationManager manager = locationManager();
        final Location aospBest = readBestAospLastKnown(manager);

        if (canUseFused()) {
            Runnable cancel = FusedLocationHelper.requestLastKnown(appContext, new FusedLocationHelper.FixSink() {
                @Override
                public void onFix(Location location) {
                    activeOperations.remove(requestId);
                    Location chosen = pickFresher(aospBest, location);
                    if (chosen != null) {
                        dispatchFix(0, requestId, chosen);
                    } else {
                        dispatchEmptyLastKnown(requestId);
                    }
                }

                @Override
                public void onEmpty() {
                    activeOperations.remove(requestId);
                    if (aospBest != null) {
                        dispatchFix(0, requestId, aospBest);
                    } else {
                        dispatchEmptyLastKnown(requestId);
                    }
                }

                @Override
                public void onError(int errorCode, String message) {
                    activeOperations.remove(requestId);
                    if (aospBest != null) {
                        dispatchFix(0, requestId, aospBest);
                    } else {
                        nativeOnLastKnownError(nativeHandle, requestId, errorCode, message);
                    }
                }
            });
            activeOperations.put(requestId, cancel);
            return;
        }

        if (manager == null) {
            nativeOnLastKnownError(nativeHandle, requestId, ERR_UNAVAILABLE, "LocationManager unavailable.");
            return;
        }
        if (aospBest != null) {
            dispatchFix(0, requestId, aospBest);
        } else {
            dispatchEmptyLastKnown(requestId);
        }
    }

    private void dispatchEmptyLastKnown(long requestId) {
        nativeOnLastKnownFix(nativeHandle, requestId, false,
                0, 0, false, 0, false, 0, false, 0, false, 0, false, 0, false, 0, false, 0,
                0, false, false, false);
    }

    @SuppressLint("MissingPermission")
    public void requestCurrent(long requestId, int accuracy, long maxAgeMs, long timeoutMs, boolean requirePrecise) {
        if (!hasForegroundManifestDeclaration()) {
            nativeOnCurrentError(nativeHandle, requestId, ERR_CONFIG_MISSING,
                    "AndroidManifest.xml is missing ACCESS_COARSE_LOCATION or ACCESS_FINE_LOCATION.");
            return;
        }
        if (!hasFinePermission() && !hasCoarsePermission()) {
            nativeOnCurrentError(nativeHandle, requestId, ERR_PERMISSION_REQUIRED,
                    "Location permission is not granted.");
            return;
        }

        final LocationManager manager = locationManager();
        if (manager == null) {
            nativeOnCurrentError(nativeHandle, requestId, ERR_UNAVAILABLE, "LocationManager unavailable.");
            return;
        }
        if (!isLocationEnabled(manager)) {
            nativeOnCurrentError(nativeHandle, requestId, ERR_SERVICE_DISABLED,
                    "Android location services are disabled.");
            return;
        }

        if (maxAgeMs > 0) {
            Location cached = readBestAospLastKnown(manager);
            if (cached != null) {
                long ageMs = System.currentTimeMillis() - cached.getTime();
                if (ageMs >= 0 && ageMs <= maxAgeMs) {
                    dispatchFix(1, requestId, cached);
                    return;
                }
            }
        }

        final List<String> aospProviders = selectAospProviders(manager, accuracy);
        final boolean useFused = canUseFused();
        if (!useFused && aospProviders.isEmpty()) {
            nativeOnCurrentError(nativeHandle, requestId, ERR_UNAVAILABLE,
                    "No enabled Android location provider is available.");
            return;
        }

        final AtomicBoolean settled = new AtomicBoolean(false);
        final AtomicReference<Location> fallbackCandidate = new AtomicReference<>(null);
        final AtomicReference<Runnable> fusedCancelRef = new AtomicReference<>(null);
        final AtomicReference<LocationListener> aospListenerRef = new AtomicReference<>(null);
        final AtomicReference<Runnable> graceTaskRef = new AtomicReference<>(null);

        final Runnable cleanupAll = () -> {
            Runnable grace = graceTaskRef.getAndSet(null);
            if (grace != null) {
                mainHandler.removeCallbacks(grace);
            }
            Runnable fusedCancel = fusedCancelRef.getAndSet(null);
            if (fusedCancel != null) {
                try {
                    fusedCancel.run();
                } catch (Throwable ignored) {
                }
            }
            LocationListener listener = aospListenerRef.getAndSet(null);
            if (listener != null) {
                mainHandler.post(() -> {
                    try {
                        manager.removeUpdates(listener);
                    } catch (Throwable ignored) {
                    }
                });
            }
        };

        final Runnable finishWithFix = () -> {
            Location best = fallbackCandidate.get();
            if (best != null && settled.compareAndSet(false, true)) {
                activeOperations.remove(requestId);
                cleanupAll.run();
                dispatchFix(1, requestId, best);
            }
        };

        activeOperations.put(requestId, () -> {
            if (settled.compareAndSet(false, true)) {
                cleanupAll.run();
            }
        });

        final long graceDelayMs = Math.min(HIGH_ACCURACY_GRACE_MS, Math.max(800L, timeoutMs / 4L));

        if (!aospProviders.isEmpty()) {
            final LocationListener listener = new LocationListener() {
                @Override
                public void onLocationChanged(Location location) {
                    if (location == null || settled.get()) return;
                    boolean isGpsOrFine = LocationManager.GPS_PROVIDER.equals(location.getProvider())
                            || (location.hasAccuracy() && location.getAccuracy() <= 30.0f);
                    if (accuracy < 2 || isGpsOrFine) {
                        if (settled.compareAndSet(false, true)) {
                            activeOperations.remove(requestId);
                            cleanupAll.run();
                            dispatchFix(1, requestId, location);
                        }
                        return;
                    }
                    // For High/Navigation indoors, hold the network fix and wait briefly for GPS/GMS.
                    fallbackCandidate.set(location);
                    if (graceTaskRef.compareAndSet(null, finishWithFix)) {
                        mainHandler.postDelayed(finishWithFix, graceDelayMs);
                    }
                }

                @Override
                public void onStatusChanged(String provider, int status, Bundle extras) {}

                @Override
                public void onProviderEnabled(String provider) {}

                @Override
                public void onProviderDisabled(String provider) {}
            };
            aospListenerRef.set(listener);

            mainHandler.post(() -> {
                if (settled.get()) return;
                boolean anyStarted = false;
                for (String provider : aospProviders) {
                    try {
                        manager.requestLocationUpdates(provider, 0L, 0.0f, listener, Looper.getMainLooper());
                        anyStarted = true;
                    } catch (SecurityException error) {
                        if (!useFused && settled.compareAndSet(false, true)) {
                            activeOperations.remove(requestId);
                            cleanupAll.run();
                            nativeOnCurrentError(nativeHandle, requestId, ERR_PERMISSION_DENIED, error.getMessage());
                        }
                        return;
                    } catch (Throwable ignored) {
                    }
                }
                if (!anyStarted && !useFused && settled.compareAndSet(false, true)) {
                    activeOperations.remove(requestId);
                    cleanupAll.run();
                    nativeOnCurrentError(nativeHandle, requestId, ERR_START_FAILED,
                            "Could not start Android LocationManager providers.");
                }
            });
        }

        if (useFused) {
            Runnable fusedCancel = FusedLocationHelper.requestCurrent(
                    appContext, accuracy, maxAgeMs, timeoutMs, requirePrecise,
                    new FusedLocationHelper.FixSink() {
                        @Override
                        public void onFix(Location location) {
                            if (location != null && settled.compareAndSet(false, true)) {
                                activeOperations.remove(requestId);
                                cleanupAll.run();
                                dispatchFix(1, requestId, location);
                            }
                        }

                        @Override
                        public void onEmpty() {
                            if (fallbackCandidate.get() != null) {
                                finishWithFix.run();
                            } else if (aospProviders.isEmpty() && settled.compareAndSet(false, true)) {
                                activeOperations.remove(requestId);
                                cleanupAll.run();
                                nativeOnCurrentError(nativeHandle, requestId, ERR_UNAVAILABLE,
                                        "No current location available.");
                            }
                        }

                        @Override
                        public void onError(int errorCode, String message) {
                            if (fallbackCandidate.get() != null) {
                                finishWithFix.run();
                            } else if (aospProviders.isEmpty() && settled.compareAndSet(false, true)) {
                                activeOperations.remove(requestId);
                                cleanupAll.run();
                                nativeOnCurrentError(nativeHandle, requestId, errorCode, message);
                            }
                        }
                    });
            fusedCancelRef.set(fusedCancel);
        }
    }

    @SuppressLint("MissingPermission")
    public int startUpdates(long streamId, int accuracy, long minIntervalMs, double minDistanceMetres, boolean allowBackground) {
        if (!hasForegroundManifestDeclaration()) return ERR_CONFIG_MISSING;
        if (!hasFinePermission() && !hasCoarsePermission()) return ERR_PERMISSION_REQUIRED;
        if (allowBackground) {
            if (!hasBackgroundManifestDeclaration()) return ERR_CONFIG_MISSING;
            if (!hasBackgroundPermission()) return ERR_PERMISSION_REQUIRED;
        }

        final LocationManager manager = locationManager();
        if (manager == null) return ERR_UNAVAILABLE;
        if (!isLocationEnabled(manager)) return ERR_SERVICE_DISABLED;

        final List<String> aospProviders = selectAospProviders(manager, accuracy);
        final boolean useFused = canUseFused();
        if (!useFused && aospProviders.isEmpty()) return ERR_UNAVAILABLE;

        final AtomicBoolean stopped = new AtomicBoolean(false);
        final AtomicBoolean fusedDelivered = new AtomicBoolean(false);
        final AtomicReference<Runnable> fusedCancelRef = new AtomicReference<>(null);
        final AtomicReference<LocationListener> aospListenerRef = new AtomicReference<>(null);
        final AtomicReference<Runnable> watchdogRef = new AtomicReference<>(null);

        final long interval = Math.max(0L, minIntervalMs);
        final float minDistance = (float) Math.max(0.0, minDistanceMetres);

        final Runnable attachAosp = () -> {
            if (stopped.get() || aospListenerRef.get() != null || aospProviders.isEmpty()) return;
            final LocationListener listener = new LocationListener() {
                @Override
                public void onLocationChanged(Location location) {
                    if (location != null && !stopped.get()) {
                        dispatchFix(2, streamId, location);
                    }
                }

                @Override
                public void onStatusChanged(String provider, int status, Bundle extras) {}

                @Override
                public void onProviderEnabled(String provider) {}

                @Override
                public void onProviderDisabled(String provider) {
                    if (!stopped.get() && !isLocationEnabled(manager)) {
                        cancel(streamId);
                        nativeOnStreamError(nativeHandle, streamId, ERR_SERVICE_DISABLED,
                                "Android location services were disabled.");
                    }
                }
            };
            if (!aospListenerRef.compareAndSet(null, listener)) return;
            mainHandler.post(() -> {
                if (stopped.get()) return;
                try {
                    for (String provider : aospProviders) {
                        manager.requestLocationUpdates(provider, interval, minDistance, listener, Looper.getMainLooper());
                    }
                } catch (SecurityException error) {
                    if (!fusedDelivered.get()) {
                        cancel(streamId);
                        nativeOnStreamError(nativeHandle, streamId, ERR_PERMISSION_DENIED, error.getMessage());
                    }
                } catch (Throwable error) {
                    if (!useFused) {
                        cancel(streamId);
                        nativeOnStreamError(nativeHandle, streamId, ERR_START_FAILED, error.getMessage());
                    }
                }
            });
        };

        activeOperations.put(streamId, () -> {
            stopped.set(true);
            Runnable watchdog = watchdogRef.getAndSet(null);
            if (watchdog != null) mainHandler.removeCallbacks(watchdog);
            Runnable fusedCancel = fusedCancelRef.getAndSet(null);
            if (fusedCancel != null) {
                try {
                    fusedCancel.run();
                } catch (Throwable ignored) {
                }
            }
            LocationListener listener = aospListenerRef.getAndSet(null);
            if (listener != null) {
                mainHandler.post(() -> {
                    try {
                        manager.removeUpdates(listener);
                    } catch (Throwable ignored) {
                    }
                });
            }
        });

        if (useFused) {
            try {
                Runnable fusedCancel = FusedLocationHelper.startUpdates(
                        appContext, accuracy, minIntervalMs, minDistanceMetres,
                        new FusedLocationHelper.FixSink() {
                            @Override
                            public void onFix(Location location) {
                                if (location == null || stopped.get()) return;
                                fusedDelivered.set(true);
                                Runnable watchdog = watchdogRef.getAndSet(null);
                                if (watchdog != null) mainHandler.removeCallbacks(watchdog);
                                dispatchFix(2, streamId, location);
                            }

                            @Override
                            public void onEmpty() {}

                            @Override
                            public void onError(int errorCode, String message) {
                                if (stopped.get()) return;
                                if (!aospProviders.isEmpty()) {
                                    attachAosp.run();
                                } else {
                                    cancel(streamId);
                                    nativeOnStreamError(nativeHandle, streamId, errorCode, message);
                                }
                            }
                        });
                fusedCancelRef.set(fusedCancel);
                if (!aospProviders.isEmpty()) {
                    Runnable watchdog = () -> {
                        if (!stopped.get() && !fusedDelivered.get()) {
                            attachAosp.run();
                        }
                    };
                    watchdogRef.set(watchdog);
                    mainHandler.postDelayed(watchdog, STREAM_FALLBACK_WATCHDOG_MS);
                }
                return 0;
            } catch (SecurityException ignored) {
                cancel(streamId);
                return ERR_PERMISSION_DENIED;
            } catch (Throwable ignored) {
                // Fall through to AOSP LocationManager below.
            }
        }

        attachAosp.run();
        return 0;
    }

    public void cancel(long id) {
        Runnable action = activeOperations.remove(id);
        if (action != null) {
            action.run();
        }
    }

    public void close() {
        List<Runnable> pending = new ArrayList<>(activeOperations.values());
        activeOperations.clear();
        for (Runnable action : pending) {
            try {
                action.run();
            } catch (Throwable ignored) {
            }
        }
    }
}
