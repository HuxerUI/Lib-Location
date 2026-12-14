package org.huxerui.lib.location;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;

import android.content.Context;
import android.content.ContextWrapper;
import android.content.pm.PackageManager;

import com.google.android.gms.location.Priority;

import org.junit.Test;

import java.lang.reflect.Method;

public class LocationBridgeTest {

    private static final class FakeContext extends ContextWrapper {
        private final boolean fineGranted;
        private final boolean coarseGranted;

        FakeContext(boolean fineGranted, boolean coarseGranted) {
            super(null);
            this.fineGranted = fineGranted;
            this.coarseGranted = coarseGranted;
        }

        @Override
        public Context getApplicationContext() {
            return this;
        }

        @Override
        public String getPackageName() {
            return "org.huxerui.lib.location.test";
        }

        @Override
        public PackageManager getPackageManager() {
            return null;
        }

        @Override
        public Object getSystemService(String name) {
            return null;
        }

        @Override
        public int checkSelfPermission(String permission) {
            if ("android.permission.ACCESS_FINE_LOCATION".equals(permission)) {
                return fineGranted ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED;
            }
            if ("android.permission.ACCESS_COARSE_LOCATION".equals(permission)) {
                return coarseGranted ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED;
            }
            return PackageManager.PERMISSION_DENIED;
        }
    }

    @Test
    public void fusedPriorityMappingMatchesAccuracyLevels() throws Exception {
        Method mapPriority = FusedLocationHelper.class.getDeclaredMethod("mapPriority", int.class);
        mapPriority.setAccessible(true);

        assertEquals(Priority.PRIORITY_LOW_POWER, mapPriority.invoke(null, 0));
        assertEquals(Priority.PRIORITY_BALANCED_POWER_ACCURACY, mapPriority.invoke(null, 1));
        assertEquals(Priority.PRIORITY_HIGH_ACCURACY, mapPriority.invoke(null, 2));
        assertEquals(Priority.PRIORITY_HIGH_ACCURACY, mapPriority.invoke(null, 3));
    }

    @Test
    public void fusedAvailabilityFailsSafelyWithoutGmsHost() {
        Context context = new FakeContext(true, true);
        assertFalse(FusedLocationHelper.isAvailable(context));
    }

    @Test
    public void capabilitiesReportGrantedPreciseAndApproximate() {
        LocationBridge preciseBridge = new LocationBridge(new FakeContext(true, true), 1L);
        int[] preciseCaps = preciseBridge.queryCapabilities();
        assertNotNull(preciseCaps);
        assertEquals(2, preciseCaps.length);
        assertEquals(LocationBridge.AVAIL_UNAVAILABLE, preciseCaps[0]);
        assertEquals(LocationBridge.ACCESS_GRANTED_PRECISE, preciseCaps[1]);

        LocationBridge coarseBridge = new LocationBridge(new FakeContext(false, true), 2L);
        int[] coarseCaps = coarseBridge.queryCapabilities();
        assertEquals(LocationBridge.ACCESS_GRANTED_APPROXIMATE, coarseCaps[1]);

        LocationBridge deniedBridge = new LocationBridge(new FakeContext(false, false), 3L);
        int[] deniedCaps = deniedBridge.queryCapabilities();
        assertEquals(LocationBridge.ACCESS_DENIED, deniedCaps[1]);
    }

    @Test
    public void startUpdatesRejectsMissingManifestDeclarations() {
        LocationBridge bridge = new LocationBridge(new FakeContext(true, true), 4L);
        int status = bridge.startUpdates(10L, 1, 1000L, 0.0, false);
        assertEquals(LocationBridge.ERR_CONFIG_MISSING, status);
    }

    @Test
    public void cancelAndCloseAreIdempotent() {
        LocationBridge bridge = new LocationBridge(new FakeContext(false, false), 5L);
        bridge.cancel(999L);
        bridge.close();
        bridge.close();
    }
}
