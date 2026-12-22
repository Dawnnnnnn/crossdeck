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
import java.util.List;
import java.util.Locale;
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

        List<EntrySource> files = new ArrayList<>();
        long[] totalBytes = {0L};
        try {
            collectDirectory(diagDir, "diagnostics", 0, files, totalBytes);
            collectDirectory(logDir, "logs", 0, files, totalBytes);
        } catch (TooLargeException error) {
            return Status.TOO_LARGE;
        }

        byte[] summary = buildSummary(diagDir, appVersion, host, port).getBytes(StandardCharsets.UTF_8);
        if (summary.length == 0 && files.isEmpty()) return Status.EMPTY;
        if (totalBytes[0] + summary.length > MAX_TOTAL_BYTES) return Status.TOO_LARGE;

        try (OutputStream raw = openOutput(context, destination)) {
            if (raw == null) return Status.FAILED;
            try (ZipOutputStream zip = new ZipOutputStream(raw)) {
                zip.putNextEntry(new ZipEntry("summary.txt"));
                zip.write(summary);
                zip.closeEntry();

                byte[] buffer = new byte[16 * 1024];
                for (EntrySource item : files) {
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

    private static String buildSummary(File diagDir, String appVersion, String host, int port) {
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

        String diagPath = diagDir.getAbsolutePath();
        String current = safeDiagnosticReport(diagPath, host, port, false);
        if (!current.isEmpty()) {
            sb.append("\n--- Current Diagnostic Report ---\n").append(current).append('\n');
        }
        String failure = safeDiagnosticReport(diagPath, host, port, true);
        if (!failure.isEmpty()) {
            sb.append("\n--- Last Failure Diagnostic Report ---\n").append(failure).append('\n');
        }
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
