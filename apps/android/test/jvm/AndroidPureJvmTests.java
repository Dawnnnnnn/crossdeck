package cn.crossdesk.mobile;

import android.content.SharedPreferences;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.function.Consumer;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Pure-JVM regression suite for Android production classes with zero Android SDK /
 * Gradle / Maven dependencies. Run with JDK 17 javac + java directly.
 */
public final class AndroidPureJvmTests {
    private static final float EPSILON = 0.0001f;
    private static int passed = 0;

    private static void fail(String message) {
        throw new AssertionError(message);
    }

    private static void assertTrue(boolean condition, String message) {
        if (!condition) fail(message);
    }

    private static void assertFalse(boolean condition, String message) {
        if (condition) fail(message);
    }

    private static void assertNull(Object value, String message) {
        if (value != null) fail(message + " (got: " + value + ")");
    }

    private static void assertNotNull(Object value, String message) {
        if (value == null) fail(message);
    }

    private static void assertEquals(Object expected, Object actual, String message) {
        if (!Objects.equals(expected, actual)) {
            fail(message + " expected=<" + expected + "> actual=<" + actual + ">");
        }
    }

    private static void assertEquals(long expected, long actual, String message) {
        if (expected != actual) {
            fail(message + " expected=<" + expected + "> actual=<" + actual + ">");
        }
    }

    private static void assertEquals(double expected, double actual, double delta, String message) {
        if (Double.isNaN(expected) != Double.isNaN(actual)
                || (!Double.isNaN(expected) && Math.abs(expected - actual) > delta)) {
            fail(message + " expected=<" + expected + "> actual=<" + actual + ">");
        }
    }

    private static void runTest(String name, ThrowingRunnable test) throws Exception {
        test.run();
        passed++;
        System.out.println("  [PASS] " + name);
    }

    @FunctionalInterface
    private interface ThrowingRunnable {
        void run() throws Exception;
    }

    // -------------------------------------------------------------------------
    // 1. org.json minimal implementation self-check
    // -------------------------------------------------------------------------

    private static void testOrgJsonRoundTripAndErrors() throws Exception {
        JSONObject obj = new JSONObject(
                "{\"text\":\"hello\\n\\u4e2d\\u6587\\\"ok\\\"\",\"intVal\":42,"
                + "\"longVal\":3233410000,\"dblVal\":12.5,\"flag\":true,\"empty\":null,"
                + "\"arr\":[1,\"two\",{\"nested\":false}]}");
        assertEquals("hello\n中文\"ok\"", obj.getString("text"), "unicode & escape string");
        assertTrue(obj.opt("intVal") instanceof Integer, "int parses as Integer");
        assertTrue(obj.opt("longVal") instanceof Long, "large int parses as Long");
        assertEquals(3233410000L, obj.optLong("longVal", -1), "long value");
        assertEquals(12.5, obj.optDouble("dblVal", Double.NaN), 0.0001, "double value");
        assertTrue(obj.optBoolean("flag"), "boolean true");
        assertTrue(obj.isNull("empty"), "null field isNull");
        assertEquals("fallback", obj.optString("empty", "fallback"), "null optString fallback");
        JSONArray arr = obj.getJSONArray("arr");
        assertEquals(3, arr.length(), "array length");
        assertEquals("two", arr.getString(1), "array string");
        assertFalse(arr.getJSONObject(2).getBoolean("nested"), "nested object bool");

        JSONObject reparsed = new JSONObject(obj.toString());
        assertEquals(obj.getString("text"), reparsed.getString("text"), "round-trip string");
        assertEquals(3233410000L, reparsed.getLong("longVal"), "round-trip long");

        for (String malformed : new String[]{"", "{", "{\"a\":1", "{\"a\":01}", "[1,2", "{\"a\":1} trailing"}) {
            boolean threw = false;
            try {
                new JSONObject(malformed);
            } catch (JSONException expected) {
                threw = true;
            }
            assertTrue(threw, "malformed JSON must throw JSONException: " + malformed);
        }
    }

    // -------------------------------------------------------------------------
    // 2. AppUpdatePackage (dated / undated / leap-year / manifest / digest)
    // -------------------------------------------------------------------------

    private static byte[] androidManifest(String artifactVersion, String tag, long size, String sha) {
        String filename = "crossdeck-android-arm64-v" + artifactVersion + ".apk";
        String url = "https://github.com/Dawnnnnnn/crossdeck/releases/download/" + tag + "/" + filename;
        return ("{\"downloads\":{\"android-arm64\":{\"version\":\"" + artifactVersion + "\","
                + "\"filename\":\"" + filename + "\","
                + "\"url\":\"" + url + "\","
                + "\"size\":" + size + ",\"sha256\":\"" + sha + "\"}}}").getBytes(StandardCharsets.UTF_8);
    }

    private static void testAppUpdatePackageDatedAndUndated() throws Exception {
        String sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

        // Undated 1.7.0
        byte[] undated = androidManifest("1.7.0", "v1.7.0", 1024, sha);
        AppUpdatePackage undatedPkg = AppUpdatePackage.fromManifest(undated, "1.7.0");
        assertNotNull(undatedPkg, "undated 1.7.0 package must parse");
        assertEquals("1.7.0", undatedPkg.version(), "undated version");
        assertEquals(1024L, undatedPkg.size(), "undated size");
        assertEquals(sha, undatedPkg.sha256(), "undated sha");
        assertNull(AppUpdatePackage.fromManifest(undated, "1.8.0"), "mismatched version rejected");
        assertNull(AppUpdatePackage.fromManifest(undated, ""), "empty version rejected");
        assertNull(AppUpdatePackage.fromManifest(null, "1.7.0"), "null manifest rejected");

        // Dated 1.8.3-20261226 matching release 1.8.3 (regression 0dcaa4da7)
        byte[] dated = androidManifest("1.8.3-20261226", "v1.8.3-20261226", 32334100, sha);
        AppUpdatePackage datedPkg = AppUpdatePackage.fromManifest(dated, "1.8.3");
        assertNotNull(datedPkg, "dated 1.8.3-20261226 must match 1.8.3");
        assertEquals("1.8.3", datedPkg.version(), "dated normalized version");
        assertEquals(
                "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.8.3-20261226/crossdeck-android-arm64-v1.8.3-20261226.apk",
                datedPkg.url(), "dated url");
        assertEquals(32334100L, datedPkg.size(), "dated size");
        assertNull(AppUpdatePackage.fromManifest(dated, "1.8.3-1"), "patch mismatch rejected");
        assertNull(AppUpdatePackage.fromManifest(dated, "1.8.4"), "minor mismatch rejected");

        // Patched + dated 1.7.13-39-20261225 with android-v tag
        byte[] patched = androidManifest("1.7.13-39-20261225", "android-v1.7.13-39-20261225", 31000000, sha);
        AppUpdatePackage patchedPkg = AppUpdatePackage.fromManifest(patched, "1.7.13-39");
        assertNotNull(patchedPkg, "patched dated 1.7.13-39-20261225 must match 1.7.13-39");
        assertEquals("1.7.13-39", patchedPkg.version(), "patched version");
        assertNull(AppUpdatePackage.fromManifest(patched, "1.7.13"), "base without patch rejected");

        // Leap year & calendar edge cases
        assertNotNull(AppUpdatePackage.fromManifest(
                androidManifest("1.8.3-20240229", "v1.8.3-20240229", 1024, sha), "1.8.3"),
                "2024-02-29 leap year accepted");
        assertNotNull(AppUpdatePackage.fromManifest(
                androidManifest("1.8.3-20000229", "v1.8.3-20000229", 1024, sha), "1.8.3"),
                "2000-02-29 century leap year accepted");
        assertNull(AppUpdatePackage.fromManifest(
                androidManifest("1.8.3-20250229", "v1.8.3-20250229", 1024, sha), "1.8.3"),
                "2025-02-29 non-leap year rejected");
        assertNull(AppUpdatePackage.fromManifest(
                androidManifest("1.8.3-19000229", "v1.8.3-19000229", 1024, sha), "1.8.3"),
                "1900-02-29 century non-leap rejected");
        assertNull(AppUpdatePackage.fromManifest(
                androidManifest("1.8.3-20260230", "v1.8.3-20260230", 1024, sha), "1.8.3"),
                "Feb 30 rejected");
        assertNull(AppUpdatePackage.fromManifest(
                androidManifest("1.8.3-2", "v1.8.3-2", 1024, sha), "1.8.3"),
                "short patch suffix must not match undated base");

        assertTrue(AppUpdatePackage.matchesReleaseVersion("1.8.3-20261226", "1.8.3"), "match dated");
        assertTrue(AppUpdatePackage.matchesReleaseVersion("1.7.13-39-20261225", "1.7.13-39"), "match patched dated");
        assertTrue(AppUpdatePackage.matchesReleaseVersion("1.7.0", "1.7.0"), "match exact");
        assertFalse(AppUpdatePackage.matchesReleaseVersion("1.8.3-20261301", "1.8.3"), "month 13 rejected");
        assertFalse(AppUpdatePackage.matchesReleaseVersion("1.8.3-20260010", "1.8.3"), "month 00 rejected");
        assertFalse(AppUpdatePackage.matchesReleaseVersion("1.8.3-20260431", "1.8.3"), "April 31 rejected");
        assertFalse(AppUpdatePackage.matchesReleaseVersion("1.8.3-20260100", "1.8.3"), "day 00 rejected");
        assertFalse(AppUpdatePackage.matchesReleaseVersion("1.8.3-00000101", "1.8.3"), "year 0000 rejected");
        assertFalse(AppUpdatePackage.matchesReleaseVersion("1.8.3-20261226-20261227", "1.8.3-20261226"),
                "double-dated artifact rejected");
        assertFalse(AppUpdatePackage.matchesReleaseVersion(null, "1.8.3"), "null artifact rejected");

        // Missing tag / bad host / bad size / bad sha256
        byte[] missingTagUrl = ("{\"downloads\":{\"android-arm64\":{\"version\":\"1.8.3-20261226\","
                + "\"filename\":\"crossdeck-android-arm64-v1.8.3-20261226.apk\","
                + "\"url\":\"https://github.com/Dawnnnnnn/crossdeck/releases/download/crossdeck-android-arm64-v1.8.3-20261226.apk\","
                + "\"size\":1024,\"sha256\":\"" + sha + "\"}}}").getBytes(StandardCharsets.UTF_8);
        assertNull(AppUpdatePackage.fromManifest(missingTagUrl, "1.8.3"), "missing tag segment rejected");

        byte[] wrongHost = ("{\"downloads\":{\"android-arm64\":{\"version\":\"1.8.3-20261226\","
                + "\"filename\":\"crossdeck-android-arm64-v1.8.3-20261226.apk\","
                + "\"url\":\"https://evil.example/v1.8.3-20261226/crossdeck-android-arm64-v1.8.3-20261226.apk\","
                + "\"size\":1024,\"sha256\":\"" + sha + "\"}}}").getBytes(StandardCharsets.UTF_8);
        assertNull(AppUpdatePackage.fromManifest(wrongHost, "1.8.3"), "untrusted download host rejected");

        byte[] oversized = androidManifest("1.8.3-20261226", "v1.8.3-20261226", 256L * 1024 * 1024 + 1, sha);
        assertNull(AppUpdatePackage.fromManifest(oversized, "1.8.3"), "oversized APK rejected");

        byte[] zeroSize = androidManifest("1.8.3-20261226", "v1.8.3-20261226", 0, sha);
        assertNull(AppUpdatePackage.fromManifest(zeroSize, "1.8.3"), "zero-size APK rejected");

        byte[] badSha = androidManifest("1.8.3-20261226", "v1.8.3-20261226", 1024, sha.toUpperCase());
        assertNull(AppUpdatePackage.fromManifest(badSha, "1.8.3"), "uppercase sha256 rejected");

        // Full realistic release manifest format (matching publish-release version.json)
        byte[] payload = "crossdeck-android-release-apk-bytes".getBytes(StandardCharsets.UTF_8);
        byte[] digest = MessageDigest.getInstance("SHA-256").digest(payload);
        StringBuilder hex = new StringBuilder(64);
        for (byte b : digest) {
            hex.append(String.format("%02x", b & 0xff));
        }
        String realSha = hex.toString();
        String realisticManifest = "{"
                + "\"latest_version\":\"1.8.4\","
                + "\"tag\":\"v1.8.4-20261226\","
                + "\"name\":\"CrossDeck v1.8.4-20261226\","
                + "\"notes\":\"Release notes\","
                + "\"downloads\":{"
                + "\"windows-x64\":{\"version\":\"1.8.4-20261226\",\"filename\":\"crossdeck-win-x64-v1.8.4-20261226.exe\",\"size\":40000000,\"sha256\":\"" + sha + "\"},"
                + "\"android-arm64\":{"
                + "\"version\":\"1.8.4-20261226\","
                + "\"filename\":\"crossdeck-android-arm64-v1.8.4-20261226.apk\","
                + "\"url\":\"https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.8.4-20261226/crossdeck-android-arm64-v1.8.4-20261226.apk\","
                + "\"size\":33554432,"
                + "\"sha256\":\"" + realSha + "\""
                + "}}}";
        AppUpdatePackage realPkg = AppUpdatePackage.fromManifest(
                realisticManifest.getBytes(StandardCharsets.UTF_8), "1.8.4");
        assertNotNull(realPkg, "realistic multi-platform version.json must parse");
        assertTrue(realPkg.matchesDigest(digest), "matching SHA-256 digest accepted");
        byte[] tampered = digest.clone();
        tampered[0] ^= 0x01;
        assertFalse(realPkg.matchesDigest(tampered), "tampered SHA-256 digest rejected");
    }

    // -------------------------------------------------------------------------
    // 3. RemoteNetworkStatistics (P2P/Relay badges, modes, diagnostics)
    // -------------------------------------------------------------------------

    private static JSONObject traffic(long in, long out, double loss) throws Exception {
        return new JSONObject().put("inbound", in).put("outbound", out).put("loss", loss);
    }

    private static JSONObject statsReport(int mode, boolean srtp, double rtt) throws Exception {
        return new JSONObject()
                .put("mode", mode)
                .put("srtp", srtp)
                .put("rtt", rtt)
                .put("video", traffic(8_000_000, 0, 0.02))
                .put("audio", traffic(64_000, 0, 0.01))
                .put("data", traffic(2_000, 3_000, 0.03))
                .put("total", traffic(8_066_000, 3_000, 0.06));
    }

    private static void testRemoteNetworkStatisticsModesAndBadges() throws Exception {
        String[][] cases = {
            {"lan_direct", "P2P", "LAN", "LAN 直连", "true", "false"},
            {"virtual_lan_direct", "P2P", "LAN", "虚拟内网直连", "true", "false"},
            {"ipv6_direct", "P2P", "IPv6", "IPv6 直连", "true", "false"},
            {"ipv6_direct_tcp", "P2P", "IPv6", "IPv6 直连 (TCP)", "true", "false"},
            {"public_direct", "P2P", "P2P", "公网直连", "true", "false"},
            {"public_direct_ip", "P2P", "P2P", "公网直连 (IP)", "true", "false"},
            {"public_direct_tcp", "P2P", "P2P", "公网直连 (TCP)", "true", "false"},
            {"relay_udp", "Relay", "Relay", "UDP 中继", "false", "true"},
            {"relay_tcp", "Relay", "Relay", "TCP 中继", "false", "true"},
            {"relay_tls", "Relay", "Relay", "TLS 中继", "false", "true"},
            {"relay_peer", "Relay", "Relay", "中继 (对端)", "false", "true"},
            {"relay_unknown", "Relay", "Relay", "中继", "false", "true"},
            {"relay", "Relay", "Relay", "中继", "false", "true"},
        };
        for (String[] row : cases) {
            JSONObject json = statsReport(2, true, 12.0).put("connectionModeKey", row[0]);
            RemoteNetworkStatistics.Report rep = new RemoteNetworkStatistics.Report(json);
            assertEquals(row[1], rep.transportBadge(), "badge for " + row[0]);
            assertEquals(row[2], rep.shortModeTag(), "short tag for " + row[0]);
            assertEquals(row[3], rep.modeLabel(), "mode label for " + row[0]);
            assertEquals(Boolean.parseBoolean(row[4]), rep.isDirectConnection(), "isDirect for " + row[0]);
            assertEquals(Boolean.parseBoolean(row[5]), rep.isRelayConnection(), "isRelay for " + row[0]);
        }

        // Fallback when connectionModeKey is "unknown" or omitted
        RemoteNetworkStatistics.Report unknownDirect = new RemoteNetworkStatistics.Report(
                statsReport(0, true, 15.0).put("connectionModeKey", "unknown"));
        assertTrue(unknownDirect.isDirectConnection(), "unknown key + mode 0 => direct");
        assertEquals("P2P", unknownDirect.transportBadge(), "unknown key + mode 0 badge");
        assertEquals("P2P", unknownDirect.shortModeTag(), "unknown key + mode 0 short tag");
        assertEquals("P2P 直连", unknownDirect.modeLabel(), "unknown key + mode 0 label");

        RemoteNetworkStatistics.Report unknownRelay = new RemoteNetworkStatistics.Report(
                statsReport(1, true, 30.0).put("connectionModeKey", "unknown").put("relayProtocol", "TLS"));
        assertFalse(unknownRelay.isDirectConnection(), "unknown key + mode 1 => not direct");
        assertTrue(unknownRelay.isRelayConnection(), "unknown key + mode 1 => relay");
        assertEquals("Relay", unknownRelay.transportBadge(), "unknown key + mode 1 badge");
        assertEquals("TURN 中继 (TLS)", unknownRelay.modeLabel(), "unknown key + mode 1 label");

        RemoteNetworkStatistics.Report unknownMode2 = new RemoteNetworkStatistics.Report(
                new JSONObject().put("mode", 2).put("srtp", false).put("connectionModeKey", "unknown"));
        assertEquals("", unknownMode2.transportBadge(), "unknown mode 2 badge empty");
        assertEquals("", unknownMode2.shortModeTag(), "unknown mode 2 short tag empty");
        assertEquals("未知", unknownMode2.modeLabel(), "unknown mode 2 label");

        RemoteNetworkStatistics.Report emptyMode2 = new RemoteNetworkStatistics.Report(new JSONObject());
        assertEquals("—", emptyMode2.modeLabel(), "empty report mode label dash");

        // Diagnostics formatting
        JSONObject diagJson = statsReport(0, true, 18.0)
                .put("connectionModeKey", "public_direct_tcp")
                .put("p2pTransport", "TCP")
                .put("localNatType", "linear-symmetric")
                .put("localNatStep", 2)
                .put("localNatFilter", "port-restricted")
                .put("remoteNatType", "cone")
                .put("tcpNatType", "cone")
                .put("punchStrategy", "birthday")
                .put("punchStage", "succeeded")
                .put("punchEpoch", 3)
                .put("multiEgressIpCount", 2)
                .put("pathMtu", 1420)
                .put("roamRebindCount", 1)
                .put("captivePortalDetected", true)
                .put("punchElapsedMs", 1500L)
                .put("portMappingProtocol", "UPnP")
                .put("portMappingEndpoint", "203.0.113.5:51000")
                .put("portMappingInjected", true)
                .put("portMappingRenewCount", 2)
                .put("routeDegradeCount", 1)
                .put("routeDegradeReason", "high-loss");
        RemoteNetworkStatistics.Report diag = new RemoteNetworkStatistics.Report(diagJson);
        assertEquals("Linear(+2)(PR) ↔ Cone · TCP:Cone", diag.natSummary(), "natSummary");
        assertTrue(diag.punchSummary().contains("[TCP P2P] birthday · succeeded"), "punchSummary header");
        assertTrue(diag.punchSummary().contains("E3 · 2IP · MTU 1420 · Roam×1 · CaptivePortal · 1s"),
                "punchSummary detail");
        assertEquals("UPnP 203.0.113.5:51000 ✓ (↻2)", diag.portMappingSummary(), "portMappingSummary");
        assertEquals("自动降级 1 次 (high-loss)", diag.degradeSummary(), "degradeSummary");
        assertTrue(diag.hasP2pDiagnostics(), "hasP2pDiagnostics");

        // Read-only relay auto-optimizing status display (suppressed under debug forceRelay and direct P2P)
        RemoteNetworkStatistics.Report udpRelay = new RemoteNetworkStatistics.Report(
                statsReport(1, true, 42.0).put("connectionModeKey", "relay_udp"));
        assertTrue(udpRelay.isAutoOptimizingRelay(false), "auto UDP relay optimizes direct P2P");
        assertFalse(udpRelay.isAutoOptimizingRelay(true), "forceRelay UDP relay does not show auto-optimizing");
        assertEquals("UDP 中继 · 自动优化直连中", udpRelay.modeDisplayLabel(false), "auto UDP relay display");
        assertEquals("UDP 中继", udpRelay.modeDisplayLabel(true), "forceRelay UDP relay display");

        RemoteNetworkStatistics.Report tcpRelay = new RemoteNetworkStatistics.Report(
                statsReport(1, true, 55.0).put("connectionModeKey", "relay_tcp"));
        assertEquals("TCP 中继 · 自动优化直连中", tcpRelay.modeDisplayLabel(false), "auto TCP relay display");
        assertEquals("TCP 中继", tcpRelay.modeDisplayLabel(true), "forceRelay TCP relay display");

        RemoteNetworkStatistics.Snapshot relaySnap = new RemoteNetworkStatistics.Snapshot(
                udpRelay, 60, 1920, 1080, 20.0, 42.0, "H264", "MediaCodec", "Win", "DXGI");
        assertTrue(relaySnap.isAutoOptimizingRelay(false), "snapshot auto relay true");
        assertFalse(relaySnap.isAutoOptimizingRelay(true), "snapshot forceRelay false");
        assertEquals("UDP 中继 · 自动优化直连中", relaySnap.modeDisplay(false), "snapshot auto relay display");
        assertEquals("UDP 中继", relaySnap.modeDisplay(true), "snapshot forceRelay display");

        RemoteNetworkStatistics.Report directPub = new RemoteNetworkStatistics.Report(
                statsReport(0, true, 16.0).put("connectionModeKey", "public_direct"));
        RemoteNetworkStatistics.Snapshot directSnap = new RemoteNetworkStatistics.Snapshot(
                directPub, 60, 1920, 1080, 12.0, 16.0, "H264", "MediaCodec", "Win", "DXGI");
        assertFalse(directSnap.isAutoOptimizingRelay(false), "direct session never auto-optimizing");
        assertFalse(directSnap.isAutoOptimizingRelay(true), "direct session forceRelay false");
        assertEquals("公网直连", directSnap.modeDisplay(false), "direct mode display unchanged");

        RemoteNetworkStatistics.Snapshot nullReportSnap = new RemoteNetworkStatistics.Snapshot(
                null, 0, 0, 0, Double.NaN, Double.NaN, "", "", "—", "");
        assertFalse(nullReportSnap.isAutoOptimizingRelay(false), "null report not auto-optimizing");
        assertEquals("—", nullReportSnap.modeDisplay(false), "null report dash");
    }

    private static void testNetworkChangeTrackerCapabilitiesAndDebounce() {
        assertEquals(1000L, RemoteNetworkStatistics.NetworkChangeTracker.DEBOUNCE_MS,
                "network change debounce must be 1000ms");

        int wifiValidated = RemoteNetworkStatistics.networkCapabilityFingerprint(
                true, false, false, false, true);
        int wifiUnvalidated = RemoteNetworkStatistics.networkCapabilityFingerprint(
                true, false, false, false, false);
        int wifiVpnValidated = RemoteNetworkStatistics.networkCapabilityFingerprint(
                true, false, false, true, true);
        int cellValidated = RemoteNetworkStatistics.networkCapabilityFingerprint(
                false, true, false, false, true);
        int ethValidated = RemoteNetworkStatistics.networkCapabilityFingerprint(
                false, false, true, false, true);
        assertTrue(wifiValidated != wifiUnvalidated, "VALIDATED changes fingerprint");
        assertTrue(wifiValidated != wifiVpnValidated, "TRANSPORT_VPN changes fingerprint");
        assertTrue(wifiValidated != cellValidated && cellValidated != ethValidated,
                "underlying transport changes fingerprint");

        RemoteNetworkStatistics.NetworkChangeTracker tracker = new RemoteNetworkStatistics.NetworkChangeTracker();
        Object wifiNet = "net-wifi";
        Object cellNet = "net-cell";
        Object otherNet = "net-other";

        // Initial callback only establishes baseline (no spurious startup dispatch)
        assertFalse(tracker.onAvailable(wifiNet, "wlan0|192.168.1.10", wifiValidated),
                "initial onAvailable does not notify");
        assertTrue(tracker.isActiveNetwork(wifiNet), "active network tracked");

        // RSSI / bandwidth micro-fluctuations keep the exact same key capability fingerprint
        assertFalse(tracker.onCapabilitiesChanged(wifiNet, null, wifiValidated),
                "unchanged capability fingerprint (RSSI jitter) must not notify");
        assertFalse(tracker.onLinkPropertiesChanged(wifiNet, "wlan0|192.168.1.10",
                RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN),
                "unchanged link signature must not notify");

        // VPN toggle on same network must notify
        assertTrue(tracker.onCapabilitiesChanged(wifiNet, null, wifiVpnValidated),
                "VPN enabled must notify");
        assertFalse(tracker.onCapabilitiesChanged(wifiNet, null, wifiVpnValidated),
                "repeated VPN fingerprint must not notify");
        assertTrue(tracker.onCapabilitiesChanged(wifiNet, null, wifiValidated),
                "VPN disabled must notify");

        // VALIDATED loss and recovery must notify
        assertTrue(tracker.onCapabilitiesChanged(wifiNet, null, wifiUnvalidated),
                "VALIDATED lost must notify");
        assertTrue(tracker.onCapabilitiesChanged(wifiNet, null, wifiValidated),
                "VALIDATED restored must notify");

        // Underlying transport switch on same handle or new network must notify
        assertTrue(tracker.onCapabilitiesChanged(wifiNet, null, ethValidated),
                "transport Wi-Fi -> Ethernet must notify");
        assertTrue(tracker.onAvailable(cellNet, "rmnet0|100.64.2.3", cellValidated),
                "switching default network Wi-Fi -> Cellular must notify");
        assertTrue(tracker.isActiveNetwork(cellNet), "cellular network becomes active");

        // Link IP address change on active network must notify
        assertTrue(tracker.onLinkPropertiesChanged(cellNet, "rmnet0|100.64.2.9",
                RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN),
                "IP address change must notify");

        // Losing a non-active network must be ignored
        assertFalse(tracker.shouldQueryFallbackForLost(otherNet), "non-active lost skips fallback query");
        assertFalse(tracker.onLost(otherNet, null, "", RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN),
                "non-active lost must not notify");
        assertTrue(tracker.isActiveNetwork(cellNet), "active network preserved after unrelated lost");

        // Losing active network with fallback switches cleanly and notifies
        assertTrue(tracker.shouldQueryFallbackForLost(cellNet), "active lost queries fallback");
        assertTrue(tracker.onLost(cellNet, wifiNet, "wlan0|192.168.1.20", wifiValidated),
                "active lost with fallback must notify");
        assertTrue(tracker.isActiveNetwork(wifiNet), "fallback network becomes active");

        // Losing active network without fallback clears state; subsequent recovery notifies
        assertTrue(tracker.onLost(wifiNet, null, "", RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN),
                "active lost without fallback must notify");
        assertFalse(tracker.isActiveNetwork(wifiNet), "active network cleared");
        assertTrue(tracker.onAvailable(wifiNet, "wlan0|192.168.1.20", wifiValidated),
                "recovery after loss must notify");

        // Startup with unknown capabilities hydrates baseline on first capabilities callback without false trigger
        RemoteNetworkStatistics.NetworkChangeTracker hydrating = new RemoteNetworkStatistics.NetworkChangeTracker();
        assertFalse(hydrating.onAvailable(wifiNet, "wlan0|192.168.1.5",
                RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN),
                "startup with unknown caps does not notify");
        assertFalse(hydrating.onCapabilitiesChanged(wifiNet, null, wifiValidated),
                "first capability hydration on same network does not falsely notify");
        assertTrue(hydrating.onCapabilitiesChanged(wifiNet, null, wifiVpnValidated),
                "subsequent VPN change after hydration notifies");
    }

    private static void testRemoteNetworkStatisticsRuntime() throws Exception {
        RemoteNetworkStatistics state = new RemoteNetworkStatistics();
        state.receiveHost("macos", "1.8.4");
        state.receiveVideoStatus("VideoToolbox", "SCK");
        state.receive(new RemoteNetworkStatistics.Report(statsReport(0, true, 20.0)), 10.0);
        state.receive(new RemoteNetworkStatistics.Report(statsReport(0, true, 100.0)), 11.0);
        assertEquals(40.0, state.snapshot(11.0).rtt, 0.0001, "EWMA RTT");
        for (double invalid : new double[]{-1.0, 2001.0}) {
            state.receive(new RemoteNetworkStatistics.Report(statsReport(0, true, invalid)), 12.0);
        }
        assertEquals(40.0, state.snapshot(13.99).rtt, 0.0001, "valid RTT retained < 3s");
        assertTrue(Double.isNaN(state.snapshot(14.0).rtt), "RTT expires at 3s");
        assertNotNull(state.snapshot(14.0).report, "report still fresh at 14.0");
        assertNull(state.snapshot(15.0).report, "report expires after 3s");
        state.receive(new RemoteNetworkStatistics.Report(statsReport(0, true, 0.0)), 16.0);
        assertEquals(0.0, state.snapshot(16.0).rtt, 0.0, "zero RTT accepted");

        state.frame(1, 100.0, 1920, 1080, 10.0);
        state.frame(1, 100.0, 1920, 1080, 10.1);
        state.frame(2, 200.0, 1920, 1080, 10.2);
        RemoteNetworkStatistics.Snapshot snap = state.snapshot(10.3);
        assertEquals(2, snap.fps, "duplicate frame id ignored");
        assertEquals(150.0, snap.latency, 0.0001, "average frame latency");
        assertEquals("1920 × 1080", snap.resolution(), "resolution");
        assertEquals("macOS / 1.8.4", snap.host, "host label");
        assertEquals(1, state.snapshot(11.0).fps, "sliding window prune");
        assertEquals(0, state.snapshot(11.3).fps, "idle video expires");
        assertTrue(Double.isNaN(state.snapshot(11.3).latency), "idle latency NaN");

        assertEquals("8.0 Mbps", RemoteNetworkStatistics.bitrate(8_000_000), "Mbps format");
        assertEquals("64 Kbps", RemoteNetworkStatistics.bitrate(64_000), "Kbps format");
        assertEquals("500 bps", RemoteNetworkStatistics.bitrate(500), "bps format");
        assertEquals("—", RemoteNetworkStatistics.bitrate(-1), "negative bitrate");
        assertEquals("2.5%", RemoteNetworkStatistics.loss(0.025), "loss format");
        assertEquals("<1 ms", RemoteNetworkStatistics.latency(0.4), "sub-ms latency");
        assertEquals("18 ms", RemoteNetworkStatistics.latency(18.2), "ms latency");
    }

    // -------------------------------------------------------------------------
    // 4. RecentConnectionPresence
    // -------------------------------------------------------------------------

    private static JSONArray presenceRecords(String... ids) throws Exception {
        JSONArray result = new JSONArray();
        for (String id : ids) {
            result.put(new JSONObject().put("id", id));
        }
        return result;
    }

    private static JSONObject presenceDevice(String id, boolean online) throws Exception {
        return new JSONObject().put("id", id).put("online", online);
    }

    private static JSONObject presenceSnapshot(JSONObject... devices) throws Exception {
        JSONArray values = new JSONArray();
        for (JSONObject device : devices) values.put(device);
        return new JSONObject().put("type", "presence").put("devices", values);
    }

    private static JSONObject presenceUpdate(String id, boolean online) throws Exception {
        return presenceDevice(id, online).put("type", "presence_update");
    }

    private static void testRecentConnectionPresence() throws Exception {
        RecentConnectionPresence presence = new RecentConnectionPresence();
        JSONArray history = presenceRecords("111111111", "222222222", "333333333");
        presence.watch(history, 0);
        presence.setConnected(true, 0);
        presence.receive(presenceUpdate("111111111", true), 1);
        assertFalse(presence.isOnline("111111111", 1), "update ignored before snapshot");
        presence.receive(presenceSnapshot(
                presenceDevice("222222222", true),
                presenceDevice("333333333", true),
                presenceDevice("999999999", true)), 2);
        assertFalse(presence.isOnline("999999999", 2), "unwatched id ignored");
        assertTrue(presence.isOnline("222222222", 2), "watched id online");
        JSONArray ordered = presence.ordered(history, 2);
        assertEquals("222222222", ordered.getJSONObject(0).getString("id"), "online first stable");
        assertEquals("333333333", ordered.getJSONObject(1).getString("id"), "online second stable");
        assertEquals("111111111", ordered.getJSONObject(2).getString("id"), "offline last");
        presence.receive(presenceUpdate("222222222", false), 3);
        assertFalse(presence.isOnline("222222222", 3), "update marks offline");
        assertEquals("333333333", presence.ordered(history, 3).getJSONObject(0).getString("id"), "resort after offline");
        presence.receive(presenceSnapshot(presenceDevice("111111111", true)), 4);
        assertFalse(presence.isOnline("333333333", 4), "snapshot replaces missing devices");

        // Refresh, expiry, reconnect & malformed inputs
        RecentConnectionPresence p2 = new RecentConnectionPresence();
        List<JSONArray> requests = new ArrayList<>();
        p2.sender = requests::add;
        p2.watch(presenceRecords("111111111", "111111111", "192.168.1.5:9090"), 0);
        assertTrue(requests.isEmpty(), "offline watch sends no request");
        p2.setConnected(true, 0);
        assertEquals(1, requests.size(), "connect sends initial refresh");
        assertEquals(1, requests.get(0).length(), "deduplicates ids and ignores direct host:port");
        p2.receive(presenceSnapshot(presenceDevice("111111111", true)), 0);
        p2.maintain(29_999);
        assertEquals(1, requests.size(), "no refresh before 30s");
        p2.maintain(30_000);
        assertEquals(2, requests.size(), "refresh at 30s");
        assertTrue(p2.isOnline("111111111", 59_999), "online < 60s");
        p2.maintain(60_000);
        assertEquals(3, requests.size(), "refresh at 60s");
        assertFalse(p2.isOnline("111111111", 60_000), "expired at 60s");
        p2.receive(presenceUpdate("111111111", true), 60_001);
        assertTrue(p2.isOnline("111111111", 60_001), "update restores online after expiry");
        p2.setConnected(false, 60_002);
        p2.receive(presenceSnapshot(presenceDevice("111111111", true)), 60_003);
        p2.maintain(120_000);
        assertEquals(3, requests.size(), "disconnected maintain sends nothing");
        assertFalse(p2.isOnline("111111111", 120_000), "disconnected always offline");
        p2.setConnected(true, 120_001);
        assertEquals(4, requests.size(), "reconnect sends refresh");
        p2.receive(presenceUpdate("111111111", true), 120_002);
        assertFalse(p2.isOnline("111111111", 120_002), "reconnect requires fresh snapshot");
        p2.receive(presenceSnapshot(new JSONObject().put("id", "111111111").put("online", "true")), 120_003);
        assertFalse(p2.isOnline("111111111", 120_003), "string 'true' rejected");
        p2.receive(presenceSnapshot(presenceDevice("111111111", true)), 120_004);
        assertTrue(p2.isOnline("111111111", 120_004), "fresh boolean snapshot restores online");
    }

    // -------------------------------------------------------------------------
    // 5. RemoteViewport
    // -------------------------------------------------------------------------

    private static void testRemoteViewportGeometry() {
        RemoteViewport vp = new RemoteViewport();
        vp.fit(1080, 1920, 1920, 1080);
        assertEquals(1080, vp.baseWidth(), "portrait fit width");
        assertEquals(607, vp.baseHeight(), "portrait fit height");
        assertEquals(656.0, vp.top(), EPSILON, "portrait top");
        assertFalse(vp.contains(540, 200), "letterbox excluded");
        assertTrue(vp.contains(0, 656), "top-left edge included");
        assertFalse(vp.contains(1080, 1263), "bottom-right exclusive");
        assertEquals(0.5, vp.normalizedX(540), EPSILON, "normX center");
        assertEquals(0.5, vp.normalizedY(959.5f), EPSILON, "normY center");

        // Off-center zoom preserves point under focus
        vp = new RemoteViewport();
        vp.fit(1000, 600, 1000, 600);
        vp.zoomBy(2, 750, 350);
        assertEquals(2.0, vp.scale(), EPSILON, "zoom 2x");
        assertEquals(-250.0, vp.offsetX(), EPSILON, "zoom offsetX");
        assertEquals(-50.0, vp.offsetY(), EPSILON, "zoom offsetY");
        assertEquals(0.75, vp.normalizedX(750), EPSILON, "focus X invariant");
        assertEquals(350.0 / 600.0, vp.normalizedY(350), EPSILON, "focus Y invariant");
        vp.zoomBy(0.5f, 750, 350);
        assertEquals(1.0, vp.scale(), EPSILON, "zoom back to 1");
        assertEquals(0.0, vp.offsetX(), EPSILON, "reset offsetX");
        assertEquals(0.0, vp.offsetY(), EPSILON, "reset offsetY");

        // Pan clamping & fixed pointer pan
        vp = new RemoteViewport();
        vp.fit(1000, 800, 1600, 900);
        vp.zoomBy(2, 500, 400);
        vp.panBy(10000, -10000);
        assertEquals(500.0, vp.offsetX(), EPSILON, "max pan X");
        assertEquals(-281.0, vp.offsetY(), EPSILON, "min pan Y");
        vp.panBy(-20000, 20000);
        assertEquals(-500.0, vp.offsetX(), EPSILON, "min pan X");
        assertEquals(281.0, vp.offsetY(), EPSILON, "max pan Y");

        // Scale clamping & invalid inputs
        vp = new RemoteViewport();
        vp.fit(1000, 600, 1000, 600);
        vp.zoomBy(100, 500, 300);
        assertEquals(10.0, vp.scale(), EPSILON, "max scale 10x");
        vp.zoomBy(0.10005f, 500, 300);
        vp.finishGesture();
        assertEquals(1.0, vp.scale(), EPSILON, "near-1 finish resets");
        assertFalse(vp.isZoomed(), "not zoomed after reset");
        vp.zoomBy(Float.NaN, 500, 300);
        vp.zoomBy(Float.POSITIVE_INFINITY, 500, 300);
        vp.zoomBy(-1, 500, 300);
        assertEquals(1.0, vp.scale(), EPSILON, "invalid zoom ignored");

        // Fixed picture blocks pointer auto-pan
        vp.zoomBy(2, 500, 300);
        assertTrue(vp.panForAbsolutePointer(990, 590, 18), "zoomed edge pan");
        assertEquals(-8.0, vp.offsetX(), EPSILON, "edge pan X");
        vp.setFixedPicture(true);
        assertFalse(vp.panForAbsolutePointer(990, 590, 18), "fixedPicture blocks edge pan");
    }

    // -------------------------------------------------------------------------
    // 6. TwoFingerScroll & TwoFingerGesture
    // -------------------------------------------------------------------------

    private static void testTwoFingerScrollAndGesture() {
        TwoFingerGesture gesture = new TwoFingerGesture(14, 18);
        gesture.begin(2, 0, 0, 100, 0);
        assertEquals(TwoFingerGesture.Mode.UNDECIDED, gesture.update(0, 8, 100, 8), "below slop undecided");
        assertEquals(TwoFingerGesture.Mode.SCROLL, gesture.update(0, 15, 100, 15), "co-travel locks scroll");
        assertEquals(TwoFingerGesture.Mode.SCROLL, gesture.update(-30, 15, 130, 15), "scroll stays locked");

        gesture.begin(2, 0, 0, 100, 0);
        assertEquals(TwoFingerGesture.Mode.UNDECIDED, gesture.update(-5, 0, 105, 0), "small spread undecided");
        assertEquals(TwoFingerGesture.Mode.PINCH, gesture.update(-10, 0, 110, 0), "opposing locks pinch");
        assertEquals(TwoFingerGesture.Mode.PINCH, gesture.update(-10, 80, 110, 80), "pinch stays locked");

        gesture.begin(3, 20, 50, 80, 50);
        assertEquals(TwoFingerGesture.Mode.PAN, gesture.update(20, 50, 160, 70), "3-finger PAN");

        // Whole notches + remainder
        TwoFingerScroll scroll = new TwoFingerScroll(16);
        scroll.add(0, 10);
        assertEquals(0, scroll.takeHorizontal(), "no H");
        assertEquals(0, scroll.takeVertical(), "no V yet");
        scroll.add(0, 28); // 38 -> 2 notches, rem 6
        assertEquals(0, scroll.takeHorizontal(), "still no H");
        assertEquals(2, scroll.takeVertical(), "2 V notches");
        scroll.add(0, 10); // 16 -> 1 notch
        assertEquals(1, scroll.takeVertical(), "remainder completes notch");

        // Deliberate turn switches axis cleanly without leaking old noise
        scroll.reset();
        scroll.add(0, 27);
        assertEquals(1, scroll.takeVertical(), "initial V notch");
        for (int i = 0; i < 3; i++) {
            scroll.add(4, 2);
            assertEquals(0, scroll.takeHorizontal(), "turn not yet locked");
            assertEquals(0, scroll.takeVertical(), "old axis suppressed during turn");
        }
        scroll.add(4, 2);
        assertEquals(1, scroll.takeHorizontal(), "turn commits to H axis");

        // Inertial fling & stale/stop guard
        scroll.reset();
        scroll.add(0, 16, 100);
        scroll.add(0, 20, 110);
        scroll.add(0, 20, 120);
        assertTrue(scroll.takeVertical() >= 3, "timed drag emits steps");
        assertTrue(scroll.beginFling(130), "fast swipe begins fling");
        assertTrue(scroll.isFlinging(), "isFlinging true");
        int flingSteps = 0;
        long now = 130;
        for (int i = 0; i < 40 && scroll.isFlinging(); i++) {
            now += 16;
            scroll.stepFling(now);
            flingSteps += scroll.takeVertical();
        }
        assertTrue(flingSteps > 0, "fling emits inertial scroll steps");
        assertFalse(scroll.isFlinging(), "fling decays to stop within budget");

        // Stale velocity must not fling
        scroll.reset();
        scroll.add(0, 20, 100);
        scroll.add(0, 20, 110);
        scroll.add(0, 20, 120);
        assertFalse(scroll.beginFling(250), "stale lift (>75ms) must not fling");
    }

    // -------------------------------------------------------------------------
    // 7. AppUpdateChecker (dedup, stale cancel, dated manifest chaining)
    // -------------------------------------------------------------------------

    private static void testAppUpdateCheckerStateMachine() {
        String sha = "a6a268f3d8e06982f55a20db81dea4e6cec5ee490bce9014082b8d1af0359abf";
        byte[] datedManifest = androidManifest("1.8.3-20261226", "v1.8.3-20261226", 32334100, sha);

        int[] cancelled = {0};
        int[] notifications = {0};
        List<Consumer<byte[]>> replies = new ArrayList<>();
        AppUpdateChecker checker = new AppUpdateChecker(
                "1.8.2",
                reply -> {
                    replies.add(reply);
                    return () -> cancelled[0]++;
                },
                (current, data) -> {
                    try {
                        String artifact = new JSONObject(new String(data, StandardCharsets.UTF_8))
                                .getJSONObject("downloads")
                                .getJSONObject("android-arm64")
                                .optString("version");
                        if (artifact.startsWith("1.8.3")) return "1.8.3";
                        return "";
                    } catch (JSONException e) {
                        return null;
                    }
                },
                () -> notifications[0]++);

        // Disabled checkNow is no-op
        checker.checkNow();
        assertTrue(replies.isEmpty(), "disabled checkNow ignored");

        // Enabling starts one request; duplicate calls deduplicate
        checker.setEnabled(true);
        checker.checkNow();
        checker.setEnabled(true);
        assertEquals(1, replies.size(), "concurrent triggers deduplicated");
        assertEquals(AppUpdateChecker.Status.CHECKING, checker.status, "checking status");

        // Dated manifest resolves AVAILABLE + non-null AppUpdatePackage
        replies.get(0).accept(datedManifest);
        assertEquals(AppUpdateChecker.Status.AVAILABLE, checker.status, "available status");
        assertTrue(checker.updateAvailable(), "updateAvailable true");
        assertEquals("1.8.3", checker.availableVersion, "availableVersion 1.8.3");
        assertNotNull(checker.updatePackage, "dated updatePackage resolved");
        assertEquals("1.8.3", checker.updatePackage.version(), "package version");

        // Failed refresh preserves existing available badge
        checker.checkNow();
        assertEquals(2, replies.size(), "manual re-check issued");
        replies.get(1).accept(null);
        assertEquals(AppUpdateChecker.Status.FAILED, checker.status, "failed status");
        assertTrue(checker.updateAvailable(), "badge retained after network failure");

        // Disabling cancels in-flight request and ignores stale reply
        checker.checkNow();
        assertEquals(3, replies.size(), "3rd check issued");
        checker.setEnabled(false);
        assertEquals(1, cancelled[0], "in-flight request cancelled");
        replies.get(2).accept("{}".getBytes(StandardCharsets.UTF_8));
        assertTrue(checker.updateAvailable(), "stale reply ignored while disabled");

        // Re-enabling starts fresh check and transitions to UP_TO_DATE
        checker.setEnabled(true);
        assertEquals(4, replies.size(), "re-enable starts fresh check");
        replies.get(3).accept("{\"downloads\":{\"android-arm64\":{\"version\":\"1.8.2\"}}}"
                .getBytes(StandardCharsets.UTF_8));
        assertEquals(AppUpdateChecker.Status.UP_TO_DATE, checker.status, "up-to-date status");
        assertFalse(checker.updateAvailable(), "badge cleared when up-to-date");
        assertNull(checker.updatePackage, "updatePackage cleared when up-to-date");
        assertTrue(notifications[0] > 0, "observer notified");
    }

    // -------------------------------------------------------------------------
    // 8. RemoteVideoSettings (1A: 4 presets, BALANCED=CLARITY, DATA_SAVER migration)
    // -------------------------------------------------------------------------

    private static final class InMemorySharedPreferences implements SharedPreferences {
        private final Map<String, Object> store = new HashMap<>();

        @Override public Map<String, ?> getAll() { return new HashMap<>(store); }
        @Override public String getString(String key, String defValue) {
            Object v = store.get(key); return v instanceof String s ? s : defValue;
        }
        @Override @SuppressWarnings("unchecked")
        public Set<String> getStringSet(String key, Set<String> defValues) {
            Object v = store.get(key); return v instanceof Set<?> s ? new HashSet<>((Set<String>) s) : defValues;
        }
        @Override public int getInt(String key, int defValue) {
            Object v = store.get(key); return v instanceof Integer i ? i : defValue;
        }
        @Override public long getLong(String key, long defValue) {
            Object v = store.get(key); return v instanceof Long l ? l : defValue;
        }
        @Override public float getFloat(String key, float defValue) {
            Object v = store.get(key); return v instanceof Float f ? f : defValue;
        }
        @Override public boolean getBoolean(String key, boolean defValue) {
            Object v = store.get(key); return v instanceof Boolean b ? b : defValue;
        }
        @Override public boolean contains(String key) { return store.containsKey(key); }

        @Override public Editor edit() {
            return new Editor() {
                private final Map<String, Object> staged = new HashMap<>();
                private final Set<String> removals = new HashSet<>();
                private boolean clearAll;

                @Override public Editor putString(String k, String v) { staged.put(k, v); removals.remove(k); return this; }
                @Override public Editor putStringSet(String k, Set<String> v) { staged.put(k, v == null ? null : new HashSet<>(v)); removals.remove(k); return this; }
                @Override public Editor putInt(String k, int v) { staged.put(k, v); removals.remove(k); return this; }
                @Override public Editor putLong(String k, long v) { staged.put(k, v); removals.remove(k); return this; }
                @Override public Editor putFloat(String k, float v) { staged.put(k, v); removals.remove(k); return this; }
                @Override public Editor putBoolean(String k, boolean v) { staged.put(k, v); removals.remove(k); return this; }
                @Override public Editor remove(String k) { removals.add(k); staged.remove(k); return this; }
                @Override public Editor clear() { clearAll = true; staged.clear(); removals.clear(); return this; }
                @Override public boolean commit() { apply(); return true; }
                @Override public void apply() {
                    if (clearAll) store.clear();
                    for (String k : removals) store.remove(k);
                    for (Map.Entry<String, Object> e : staged.entrySet()) {
                        if (e.getValue() == null) store.remove(e.getKey());
                        else store.put(e.getKey(), e.getValue());
                    }
                }
            };
        }
    }

    private static void testRemoteVideoSettingsMigrationAndPresets() {
        // Exactly 4 clear presets remain; DATA_SAVER is removed and BALANCED uses PREFERENCE_CLARITY(1).
        RemoteVideoSettings.Preset[] presets = RemoteVideoSettings.Preset.values();
        assertEquals(4, presets.length, "exactly 4 video presets remain");
        for (RemoteVideoSettings.Preset p : presets) {
            assertFalse("DATA_SAVER".equals(p.name()), "DATA_SAVER preset must be removed");
        }
        RemoteVideoSettings.Values balanced = RemoteVideoSettings.valuesForPreset(
                RemoteVideoSettings.Preset.BALANCED, 1, true, true);
        assertEquals(1, balanced.quality, "BALANCED quality");
        assertEquals(60, balanced.frameRate, "BALANCED frameRate");
        assertEquals(RemoteVideoSettings.PREFERENCE_CLARITY, balanced.preference,
                "BALANCED must use PREFERENCE_CLARITY(1)");
        assertEquals(RemoteVideoSettings.PREFERENCE_CLARITY,
                RemoteVideoSettings.valuesForPreset(RemoteVideoSettings.Preset.BALANCED).preference,
                "default BALANCED must use PREFERENCE_CLARITY(1)");

        // Legacy DATA_SAVER polluted SharedPreferences auto-heals back to clarity defaults once.
        InMemorySharedPreferences polluted = new InMemorySharedPreferences();
        polluted.edit()
                .putInt(RemoteVideoSettings.VIDEO_PREFERENCE, RemoteVideoSettings.PREFERENCE_SMOOTHNESS)
                .putInt(RemoteVideoSettings.DEFAULT_QUALITY, 0)
                .putInt(RemoteVideoSettings.DEFAULT_FRAME_RATE, 30)
                .apply();
        RemoteVideoSettings healed = new RemoteVideoSettings(polluted, 1920);
        assertTrue(polluted.getBoolean(RemoteVideoSettings.DATA_SAVER_MIGRATED_KEY, false),
                "migration marker persisted");
        assertFalse(polluted.contains(RemoteVideoSettings.DEFAULT_QUALITY),
                "polluted quality=0 cleared to screen recommendation");
        assertEquals(60, polluted.getInt(RemoteVideoSettings.DEFAULT_FRAME_RATE, -1),
                "polluted 30fps restored to 60fps");
        assertEquals(RemoteVideoSettings.PREFERENCE_CLARITY,
                polluted.getInt(RemoteVideoSettings.VIDEO_PREFERENCE, -1),
                "polluted smoothness preference restored to clarity");
        assertEquals(1, healed.selection.quality, "healed selection quality");
        assertEquals(60, healed.selection.frameRate, "healed selection frameRate");
        assertEquals(RemoteVideoSettings.PREFERENCE_CLARITY, healed.selection.preference,
                "healed selection preference");
        assertEquals(RemoteVideoSettings.Preset.BALANCED, healed.activePreset(),
                "healed selection matches BALANCED preset");

        // Migration runs only once: subsequent intentional manual choice of (0, 30, 0) is preserved.
        polluted.edit()
                .putInt(RemoteVideoSettings.VIDEO_PREFERENCE, RemoteVideoSettings.PREFERENCE_SMOOTHNESS)
                .putInt(RemoteVideoSettings.DEFAULT_QUALITY, 0)
                .putInt(RemoteVideoSettings.DEFAULT_FRAME_RATE, 30)
                .apply();
        RemoteVideoSettings manualAfterMigration = new RemoteVideoSettings(polluted, 1920);
        assertEquals(0, manualAfterMigration.selection.quality, "manual quality preserved post-migration");
        assertEquals(30, manualAfterMigration.selection.frameRate, "manual fps preserved post-migration");
        assertEquals(RemoteVideoSettings.PREFERENCE_SMOOTHNESS, manualAfterMigration.selection.preference,
                "manual smoothness preserved post-migration");

        // Unpolluted ESPORTS user profile is left untouched while recording migration marker.
        InMemorySharedPreferences esportsPrefs = new InMemorySharedPreferences();
        esportsPrefs.edit()
                .putInt(RemoteVideoSettings.VIDEO_PREFERENCE, RemoteVideoSettings.PREFERENCE_SMOOTHNESS)
                .putInt(RemoteVideoSettings.DEFAULT_QUALITY, 3)
                .putInt(RemoteVideoSettings.DEFAULT_FRAME_RATE, 120)
                .apply();
        RemoteVideoSettings esports = new RemoteVideoSettings(esportsPrefs, 1920);
        assertTrue(esportsPrefs.getBoolean(RemoteVideoSettings.DATA_SAVER_MIGRATED_KEY, false),
                "esports migration marker persisted");
        assertEquals(3, esports.selection.quality, "esports quality preserved");
        assertEquals(120, esports.selection.frameRate, "esports fps preserved");
        assertEquals(RemoteVideoSettings.PREFERENCE_SMOOTHNESS, esports.selection.preference,
                "esports preference preserved");
    }

    // -------------------------------------------------------------------------
    // 9. RemoteScreenLockState (2A: cross-platform lock status, UAC isolation,
    //    reentrant unlock, foreground offer stash & credential preservation)
    // -------------------------------------------------------------------------

    private static JSONObject screenLockJson(boolean locked, boolean unlockable, boolean passwordSupported,
                                             boolean pinSupported, int defaultMode, long cooldownMs,
                                             long revision, String platform, String reason) throws Exception {
        return new JSONObject()
                .put("locked", locked)
                .put("unlockable", unlockable)
                .put("password_supported", passwordSupported)
                .put("pin_supported", pinSupported)
                .put("default_mode", defaultMode)
                .put("cooldown_remaining_ms", cooldownMs)
                .put("revision", revision)
                .put("platform", platform)
                .put("reason", reason);
    }

    private static void testRemoteScreenLockStateAndUnlockRetry() throws Exception {
        // Legacy fallback before authoritative screen_lock_status arrives.
        RemoteScreenLockState legacy = new RemoteScreenLockState();
        assertTrue(legacy.applyLegacyServiceStage("lock-screen", "windows"), "legacy lock-screen triggers lock");
        assertTrue(legacy.isLocked(), "legacy locked");
        assertTrue(legacy.isLegacyFallback(), "legacy fallback flag");
        assertTrue(legacy.shouldShowBanner(false, false), "legacy lock banner visible");
        assertTrue(legacy.applyLegacyServiceStage("user-desktop", "windows"), "legacy unlock clears lock");
        assertFalse(legacy.isLocked(), "legacy unlocked");

        // Authoritative screen_lock_status isolates Windows UAC (secure-desktop) from real lock screen.
        RemoteScreenLockState state = new RemoteScreenLockState();
        assertTrue(state.applyScreenLockStatus(
                screenLockJson(false, false, true, true, 1, 0L, 1L, "windows", ""), 1000L),
                "initial unlocked status accepted");
        assertTrue(state.isProtocolReceived(), "protocolReceived set");
        assertFalse(state.isLocked(), "not locked initially");
        assertFalse(state.applyLegacyServiceStage("secure-desktop", "windows"),
                "Windows UAC secure-desktop must NOT override authoritative screen_lock_status");
        assertFalse(state.isLocked(), "UAC does not falsely mark locked");
        assertFalse(state.shouldShowBanner(false, false), "UAC does not pop lockBanner");

        // Real Windows lock with unlockable=true.
        assertTrue(state.applyScreenLockStatus(
                screenLockJson(true, true, true, true, 1, 0L, 2L, "windows", ""), 2000L),
                "real lock accepted");
        assertTrue(state.isLocked() && state.isUnlockable(), "locked and unlockable");
        assertEquals("windows", state.platform(), "windows platform");
        assertEquals("一键解锁", state.oneTapButtonLabel(2000L), "primary button label");
        assertTrue(state.canTriggerOneTapUnlock(false, 2000L), "can trigger one-tap unlock");
        assertFalse(state.canTriggerOneTapUnlock(true, 2000L), "viewOnly blocks one-tap unlock");

        // Stale revision rejected.
        assertFalse(state.applyScreenLockStatus(
                screenLockJson(false, false, true, true, 1, 0L, 1L, "windows", ""), 2500L),
                "stale revision ignored");
        assertTrue(state.isLocked(), "still locked after stale packet");

        // Foreground race: pending offer stashed while backgrounded and consumed on resume.
        JSONObject stashedOffer = new JSONObject()
                .put("state", "offer").put("target", "CrossDeck/WindowsUnlock/viewer/abc").put("manual", true);
        state.stashPendingOffer(stashedOffer, 3000L);
        assertTrue(state.hasPendingOffer(5000L), "pending offer retained before TTL");
        JSONObject taken = state.takePendingOffer(5000L);
        assertNotNull(taken, "pending offer consumed");
        assertEquals("CrossDeck/WindowsUnlock/viewer/abc", taken.getString("target"), "offer target preserved");
        assertFalse(state.hasPendingOffer(5001L), "offer cleared after consumption");
        state.stashPendingOffer(stashedOffer, 6000L);
        assertNull(state.takePendingOffer(6000L + RemoteScreenLockState.PENDING_OFFER_TTL_MS),
                "expired pending offer discarded");

        // Manual reentrant unlock + non-credential failure keeps saved credential & allows immediate retry.
        assertTrue(state.beginManualRequest(7000L), "manual unlock request starts");
        assertFalse(state.beginManualRequest(7100L), "duplicate manual click debounced while in-flight");
        assertEquals("解锁中…", state.oneTapButtonLabel(7100L), "in-flight button label");
        assertFalse(state.canTriggerOneTapUnlock(false, 7100L), "button disabled while in-flight");

        // Non-credential failure reasons MUST keep saved credential.
        for (String[] nonCred : new String[][]{
                {"expired", "pin_unlock_timeout"},
                {"expired", "focus_not_logon_ui"},
                {"expired", "pin_unlock_cooldown"},
                {"failed", ""},
                {"rejected", "focus_not_logon_ui"},
        }) {
            assertFalse(RemoteScreenLockState.shouldDeleteSavedCredential(nonCred[0], nonCred[1], true),
                    "saved credential kept on non-credential error: " + nonCred[0] + "/" + nonCred[1]);
        }
        state.onUnlockSubmitted(7500L);
        state.onUnlockFinished("expired", "pin_unlock_timeout", 0L, 9000L);
        assertFalse(state.isRequestInFlight(), "in-flight cleared after timeout");
        assertFalse(state.wasLastCredentialRejected(), "non-credential timeout keeps silent retry eligibility");
        assertTrue(state.isLocked(), "still locked after timeout");
        assertTrue(state.beginManualRequest(9100L), "reentrant retry succeeds after timeout");

        // Real credential rejection deletes saved credential (when fromStore=true) and enters cooldown.
        for (String credReason : new String[]{"", "password_rejected", "pin_rejected", "invalid_credentials", "bad_password"}) {
            assertTrue(RemoteScreenLockState.shouldDeleteSavedCredential("rejected", credReason, true),
                    "saved credential deleted on real rejection: " + credReason);
            assertFalse(RemoteScreenLockState.shouldDeleteSavedCredential("rejected", credReason, false),
                    "non-stored attempt does not trigger store deletion");
        }
        state.onUnlockFinished("rejected", "pin_rejected", 15_000L, 10_000L);
        assertTrue(state.wasLastCredentialRejected(), "credential rejection recorded for current lock cycle");
        assertEquals(15, state.cooldownSeconds(10_000L), "15s cooldown active");
        assertEquals("冷却中 (15s)", state.oneTapButtonLabel(10_000L), "cooldown button label");
        assertFalse(state.canTriggerOneTapUnlock(false, 10_000L), "button disabled during cooldown");
        assertTrue(state.tick(25_000L), "cooldown expiry notifies tick");
        assertEquals(0, state.cooldownSeconds(25_000L), "cooldown expired");
        assertEquals("一键解锁", state.oneTapButtonLabel(25_000L), "button label restored after cooldown");
        assertTrue(state.canTriggerOneTapUnlock(false, 25_000L), "button re-enabled after cooldown");

        // Dismissing hides banner for current revision, unlock hides cleanly, next revision re-shows.
        state.dismissBanner();
        assertFalse(state.shouldShowBanner(false, false), "dismissed hides banner");
        assertTrue(state.applyScreenLockStatus(
                screenLockJson(true, true, true, true, 1, 0L, 3L, "windows", ""), 26_000L),
                "new lock revision accepted");
        assertTrue(state.shouldShowBanner(false, false), "new revision re-shows banner");
        assertFalse(state.wasLastCredentialRejected(), "new revision resets rejection latch");
        state.onUnlockFinished("accepted", "", 0L, 27_000L);
        assertFalse(state.isLocked(), "accepted unlocks state");
        assertFalse(state.shouldShowBanner(false, false), "accepted auto-hides banner");

        // Cross-platform non-unlockable reason text (macOS missing Accessibility & Linux unsupported desktop).
        RemoteScreenLockState macLock = new RemoteScreenLockState();
        assertTrue(macLock.applyScreenLockStatus(
                screenLockJson(true, false, false, false, 0, 0L, 1L, "macos", "no_accessibility"), 1000L),
                "macOS lock accepted");
        assertTrue(macLock.isLocked() && !macLock.isUnlockable(), "macOS locked but not unlockable");
        assertEquals("请在被控端授予辅助功能权限以启用一键解锁", macLock.bannerSubtitle(1000L),
                "macOS no_accessibility reason");

        RemoteScreenLockState linuxLock = new RemoteScreenLockState();
        assertTrue(linuxLock.applyScreenLockStatus(
                screenLockJson(true, false, false, false, 0, 0L, 1L, "linux", "unsupported_desktop"), 1000L),
                "Linux lock accepted");
        assertEquals("当前桌面环境暂不支持自动解锁", linuxLock.bannerSubtitle(1000L),
                "Linux unsupported_desktop reason");
    }

    // -------------------------------------------------------------------------
    // 10. RemotePrivacyScreen (3A: no 5s anxiety banner, silent query calibration
    //     with 3s throttle, explicit failure warnings, reconnect auto-restore)
    // -------------------------------------------------------------------------

    private static JSONObject privacyStatusMsg(int state, boolean supported, boolean overlay,
                                               boolean paused, long revision, String reason,
                                               long localUnlockRevision) throws Exception {
        return new JSONObject()
                .put("type", 10)
                .put("privacy_status", new JSONObject()
                        .put("state", state)
                        .put("supported", supported)
                        .put("input_block_supported", true)
                        .put("overlay_active", overlay)
                        .put("input_blocked", overlay)
                        .put("remote_paused", paused)
                        .put("revision", revision)
                        .put("reason", reason)
                        .put("local_unlock_revision", localUnlockRevision));
    }

    private static void testRemotePrivacyScreenSyncAndReconnectRestore() throws Exception {
        RemotePrivacyScreen privacy = new RemotePrivacyScreen();
        privacy.receive(privacyStatusMsg(3, true, true, false, 1L, "", 0L), 1_000L);
        assertTrue(privacy.enabled(1_000L), "confirmed ON");
        assertEquals("", privacy.sessionWarning(1_000L), "no warning when ON");

        // > 5s and > 30s without heartbeat MUST retain confirmed state and NEVER show anxiety banner.
        assertTrue(privacy.enabled(6_500L), "still ON past 5s without heartbeat");
        assertTrue(privacy.enabled(35_000L), "still ON past 30s without heartbeat");
        assertTrue(privacy.canToggle(35_000L), "toggle stays enabled past 5s");
        assertTrue(privacy.canLock(35_000L), "lock stays enabled past 5s");
        assertEquals("", privacy.sessionWarning(6_500L), "no 5s anxiety warning");
        assertEquals("", privacy.sessionWarning(35_000L), "no 30s anxiety warning");
        assertEquals("", privacy.feedback(35_000L), "no expired feedback");
        assertEquals("隐私屏已开启", privacy.status(35_000L), "status retains confirmed ON");

        // Silent query calibration triggers after 3.5s stale threshold with 3s minimum throttle.
        assertFalse(privacy.needsSync(4_499L), "not stale before 3.5s");
        assertFalse(privacy.consumeQuerySlot(4_499L, false), "no unforced query before 3.5s");
        assertTrue(privacy.needsSync(4_500L), "stale at 3.5s");
        assertTrue(privacy.consumeQuerySlot(4_500L, false), "silent query allowed at 3.5s");
        assertFalse(privacy.consumeQuerySlot(6_000L, false), "throttled within 3s");
        assertFalse(privacy.consumeQuerySlot(6_500L, true), "forced network-change query still respects 3s throttle");
        assertTrue(privacy.consumeQuerySlot(7_500L, true), "forced query allowed once 3s elapsed");

        // Explicit unexpected drop to OFF triggers actionable unprotected warning.
        privacy.receive(privacyStatusMsg(1, true, false, false, 2L, "", 0L), 8_000L);
        assertEquals("当前屏幕未受保护，被控电脑前的人可能看到你的操作。", privacy.sessionWarning(8_000L),
                "unexpected drop to OFF warns unprotected");

        // Re-enable then voluntary disable clears warning cleanly.
        assertTrue(privacy.begin(9_000L, false) > 0, "begin re-enable");
        assertEquals("", privacy.sessionWarning(9_000L), "begin clears prior drop warning");
        privacy.receive(privacyStatusMsg(3, true, true, false, 3L, "", 0L), 9_200L);
        assertTrue(privacy.begin(10_000L, false) > 0, "begin voluntary disable");
        privacy.receive(privacyStatusMsg(4, true, true, false, 4L, "", 0L), 10_100L);
        privacy.receive(privacyStatusMsg(1, true, false, false, 5L, "", 0L), 10_300L);
        assertEquals("", privacy.sessionWarning(10_300L), "voluntary disable produces no warning");

        // Explicit host failed state triggers unprotected warning.
        privacy.receive(privacyStatusMsg(5, true, false, false, 6L, "overlay lost", 0L), 11_000L);
        assertEquals("当前屏幕未受保护，被控电脑前的人可能看到你的操作。", privacy.sessionWarning(11_000L),
                "explicit failed state warns unprotected");

        // Auto-reconnect privacy restore tracker.
        RemotePrivacyScreen.ReconnectRestoreTracker tracker = new RemotePrivacyScreen.ReconnectRestoreTracker();
        tracker.onUserAction(true);
        assertTrue(tracker.isDesiredEnabled(), "desired ON after user enable");
        tracker.onAutoReconnected(false);
        assertTrue(tracker.isRestorePending(), "restore pending after auto-reconnect");

        // First authoritative OFF status (not locally unlocked) triggers silent enable once.
        RemotePrivacyScreen reconnected = new RemotePrivacyScreen();
        reconnected.receive(privacyStatusMsg(1, true, false, false, 1L, "", 0L), 20_000L);
        assertTrue(tracker.observeStatus(reconnected, 20_000L, false),
                "first OFF status after reconnect triggers silent restore");
        assertFalse(tracker.isRestorePending(), "restore pending cleared after single trigger");
        assertFalse(tracker.observeStatus(reconnected, 21_000L, false),
                "must not double-trigger restore");

        // Local unlock clears desiredEnabled and suppresses restore on reconnect.
        reconnected.receive(privacyStatusMsg(3, true, true, false, 2L, "", 0L), 22_000L);
        assertFalse(tracker.observeStatus(reconnected, 22_000L, false), "already ON does not re-send");
        assertTrue(tracker.isDesiredEnabled(), "confirmed ON keeps desiredEnabled");
        reconnected.receive(privacyStatusMsg(1, true, false, false, 3L, "", 1L), 23_000L);
        assertTrue(reconnected.unlockNotice, "local unlock detected");
        assertFalse(tracker.observeStatus(reconnected, 23_000L, false), "local unlock does not restore");
        assertFalse(tracker.isDesiredEnabled(), "local unlock clears desiredEnabled");
        tracker.onAutoReconnected(false);
        assertFalse(tracker.isRestorePending(), "no restore after local unlock");

        // User-initiated disable in-flight MUST NOT be flipped back to desiredEnabled=true
        // by periodic 1Hz ticks or same-revision host heartbeats before state=4/1 arrives.
        RemotePrivacyScreen userDisableScreen = new RemotePrivacyScreen();
        RemotePrivacyScreen.ReconnectRestoreTracker disableTracker =
                new RemotePrivacyScreen.ReconnectRestoreTracker();
        userDisableScreen.receive(privacyStatusMsg(3, true, true, false, 1L, "", 0L), 30_000L);
        assertFalse(disableTracker.observeStatus(userDisableScreen, 30_000L, false),
                "confirmed ON records desiredEnabled");
        assertTrue(disableTracker.isDesiredEnabled(), "desiredEnabled true while ON");
        long disableReqId = userDisableScreen.begin(30_200L, false);
        assertTrue(disableReqId > 0, "user disable begin succeeds");
        assertTrue(userDisableScreen.isDisableRequested(), "disableRequested set in-flight");
        disableTracker.onUserAction(false);
        assertFalse(disableTracker.isDesiredEnabled(), "user disable clears desiredEnabled");
        // Periodic tick before host responds: screen.enabled() is still true, must keep desiredEnabled=false.
        assertFalse(disableTracker.observeStatus(userDisableScreen, 30_500L, false),
                "in-flight disable observeStatus does not restore");
        assertFalse(disableTracker.isDesiredEnabled(),
                "in-flight disable must not flip desiredEnabled back to true");
        // Same-revision heartbeat before state=4/1 arrives.
        userDisableScreen.receive(privacyStatusMsg(3, true, true, false, 1L, "", 0L), 30_800L);
        assertTrue(userDisableScreen.isDisableRequested(), "same-rev heartbeat keeps disableRequested");
        assertFalse(disableTracker.observeStatus(userDisableScreen, 30_800L, false),
                "same-rev heartbeat does not restore");
        assertFalse(disableTracker.isDesiredEnabled(),
                "same-rev heartbeat must not flip desiredEnabled back to true");
        // Host transitions stopping (4) -> off (1).
        userDisableScreen.receive(privacyStatusMsg(4, true, true, false, 2L, "", 0L), 31_000L);
        assertFalse(disableTracker.observeStatus(userDisableScreen, 31_000L, false), "stopping status");
        assertFalse(disableTracker.isDesiredEnabled(), "stopping keeps desiredEnabled false");
        userDisableScreen.receive(privacyStatusMsg(1, true, false, false, 3L, "", 0L), 31_200L);
        assertFalse(userDisableScreen.isDisableRequested(), "off clears disableRequested");
        assertFalse(disableTracker.observeStatus(userDisableScreen, 31_200L, false), "off status");
        assertFalse(disableTracker.isDesiredEnabled(), "off keeps desiredEnabled false");
        disableTracker.onAutoReconnected(false);
        assertFalse(disableTracker.isRestorePending(),
                "auto-reconnect after voluntary disable must not schedule restore");
        RemotePrivacyScreen postDisableReconnected = new RemotePrivacyScreen();
        postDisableReconnected.receive(privacyStatusMsg(1, true, false, false, 1L, "", 0L), 32_000L);
        assertFalse(disableTracker.observeStatus(postDisableReconnected, 32_000L, false),
                "auto-reconnect after voluntary disable must not re-enable privacy screen");

        // Send failure during disable also preserves desiredEnabled=false until a fresh status arrives.
        RemotePrivacyScreen failDisableScreen = new RemotePrivacyScreen();
        RemotePrivacyScreen.ReconnectRestoreTracker failTracker =
                new RemotePrivacyScreen.ReconnectRestoreTracker();
        failDisableScreen.receive(privacyStatusMsg(3, true, true, false, 1L, "", 0L), 40_000L);
        failTracker.observeStatus(failDisableScreen, 40_000L, false);
        long failedDisableId = failDisableScreen.begin(40_100L, false);
        failTracker.onUserAction(false);
        failDisableScreen.failed(failedDisableId);
        assertFalse(failDisableScreen.failure.isEmpty(), "failure message recorded");
        assertFalse(failTracker.observeStatus(failDisableScreen, 40_200L, false),
                "failed disable observeStatus returns false");
        assertFalse(failTracker.isDesiredEnabled(),
                "failed disable must not flip desiredEnabled back to true");
    }

    public static void main(String[] args) throws Exception {
        System.out.println("Running Android pure-JVM unit tests...");
        runTest("org.json minimal parser round-trip & error checks", AndroidPureJvmTests::testOrgJsonRoundTripAndErrors);
        runTest("AppUpdatePackage dated/undated/leap-year/manifest/digest", AndroidPureJvmTests::testAppUpdatePackageDatedAndUndated);
        runTest("RemoteNetworkStatistics P2P/Relay badges, modes & diagnostics", AndroidPureJvmTests::testRemoteNetworkStatisticsModesAndBadges);
        runTest("RemoteNetworkStatistics NetworkChangeTracker capability fingerprint & debounce", AndroidPureJvmTests::testNetworkChangeTrackerCapabilitiesAndDebounce);
        runTest("RemoteNetworkStatistics runtime window & EWMA", AndroidPureJvmTests::testRemoteNetworkStatisticsRuntime);
        runTest("RecentConnectionPresence snapshot, expiry & malformed guard", AndroidPureJvmTests::testRecentConnectionPresence);
        runTest("RemoteViewport geometry, zoom, pan & fixedPicture", AndroidPureJvmTests::testRemoteViewportGeometry);
        runTest("TwoFingerScroll & TwoFingerGesture axis lock, turn & fling", AndroidPureJvmTests::testTwoFingerScrollAndGesture);
        runTest("AppUpdateChecker dedup, cancellation & dated manifest chain", AndroidPureJvmTests::testAppUpdateCheckerStateMachine);
        runTest("RemoteVideoSettings 4-preset BALANCED=CLARITY & DATA_SAVER migration", AndroidPureJvmTests::testRemoteVideoSettingsMigrationAndPresets);
        runTest("RemoteScreenLockState cross-platform status, UAC isolation & unlock retry", AndroidPureJvmTests::testRemoteScreenLockStateAndUnlockRetry);
        runTest("RemotePrivacyScreen silent query sync & auto-reconnect restore", AndroidPureJvmTests::testRemotePrivacyScreenSyncAndReconnectRestore);
        System.out.println("PASS: Android pure-JVM tests (" + passed + " suites)");
    }
}
