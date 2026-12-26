package org.json;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Minimal pure-JVM org.json.JSONObject for running Android production logic tests
 * without android.jar's RuntimeException("Stub!") shells.
 */
public class JSONObject {
    public static final Object NULL = new Object() {
        @Override
        public boolean equals(Object other) {
            return other == null || other == this;
        }

        @Override
        public int hashCode() {
            return 0;
        }

        @Override
        public String toString() {
            return "null";
        }
    };

    private final Map<String, Object> entries;

    public JSONObject() {
        this.entries = new LinkedHashMap<>();
    }

    public JSONObject(String json) throws JSONException {
        if (json == null) {
            throw new JSONException("JSON string is null");
        }
        Object parsed = new Parser(json).parseRoot();
        if (!(parsed instanceof JSONObject obj)) {
            throw new JSONException("Value is not a JSONObject");
        }
        this.entries = obj.entries;
    }

    JSONObject(Map<String, Object> entries) {
        this.entries = entries;
    }

    public int length() {
        return entries.size();
    }

    public boolean has(String name) {
        return name != null && entries.containsKey(name);
    }

    public boolean isNull(String name) {
        Object value = entries.get(name);
        return value == null || value == NULL;
    }

    public Object opt(String name) {
        return name == null ? null : entries.get(name);
    }

    public Object get(String name) throws JSONException {
        if (name == null || !entries.containsKey(name)) {
            throw new JSONException("No value for " + name);
        }
        return entries.get(name);
    }

    public JSONObject getJSONObject(String name) throws JSONException {
        Object value = get(name);
        if (value instanceof JSONObject obj) {
            return obj;
        }
        throw new JSONException("Value for " + name + " is not a JSONObject");
    }

    public JSONObject optJSONObject(String name) {
        Object value = opt(name);
        return value instanceof JSONObject obj ? obj : null;
    }

    public JSONArray getJSONArray(String name) throws JSONException {
        Object value = get(name);
        if (value instanceof JSONArray arr) {
            return arr;
        }
        throw new JSONException("Value for " + name + " is not a JSONArray");
    }

    public JSONArray optJSONArray(String name) {
        Object value = opt(name);
        return value instanceof JSONArray arr ? arr : null;
    }

    public String getString(String name) throws JSONException {
        Object value = get(name);
        if (value == NULL) {
            throw new JSONException("Value for " + name + " is null");
        }
        return String.valueOf(value);
    }

    public String optString(String name) {
        return optString(name, "");
    }

    public String optString(String name, String fallback) {
        Object value = opt(name);
        if (value == null || value == NULL) {
            return fallback;
        }
        return String.valueOf(value);
    }

    public int getInt(String name) throws JSONException {
        Integer coerced = toInteger(get(name));
        if (coerced == null) {
            throw new JSONException("Value for " + name + " cannot be converted to int");
        }
        return coerced;
    }

    public int optInt(String name) {
        return optInt(name, 0);
    }

    public int optInt(String name, int fallback) {
        Integer coerced = toInteger(opt(name));
        return coerced != null ? coerced : fallback;
    }

    public long getLong(String name) throws JSONException {
        Long coerced = toLong(get(name));
        if (coerced == null) {
            throw new JSONException("Value for " + name + " cannot be converted to long");
        }
        return coerced;
    }

    public long optLong(String name) {
        return optLong(name, 0L);
    }

    public long optLong(String name, long fallback) {
        Long coerced = toLong(opt(name));
        return coerced != null ? coerced : fallback;
    }

    public double getDouble(String name) throws JSONException {
        Double coerced = toDouble(get(name));
        if (coerced == null) {
            throw new JSONException("Value for " + name + " cannot be converted to double");
        }
        return coerced;
    }

    public double optDouble(String name) {
        return optDouble(name, Double.NaN);
    }

    public double optDouble(String name, double fallback) {
        Double coerced = toDouble(opt(name));
        return coerced != null ? coerced : fallback;
    }

    public boolean getBoolean(String name) throws JSONException {
        Boolean coerced = toBoolean(get(name));
        if (coerced == null) {
            throw new JSONException("Value for " + name + " cannot be converted to boolean");
        }
        return coerced;
    }

    public boolean optBoolean(String name) {
        return optBoolean(name, false);
    }

    public boolean optBoolean(String name, boolean fallback) {
        Boolean coerced = toBoolean(opt(name));
        return coerced != null ? coerced : fallback;
    }

    public JSONObject put(String name, Object value) throws JSONException {
        if (name == null) {
            throw new JSONException("Key cannot be null");
        }
        if (value == null) {
            entries.remove(name);
            return this;
        }
        if (value instanceof Double d && (!Double.isFinite(d))) {
            throw new JSONException("Forbidden numeric value: " + d);
        }
        if (value instanceof Float f && (!Float.isFinite(f))) {
            throw new JSONException("Forbidden numeric value: " + f);
        }
        entries.put(name, value);
        return this;
    }

    public JSONObject put(String name, boolean value) throws JSONException {
        return put(name, Boolean.valueOf(value));
    }

    public JSONObject put(String name, int value) throws JSONException {
        return put(name, Integer.valueOf(value));
    }

    public JSONObject put(String name, long value) throws JSONException {
        return put(name, Long.valueOf(value));
    }

    public JSONObject put(String name, double value) throws JSONException {
        if (!Double.isFinite(value)) {
            throw new JSONException("Forbidden numeric value: " + value);
        }
        return put(name, Double.valueOf(value));
    }

    @Override
    public String toString() {
        StringBuilder out = new StringBuilder();
        out.append('{');
        boolean first = true;
        for (Map.Entry<String, Object> entry : entries.entrySet()) {
            if (!first) {
                out.append(',');
            }
            first = false;
            appendString(out, entry.getKey());
            out.append(':');
            appendValue(out, entry.getValue());
        }
        out.append('}');
        return out.toString();
    }

    static Integer toInteger(Object value) {
        if (value instanceof Integer i) return i;
        if (value instanceof Number n) return n.intValue();
        if (value instanceof String s) {
            try {
                return (int) Double.parseDouble(s);
            } catch (NumberFormatException ignored) {
                return null;
            }
        }
        return null;
    }

    static Long toLong(Object value) {
        if (value instanceof Long l) return l;
        if (value instanceof Integer i) return i.longValue();
        if (value instanceof Number n) return n.longValue();
        if (value instanceof String s) {
            try {
                return Long.parseLong(s);
            } catch (NumberFormatException ignored) {
                try {
                    return (long) Double.parseDouble(s);
                } catch (NumberFormatException ignored2) {
                    return null;
                }
            }
        }
        return null;
    }

    static Double toDouble(Object value) {
        if (value instanceof Double d) return d;
        if (value instanceof Number n) return n.doubleValue();
        if (value instanceof String s) {
            try {
                return Double.valueOf(s);
            } catch (NumberFormatException ignored) {
                return null;
            }
        }
        return null;
    }

    static Boolean toBoolean(Object value) {
        if (value instanceof Boolean b) return b;
        if (value instanceof String s) {
            if ("true".equalsIgnoreCase(s)) return Boolean.TRUE;
            if ("false".equalsIgnoreCase(s)) return Boolean.FALSE;
        }
        return null;
    }

    static void appendValue(StringBuilder out, Object value) {
        if (value == null || value == NULL) {
            out.append("null");
        } else if (value instanceof JSONObject || value instanceof JSONArray
                || value instanceof Number || value instanceof Boolean) {
            out.append(value.toString());
        } else {
            appendString(out, value.toString());
        }
    }

    static void appendString(StringBuilder out, String text) {
        out.append('"');
        for (int i = 0; i < text.length(); i++) {
            char ch = text.charAt(i);
            switch (ch) {
                case '"' -> out.append("\\\"");
                case '\\' -> out.append("\\\\");
                case '\b' -> out.append("\\b");
                case '\f' -> out.append("\\f");
                case '\n' -> out.append("\\n");
                case '\r' -> out.append("\\r");
                case '\t' -> out.append("\\t");
                default -> {
                    if (ch < 0x20) {
                        out.append(String.format("\\u%04x", (int) ch));
                    } else {
                        out.append(ch);
                    }
                }
            }
        }
        out.append('"');
    }

    static final class Parser {
        private final String input;
        private int pos;

        Parser(String input) {
            this.input = input;
        }

        Object parseRoot() throws JSONException {
            skipWhitespace();
            Object value = parseValue();
            skipWhitespace();
            if (pos != input.length()) {
                throw error("Trailing characters after JSON value");
            }
            return value;
        }

        private Object parseValue() throws JSONException {
            skipWhitespace();
            if (pos >= input.length()) {
                throw error("Unexpected end of JSON input");
            }
            char ch = input.charAt(pos);
            return switch (ch) {
                case '{' -> parseObject();
                case '[' -> parseArray();
                case '"' -> parseString();
                case 't' -> parseLiteral("true", Boolean.TRUE);
                case 'f' -> parseLiteral("false", Boolean.FALSE);
                case 'n' -> parseLiteral("null", NULL);
                default -> {
                    if (ch == '-' || (ch >= '0' && ch <= '9')) {
                        yield parseNumber();
                    }
                    throw error("Unexpected character '" + ch + "'");
                }
            };
        }

        private JSONObject parseObject() throws JSONException {
            expect('{');
            Map<String, Object> map = new LinkedHashMap<>();
            skipWhitespace();
            if (peek('}')) {
                pos++;
                return new JSONObject(map);
            }
            while (true) {
                skipWhitespace();
                if (pos >= input.length() || input.charAt(pos) != '"') {
                    throw error("Expected string key in object");
                }
                String key = parseString();
                skipWhitespace();
                expect(':');
                Object val = parseValue();
                map.put(key, val);
                skipWhitespace();
                if (peek(',')) {
                    pos++;
                    continue;
                }
                if (peek('}')) {
                    pos++;
                    return new JSONObject(map);
                }
                throw error("Expected ',' or '}' in object");
            }
        }

        private JSONArray parseArray() throws JSONException {
            expect('[');
            List<Object> list = new ArrayList<>();
            skipWhitespace();
            if (peek(']')) {
                pos++;
                return new JSONArray(list);
            }
            while (true) {
                list.add(parseValue());
                skipWhitespace();
                if (peek(',')) {
                    pos++;
                    continue;
                }
                if (peek(']')) {
                    pos++;
                    return new JSONArray(list);
                }
                throw error("Expected ',' or ']' in array");
            }
        }

        private String parseString() throws JSONException {
            expect('"');
            StringBuilder sb = new StringBuilder();
            while (pos < input.length()) {
                char ch = input.charAt(pos++);
                if (ch == '"') {
                    return sb.toString();
                }
                if (ch < 0x20) {
                    throw error("Unescaped control character in string");
                }
                if (ch == '\\') {
                    if (pos >= input.length()) {
                        throw error("Unterminated escape sequence");
                    }
                    char esc = input.charAt(pos++);
                    switch (esc) {
                        case '"' -> sb.append('"');
                        case '\\' -> sb.append('\\');
                        case '/' -> sb.append('/');
                        case 'b' -> sb.append('\b');
                        case 'f' -> sb.append('\f');
                        case 'n' -> sb.append('\n');
                        case 'r' -> sb.append('\r');
                        case 't' -> sb.append('\t');
                        case 'u' -> {
                            if (pos + 4 > input.length()) {
                                throw error("Incomplete unicode escape");
                            }
                            String hex = input.substring(pos, pos + 4);
                            pos += 4;
                            try {
                                sb.append((char) Integer.parseInt(hex, 16));
                            } catch (NumberFormatException e) {
                                throw error("Invalid unicode escape \\u" + hex);
                            }
                        }
                        default -> throw error("Invalid escape \\" + esc);
                    }
                } else {
                    sb.append(ch);
                }
            }
            throw error("Unterminated string");
        }

        private Number parseNumber() throws JSONException {
            int start = pos;
            if (peek('-')) {
                pos++;
            }
            if (pos >= input.length()) {
                throw error("Incomplete number");
            }
            if (input.charAt(pos) == '0') {
                pos++;
                if (pos < input.length() && input.charAt(pos) >= '0' && input.charAt(pos) <= '9') {
                    throw error("Leading zeros not allowed in JSON number");
                }
            } else if (input.charAt(pos) >= '1' && input.charAt(pos) <= '9') {
                while (pos < input.length() && input.charAt(pos) >= '0' && input.charAt(pos) <= '9') {
                    pos++;
                }
            } else {
                throw error("Invalid number");
            }
            boolean floating = false;
            if (peek('.')) {
                floating = true;
                pos++;
                int fracStart = pos;
                while (pos < input.length() && input.charAt(pos) >= '0' && input.charAt(pos) <= '9') {
                    pos++;
                }
                if (pos == fracStart) {
                    throw error("Expected digit after decimal point");
                }
            }
            if (peek('e') || peek('E')) {
                floating = true;
                pos++;
                if (peek('+') || peek('-')) {
                    pos++;
                }
                int expStart = pos;
                while (pos < input.length() && input.charAt(pos) >= '0' && input.charAt(pos) <= '9') {
                    pos++;
                }
                if (pos == expStart) {
                    throw error("Expected digit in exponent");
                }
            }
            String token = input.substring(start, pos);
            try {
                if (!floating) {
                    long value = Long.parseLong(token);
                    if (value >= Integer.MIN_VALUE && value <= Integer.MAX_VALUE) {
                        return (int) value;
                    }
                    return value;
                }
                double d = Double.parseDouble(token);
                if (!Double.isFinite(d)) {
                    throw error("Non-finite number " + token);
                }
                return d;
            } catch (NumberFormatException e) {
                try {
                    double d = Double.parseDouble(token);
                    if (!Double.isFinite(d)) {
                        throw error("Non-finite number " + token);
                    }
                    return d;
                } catch (NumberFormatException e2) {
                    throw error("Invalid number " + token);
                }
            }
        }

        private Object parseLiteral(String expected, Object value) throws JSONException {
            if (!input.startsWith(expected, pos)) {
                throw error("Expected " + expected);
            }
            pos += expected.length();
            return value;
        }

        private void skipWhitespace() {
            while (pos < input.length()) {
                char ch = input.charAt(pos);
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                    pos++;
                } else {
                    break;
                }
            }
        }

        private boolean peek(char ch) {
            return pos < input.length() && input.charAt(pos) == ch;
        }

        private void expect(char ch) throws JSONException {
            if (!peek(ch)) {
                throw error("Expected '" + ch + "'");
            }
            pos++;
        }

        private JSONException error(String message) {
            return new JSONException(message + " at index " + pos);
        }
    }
}
