package cn.crossdesk.mobile;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.widget.Toast;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URL;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.HashSet;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import javax.net.ssl.HttpsURLConnection;

/** Downloads Android releases and hands verified APKs to the system installer. */
final class AppUpdateInstaller {
    enum Status { IDLE, DOWNLOADING, INSTALLING, DOWNLOAD_FAILED, INVALID_PACKAGE, INSTALL_FAILED }

    private static final int INSTALL_RESULT = 803;
    private static final Executor WORKER = Executors.newSingleThreadExecutor(
            work -> new Thread(work, "CrossDeck Android update"));

    private final Activity activity;
    private final PackageManager packages;
    private final PackageInstaller installer;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final File apk;
    private final Runnable changed;
    private Download download;
    private PendingIntent result;
    private int installSession = -1;
    private boolean confirmationOpened;
    Status status = Status.IDLE;
    int progress;

    AppUpdateInstaller(Activity activity, Runnable changed) {
        this.activity = activity;
        this.changed = changed;
        packages = activity.getPackageManager();
        installer = packages.getPackageInstaller();
        apk = new File(activity.getCacheDir(), "crossdeck-update.apk");
    }

    void start(AppUpdatePackage release) {
        if (release == null || download != null || installSession != -1) return;
        if (!packages.canRequestPackageInstalls()) {
            try {
                activity.startActivity(new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                        Uri.fromParts("package", activity.getPackageName(), null)));
                Toast.makeText(activity, L10n.tr("请允许 CrossDesk 安装未知应用，然后返回重试。"),
                        Toast.LENGTH_LONG).show();
            } catch (ActivityNotFoundException | SecurityException error) {
                setStatus(Status.INSTALL_FAILED);
            }
            return;
        }
        progress = 0;
        download = new Download(release);
        WORKER.execute(download);
        setStatus(Status.DOWNLOADING);
    }

    void cancelDownload() {
        if (download == null) return;
        download.cancelled = true;
        download = null;
        setStatus(Status.IDLE);
    }

    void resetFailure() {
        if (status == Status.DOWNLOAD_FAILED || status == Status.INVALID_PACKAGE || status == Status.INSTALL_FAILED) {
            setStatus(Status.IDLE);
        }
    }

    void stop() {
        cancelDownload();
        if (installSession != -1 && !confirmationOpened) finishInstall(Status.IDLE, true);
    }

    void close() {
        stop();
        if (result != null) result.cancel();
    }

    @SuppressWarnings("deprecation")
    boolean onActivityResult(int request, Intent data) {
        if (request != INSTALL_RESULT) return false;
        if (data == null || installSession == -1
                || data.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1) != installSession) return true;
        int code = data.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
        if (code == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            Intent confirmation = data.getParcelableExtra(Intent.EXTRA_INTENT);
            try {
                if (confirmation == null) finishInstall(Status.INSTALL_FAILED, true);
                else {
                    activity.startActivity(confirmation);
                    confirmationOpened = true;
                }
            } catch (ActivityNotFoundException | SecurityException error) {
                finishInstall(Status.INSTALL_FAILED, true);
            }
        } else {
            finishInstall(code == PackageInstaller.STATUS_SUCCESS
                    || code == PackageInstaller.STATUS_FAILURE_ABORTED ? Status.IDLE : Status.INSTALL_FAILED, false);
        }
        return true;
    }

    private void finishDownload(Download completed, int session, Status failure) {
        if (download != completed) {
            if (session != -1) abandon(session);
            return;
        }
        download = null;
        if (session == -1) {
            setStatus(failure);
            return;
        }
        installSession = session;
        int flags = Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0;
        // Bind the result to this activity with an explicit package so API 34+ mutable PendingIntent checks stay satisfied.
        try (PackageInstaller.Session staged = installer.openSession(session)) {
            Intent callback = new Intent().setPackage(activity.getPackageName());
            result = activity.createPendingResult(INSTALL_RESULT, callback, flags | PendingIntent.FLAG_CANCEL_CURRENT);
            if (result == null) throw new IOException("No install result callback");
            staged.commit(result.getIntentSender());
            setStatus(Status.INSTALLING);
        } catch (IOException | RuntimeException error) {
            android.util.Log.w("CrossDeck", "Android update commit failed", error);
            finishInstall(Status.INSTALL_FAILED, true);
        }
    }

    private void finishInstall(Status next, boolean discard) {
        if (discard) abandon(installSession);
        if (result != null) result.cancel();
        result = null;
        installSession = -1;
        confirmationOpened = false;
        setStatus(next);
    }

    private void abandon(int session) {
        try { installer.abandonSession(session); }
        catch (SecurityException ignored) { /* Android may have already removed the session. */ }
    }

    private void setStatus(Status next) {
        status = next;
        changed.run();
    }

    private final class Download implements Runnable {
        private final AppUpdatePackage release;
        private volatile boolean cancelled;

        Download(AppUpdatePackage release) { this.release = release; }

        @Override public void run() {
            int session = -1;
            Status failure = Status.DOWNLOAD_FAILED;
            try {
                if (cancelled) return;
                boolean digestMatches = fetch();
                if (cancelled) return;
                failure = Status.INVALID_PACKAGE;
                if (!digestMatches || !isSignedUpgrade(packages, activity.getPackageName(), apk, release.version())) return;
                if (cancelled) return;
                failure = Status.INSTALL_FAILED;
                session = stage();
            } catch (Exception error) {
                android.util.Log.w("CrossDeck", "Android update failed at " + failure, error);
            } finally {
                apk.delete();
                int staged = session;
                Status lastFailure = failure;
                main.post(() -> finishDownload(this, staged, lastFailure));
            }
        }

        private boolean isTrustedDownloadHost(String host) {
            if (host == null) return false;
            String h = host.toLowerCase(java.util.Locale.ROOT);
            return "github.com".equals(h)
                    || "objects.githubusercontent.com".equals(h)
                    || "release-assets.githubusercontent.com".equals(h);
        }

        private HttpsURLConnection openFollowingTrustedRedirects(String initialUrl) throws Exception {
            String current = initialUrl;
            for (int hop = 0; hop <= 3; ++hop) {
                URL parsed = new URL(current);
                if (!"https".equalsIgnoreCase(parsed.getProtocol()) || !isTrustedDownloadHost(parsed.getHost())) {
                    throw new IOException("Untrusted update download host");
                }
                HttpsURLConnection conn = (HttpsURLConnection) parsed.openConnection();
                conn.setConnectTimeout(5000);
                conn.setReadTimeout(10000);
                conn.setUseCaches(false);
                conn.setInstanceFollowRedirects(false);
                int status = conn.getResponseCode();
                if (status == 200) return conn;
                if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && hop < 3) {
                    String location = conn.getHeaderField("Location");
                    conn.disconnect();
                    if (location == null || location.isEmpty()) throw new IOException("Missing redirect location");
                    current = new URL(parsed, location).toString();
                    continue;
                }
                conn.disconnect();
                throw new IOException("Unexpected update HTTP status: " + status);
            }
            throw new IOException("Too many redirects");
        }

        private boolean fetch() throws Exception {
            HttpsURLConnection connection = openFollowingTrustedRedirects(release.url());
            try {
                long length = connection.getContentLengthLong();
                if (length != -1 && length != release.size()) return false;
                MessageDigest sha256 = MessageDigest.getInstance("SHA-256");
                long received = 0;
                int previous = 0;
                try (InputStream input = connection.getInputStream(); OutputStream output = new FileOutputStream(apk)) {
                    byte[] buffer = new byte[65536];
                    int count;
                    while (!cancelled && (count = input.read(buffer)) != -1) {
                        received += count;
                        if (received > release.size()) return false;
                        output.write(buffer, 0, count);
                        sha256.update(buffer, 0, count);
                        int percent = (int) (100 * received / release.size());
                        if (percent != previous) {
                            previous = percent;
                            main.post(() -> {
                                if (download != this) return;
                                progress = percent;
                                changed.run();
                            });
                        }
                    }
                }
                return received == release.size() && release.matchesDigest(sha256.digest());
            } finally {
                connection.disconnect();
            }
        }

        private int stage() throws IOException {
            PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(
                    PackageInstaller.SessionParams.MODE_FULL_INSTALL);
            params.setAppPackageName(activity.getPackageName());
            params.setSize(release.size());
            if (Build.VERSION.SDK_INT >= 31) {
                params.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_REQUIRED);
            }
            int session = installer.createSession(params);
            try (PackageInstaller.Session target = installer.openSession(session);
                 InputStream input = new FileInputStream(apk);
                 OutputStream output = target.openWrite("base.apk", 0, release.size())) {
                byte[] buffer = new byte[65536];
                int count;
                while (!cancelled && (count = input.read(buffer)) != -1) output.write(buffer, 0, count);
                if (!cancelled) target.fsync(output);
            } catch (IOException | RuntimeException error) {
                abandon(session);
                throw error;
            }
            if (cancelled) {
                abandon(session);
                return -1;
            }
            return session;
        }
    }

    @SuppressWarnings("deprecation")
    static boolean isSignedUpgrade(PackageManager packages, String packageName, File apk, String version)
            throws PackageManager.NameNotFoundException {
        int installedFlags = Build.VERSION.SDK_INT >= 28
                ? PackageManager.GET_SIGNING_CERTIFICATES : PackageManager.GET_SIGNATURES;
        // Include GET_SIGNATURES for archive parsing to work around AOSP builds where
        // getPackageArchiveInfo leaves signingInfo null when only GET_SIGNING_CERTIFICATES is set.
        int archiveFlags = Build.VERSION.SDK_INT >= 28
                ? (PackageManager.GET_SIGNING_CERTIFICATES | PackageManager.GET_SIGNATURES)
                : PackageManager.GET_SIGNATURES;
        PackageInfo installed = packages.getPackageInfo(packageName, installedFlags);
        PackageInfo candidate = packages.getPackageArchiveInfo(apk.getAbsolutePath(), archiveFlags);
        if (candidate == null || !packageName.equals(candidate.packageName) || !version.equals(candidate.versionName)) {
            return false;
        }
        long installedCode = Build.VERSION.SDK_INT >= 28 ? installed.getLongVersionCode() : installed.versionCode;
        long candidateCode = Build.VERSION.SDK_INT >= 28 ? candidate.getLongVersionCode() : candidate.versionCode;
        if (candidateCode <= installedCode) return false;
        Signature[] current = signers(installed);
        Signature[] update = signers(candidate);
        return current != null && current.length != 0 && update != null && update.length != 0
                && new HashSet<>(Arrays.asList(current)).equals(new HashSet<>(Arrays.asList(update)));
    }

    @SuppressWarnings("deprecation")
    private static Signature[] signers(PackageInfo info) {
        if (Build.VERSION.SDK_INT >= 28 && info.signingInfo != null) {
            Signature[] certs = info.signingInfo.getApkContentsSigners();
            if (certs != null && certs.length != 0) return certs;
        }
        return info.signatures;
    }
}
