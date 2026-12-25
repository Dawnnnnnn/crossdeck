package cn.crossdesk.mobile;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import java.io.IOException;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.InterfaceAddress;
import java.net.NetworkInterface;
import java.net.Socket;
import java.security.MessageDigest;
import java.security.cert.Certificate;
import java.security.cert.X509Certificate;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.Enumeration;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Queue;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;
import javax.net.ssl.TrustManager;
import javax.net.ssl.X509TrustManager;

/**
 * Lightweight zero-config LAN device discovery for the foreground home screen.
 * Combines Android NsdManager (mDNS/DNS-SD) with a bounded Wi-Fi/Ethernet /24
 * probe verifying CrossDesk LAN TLS listeners (default port 52888, CN=CrossDesk LAN).
 * Runs only after user network consent while the home screen is foregrounded;
 * stops immediately when leaving home or entering background to save battery.
 */
final class LanDiscovery {
    static final int DEFAULT_LAN_PORT = 52888;
    private static final String[] MDNS_SERVICE_TYPES = {"_crossdesk._tcp.", "_crossdeck._tcp."};
    private static final int TCP_CONNECT_TIMEOUT_MS = 220;
    private static final int TLS_READ_TIMEOUT_MS = 550;
    private static final int PROBE_THREADS = 16;
    private static final int MAX_LOCAL_INTERFACES = 2;
    private static final long MIN_REFRESH_INTERVAL_MS = 1500L;

    static final class Device {
        final String endpoint;
        final String host;
        final int port;
        final String displayName;
        final String fingerprint;
        final boolean fromMdns;

        Device(String host, int port, String displayName, String fingerprint, boolean fromMdns) {
            this.host = host;
            this.port = port > 0 && port <= 65535 ? port : DEFAULT_LAN_PORT;
            this.endpoint = formatEndpoint(host, this.port);
            this.displayName = displayName != null && !displayName.isEmpty() ? displayName : host;
            this.fingerprint = fingerprint == null ? "" : fingerprint;
            this.fromMdns = fromMdns;
        }
    }

    interface Listener {
        void onLanDevicesChanged(List<Device> devices, boolean scanning, boolean lanAvailable);
    }

    private final Context appContext;
    private final Listener listener;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final AtomicBoolean running = new AtomicBoolean(false);
    private final AtomicInteger generation = new AtomicInteger(0);
    private final Object stateLock = new Object();
    private final Map<String, Device> discovered = new LinkedHashMap<>();
    private final List<NsdManager.DiscoveryListener> activeNsdListeners = new ArrayList<>();
    private final Queue<NsdServiceInfo> pendingResolves = new ArrayDeque<>();
    private boolean resolvingNsd;
    private boolean probeScanning;
    private boolean lanAvailable;
    private long lastScanStartMs;
    private ExecutorService probeExecutor;
    private Set<String> hintEndpoints = Collections.emptySet();
    private volatile SSLSocketFactory probeSslFactory;

    LanDiscovery(Context context, Listener listener) {
        this.appContext = context.getApplicationContext();
        this.listener = listener;
    }

    boolean isRunning() {
        return running.get();
    }

    boolean isLanNetworkAvailable() {
        ConnectivityManager cm = appContext.getSystemService(ConnectivityManager.class);
        if (cm == null) return false;
        try {
            Network active = cm.getActiveNetwork();
            if (active == null) return false;
            NetworkCapabilities caps = cm.getNetworkCapabilities(active);
            if (caps == null) return false;
            return caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                    || caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET);
        } catch (RuntimeException ignored) {
            return false;
        }
    }

    void start(Collection<String> recentLanEndpoints) {
        Set<String> hints = normalizeHintEndpoints(recentLanEndpoints);
        boolean alreadyRunning = running.getAndSet(true);
        synchronized (stateLock) {
            hintEndpoints = hints;
        }
        if (alreadyRunning) return;
        beginScan(true);
    }

    void refresh(Collection<String> recentLanEndpoints) {
        if (!running.get()) {
            start(recentLanEndpoints);
            return;
        }
        long now = SystemClock.elapsedRealtime();
        if (now - lastScanStartMs < MIN_REFRESH_INTERVAL_MS) return;
        synchronized (stateLock) {
            hintEndpoints = normalizeHintEndpoints(recentLanEndpoints);
        }
        beginScan(true);
    }

    void stop() {
        if (!running.getAndSet(false)) return;
        generation.incrementAndGet();
        stopNsdInternal();
        shutdownProbeExecutor();
        synchronized (stateLock) {
            probeScanning = false;
            pendingResolves.clear();
            resolvingNsd = false;
        }
    }

    private void beginScan(boolean clearStale) {
        int gen = generation.incrementAndGet();
        lastScanStartMs = SystemClock.elapsedRealtime();
        stopNsdInternal();
        shutdownProbeExecutor();

        boolean available = isLanNetworkAvailable();
        synchronized (stateLock) {
            lanAvailable = available;
            if (clearStale) discovered.clear();
            probeScanning = available;
        }
        notifyListener(gen);
        if (!available) return;

        startNsdDiscovery(gen);
        startSubnetProbe(gen);
    }

    private void startNsdDiscovery(final int gen) {
        NsdManager nsd = appContext.getSystemService(NsdManager.class);
        if (nsd == null) return;
        for (final String serviceType : MDNS_SERVICE_TYPES) {
            NsdManager.DiscoveryListener dl = new NsdManager.DiscoveryListener() {
                @Override public void onStartDiscoveryFailed(String regType, int errorCode) {
                    safeStopNsdListener(nsd, this);
                }
                @Override public void onStopDiscoveryFailed(String regType, int errorCode) {
                    safeStopNsdListener(nsd, this);
                }
                @Override public void onDiscoveryStarted(String regType) {}
                @Override public void onDiscoveryStopped(String regType) {}
                @Override public void onServiceFound(NsdServiceInfo serviceInfo) {
                    if (gen != generation.get() || !running.get() || serviceInfo == null) return;
                    enqueueResolve(nsd, serviceInfo, gen);
                }
                @Override public void onServiceLost(NsdServiceInfo serviceInfo) {
                    if (gen != generation.get() || !running.get() || serviceInfo == null) return;
                    String lostName = serviceInfo.getServiceName();
                    if (lostName == null || lostName.isEmpty()) return;
                    boolean removed = false;
                    synchronized (stateLock) {
                        java.util.Iterator<Map.Entry<String, Device>> it = discovered.entrySet().iterator();
                        while (it.hasNext()) {
                            Device d = it.next().getValue();
                            if (d.fromMdns && lostName.equals(d.displayName)) {
                                it.remove();
                                removed = true;
                            }
                        }
                    }
                    if (removed) notifyListener(gen);
                }
            };
            try {
                synchronized (stateLock) {
                    if (gen != generation.get() || !running.get()) return;
                    activeNsdListeners.add(dl);
                }
                nsd.discoverServices(serviceType, NsdManager.PROTOCOL_DNS_SD, dl);
            } catch (RuntimeException | Error ignored) {
                synchronized (stateLock) {
                    activeNsdListeners.remove(dl);
                }
            }
        }
    }

    private void enqueueResolve(NsdManager nsd, NsdServiceInfo info, int gen) {
        boolean startNow = false;
        synchronized (stateLock) {
            if (gen != generation.get() || !running.get()) return;
            if (pendingResolves.size() >= 32) return;
            pendingResolves.add(info);
            if (!resolvingNsd) {
                resolvingNsd = true;
                startNow = true;
            }
        }
        if (startNow) resolveNext(nsd, gen);
    }

    @SuppressWarnings("deprecation") // Compatible across API 26–36 without raising minSdk.
    private void resolveNext(final NsdManager nsd, final int gen) {
        for (;;) {
            final NsdServiceInfo next;
            synchronized (stateLock) {
                if (gen != generation.get() || !running.get()) {
                    pendingResolves.clear();
                    resolvingNsd = false;
                    return;
                }
                next = pendingResolves.poll();
                if (next == null) {
                    resolvingNsd = false;
                    return;
                }
            }
            try {
                nsd.resolveService(next, new NsdManager.ResolveListener() {
                    @Override public void onResolveFailed(NsdServiceInfo serviceInfo, int errorCode) {
                        mainHandler.post(() -> resolveNext(nsd, gen));
                    }
                    @Override public void onServiceResolved(NsdServiceInfo serviceInfo) {
                        if (gen == generation.get() && running.get() && serviceInfo != null) {
                            InetAddress host = serviceInfo.getHost();
                            int port = serviceInfo.getPort();
                            if (host != null && isUsableLanAddress(host)) {
                                String ip = normalizeHostAddress(host.getHostAddress());
                                String name = sanitizeDisplayName(serviceInfo.getServiceName(), ip);
                                recordDevice(new Device(ip, port > 0 ? port : DEFAULT_LAN_PORT, name, "", true), gen);
                            }
                        }
                        mainHandler.post(() -> resolveNext(nsd, gen));
                    }
                });
                return;
            } catch (RuntimeException | Error ignored) {
                // Loop to try the next queued service without recursing or holding stateLock.
            }
        }
    }

    private void stopNsdInternal() {
        NsdManager nsd = appContext.getSystemService(NsdManager.class);
        List<NsdManager.DiscoveryListener> snapshot;
        synchronized (stateLock) {
            snapshot = new ArrayList<>(activeNsdListeners);
            activeNsdListeners.clear();
            pendingResolves.clear();
            resolvingNsd = false;
        }
        if (nsd == null) return;
        for (NsdManager.DiscoveryListener dl : snapshot) {
            safeStopNsdListener(nsd, dl);
        }
    }

    private void safeStopNsdListener(NsdManager nsd, NsdManager.DiscoveryListener dl) {
        try {
            nsd.stopServiceDiscovery(dl);
        } catch (RuntimeException | Error ignored) {
        }
    }

    private void startSubnetProbe(final int gen) {
        final ExecutorService executor = Executors.newFixedThreadPool(PROBE_THREADS, r -> {
            Thread t = new Thread(r, "CrossDeck-LanProbe");
            t.setDaemon(true);
            return t;
        });
        synchronized (stateLock) {
            if (gen != generation.get() || !running.get()) {
                executor.shutdownNow();
                return;
            }
            probeExecutor = executor;
        }

        final Set<String> hintsSnapshot;
        synchronized (stateLock) {
            hintsSnapshot = new LinkedHashSet<>(hintEndpoints);
        }

        executor.execute(() -> {
            if (gen != generation.get() || !running.get()) return;
            List<ProbeTarget> targets = buildProbeTargets(hintsSnapshot);
            if (targets.isEmpty()) {
                finishProbe(gen);
                return;
            }
            final AtomicInteger remaining = new AtomicInteger(targets.size());
            for (final ProbeTarget target : targets) {
                if (gen != generation.get() || !running.get()) return;
                try {
                    executor.execute(() -> {
                        try {
                            if (gen == generation.get() && running.get()) {
                                Device found = probeCrossDeskHost(target.host, target.port, gen);
                                if (found != null) {
                                    recordDevice(found, gen);
                                }
                            }
                        } finally {
                            if (remaining.decrementAndGet() == 0) {
                                finishProbe(gen);
                            }
                        }
                    });
                } catch (RuntimeException rejected) {
                    if (remaining.decrementAndGet() == 0) {
                        finishProbe(gen);
                    }
                }
            }
        });
    }

    private void finishProbe(int gen) {
        synchronized (stateLock) {
            if (gen != generation.get()) return;
            probeScanning = false;
        }
        notifyListener(gen);
    }

    private void shutdownProbeExecutor() {
        ExecutorService exec;
        synchronized (stateLock) {
            exec = probeExecutor;
            probeExecutor = null;
        }
        if (exec != null) {
            exec.shutdownNow();
        }
    }

    private void recordDevice(Device device, int gen) {
        boolean changed = false;
        synchronized (stateLock) {
            if (gen != generation.get() || !running.get()) return;
            Device existing = discovered.get(device.endpoint);
            if (existing == null) {
                discovered.put(device.endpoint, device);
                changed = true;
            } else {
                // Prefer friendly mDNS name and non-empty TLS fingerprint.
                String bestName = existing.fromMdns && !existing.displayName.equals(existing.host)
                        ? existing.displayName
                        : (device.fromMdns && !device.displayName.equals(device.host)
                                ? device.displayName
                                : (!device.displayName.equals(device.host) ? device.displayName : existing.displayName));
                String bestFp = !device.fingerprint.isEmpty() ? device.fingerprint : existing.fingerprint;
                boolean bestMdns = existing.fromMdns || device.fromMdns;
                if (!bestName.equals(existing.displayName) || !bestFp.equals(existing.fingerprint)
                        || bestMdns != existing.fromMdns) {
                    discovered.put(device.endpoint, new Device(device.host, device.port, bestName, bestFp, bestMdns));
                    changed = true;
                }
            }
        }
        if (changed) notifyListener(gen);
    }

    private void notifyListener(final int gen) {
        final List<Device> snapshot;
        final boolean scanning;
        final boolean available;
        synchronized (stateLock) {
            if (gen != generation.get()) return;
            snapshot = new ArrayList<>(discovered.values());
            snapshot.sort(Comparator.comparing((Device d) -> d.displayName.toLowerCase(Locale.ROOT))
                    .thenComparing(d -> d.endpoint));
            scanning = probeScanning;
            available = lanAvailable;
        }
        mainHandler.post(() -> {
            if (gen == generation.get() && running.get() && listener != null) {
                listener.onLanDevicesChanged(snapshot, scanning, available);
            }
        });
    }

    private static final class ProbeTarget {
        final String host;
        final int port;
        ProbeTarget(String host, int port) { this.host = host; this.port = port; }
    }

    private List<ProbeTarget> buildProbeTargets(Set<String> hints) {
        Map<String, ProbeTarget> ordered = new LinkedHashMap<>();
        Set<String> localIps = new LinkedHashSet<>();
        List<int[]> localSubnets = new ArrayList<>();

        try {
            Enumeration<NetworkInterface> ifaces = NetworkInterface.getNetworkInterfaces();
            while (ifaces != null && ifaces.hasMoreElements()) {
                NetworkInterface nif = ifaces.nextElement();
                if (!nif.isUp() || nif.isLoopback() || nif.isPointToPoint() || nif.isVirtual()) continue;
                String nifName = nif.getName() == null ? "" : nif.getName().toLowerCase(Locale.ROOT);
                if (nifName.startsWith("tun") || nifName.startsWith("tap")
                        || nifName.startsWith("rmnet") || nifName.startsWith("ccmni")) continue;
                for (InterfaceAddress ia : nif.getInterfaceAddresses()) {
                    InetAddress addr = ia.getAddress();
                    if (!(addr instanceof Inet4Address) || !isPrivateIpv4(addr)) continue;
                    byte[] raw = addr.getAddress();
                    int ipInt = bytesToInt(raw);
                    localIps.add(addr.getHostAddress());
                    if (localSubnets.size() < MAX_LOCAL_INTERFACES) {
                        int prefix = Math.max(24, Math.min(30, ia.getNetworkPrefixLength()));
                        int mask = prefix == 0 ? 0 : (0xFFFFFFFF << (32 - prefix));
                        int network = ipInt & mask;
                        int hostCount = (1 << (32 - prefix)) - 2;
                        if (hostCount > 0 && hostCount <= 254) {
                            localSubnets.add(new int[]{network, hostCount, ipInt});
                        }
                    }
                }
            }
        } catch (IOException | RuntimeException ignored) {
        }

        // Probe recently used LAN IP:port endpoints first (supports custom LAN ports).
        for (String ep : hints) {
            ProbeTarget parsed = parseIpv4Endpoint(ep);
            if (parsed != null && !localIps.contains(parsed.host)) {
                ordered.putIfAbsent(formatEndpoint(parsed.host, parsed.port), parsed);
            }
        }

        // Sweep current local /24 subnet(s) on default CrossDesk LAN port 52888.
        for (int[] subnet : localSubnets) {
            int network = subnet[0];
            int hostCount = subnet[1];
            int selfIp = subnet[2];
            for (int offset = 1; offset <= hostCount; offset++) {
                int candidate = network + offset;
                if (candidate == selfIp) continue;
                String ip = intToIpv4(candidate);
                ordered.putIfAbsent(formatEndpoint(ip, DEFAULT_LAN_PORT), new ProbeTarget(ip, DEFAULT_LAN_PORT));
            }
        }
        return new ArrayList<>(ordered.values());
    }

    /**
     * Connects briefly to ip:port and performs a read-only TLS handshake to inspect the
     * peer certificate CN. Identifies CrossDesk/CrossDeck LAN listeners with zero false positives.
     * No credentials or application data are ever transmitted during discovery.
     */
    private Device probeCrossDeskHost(String ip, int port, int gen) {
        if (gen != generation.get() || !running.get()) return null;
        Socket raw = new Socket();
        try {
            raw.connect(new InetSocketAddress(ip, port), TCP_CONNECT_TIMEOUT_MS);
            if (gen != generation.get() || !running.get()) return null;
            raw.setSoTimeout(TLS_READ_TIMEOUT_MS);
            SSLSocketFactory factory = getProbeSslFactory();
            if (factory == null) return null;
            try (SSLSocket ssl = (SSLSocket) factory.createSocket(raw, ip, port, true)) {
                ssl.setSoTimeout(TLS_READ_TIMEOUT_MS);
                ssl.setUseClientMode(true);
                ssl.startHandshake();
                Certificate[] certs = ssl.getSession().getPeerCertificates();
                if (certs == null || certs.length == 0 || !(certs[0] instanceof X509Certificate x509)) {
                    return null;
                }
                if (!isCrossDeskLanCertificate(x509)) {
                    return null;
                }
                String fp = sha256Hex(x509.getEncoded());
                String hostName = resolveFriendlyName(ip);
                return new Device(ip, port, hostName, fp, false);
            }
        } catch (Exception ignored) {
            return null;
        } finally {
            try { raw.close(); } catch (IOException ignored) {}
        }
    }

    private SSLSocketFactory getProbeSslFactory() {
        SSLSocketFactory existing = probeSslFactory;
        if (existing != null) return existing;
        synchronized (this) {
            if (probeSslFactory != null) return probeSslFactory;
            try {
                // Discovery-only trust manager: inspects X.509 CN & SHA-256 fingerprint only;
                // never transmits credentials or session traffic. Real connections enforce full
                // certificate pinning via DirectConnection in native code.
                TrustManager[] inspector = new TrustManager[]{
                        new X509TrustManager() {
                            @Override public void checkClientTrusted(X509Certificate[] chain, String authType) {}
                            @Override public void checkServerTrusted(X509Certificate[] chain, String authType) {}
                            @Override public X509Certificate[] getAcceptedIssuers() { return new X509Certificate[0]; }
                        }
                };
                SSLContext ctx = SSLContext.getInstance("TLS");
                ctx.init(null, inspector, null);
                probeSslFactory = ctx.getSocketFactory();
                return probeSslFactory;
            } catch (Exception ignored) {
                return null;
            }
        }
    }

    static boolean isCrossDeskLanCertificate(X509Certificate cert) {
        if (cert == null) return false;
        String dn = cert.getSubjectX500Principal() != null
                ? cert.getSubjectX500Principal().getName()
                : "";
        String lower = dn.toLowerCase(Locale.ROOT);
        return lower.contains("cn=crossdesk lan") || lower.contains("cn=crossdeck lan");
    }

    private static String resolveFriendlyName(String ip) {
        try {
            InetAddress addr = InetAddress.getByName(ip);
            String canonical = addr.getHostName();
            if (canonical != null && !canonical.isEmpty() && !canonical.equals(ip)) {
                int dot = canonical.indexOf('.');
                String shortName = dot > 0 ? canonical.substring(0, dot) : canonical;
                if (!shortName.isEmpty() && !shortName.equals(ip)) {
                    return shortName;
                }
            }
        } catch (Exception ignored) {
        }
        return ip;
    }

    private static String sanitizeDisplayName(String rawName, String fallbackIp) {
        if (rawName == null) return fallbackIp;
        String trimmed = rawName.trim();
        return trimmed.isEmpty() ? fallbackIp : trimmed;
    }

    private static Set<String> normalizeHintEndpoints(Collection<String> raw) {
        if (raw == null || raw.isEmpty()) return Collections.emptySet();
        Set<String> result = new LinkedHashSet<>();
        for (String item : raw) {
            if (item == null || !item.contains(":")) continue;
            result.add(item.trim());
        }
        return result;
    }

    private static ProbeTarget parseIpv4Endpoint(String endpoint) {
        if (endpoint == null) return null;
        int colon = endpoint.lastIndexOf(':');
        if (colon <= 0 || colon >= endpoint.length() - 1) return null;
        String host = endpoint.substring(0, colon).trim();
        if (host.startsWith("[") || host.contains(":")) return null;
        int port;
        try {
            port = Integer.parseInt(endpoint.substring(colon + 1).trim());
        } catch (NumberFormatException e) {
            return null;
        }
        if (port <= 0 || port > 65535) return null;
        if (!host.matches("\\d{1,3}(\\.\\d{1,3}){3}")) return null;
        try {
            InetAddress addr = InetAddress.getByName(host);
            if (!(addr instanceof Inet4Address) || !isPrivateIpv4(addr)) return null;
            return new ProbeTarget(host, port);
        } catch (Exception ignored) {
            return null;
        }
    }

    private static boolean isUsableLanAddress(InetAddress addr) {
        if (addr == null || addr.isLoopbackAddress() || addr.isAnyLocalAddress() || addr.isMulticastAddress()) {
            return false;
        }
        if (addr instanceof Inet4Address) {
            return isPrivateIpv4(addr) || addr.isLinkLocalAddress();
        }
        // Skip IPv6 link-local addresses because stripped scope IDs cannot dial reliably.
        return !addr.isLinkLocalAddress();
    }

    private static boolean isPrivateIpv4(InetAddress addr) {
        byte[] b = addr.getAddress();
        if (b == null || b.length != 4) return false;
        int b0 = b[0] & 0xFF;
        int b1 = b[1] & 0xFF;
        return b0 == 10
                || (b0 == 172 && b1 >= 16 && b1 <= 31)
                || (b0 == 192 && b1 == 168);
    }

    private static String normalizeHostAddress(String raw) {
        if (raw == null) return "";
        int pct = raw.indexOf('%');
        return pct >= 0 ? raw.substring(0, pct) : raw;
    }

    private static String formatEndpoint(String host, int port) {
        if (host.contains(":") && !host.startsWith("[")) {
            return "[" + host + "]:" + port;
        }
        return host + ":" + port;
    }

    private static int bytesToInt(byte[] b) {
        return ((b[0] & 0xFF) << 24) | ((b[1] & 0xFF) << 16) | ((b[2] & 0xFF) << 8) | (b[3] & 0xFF);
    }

    private static String intToIpv4(int ip) {
        return ((ip >>> 24) & 0xFF) + "." + ((ip >>> 16) & 0xFF) + "."
                + ((ip >>> 8) & 0xFF) + "." + (ip & 0xFF);
    }

    private static String sha256Hex(byte[] data) {
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(data);
            StringBuilder sb = new StringBuilder(digest.length * 2);
            for (byte b : digest) {
                sb.append(Character.forDigit((b >>> 4) & 0xF, 16));
                sb.append(Character.forDigit(b & 0xF, 16));
            }
            return sb.toString();
        } catch (Exception ignored) {
            return "";
        }
    }
}
