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
            if (!matchesReleaseVersion(artifactVersion, version)) return null;
            String filename = entry.optString("filename");
            String signedName = "crossdeck-android-arm64-v" + artifactVersion + ".apk";
            if (!signedName.equals(filename)) return null;
            String url = entry.optString("url");
            if (!url.startsWith(DOWNLOAD_BASE) || !url.endsWith("/" + filename)) return null;
            int tagEnd = url.length() - filename.length() - 1;
            if (tagEnd <= DOWNLOAD_BASE.length()) return null;
            String tag = url.substring(DOWNLOAD_BASE.length(), tagEnd);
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

    static boolean matchesReleaseVersion(String artifactVersion, String releaseVersion) {
        if (artifactVersion == null || releaseVersion == null || releaseVersion.isEmpty()) return false;
        if (artifactVersion.equals(releaseVersion)) return true;
        int prefixLength = releaseVersion.length();
        if (hasTrailingCompactDate(releaseVersion)
                || artifactVersion.length() != prefixLength + 9
                || !artifactVersion.startsWith(releaseVersion)
                || artifactVersion.charAt(prefixLength) != '-') {
            return false;
        }
        return isValidCompactDate(artifactVersion, prefixLength + 1);
    }

    private static boolean hasTrailingCompactDate(String value) {
        int len = value.length();
        return len >= 9 && value.charAt(len - 9) == '-' && isValidCompactDate(value, len - 8);
    }

    private static boolean isValidCompactDate(String value, int offset) {
        for (int i = 0; i < 8; ++i) {
            char ch = value.charAt(offset + i);
            if (ch < '0' || ch > '9') return false;
        }
        int year = parseDigits(value, offset, 4);
        int month = parseDigits(value, offset + 4, 2);
        int day = parseDigits(value, offset + 6, 2);
        if (year < 1 || month < 1 || month > 12 || day < 1) return false;
        return day <= daysInMonth(year, month);
    }

    private static int parseDigits(String value, int offset, int length) {
        int result = 0;
        for (int i = 0; i < length; ++i) {
            result = result * 10 + (value.charAt(offset + i) - '0');
        }
        return result;
    }

    private static int daysInMonth(int year, int month) {
        return switch (month) {
            case 2 -> ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0)) ? 29 : 28;
            case 4, 6, 9, 11 -> 30;
            default -> 31;
        };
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
