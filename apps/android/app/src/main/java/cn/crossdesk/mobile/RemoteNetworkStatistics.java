package cn.crossdesk.mobile;

import java.util.ArrayDeque;
import java.util.Locale;
import java.util.Objects;
import org.json.JSONObject;

/** Monotonic, thread-safe measurements; the UI samples these once a second, as on iOS. */
final class RemoteNetworkStatistics {
    static final class Traffic {
        final long inbound, outbound;
        final double loss;

        Traffic(JSONObject json) {
            inbound = json.optLong("inbound", -1);
            outbound = json.optLong("outbound", -1);
            loss = json.optDouble("loss", Double.NaN);
        }
    }

    static final class Report {
        final Traffic[] traffic = new Traffic[4];
        final int mode;
        final boolean srtp;
        final double rtt;
        final String decoder, localEndpoint, remoteEndpoint, relayProtocol;
        final String p2pTransport, localCandidateType, remoteCandidateType;
        final String connectionModeKey;
        final boolean isDirect;
        final String localNatType, remoteNatType, localNatFilter, tcpNatType;
        final int localNatStep, remoteNatStep;
        final String punchStrategy, punchStage;
        final int punchEpoch;
        final long punchElapsedMs;
        final boolean punchFirewallBlocked;
        final String portMappingProtocol, portMappingEndpoint;
        final boolean portMappingInjected;
        final int portMappingRenewCount;
        final int routeDegradeCount;
        final String routeDegradeReason;
        final int routePreference;
        final int multiEgressIpCount;
        final boolean captivePortalDetected;
        final int pathMtu;
        final int roamRebindCount;

        Report(JSONObject json) {
            String[] keys = {"video", "audio", "data", "total"};
            for (int i = 0; i < keys.length; i++) {
                JSONObject item = json.optJSONObject(keys[i]);
                traffic[i] = item == null ? null : new Traffic(item);
            }
            mode = json.optInt("mode", 2);
            srtp = json.optBoolean("srtp");
            rtt = json.optDouble("rtt", Double.NaN);
            decoder = json.optString("decoder", "");
            relayProtocol = json.optString("relayProtocol", "");
            p2pTransport = json.optString("p2pTransport", "");
            localEndpoint = json.optString("localEndpoint", "");
            remoteEndpoint = json.optString("remoteEndpoint", "");
            localCandidateType = json.optString("localCandidateType", "");
            remoteCandidateType = json.optString("remoteCandidateType", "");
            connectionModeKey = json.optString("connectionModeKey", "");
            isDirect = json.has("isDirect")
                    ? json.optBoolean("isDirect", false)
                    : (connectionModeKey.isEmpty() || "unknown".equals(connectionModeKey)
                            ? mode == 0 : isDirectModeKey(connectionModeKey));

            localNatType = json.optString("localNatType", "");
            remoteNatType = json.optString("remoteNatType", "");
            localNatStep = json.optInt("localNatStep", 0);
            remoteNatStep = json.optInt("remoteNatStep", 0);
            localNatFilter = json.optString("localNatFilter", "");
            tcpNatType = json.optString("tcpNatType", "");

            punchStrategy = json.optString("punchStrategy", "");
            punchStage = json.optString("punchStage", "");
            punchEpoch = json.optInt("punchEpoch", 0);
            punchElapsedMs = json.optLong("punchElapsedMs", 0L);
            punchFirewallBlocked = json.optBoolean("punchFirewallBlocked", false);

            portMappingProtocol = json.optString("portMappingProtocol", "");
            portMappingEndpoint = json.optString("portMappingEndpoint", "");
            portMappingInjected = json.optBoolean("portMappingInjected", false);
            portMappingRenewCount = json.optInt("portMappingRenewCount", 0);

            routeDegradeCount = json.optInt("routeDegradeCount", 0);
            routeDegradeReason = json.optString("routeDegradeReason", "");
            routePreference = json.optInt("routePreference", 0);
            multiEgressIpCount = json.optInt("multiEgressIpCount", 0);
            captivePortalDetected = json.optBoolean("captivePortalDetected", false);
            pathMtu = json.optInt("pathMtu", 0);
            roamRebindCount = json.optInt("roamRebindCount", 0);
        }

        boolean isDirectConnection() {
            return isDirect;
        }

        boolean isRelayConnection() {
            if (!connectionModeKey.isEmpty() && !"unknown".equals(connectionModeKey)) {
                return switch (connectionModeKey) {
                    case "relay_udp", "relay_tcp", "relay_tls", "relay_peer", "relay_unknown", "relay" -> true;
                    default -> false;
                };
            }
            return mode == 1;
        }

        boolean isAutoOptimizingRelay(boolean forceRelay) {
            return !forceRelay && isRelayConnection();
        }

        String modeDisplayLabel(boolean forceRelay) {
            String label = modeLabel();
            if (isAutoOptimizingRelay(forceRelay)) {
                return label + " · " + L10n.tr("自动优化直连中");
            }
            return label;
        }

        String transportBadge() {
            if (isDirectConnection()) return "P2P";
            if (isRelayConnection()) return "Relay";
            return "";
        }

        String shortModeTag() {
            if (!connectionModeKey.isEmpty()) {
                String tag = switch (connectionModeKey) {
                    case "lan_direct", "virtual_lan_direct" -> "LAN";
                    case "ipv6_direct", "ipv6_direct_tcp" -> "IPv6";
                    case "public_direct", "public_direct_ip", "public_direct_tcp" -> "P2P";
                    case "relay_udp", "relay_tcp", "relay_tls", "relay_peer", "relay_unknown", "relay" -> "Relay";
                    default -> "";
                };
                if (!tag.isEmpty()) return tag;
            }
            if (mode == 0) return "P2P";
            if (mode == 1) return "Relay";
            return "";
        }

        String modeLabel() {
            if (!connectionModeKey.isEmpty()) {
                String labeled = switch (connectionModeKey) {
                    case "lan_direct" -> L10n.tr("LAN 直连");
                    case "virtual_lan_direct" -> L10n.tr("虚拟内网直连");
                    case "ipv6_direct" -> L10n.tr("IPv6 直连");
                    case "ipv6_direct_tcp" -> L10n.tr("IPv6 直连 (TCP)");
                    case "public_direct" -> L10n.tr("公网直连");
                    case "public_direct_ip" -> L10n.tr("公网直连 (IP)");
                    case "public_direct_tcp" -> L10n.tr("公网直连 (TCP)");
                    case "relay_udp" -> L10n.tr("UDP 中继");
                    case "relay_tcp" -> L10n.tr("TCP 中继");
                    case "relay_tls" -> L10n.tr("TLS 中继");
                    case "relay_peer" -> L10n.tr("中继 (对端)");
                    case "relay_unknown", "relay" -> L10n.tr("中继");
                    default -> "";
                };
                if (!labeled.isEmpty()) return labeled;
            }
            if (mode == 0) return L10n.tr("P2P 直连");
            if (mode == 1) {
                return L10n.tr("TURN 中继") + (relayProtocol.isEmpty() ? "" : " (" + relayProtocol + ")");
            }
            if ("unknown".equals(connectionModeKey)) return L10n.tr("未知");
            return "—";
        }

        String natSummary() {
            String local = formatNatEndpoint(localNatType, localNatStep);
            String filterBadge = formatNatFilterBadge(localNatFilter);
            if (!local.isEmpty() && !filterBadge.isEmpty()) local += filterBadge;
            String remote = formatNatEndpoint(remoteNatType, remoteNatStep);
            if (local.isEmpty() && remote.isEmpty()) return "";
            String out = (local.isEmpty() ? "?" : local) + " ↔ " + (remote.isEmpty() ? "?" : remote);
            if (!tcpNatType.isEmpty() && !"unknown".equals(tcpNatType)) {
                out += " · TCP:" + formatNatEndpoint(tcpNatType, 0);
            }
            return out;
        }

        String punchSummary() {
            StringBuilder summary = new StringBuilder();
            if ("TCP".equalsIgnoreCase(p2pTransport)) {
                summary.append("[TCP P2P]");
            }
            if (!punchStrategy.isEmpty()) {
                if (summary.length() > 0) summary.append(' ');
                summary.append(punchStrategy);
            }
            if (!punchStage.isEmpty()) {
                if (summary.length() > 0) summary.append(" · ");
                summary.append(punchStage);
            }
            StringBuilder detail = new StringBuilder();
            if (punchEpoch > 0) {
                detail.append('E').append(punchEpoch);
            }
            if (multiEgressIpCount > 1) {
                appendDetail(detail, multiEgressIpCount + "IP");
            }
            if (pathMtu > 1200) {
                appendDetail(detail, "MTU " + pathMtu);
            }
            if (roamRebindCount > 0) {
                appendDetail(detail, "Roam×" + roamRebindCount);
            }
            if (captivePortalDetected) {
                appendDetail(detail, "CaptivePortal");
            }
            if (punchElapsedMs > 0) {
                appendDetail(detail, punchElapsedMs >= 1000
                        ? (punchElapsedMs / 1000) + "s" : punchElapsedMs + "ms");
            }
            if (detail.length() > 0) {
                if (summary.length() > 0) {
                    summary.append(" (").append(detail).append(')');
                } else {
                    summary.append(detail);
                }
            }
            return summary.toString();
        }

        String portMappingSummary() {
            if (portMappingProtocol.isEmpty() && portMappingEndpoint.isEmpty()) return "";
            StringBuilder result = new StringBuilder();
            if (portMappingProtocol.isEmpty()) {
                result.append(portMappingEndpoint);
            } else if (portMappingEndpoint.isEmpty()) {
                result.append(portMappingProtocol);
            } else {
                result.append(portMappingProtocol).append(' ').append(portMappingEndpoint);
            }
            if (portMappingInjected) result.append(" ✓");
            if (portMappingRenewCount > 0) result.append(" (↻").append(portMappingRenewCount).append(')');
            return result.toString();
        }

        String degradeSummary() {
            if (routeDegradeCount <= 0) return "";
            String summary = L10n.format("自动降级 {0} 次", routeDegradeCount);
            if (!routeDegradeReason.isEmpty()) {
                summary += " (" + routeDegradeReason + ")";
            }
            return summary;
        }

        boolean hasP2pDiagnostics() {
            return !natSummary().isEmpty() || !punchSummary().isEmpty() || punchFirewallBlocked
                    || !portMappingSummary().isEmpty() || !degradeSummary().isEmpty();
        }

        private static void appendDetail(StringBuilder builder, String token) {
            if (builder.length() > 0) builder.append(" · ");
            builder.append(token);
        }

        private static boolean isDirectModeKey(String key) {
            return switch (key) {
                case "lan_direct", "virtual_lan_direct", "ipv6_direct", "ipv6_direct_tcp",
                        "public_direct", "public_direct_ip", "public_direct_tcp" -> true;
                default -> false;
            };
        }

        private static String formatNatStep(int step) {
            if (step == 0) return "";
            return "(" + (step > 0 ? "+" : "") + step + ")";
        }

        private static String formatNatEndpoint(String natType, int step) {
            if (natType == null || natType.isEmpty()) return "";
            return switch (natType) {
                case "none" -> "None";
                case "cone" -> "Cone";
                case "linear-symmetric" -> "Linear" + formatNatStep(step);
                case "random-symmetric" -> "Random";
                case "unknown" -> "Unknown";
                default -> step != 0 ? natType + formatNatStep(step) : natType;
            };
        }

        private static String formatNatFilterBadge(String filter) {
            if (filter == null) return "";
            return switch (filter) {
                case "full-cone" -> "(FC)";
                case "restricted" -> "(AR)";
                case "port-restricted" -> "(PR)";
                default -> "";
            };
        }
    }

    static final class Snapshot {
        final Report report;
        final int fps, width, height;
        final double latency, rtt;
        final String remoteEncoder, localDecoder, host, captureMethod;

        Snapshot(Report report, int fps, int width, int height, double latency, double rtt,
                 String remoteEncoder, String localDecoder, String host, String captureMethod) {
            this.report = report;
            this.fps = fps;
            this.width = width;
            this.height = height;
            this.latency = latency;
            this.rtt = rtt;
            this.remoteEncoder = remoteEncoder;
            this.localDecoder = localDecoder;
            this.host = host;
            this.captureMethod = captureMethod;
        }

        String mode() {
            return report == null ? "—" : report.modeLabel();
        }

        boolean isAutoOptimizingRelay(boolean forceRelay) {
            return report != null && report.isAutoOptimizingRelay(forceRelay);
        }

        String modeDisplay(boolean forceRelay) {
            return report == null ? "—" : report.modeDisplayLabel(forceRelay);
        }

        boolean isDirect() {
            return report != null && report.isDirectConnection();
        }

        boolean isRelay() {
            return report != null && report.isRelayConnection();
        }

        String transportBadge() {
            return report == null ? "" : report.transportBadge();
        }

        String shortModeTag() {
            return report == null ? "" : report.shortModeTag();
        }

        String resolution() {
            return width > 0 && height > 0 ? width + " × " + height : "—";
        }
    }

    private static final class Frame {
        final double time, latency;

        Frame(double time, double latency) {
            this.time = time;
            this.latency = latency;
        }
    }

    private Report report;
    private String remoteEncoder = "", host = "—", captureMethod = "";
    private double reportTime, rttTime, averageRtt = Double.NaN;
    private long lastFrameId;
    private int width, height;
    private final ArrayDeque<Frame> frames = new ArrayDeque<>();

    static double now() {
        return System.nanoTime() / 1_000_000_000.0;
    }

    synchronized void receiveHost(String platform, String version) {
        String name = platform.isEmpty() || platform.equals("unknown") ? "—" : RemoteShortcuts.platformName(platform);
        host = name.equals("—") && version.isEmpty() ? "—" : name + " / " + (version.isEmpty() ? "—" : version);
    }

    synchronized void receiveVideoStatus(String encoder, String method) {
        remoteEncoder = encoder;
        captureMethod = method;
    }

    synchronized void receive(Report value, double now) {
        report = value;
        reportTime = now;
        if (!Double.isFinite(value.rtt) || value.rtt < 0 || value.rtt > 2000) return;
        averageRtt = Double.isFinite(averageRtt) && now - rttTime < 3
                ? averageRtt + .25 * (value.rtt - averageRtt) : value.rtt;
        rttTime = now;
    }

    synchronized void frame(long id, double latency, int width, int height, double now) {
        if (id <= lastFrameId || width <= 0 || height <= 0) return;
        lastFrameId = id;
        this.width = width;
        this.height = height;
        // Native code validates clock calibration before adding local decode/render waits.
        // A valid but slow frame must not disappear just because its delay exceeds 5 s.
        prune(now);
        frames.addLast(new Frame(now, Double.isFinite(latency) && latency >= 0 ? latency : Double.NaN));
        while (frames.size() > 240) frames.removeFirst();
    }

    synchronized void resetVideo() {
        frames.clear();
        width = height = 0;
    }

    synchronized Snapshot snapshot(double now) {
        prune(now);
        double total = 0;
        int count = 0;
        for (Frame frame : frames) {
            if (Double.isFinite(frame.latency)) {
                total += frame.latency;
                count++;
            }
        }
        return new Snapshot(now - reportTime < 3 ? report : null, frames.size(), width, height,
                count == 0 ? Double.NaN : total / count, now - rttTime < 3 ? averageRtt : Double.NaN,
                remoteEncoder, report == null ? "" : report.decoder, host, captureMethod);
    }

    private void prune(double now) {
        while (!frames.isEmpty() && now - frames.peekFirst().time >= 1) frames.removeFirst();
    }

    static String bitrate(long value) {
        return value < 0 ? "—"
                : value >= 1_000_000 ? String.format(Locale.ROOT, "%.1f Mbps", value / 1_000_000.0)
                : value >= 1000 ? String.format(Locale.ROOT, "%.0f Kbps", value / 1000.0)
                : value + " bps";
    }

    static String loss(double value) {
        return Double.isFinite(value) && value >= 0 ? String.format(Locale.ROOT, "%.1f%%", value * 100) : "—";
    }

    static String latency(double value) {
        return !Double.isFinite(value) || value < 0 ? "—"
                : value < 1 ? "<1 ms" : String.format(Locale.ROOT, "%.0f ms", value);
    }

    enum StutterCause { NONE, NETWORK, DECODE }

    /**
     * Evaluates 1 Hz statistics snapshots and surfaces a human-readable attribution
     * only after 5 consecutive degraded seconds so transient spikes never nag.
     */
    static final class StutterDetector {
        private static final int TRIGGER_SECONDS = 5;
        private static final double HIGH_RTT_MS = 120.0;
        private static final double HIGH_LOSS_RATE = 0.03;
        private static final double HIGH_DECODE_LATENCY_MS = 100.0;
        private static final double LOW_RTT_FOR_DECODE_MS = 80.0;
        private static final long DEFAULT_COOLDOWN_MS = 60_000L;

        private int networkBadSeconds;
        private int decodeBadSeconds;
        private long suppressedUntilMs;
        private boolean permanentlyDismissed;

        void reset() {
            networkBadSeconds = 0;
            decodeBadSeconds = 0;
            suppressedUntilMs = 0;
            permanentlyDismissed = false;
        }

        void dismiss(long nowMs, boolean permanent) {
            networkBadSeconds = 0;
            decodeBadSeconds = 0;
            if (permanent) permanentlyDismissed = true;
            else suppressedUntilMs = nowMs + DEFAULT_COOLDOWN_MS;
        }

        StutterCause observe(Snapshot snapshot, int targetFps, long nowMs) {
            if (permanentlyDismissed || snapshot == null || nowMs < suppressedUntilMs) {
                return StutterCause.NONE;
            }
            double videoLoss = snapshot.report != null && snapshot.report.traffic[0] != null
                    ? snapshot.report.traffic[0].loss : Double.NaN;
            boolean highRtt = Double.isFinite(snapshot.rtt) && snapshot.rtt > HIGH_RTT_MS;
            boolean highLoss = Double.isFinite(videoLoss) && videoLoss > HIGH_LOSS_RATE;
            boolean networkBad = highRtt || highLoss;

            boolean highDecodeLatency = Double.isFinite(snapshot.latency)
                    && snapshot.latency > HIGH_DECODE_LATENCY_MS
                    && (!Double.isFinite(snapshot.rtt) || snapshot.rtt < LOW_RTT_FOR_DECODE_MS);
            boolean lowFps = targetFps >= 60 && snapshot.fps > 0
                    && snapshot.fps < Math.round(targetFps * 0.6f);
            boolean decodeBad = !networkBad && (highDecodeLatency || lowFps);

            if (networkBad) {
                networkBadSeconds++;
                decodeBadSeconds = 0;
            } else if (decodeBad) {
                decodeBadSeconds++;
                networkBadSeconds = 0;
            } else {
                networkBadSeconds = 0;
                decodeBadSeconds = 0;
            }

            if (networkBadSeconds >= TRIGGER_SECONDS) return StutterCause.NETWORK;
            if (decodeBadSeconds >= TRIGGER_SECONDS) return StutterCause.DECODE;
            return StutterCause.NONE;
        }
    }

    static final int NETWORK_CAPABILITY_UNKNOWN = -1;
    static final int NETWORK_CAPABILITY_WIFI = 1 << 0;
    static final int NETWORK_CAPABILITY_CELLULAR = 1 << 1;
    static final int NETWORK_CAPABILITY_ETHERNET = 1 << 2;
    static final int NETWORK_CAPABILITY_VPN = 1 << 3;
    static final int NETWORK_CAPABILITY_VALIDATED = 1 << 4;

    static int networkCapabilityFingerprint(
            boolean wifi, boolean cellular, boolean ethernet, boolean vpn, boolean validated) {
        int mask = 0;
        if (wifi) mask |= NETWORK_CAPABILITY_WIFI;
        if (cellular) mask |= NETWORK_CAPABILITY_CELLULAR;
        if (ethernet) mask |= NETWORK_CAPABILITY_ETHERNET;
        if (vpn) mask |= NETWORK_CAPABILITY_VPN;
        if (validated) mask |= NETWORK_CAPABILITY_VALIDATED;
        return mask;
    }

    static boolean shouldNotifyCapabilitiesChange(
            boolean networkChanged, int previousFingerprint, int nextFingerprint) {
        if (networkChanged) return true;
        if (nextFingerprint == NETWORK_CAPABILITY_UNKNOWN) return false;
        if (previousFingerprint == NETWORK_CAPABILITY_UNKNOWN) return false;
        return previousFingerprint != nextFingerprint;
    }

    /**
     * Tracks active default network, link signature, and key capability fingerprint
     * (Wi-Fi/Cellular/Ethernet/VPN/Validated) so RSSI or bandwidth fluctuations do not
     * trigger redundant network-change notifications.
     */
    static final class NetworkChangeTracker {
        static final long DEBOUNCE_MS = 1000L;

        private Object activeNetwork;
        private String activeLinkSignature = "";
        private int activeCapabilitiesFingerprint = NETWORK_CAPABILITY_UNKNOWN;
        private boolean initialized;

        boolean isActiveNetwork(Object network) {
            return initialized && network != null && Objects.equals(network, activeNetwork);
        }

        boolean shouldQueryFallbackForLost(Object network) {
            return initialized && network != null
                    && (activeNetwork == null || Objects.equals(network, activeNetwork));
        }

        boolean onAvailable(Object network, String linkSignature, int capabilitiesFingerprint) {
            if (network == null) return false;
            String normalizedSignature = linkSignature == null ? "" : linkSignature;
            if (!initialized) {
                initialized = true;
                activeNetwork = network;
                activeLinkSignature = normalizedSignature;
                activeCapabilitiesFingerprint = capabilitiesFingerprint;
                return false;
            }
            boolean networkChanged = !Objects.equals(network, activeNetwork);
            boolean linkChanged = !normalizedSignature.isEmpty()
                    && !normalizedSignature.equals(activeLinkSignature);
            boolean capabilitiesChanged = shouldNotifyCapabilitiesChange(
                    networkChanged, activeCapabilitiesFingerprint, capabilitiesFingerprint);
            activeNetwork = network;
            if (networkChanged || !normalizedSignature.isEmpty()) {
                activeLinkSignature = normalizedSignature;
            }
            if (networkChanged || capabilitiesFingerprint != NETWORK_CAPABILITY_UNKNOWN) {
                activeCapabilitiesFingerprint = capabilitiesFingerprint;
            }
            return networkChanged || linkChanged || capabilitiesChanged;
        }

        boolean onCapabilitiesChanged(Object network, String fallbackLinkSignature, int capabilitiesFingerprint) {
            if (network == null) return false;
            if (!initialized) {
                initialized = true;
                activeNetwork = network;
                activeLinkSignature = fallbackLinkSignature == null ? "" : fallbackLinkSignature;
                activeCapabilitiesFingerprint = capabilitiesFingerprint;
                return false;
            }
            boolean networkChanged = !Objects.equals(network, activeNetwork);
            boolean capabilitiesChanged = shouldNotifyCapabilitiesChange(
                    networkChanged, activeCapabilitiesFingerprint, capabilitiesFingerprint);
            if (networkChanged) {
                activeNetwork = network;
                activeLinkSignature = fallbackLinkSignature == null ? "" : fallbackLinkSignature;
                activeCapabilitiesFingerprint = capabilitiesFingerprint;
            } else if (capabilitiesFingerprint != NETWORK_CAPABILITY_UNKNOWN) {
                activeCapabilitiesFingerprint = capabilitiesFingerprint;
            }
            return networkChanged || capabilitiesChanged;
        }

        boolean onLinkPropertiesChanged(Object network, String linkSignature, int capabilitiesFingerprint) {
            if (network == null) return false;
            String normalizedSignature = linkSignature == null ? "" : linkSignature;
            if (!initialized) {
                initialized = true;
                activeNetwork = network;
                activeLinkSignature = normalizedSignature;
                activeCapabilitiesFingerprint = capabilitiesFingerprint;
                return false;
            }
            boolean networkChanged = !Objects.equals(network, activeNetwork);
            boolean signatureChanged = !normalizedSignature.equals(activeLinkSignature);
            boolean capabilitiesChanged = shouldNotifyCapabilitiesChange(
                    networkChanged, activeCapabilitiesFingerprint, capabilitiesFingerprint);
            activeNetwork = network;
            if (networkChanged || signatureChanged) {
                activeLinkSignature = normalizedSignature;
            }
            if (networkChanged || capabilitiesFingerprint != NETWORK_CAPABILITY_UNKNOWN) {
                activeCapabilitiesFingerprint = capabilitiesFingerprint;
            }
            return networkChanged || signatureChanged || capabilitiesChanged;
        }

        boolean onLost(Object network, Object fallbackNetwork, String fallbackLinkSignature, int fallbackCapabilities) {
            if (network == null) return false;
            if (!initialized) {
                initialized = true;
                return false;
            }
            if (activeNetwork != null && !Objects.equals(network, activeNetwork)) {
                return false;
            }
            if (fallbackNetwork != null && !Objects.equals(fallbackNetwork, network)) {
                activeNetwork = fallbackNetwork;
                activeLinkSignature = fallbackLinkSignature == null ? "" : fallbackLinkSignature;
                activeCapabilitiesFingerprint = fallbackCapabilities;
            } else {
                activeNetwork = null;
                activeLinkSignature = "";
                activeCapabilitiesFingerprint = NETWORK_CAPABILITY_UNKNOWN;
            }
            return true;
        }
    }
}
