package cn.crossdesk.mobile;

import android.content.Context;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.TimeZone;
import java.util.function.Consumer;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** Pure-Java diagnostic log ZIP exporter using standard java.util.zip. */
final class DiagnosticsExporter {
    static final long MAX_TOTAL_BYTES = 32L * 1024L * 1024L;
    private static final long MAX_SINGLE_FILE_BYTES = 16L * 1024L * 1024L;
    private static final int MAX_DEPTH = 4;
    private static final int MAX_FILE_COUNT = 256;
    private static final String SUMMARY_ENTRY = "summary.txt";
    private static final String CONNECTION_EVENTS_ENTRY = "logs/connection-events.txt";
    private static final String PERSISTED_EVENTS_ENTRY = "logs/connection-events.log";
    private static final String PERSISTED_PREV_EVENTS_ENTRY = "logs/connection-events.prev.log";
    private static final String LAST_CRASH_ENTRY = "logs/last-crash.txt";

    enum Status {
        OK,
        EMPTY,
        TOO_LARGE,
        FAILED
    }

    private DiagnosticsExporter() { }

    static String suggestedFileName() {
        SimpleDateFormat format = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT);
        format.setTimeZone(TimeZone.getTimeZone("UTC"));
        return "CrossDeck-diagnostics-" + format.format(new Date()) + ".zip";
    }

    static void exportToUri(Context context, Uri destination, String appVersion,
                            String host, int port, Consumer<Status> completion) {
        Context app = context.getApplicationContext();
        Handler main = new Handler(Looper.getMainLooper());
        Thread worker = new Thread(() -> {
            Status result = writeZip(app, destination, appVersion, host, port);
            main.post(() -> completion.accept(result));
        }, "CrossDeck diagnostics export");
        worker.setDaemon(true);
        worker.start();
    }

    private static Status writeZip(Context context, Uri destination, String appVersion,
                                   String host, int port) {
        if (destination == null) return Status.FAILED;
        File baseDir = context.getNoBackupFilesDir();
        File diagDir = new File(baseDir, "diagnostics");
        File logDir = new File(baseDir, "logs");

        String diagPath = diagDir.getAbsolutePath();
        String currentReport = safeDiagnosticReport(diagPath, host, port, false);
        String failureReport = safeDiagnosticReport(diagPath, host, port, true);
        byte[] connectionEvents = safeDiagnosticLogs();
        boolean hasConnectionEvents = connectionEvents != null && connectionEvents.length > 0;

        List<EntrySource> files = new ArrayList<>();
        long[] totalBytes = {0L};
        try {
            collectDirectory(diagDir, "diagnostics", 0, files, totalBytes);
            collectDirectory(logDir, "logs", 0, files, totalBytes);
        } catch (TooLargeException error) {
            return Status.TOO_LARGE;
        }
        removeEntryByName(files, SUMMARY_ENTRY, totalBytes);
        if (hasConnectionEvents) {
            removeEntryByName(files, CONNECTION_EVENTS_ENTRY, totalBytes);
        }
        deduplicateEntries(files, totalBytes);

        byte[] summary = buildSummary(appVersion, host, port, currentReport, failureReport,
                connectionEvents, files).getBytes(StandardCharsets.UTF_8);
        if (summary.length == 0 && files.isEmpty() && !hasConnectionEvents) return Status.EMPTY;
        long extraBytes = summary.length + (hasConnectionEvents ? connectionEvents.length : 0L);
        if (totalBytes[0] + extraBytes > MAX_TOTAL_BYTES) return Status.TOO_LARGE;

        try (OutputStream raw = openOutput(context, destination)) {
            if (raw == null) return Status.FAILED;
            try (ZipOutputStream zip = new ZipOutputStream(raw)) {
                Set<String> writtenEntries = new HashSet<>();
                zip.putNextEntry(new ZipEntry(SUMMARY_ENTRY));
                zip.write(summary);
                zip.closeEntry();
                writtenEntries.add(SUMMARY_ENTRY);

                if (hasConnectionEvents && writtenEntries.add(CONNECTION_EVENTS_ENTRY)) {
                    zip.putNextEntry(new ZipEntry(CONNECTION_EVENTS_ENTRY));
                    zip.write(connectionEvents);
                    zip.closeEntry();
                }

                byte[] buffer = new byte[16 * 1024];
                for (EntrySource item : files) {
                    if (!writtenEntries.add(item.entryName)) continue;
                    writeFileEntry(zip, item, buffer);
                }
                zip.finish();
            }
            return Status.OK;
        } catch (IOException | SecurityException | IllegalArgumentException error) {
            return Status.FAILED;
        }
    }

    private static OutputStream openOutput(Context context, Uri destination) throws IOException {
        try {
            return context.getContentResolver().openOutputStream(destination, "w");
        } catch (IllegalArgumentException fallback) {
            return context.getContentResolver().openOutputStream(destination);
        }
    }

    private static void writeFileEntry(ZipOutputStream zip, EntrySource item, byte[] buffer) throws IOException {
        if (Files.isSymbolicLink(item.file.toPath()) || !item.file.isFile()) return;
        zip.putNextEntry(new ZipEntry(item.entryName));
        long written = 0;
        try (FileInputStream in = new FileInputStream(item.file)) {
            int count;
            while ((count = in.read(buffer)) != -1) {
                if (written + count > MAX_SINGLE_FILE_BYTES) {
                    int remaining = (int) Math.max(0, MAX_SINGLE_FILE_BYTES - written);
                    if (remaining > 0) zip.write(buffer, 0, remaining);
                    break;
                }
                zip.write(buffer, 0, count);
                written += count;
            }
        }
        zip.closeEntry();
    }

    private static void collectDirectory(File root, String prefix, int depth,
                                         List<EntrySource> out, long[] totalBytes) throws TooLargeException {
        if (root == null || !root.isDirectory() || depth > MAX_DEPTH || out.size() >= MAX_FILE_COUNT) return;
        if (Files.isSymbolicLink(root.toPath())) return;
        File[] children = root.listFiles();
        if (children == null) return;
        String canonicalRoot;
        try {
            canonicalRoot = root.getCanonicalPath();
        } catch (IOException error) {
            return;
        }
        Arrays.sort(children, (a, b) -> a.getName().compareTo(b.getName()));
        for (File child : children) {
            if (out.size() >= MAX_FILE_COUNT) return;
            String name = child.getName();
            if (name.isEmpty() || name.equals(".") || name.equals("..")
                    || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0) {
                continue;
            }
            if (Files.isSymbolicLink(child.toPath())) continue;
            try {
                String canonicalChild = child.getCanonicalPath();
                if (!canonicalChild.startsWith(canonicalRoot + File.separator)) continue;
            } catch (IOException error) {
                continue;
            }
            String entryPath = prefix + "/" + name;
            if (child.isDirectory()) {
                collectDirectory(child, entryPath, depth + 1, out, totalBytes);
            } else if (child.isFile()) {
                long size = Math.max(0L, child.length());
                if (size > MAX_SINGLE_FILE_BYTES || totalBytes[0] + size > MAX_TOTAL_BYTES) {
                    throw new TooLargeException();
                }
                totalBytes[0] += size;
                out.add(new EntrySource(child, entryPath));
            }
        }
    }

    private static void removeEntryByName(List<EntrySource> files, String entryName, long[] totalBytes) {
        for (int i = files.size() - 1; i >= 0; i--) {
            EntrySource item = files.get(i);
            if (entryName.equals(item.entryName)) {
                long size = Math.max(0L, item.file.length());
                totalBytes[0] = Math.max(0L, totalBytes[0] - size);
                files.remove(i);
            }
        }
    }

    private static void deduplicateEntries(List<EntrySource> files, long[] totalBytes) {
        Set<String> seen = new HashSet<>();
        for (int i = 0; i < files.size(); ) {
            EntrySource item = files.get(i);
            if (!seen.add(item.entryName)) {
                long size = Math.max(0L, item.file.length());
                totalBytes[0] = Math.max(0L, totalBytes[0] - size);
                files.remove(i);
            } else {
                i++;
            }
        }
    }

    private static EntrySource findEntryByName(List<EntrySource> files, String entryName) {
        for (EntrySource item : files) {
            if (entryName.equals(item.entryName)) return item;
        }
        return null;
    }

    private static int countLines(byte[] data) {
        if (data == null || data.length == 0) return 0;
        int lines = 0;
        for (byte b : data) {
            if (b == '\n') lines++;
        }
        if (data[data.length - 1] != '\n') lines++;
        return lines;
    }

    private static String buildSummary(String appVersion, String host, int port,
                                       String currentReport, String failureReport,
                                       byte[] connectionEvents, List<EntrySource> files) {
        StringBuilder sb = new StringBuilder();
        SimpleDateFormat iso = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'", Locale.ROOT);
        iso.setTimeZone(TimeZone.getTimeZone("UTC"));
        sb.append("CrossDeck ").append(appVersion == null ? "" : appVersion).append(" (Android)\n");
        sb.append("ExportedAtUTC: ").append(iso.format(new Date())).append('\n');
        sb.append("AndroidSDK: ").append(Build.VERSION.SDK_INT)
                .append(" (").append(Build.VERSION.RELEASE).append(")\n");
        sb.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL).append('\n');
        sb.append("ABIs: ").append(Arrays.toString(Build.SUPPORTED_ABIS)).append('\n');
        sb.append("Server: ").append(host == null ? "" : host).append(':').append(port).append('\n');
        sb.append("CollectedFiles: ").append(files.size()).append('\n');
        sb.append("ConnectionEventsLog: ");
        if (connectionEvents == null) {
            sb.append("unavailable\n");
        } else if (connectionEvents.length == 0) {
            sb.append("empty (0 bytes)\n");
        } else {
            sb.append("included (")
                    .append(countLines(connectionEvents))
                    .append(" lines, ")
                    .append(connectionEvents.length)
                    .append(" bytes) -> ")
                    .append(CONNECTION_EVENTS_ENTRY)
                    .append('\n');
        }
        EntrySource persistedEvents = findEntryByName(files, PERSISTED_EVENTS_ENTRY);
        sb.append("PersistedConnectionEventsLog: ");
        if (persistedEvents != null) {
            sb.append("included (").append(Math.max(0L, persistedEvents.file.length()))
                    .append(" bytes) -> ").append(PERSISTED_EVENTS_ENTRY).append('\n');
        } else {
            sb.append("none\n");
        }
        EntrySource persistedPrevEvents = findEntryByName(files, PERSISTED_PREV_EVENTS_ENTRY);
        sb.append("PersistedPrevConnectionEventsLog: ");
        if (persistedPrevEvents != null) {
            sb.append("included (").append(Math.max(0L, persistedPrevEvents.file.length()))
                    .append(" bytes) -> ").append(PERSISTED_PREV_EVENTS_ENTRY).append('\n');
        } else {
            sb.append("none\n");
        }
        EntrySource lastCrash = findEntryByName(files, LAST_CRASH_ENTRY);
        sb.append("LastCrashLog: ");
        if (lastCrash != null) {
            sb.append("included (").append(Math.max(0L, lastCrash.file.length()))
                    .append(" bytes) -> ").append(LAST_CRASH_ENTRY).append('\n');
        } else {
            sb.append("none\n");
        }

        sb.append("\n--- Current Diagnostic Report ---\n");
        sb.append(currentReport.isEmpty() ? "(unavailable)" : currentReport).append('\n');
        sb.append("\n--- Last Failure Diagnostic Report ---\n");
        sb.append(failureReport.isEmpty() ? "(none)" : failureReport).append('\n');
        return sb.toString();
    }

    private static String safeDiagnosticReport(String directory, String host, int port, boolean failure) {
        try {
            String value = NativeSession.diagnosticReport(directory, host == null ? "" : host, port, failure);
            return value == null ? "" : value.trim();
        } catch (UnsatisfiedLinkError | RuntimeException error) {
            return "";
        }
    }

    private static byte[] safeDiagnosticLogs() {
        try {
            return NativeSession.diagnosticLogs();
        } catch (UnsatisfiedLinkError | RuntimeException error) {
            return null;
        }
    }

    private static final class EntrySource {
        final File file;
        final String entryName;

        EntrySource(File file, String entryName) {
            this.file = file;
            this.entryName = entryName;
        }
    }

    private static final class TooLargeException extends Exception {
        private static final long serialVersionUID = 1L;
    }
}
