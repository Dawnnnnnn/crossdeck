package cn.crossdesk.mobile;

import java.nio.charset.StandardCharsets;
import java.util.regex.Pattern;
import org.json.JSONException;
import org.json.JSONObject;

record AppUpdatePackage(String version, String url, long size, String sha256) {
    private static final String DOWNLOAD_BASE =
            "https://github.com/Dawnnnnnn/crossdeck/releases/download/";
    private static final long MAX_BYTES = 256L * 1024 * 1024;
    private static final Pattern VERSION = Pattern.compile("[0-9]+(?:\\.[0-9]+){1,3}(?:-[0-9]+){0,2}");
    private static final Pattern SHA256 = Pattern.compile("[0-9a-f]{64}");
    private static final Pattern TAG = Pattern.compile("(?:android-)?v[0-9]+(?:\\.[0-9]+){1,3}(?:-[0-9]+){0,2}");

    static AppUpdatePackage fromManifest(byte[] data, String version) {
        if (data == null || version == null || version.isEmpty()) return null;
        try {
            JSONObject entry = new JSONObject(new String(data, StandardCharsets.UTF_8))
                    .getJSONObject("downloads").getJSONObject("android-arm64");
            String artifactVersion = entry.optString("version");
            if (artifactVersion.length() > 63 || !VERSION.matcher(artifactVersion).matches()) return null;
            if (!artifactVersion.equals(version)) return null;
            String filename = entry.optString("filename");
            String signedName = "crossdeck-android-arm64-v" + artifactVersion + ".apk";
            if (!signedName.equals(filename)) return null;
            String url = entry.optString("url");
            if (!url.startsWith(DOWNLOAD_BASE) || !url.endsWith("/" + filename)) return null;
            String tag = url.substring(DOWNLOAD_BASE.length(), url.length() - filename.length() - 1);
            if (!TAG.matcher(tag).matches()) return null;
            Object value = entry.opt("size");
            if (!(value instanceof Integer || value instanceof Long)) return null;
            long size = ((Number) value).longValue();
            String hash = entry.optString("sha256");
            if (size <= 0 || size > MAX_BYTES || !SHA256.matcher(hash).matches()) return null;
            return new AppUpdatePackage(version, url, size, hash);
        } catch (JSONException error) {
            return null;
        }
    }

    boolean matchesDigest(byte[] digest) {
        byte[] expected = new byte[digest.length];
        for (int i = 0; i < expected.length; ++i) {
            expected[i] = (byte) (Character.digit(sha256.charAt(i * 2), 16) * 16
                    + Character.digit(sha256.charAt(i * 2 + 1), 16));
        }
        return java.security.MessageDigest.isEqual(expected, digest);
    }
}
