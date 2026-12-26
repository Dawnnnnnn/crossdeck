package cn.crossdesk.mobile;

import android.app.Application;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.attribute.PosixFilePermissions;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.TimeZone;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.regex.Pattern;

/** Initialize localization and process-wide network monitoring before any activity or service. */
public final class CrossDeskApplication extends Application {
    interface NetworkListener {
        void onNetworkChanged(boolean hasActiveNetwork);
    }

    static final String LAST_CRASH_FILE_NAME = "last-crash.txt";
    static final int MAX_CRASH_LOG_BYTES = 64 * 1024;
    static final long NETWORK_CHANGE_DEBOUNCE_MS = RemoteNetworkStatistics.NetworkChangeTracker.DEBOUNCE_MS;
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final CopyOnWriteArrayList<NetworkListener> NETWORK_LISTENERS = new CopyOnWriteArrayList<>();
    private static final AtomicBoolean CRASH_HANDLER_INSTALLED = new AtomicBoolean(false);
    private static final Pattern KV_SECRET_PATTERN = Pattern.compile(
            "(?i)(\\b(?:password|passwd|pwd|token|secret|secret[_-]key|pin|pin[_-]code|"
                    + "authorization|proxy[_-]authorization|credential|credentials|passphrase|"
                    + "api[_-]?key|cookie|private[_-]key|trust[_-]key|turn[_-]pass(?:word)?|"
                    + "ice[_-]pwd|srtp[_-]key|session[_-]key|master[_-]key|auth[_-]key)"
                    + "\\b[\"']?\\s*[:=]\\s*(?:(?:Bearer|Basic|Digest|Token)\\s+)?)"
                    + "(?:\"(?:\\\\.|[^\"\\\\])*\"|'(?:\\\\.|[^'\\\\])*'|[^\\s,;\\])}>\"'&]+)");
    private static final Pattern URI_USERINFO_PATTERN = Pattern.compile(
            "([a-zA-Z][a-zA-Z0-9+.-]*://[^\\s/@:]+:)[^\\s/@]+(@)");
    private static final Pattern AT_CREDENTIAL_PATTERN = Pattern.compile(
            "([^\\s,;\\])}>\"'\\[({<@]+@)([^\\s,;\\])}>\"'\\[({<@]+)");

    private ConnectivityManager connectivityManager;
    private final RemoteNetworkStatistics.NetworkChangeTracker networkTracker =
            new RemoteNetworkStatistics.NetworkChangeTracker();
    private boolean pendingHasActiveNetwork;

    private final Runnable dispatchNetworkChange = () -> {
        boolean hasActive = pendingHasActiveNetwork;
        if (!hasActive && connectivityManager != null) {
            try {
                hasActive = connectivityManager.getActiveNetwork() != null;
            } catch (RuntimeException ignored) {
            }
        }
        for (NetworkListener listener : NETWORK_LISTENERS) {
            listener.onNetworkChanged(hasActive);
        }
    };

    private final ConnectivityManager.NetworkCallback defaultNetworkCallback =
            new ConnectivityManager.NetworkCallback() {
                @Override public void onAvailable(Network network) {
                    String initialSignature = currentLinkSignature(network);
                    int initialCapabilities = currentCapabilitiesFingerprint(network);
                    MAIN.post(() -> {
                        if (networkTracker.onAvailable(network, initialSignature, initialCapabilities)) {
                            scheduleNetworkDispatch(true);
                        }
                    });
                }

                @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities networkCapabilities) {
                    int fingerprint = capabilitiesFingerprint(networkCapabilities);
                    MAIN.post(() -> {
                        String signature = networkTracker.isActiveNetwork(network)
                                ? null : currentLinkSignature(network);
                        if (networkTracker.onCapabilitiesChanged(network, signature, fingerprint)) {
                            scheduleNetworkDispatch(true);
                        }
                    });
                }

                @Override public void onLinkPropertiesChanged(Network network, LinkProperties linkProperties) {
                    String signature = linkSignature(linkProperties);
                    MAIN.post(() -> {
                        int fingerprint = networkTracker.isActiveNetwork(network)
                                ? RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN
                                : currentCapabilitiesFingerprint(network);
                        if (networkTracker.onLinkPropertiesChanged(network, signature, fingerprint)) {
                            scheduleNetworkDispatch(true);
                        }
                    });
                }

                @Override public void onLost(Network network) {
                    MAIN.post(() -> {
                        Network fallback = null;
                        String fallbackSignature = "";
                        int fallbackCapabilities = RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN;
                        if (networkTracker.shouldQueryFallbackForLost(network) && connectivityManager != null) {
                            try {
                                Network current = connectivityManager.getActiveNetwork();
                                if (current != null && !current.equals(network)) {
                                    fallback = current;
                                    fallbackSignature = currentLinkSignature(current);
                                    fallbackCapabilities = currentCapabilitiesFingerprint(current);
                                }
                            } catch (RuntimeException ignored) {
                            }
                        }
                        if (networkTracker.onLost(network, fallback, fallbackSignature, fallbackCapabilities)) {
                            scheduleNetworkDispatch(fallback != null);
                        }
                    });
                }
            };

    private String currentLinkSignature(Network network) {
        if (connectivityManager == null || network == null) return "";
        try {
            return linkSignature(connectivityManager.getLinkProperties(network));
        } catch (RuntimeException ignored) {
            return "";
        }
    }

    private int currentCapabilitiesFingerprint(Network network) {
        if (connectivityManager == null || network == null) {
            return RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN;
        }
        try {
            return capabilitiesFingerprint(connectivityManager.getNetworkCapabilities(network));
        } catch (RuntimeException ignored) {
            return RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN;
        }
    }

    private static int capabilitiesFingerprint(NetworkCapabilities capabilities) {
        if (capabilities == null) {
            return RemoteNetworkStatistics.NETWORK_CAPABILITY_UNKNOWN;
        }
        return RemoteNetworkStatistics.networkCapabilityFingerprint(
                capabilities.hasTransport(NetworkCapabilities.TRANSPORT_WIFI),
                capabilities.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR),
                capabilities.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET),
                capabilities.hasTransport(NetworkCapabilities.TRANSPORT_VPN),
                capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED));
    }

    private static String linkSignature(LinkProperties properties) {
        if (properties == null) return "";
        String iface = properties.getInterfaceName();
        List<String> addresses = new ArrayList<>();
        for (LinkAddress addr : properties.getLinkAddresses()) {
            if (addr != null && addr.getAddress() != null) {
                addresses.add(addr.getAddress().getHostAddress());
            }
        }
        Collections.sort(addresses);
        return (iface == null ? "" : iface) + "|" + String.join(",", addresses);
    }

    private void scheduleNetworkDispatch(boolean hasActiveNetwork) {
        pendingHasActiveNetwork = hasActiveNetwork;
        MAIN.removeCallbacks(dispatchNetworkChange);
        MAIN.postDelayed(dispatchNetworkChange, NETWORK_CHANGE_DEBOUNCE_MS);
    }

    static void addNetworkListener(NetworkListener listener) {
        if (listener != null) NETWORK_LISTENERS.addIfAbsent(listener);
    }

    static void removeNetworkListener(NetworkListener listener) {
        if (listener != null) NETWORK_LISTENERS.remove(listener);
    }

    static void installCrashHandler(File noBackupFilesDir) {
        if (noBackupFilesDir == null) return;
        Thread.UncaughtExceptionHandler existing = Thread.getDefaultUncaughtExceptionHandler();
        if (existing instanceof CrashLoggingExceptionHandler) {
            CRASH_HANDLER_INSTALLED.set(true);
            return;
        }
        if (!CRASH_HANDLER_INSTALLED.compareAndSet(false, true)) return;
        Thread.setDefaultUncaughtExceptionHandler(
                new CrashLoggingExceptionHandler(new File(noBackupFilesDir, "logs"), existing));
    }

    static String redactCrashText(String input) {
        if (input == null || input.isEmpty()) return "";
        String out = KV_SECRET_PATTERN.matcher(input).replaceAll("$1[REDACTED]");
        out = URI_USERINFO_PATTERN.matcher(out).replaceAll("$1[REDACTED]$2");
        out = AT_CREDENTIAL_PATTERN.matcher(out).replaceAll("$1[REDACTED]");
        return out;
    }

    static byte[] truncateUtf8Bytes(String text, int maxBytes) {
        byte[] raw = text.getBytes(StandardCharsets.UTF_8);
        if (raw.length <= maxBytes) return raw;
        byte[] suffix = "\n...[truncated]\n".getBytes(StandardCharsets.UTF_8);
        if (maxBytes <= suffix.length) {
            byte[] trimmed = new byte[Math.max(0, maxBytes)];
            System.arraycopy(raw, 0, trimmed, 0, trimmed.length);
            return trimmed;
        }
        int cut = maxBytes - suffix.length;
        while (cut > 0 && (raw[cut] & 0xC0) == 0x80) {
            cut--;
        }
        byte[] out = new byte[cut + suffix.length];
        System.arraycopy(raw, 0, out, 0, cut);
        System.arraycopy(suffix, 0, out, cut, suffix.length);
        return out;
    }

    static void writeCrashLog(File logDir, Thread thread, Throwable throwable) {
        if (logDir == null || throwable == null) return;
        if (!logDir.isDirectory() && !logDir.mkdirs()) return;
        if (Files.isSymbolicLink(logDir.toPath())) return;
        File target = new File(logDir, LAST_CRASH_FILE_NAME);
        if (Files.isSymbolicLink(target.toPath())) return;

        SimpleDateFormat iso = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS'Z'", Locale.ROOT);
        iso.setTimeZone(TimeZone.getTimeZone("UTC"));
        StringWriter stack = new StringWriter();
        throwable.printStackTrace(new PrintWriter(stack));

        StringBuilder report = new StringBuilder();
        report.append("CrashTimeUTC: ").append(iso.format(new Date())).append('\n');
        report.append("AppVersion: ").append(BuildConfig.VERSION_NAME).append('\n');
        report.append("AndroidSDK: ").append(Build.VERSION.SDK_INT)
                .append(" (").append(Build.VERSION.RELEASE == null ? "" : Build.VERSION.RELEASE).append(")\n");
        report.append("Device: ").append(Build.MANUFACTURER == null ? "" : Build.MANUFACTURER)
                .append(' ').append(Build.MODEL == null ? "" : Build.MODEL).append('\n');
        if (thread != null) {
            report.append("Thread: ").append(thread.getName())
                    .append(" (id=").append(thread.getId()).append(")\n");
        }
        report.append('\n');
        report.append(redactCrashText(stack.toString()));
        if (report.length() == 0 || report.charAt(report.length() - 1) != '\n') {
            report.append('\n');
        }

        byte[] payload = truncateUtf8Bytes(report.toString(), MAX_CRASH_LOG_BYTES);
        File temp = new File(logDir, LAST_CRASH_FILE_NAME + ".tmp");
        try {
            if (Files.isSymbolicLink(temp.toPath())) return;
            try (FileOutputStream fos = new FileOutputStream(temp, false)) {
                fos.write(payload);
                fos.flush();
                fos.getFD().sync();
            }
            applyOwnerOnlyPermissions(temp);
            if (!temp.renameTo(target)) {
                // Fallback overwrite if rename across existing file failed on a quirk filesystem.
                if (!Files.isSymbolicLink(target.toPath())) {
                    try (FileOutputStream fos = new FileOutputStream(target, false)) {
                        fos.write(payload);
                        fos.flush();
                        fos.getFD().sync();
                    }
                }
                temp.delete();
            }
            applyOwnerOnlyPermissions(target);
        } catch (IOException | SecurityException ignored) {
            temp.delete();
        }
    }

    private static void applyOwnerOnlyPermissions(File file) {
        if (file == null) return;
        file.setReadable(false, false);
        file.setReadable(true, true);
        file.setWritable(false, false);
        file.setWritable(true, true);
        file.setExecutable(false, false);
        try {
            Files.setPosixFilePermissions(file.toPath(), PosixFilePermissions.fromString("rw-------"));
        } catch (IOException | UnsupportedOperationException | SecurityException ignored) {
        }
    }

    private static final class CrashLoggingExceptionHandler implements Thread.UncaughtExceptionHandler {
        private final File logDir;
        private final Thread.UncaughtExceptionHandler previous;

        CrashLoggingExceptionHandler(File logDir, Thread.UncaughtExceptionHandler previous) {
            this.logDir = logDir;
            this.previous = previous;
        }

        @Override public void uncaughtException(Thread thread, Throwable throwable) {
            try {
                writeCrashLog(logDir, thread, throwable);
                String type = throwable != null ? throwable.getClass().getSimpleName() : "unknown";
                String threadName = thread != null ? thread.getName() : "unknown";
                NativeSession.logDiagnosticEvent("uncaught-exception thread=" + threadName + " type=" + type);
            } catch (Throwable ignored) {
            } finally {
                if (previous != null) {
                    previous.uncaughtException(thread, throwable);
                }
            }
        }
    }

    @Override public void onCreate() {
        super.onCreate();
        File noBackupDir = getNoBackupFilesDir();
        installCrashHandler(noBackupDir);
        NativeSession.configureDiagnosticLogDirectory(new File(noBackupDir, "logs"));
        L10n.initialize(this);
        connectivityManager = getSystemService(ConnectivityManager.class);
        if (connectivityManager != null) {
            try {
                connectivityManager.registerDefaultNetworkCallback(defaultNetworkCallback);
            } catch (RuntimeException error) {
                Log.w("CrossDeck", "Unable to register default network callback", error);
            }
        }
    }
}
