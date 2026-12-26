package org.json;

import java.util.ArrayList;
import java.util.Collection;
import java.util.List;

/**
 * Minimal pure-JVM org.json.JSONArray for running Android production logic tests
 * without android.jar's RuntimeException("Stub!") shells.
 */
public class JSONArray {
    private final List<Object> values;

    public JSONArray() {
        this.values = new ArrayList<>();
    }

    public JSONArray(Collection<?> copyFrom) {
        this.values = new ArrayList<>();
        if (copyFrom != null) {
            for (Object item : copyFrom) {
                values.add(item == null ? JSONObject.NULL : item);
            }
        }
    }

    public JSONArray(String json) throws JSONException {
        if (json == null) {
            throw new JSONException("JSON string is null");
        }
        Object parsed = new JSONObject.Parser(json).parseRoot();
        if (!(parsed instanceof JSONArray arr)) {
            throw new JSONException("Value is not a JSONArray");
        }
        this.values = arr.values;
    }

    JSONArray(List<Object> values) {
        this.values = values;
    }

    public int length() {
        return values.size();
    }

    public Object opt(int index) {
        if (index < 0 || index >= values.size()) {
            return null;
        }
        return values.get(index);
    }

    public Object get(int index) throws JSONException {
        if (index < 0 || index >= values.size()) {
            throw new JSONException("Index " + index + " out of range [0.." + values.size() + ")");
        }
        return values.get(index);
    }

    public JSONObject getJSONObject(int index) throws JSONException {
        Object value = get(index);
        if (value instanceof JSONObject obj) {
            return obj;
        }
        throw new JSONException("Value at " + index + " is not a JSONObject");
    }

    public JSONObject optJSONObject(int index) {
        Object value = opt(index);
        return value instanceof JSONObject obj ? obj : null;
    }

    public JSONArray optJSONArray(int index) {
        Object value = opt(index);
        return value instanceof JSONArray arr ? arr : null;
    }

    public String getString(int index) throws JSONException {
        Object value = get(index);
        if (value == JSONObject.NULL) {
            throw new JSONException("Value at " + index + " is null");
        }
        return String.valueOf(value);
    }

    public String optString(int index) {
        return optString(index, "");
    }

    public String optString(int index, String fallback) {
        Object value = opt(index);
        if (value == null || value == JSONObject.NULL) {
            return fallback;
        }
        return String.valueOf(value);
    }

    public int optInt(int index) {
        return optInt(index, 0);
    }

    public int optInt(int index, int fallback) {
        Integer coerced = JSONObject.toInteger(opt(index));
        return coerced != null ? coerced : fallback;
    }

    public long optLong(int index) {
        return optLong(index, 0L);
    }

    public long optLong(int index, long fallback) {
        Long coerced = JSONObject.toLong(opt(index));
        return coerced != null ? coerced : fallback;
    }

    public boolean optBoolean(int index) {
        return optBoolean(index, false);
    }

    public boolean optBoolean(int index, boolean fallback) {
        Boolean coerced = JSONObject.toBoolean(opt(index));
        return coerced != null ? coerced : fallback;
    }

    public JSONArray put(Object value) {
        values.add(value == null ? JSONObject.NULL : value);
        return this;
    }

    public JSONArray put(int value) {
        values.add(value);
        return this;
    }

    public JSONArray put(long value) {
        values.add(value);
        return this;
    }

    public JSONArray put(boolean value) {
        values.add(value);
        return this;
    }

    @Override
    public String toString() {
        StringBuilder out = new StringBuilder();
        out.append('[');
        for (int i = 0; i < values.size(); i++) {
            if (i > 0) {
                out.append(',');
            }
            JSONObject.appendValue(out, values.get(i));
        }
        out.append(']');
        return out.toString();
    }
}
