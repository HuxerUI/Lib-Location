package org.huxerui.lib.location;

import android.annotation.SuppressLint;
import android.content.Context;
import android.location.Location;
import android.os.Looper;

import com.google.android.gms.common.ConnectionResult;
import com.google.android.gms.common.GoogleApiAvailability;
import com.google.android.gms.location.CurrentLocationRequest;
import com.google.android.gms.location.FusedLocationProviderClient;
import com.google.android.gms.location.Granularity;
import com.google.android.gms.location.LocationCallback;
import com.google.android.gms.location.LocationRequest;
import com.google.android.gms.location.LocationResult;
import com.google.android.gms.location.LocationServices;
import com.google.android.gms.location.Priority;
import com.google.android.gms.tasks.CancellationTokenSource;

/**
 * Isolated Google Play Services FusedLocationProviderClient integration.
 * Loaded only when GMS classes are on the classpath and Google Play Services is available on the device.
 */
final class FusedLocationHelper {

    interface FixSink {
        void onFix(Location location);
        void onEmpty();
        void onError(int errorCode, String message);
    }

    private FusedLocationHelper() {}

    static boolean isAvailable(Context context) {
        try {
            return GoogleApiAvailability.getInstance().isGooglePlayServicesAvailable(context)
                    == ConnectionResult.SUCCESS;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static int mapPriority(int accuracy) {
        switch (accuracy) {
            case 0: // LowPower
                return Priority.PRIORITY_LOW_POWER;
            case 1: // Balanced
                return Priority.PRIORITY_BALANCED_POWER_ACCURACY;
            case 2: // High
            case 3: // Navigation
                return Priority.PRIORITY_HIGH_ACCURACY;
            default:
                return Priority.PRIORITY_BALANCED_POWER_ACCURACY;
        }
    }

    @SuppressLint("MissingPermission")
    static Runnable requestLastKnown(Context context, FixSink sink) {
        final boolean[] cancelled = new boolean[] { false };
        try {
            FusedLocationProviderClient client = LocationServices.getFusedLocationProviderClient(context);
            client.getLastLocation()
                    .addOnSuccessListener(location -> {
                        if (cancelled[0]) return;
                        if (location != null) {
                            sink.onFix(location);
                        } else {
                            sink.onEmpty();
                        }
                    })
                    .addOnFailureListener(error -> {
                        if (cancelled[0]) return;
                        sink.onError(LocationBridge.ERR_READ_FAILED,
                                error != null && error.getMessage() != null ? error.getMessage()
                                        : "FusedLocationProvider getLastLocation failed.");
                    });
        } catch (SecurityException error) {
            sink.onError(LocationBridge.ERR_PERMISSION_DENIED, error.getMessage());
        } catch (Throwable error) {
            sink.onError(LocationBridge.ERR_READ_FAILED, error.getMessage());
        }
        return () -> cancelled[0] = true;
    }

    @SuppressLint("MissingPermission")
    static Runnable requestCurrent(
            Context context,
            int accuracy,
            long maxAgeMs,
            long timeoutMs,
            boolean requirePrecise,
            FixSink sink) {
        final CancellationTokenSource tokenSource = new CancellationTokenSource();
        final boolean[] cancelled = new boolean[] { false };
        try {
            FusedLocationProviderClient client = LocationServices.getFusedLocationProviderClient(context);
            CurrentLocationRequest request = new CurrentLocationRequest.Builder()
                    .setPriority(mapPriority(accuracy))
                    .setGranularity(requirePrecise ? Granularity.GRANULARITY_FINE
                            : Granularity.GRANULARITY_PERMISSION_LEVEL)
                    .setMaxUpdateAgeMillis(Math.max(0L, maxAgeMs))
                    .setDurationMillis(Math.max(1L, timeoutMs))
                    .build();

            client.getCurrentLocation(request, tokenSource.getToken())
                    .addOnSuccessListener(location -> {
                        if (cancelled[0]) return;
                        if (location != null) {
                            sink.onFix(location);
                        } else {
                            sink.onError(LocationBridge.ERR_UNAVAILABLE,
                                    "FusedLocationProvider returned no current location.");
                        }
                    })
                    .addOnFailureListener(error -> {
                        if (cancelled[0]) return;
                        sink.onError(LocationBridge.ERR_READ_FAILED,
                                error != null && error.getMessage() != null ? error.getMessage()
                                        : "FusedLocationProvider getCurrentLocation failed.");
                    });
        } catch (SecurityException error) {
            sink.onError(LocationBridge.ERR_PERMISSION_DENIED, error.getMessage());
        } catch (Throwable error) {
            sink.onError(LocationBridge.ERR_START_FAILED, error.getMessage());
        }
        return () -> {
            cancelled[0] = true;
            tokenSource.cancel();
        };
    }

    @SuppressLint("MissingPermission")
    static Runnable startUpdates(
            Context context,
            int accuracy,
            long minIntervalMs,
            double minDistanceMetres,
            FixSink sink) {
        final FusedLocationProviderClient client = LocationServices.getFusedLocationProviderClient(context);
        final LocationCallback callback = new LocationCallback() {
            @Override
            public void onLocationResult(LocationResult result) {
                if (result == null) return;
                Location last = result.getLastLocation();
                if (last != null) {
                    sink.onFix(last);
                }
            }
        };

        long interval = Math.max(250L, minIntervalMs);
        LocationRequest.Builder builder = new LocationRequest.Builder(mapPriority(accuracy), interval)
                .setMinUpdateIntervalMillis(Math.max(0L, minIntervalMs))
                .setGranularity(Granularity.GRANULARITY_PERMISSION_LEVEL);
        if (minDistanceMetres > 0.0) {
            builder.setMinUpdateDistanceMeters((float) minDistanceMetres);
        }

        client.requestLocationUpdates(builder.build(), callback, Looper.getMainLooper())
                .addOnFailureListener(error -> sink.onError(
                        LocationBridge.ERR_START_FAILED,
                        error != null && error.getMessage() != null ? error.getMessage()
                                : "FusedLocationProvider requestLocationUpdates failed."));

        return () -> {
            try {
                client.removeLocationUpdates(callback);
            } catch (Throwable ignored) {
            }
        };
    }
}
