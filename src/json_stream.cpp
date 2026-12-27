#include "whatif/json_stream.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <variant>

namespace whatif {

bool parse_duration_ns(std::string_view text, DurationNs& out) noexcept {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    if (text.empty()) {
        return false;
    }

    std::size_t pos = 0;
    if (text[pos] == '+' || text[pos] == '-') {
        ++pos;
    }
    std::size_t num_start = 0;
    bool has_digit = false;
    bool has_dot = false;
    while (pos < text.size()) {
        char c = text[pos];
        if (std::isdigit(static_cast<unsigned char>(c))) {
            has_digit = true;
            ++pos;
        } else if (c == '.' && !has_dot) {
            has_dot = true;
            ++pos;
        } else {
            break;
        }
    }
    if (!has_digit) {
        return false;
    }

    std::string num_str(text.substr(num_start, pos - num_start));
    std::string_view unit = text.substr(pos);
    while (!unit.empty() && std::isspace(static_cast<unsigned char>(unit.front()))) {
        unit.remove_prefix(1);
    }

    char* endp = nullptr;
    double value = std::strtod(num_str.c_str(), &endp);
    if (!endp || *endp != '\0' || !std::isfinite(value)) {
        return false;
    }

    double mult = 1.0;
    if (unit.empty() || unit == "ns") {
        mult = 1.0;
    } else if (unit == "us" || unit == "µs") {
        mult = 1e3;
    } else if (unit == "ms") {
        mult = 1e6;
    } else if (unit == "s") {
        mult = 1e9;
    } else if (unit == "m") {
        mult = 60.0 * 1e9;
    } else {
        return false;
    }

    double ns = value * mult;
    if (!std::isfinite(ns)) {
        return false;
    }
    out = static_cast<DurationNs>(std::llround(ns));
    return true;
}

std::string format_duration_ns(double ns) {
    std::ostringstream oss;
    oss << std::fixed;
    double abs_ns = std::fabs(ns);
    if (abs_ns >= 1e9) {
        oss << std::setprecision(2) << (ns / 1e9) << "s";
    } else if (abs_ns >= 1e6) {
        oss << std::setprecision(2) << (ns / 1e6) << "ms";
    } else if (abs_ns >= 1e3) {
        oss << std::setprecision(1) << (ns / 1e3) << "us";
    } else {
        oss << std::setprecision(0) << ns << "ns";
    }
    return oss.str();
}

bool wildcard_match(std::string_view pattern, std::string_view text) noexcept {
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star = std::string_view::npos;
    std::size_t match = 0;

    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            match = t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++match;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

namespace {

struct JsonValue {
    using Array = std::vector<JsonValue>;
    using Object = std::unordered_map<std::string, JsonValue>;
    std::variant<std::nullptr_t, bool, double, int64_t, std::string, Array, Object> data;

    bool is_object() const noexcept { return std::holds_alternative<Object>(data); }
    bool is_array() const noexcept { return std::holds_alternative<Array>(data); }
    bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }

    const Object* as_object() const noexcept { return std::get_if<Object>(&data); }
    const Array* as_array() const noexcept { return std::get_if<Array>(&data); }
    const std::string* as_string() const noexcept { return std::get_if<std::string>(&data); }

    const JsonValue* get(const std::string& key) const noexcept {
        auto* obj = as_object();
        if (!obj) {
            return nullptr;
        }
        auto it = obj->find(key);
        return it == obj->end() ? nullptr : &it->second;
    }

    std::string to_string_or(const std::string& fallback = "") const {
        if (auto* s = std::get_if<std::string>(&data)) {
            return *s;
        }
        if (auto* i = std::get_if<int64_t>(&data)) {
            return std::to_string(*i);
        }
        if (auto* d = std::get_if<double>(&data)) {
            return std::to_string(static_cast<int64_t>(*d));
        }
        return fallback;
    }

    bool to_int64(int64_t& out) const noexcept {
        if (auto* i = std::get_if<int64_t>(&data)) {
            out = *i;
            return true;
        }
        if (auto* d = std::get_if<double>(&data)) {
            if (!std::isfinite(*d)) {
                return false;
            }
            out = static_cast<int64_t>(std::llround(*d));
            return true;
        }
        if (auto* s = std::get_if<std::string>(&data)) {
            if (s->empty()) {
                return false;
            }
            char* endp = nullptr;
            long long val = std::strtoll(s->c_str(), &endp, 10);
            if (endp && *endp == '\0') {
                out = static_cast<int64_t>(val);
                return true;
            }
            double dval = std::strtod(s->c_str(), &endp);
            if (endp && *endp == '\0' && std::isfinite(dval)) {
                out = static_cast<int64_t>(std::llround(dval));
                return true;
            }
            DurationNs parsed = 0;
            if (parse_duration_ns(*s, parsed)) {
                out = parsed;
                return true;
            }
        }
        return false;
    }
};

class StreamReader {
public:
    explicit StreamReader(std::istream& in) : in_(in) {}

    int peek() {
        if (has_buf_) {
            return buf_;
        }
        buf_ = in_.get();
        has_buf_ = true;
        return buf_;
    }

    int get() {
        if (has_buf_) {
            has_buf_ = false;
            if (buf_ == '\n') {
                ++line_;
            }
            return buf_;
        }
        int c = in_.get();
        if (c == '\n') {
            ++line_;
        }
        return c;
    }

    void skip_ws() {
        while (true) {
            int c = peek();
            if (c == EOF) {
                break;
            }
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                get();
            } else {
                break;
            }
        }
    }

    std::size_t line() const noexcept { return line_; }

    bool parse_value(JsonValue& out, std::string& error, int depth = 0) {
        if (depth > 64) {
            error = "JSON nesting depth exceeded at line " + std::to_string(line_);
            return false;
        }
        skip_ws();
        int c = peek();
        if (c == EOF) {
            error = "Unexpected EOF at line " + std::to_string(line_);
            return false;
        }
        if (c == '{') {
            return parse_object(out, error, depth + 1);
        }
        if (c == '[') {
            return parse_array(out, error, depth + 1);
        }
        if (c == '"') {
            std::string s;
            if (!parse_string(s, error)) {
                return false;
            }
            out.data = std::move(s);
            return true;
        }
        if (c == 't') {
            return parse_literal("true", true, out, error);
        }
        if (c == 'f') {
            return parse_literal("false", false, out, error);
        }
        if (c == 'n') {
            if (!consume_literal("null", error)) {
                return false;
            }
            out.data = nullptr;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parse_number(out, error);
        }
        error = std::string("Unexpected character '") + static_cast<char>(c) +
                "' at line " + std::to_string(line_);
        return false;
    }

private:
    std::istream& in_;
    bool has_buf_ = false;
    int buf_ = EOF;
    std::size_t line_ = 1;

    bool consume_literal(const char* lit, std::string& error) {
        for (const char* p = lit; *p; ++p) {
            if (get() != *p) {
                error = std::string("Invalid literal (expected ") + lit +
                        ") at line " + std::to_string(line_);
                return false;
            }
        }
        return true;
    }

    bool parse_literal(const char* lit, bool val, JsonValue& out, std::string& error) {
        if (!consume_literal(lit, error)) {
            return false;
        }
        out.data = val;
        return true;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(uint32_t& value) {
        value = 0;
        for (int i = 0; i < 4; ++i) {
            int c = get();
            value <<= 4;
            if (c >= '0' && c <= '9') {
                value |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                value |= static_cast<uint32_t>(10 + c - 'a');
            } else if (c >= 'A' && c <= 'F') {
                value |= static_cast<uint32_t>(10 + c - 'A');
            } else {
                return false;
            }
        }
        return true;
    }

    bool parse_string(std::string& out, std::string& error) {
        if (get() != '"') {
            error = "Expected '\"' at line " + std::to_string(line_);
            return false;
        }
        out.clear();
        while (true) {
            int c = get();
            if (c == EOF) {
                error = "Unterminated string at line " + std::to_string(line_);
                return false;
            }
            if (c == '"') {
                return true;
            }
            if (c == '\\') {
                int esc = get();
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) {
                            error = "Invalid unicode escape at line " + std::to_string(line_);
                            return false;
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (get() == '\\' && get() == 'u') {
                                uint32_t low = 0;
                                if (parse_hex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                                    cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                }
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        error = "Invalid escape sequence at line " + std::to_string(line_);
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }

    bool parse_number(JsonValue& out, std::string& error) {
        std::string raw;
        bool is_float = false;
        if (peek() == '-') {
            raw.push_back(static_cast<char>(get()));
        }
        while (true) {
            int c = peek();
            if (c != EOF && std::isdigit(static_cast<unsigned char>(c))) {
                raw.push_back(static_cast<char>(get()));
            } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
                if ((c == '+' || c == '-') && (raw.empty() || (raw.back() != 'e' && raw.back() != 'E'))) {
                    break;
                }
                is_float = true;
                raw.push_back(static_cast<char>(get()));
            } else {
                break;
            }
        }
        if (raw.empty() || raw == "-") {
            error = "Invalid number at line " + std::to_string(line_);
            return false;
        }
        char* endp = nullptr;
        if (!is_float) {
            long long iv = std::strtoll(raw.c_str(), &endp, 10);
            if (endp && *endp == '\0') {
                out.data = static_cast<int64_t>(iv);
                return true;
            }
        }
        double dv = std::strtod(raw.c_str(), &endp);
        if (!endp || *endp != '\0' || !std::isfinite(dv)) {
            error = "Invalid number '" + raw + "' at line " + std::to_string(line_);
            return false;
        }
        out.data = dv;
        return true;
    }

    bool parse_array(JsonValue& out, std::string& error, int depth) {
        if (get() != '[') {
            error = "Expected '[' at line " + std::to_string(line_);
            return false;
        }
        JsonValue::Array arr;
        skip_ws();
        if (peek() == ']') {
            get();
            out.data = std::move(arr);
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!parse_value(elem, error, depth)) {
                return false;
            }
            arr.push_back(std::move(elem));
            skip_ws();
            int c = get();
            if (c == ']') {
                out.data = std::move(arr);
                return true;
            }
            if (c != ',') {
                error = "Expected ',' or ']' at line " + std::to_string(line_);
                return false;
            }
        }
    }

    bool parse_object(JsonValue& out, std::string& error, int depth) {
        if (get() != '{') {
            error = "Expected '{' at line " + std::to_string(line_);
            return false;
        }
        JsonValue::Object obj;
        skip_ws();
        if (peek() == '}') {
            get();
            out.data = std::move(obj);
            return true;
        }
        while (true) {
            skip_ws();
            std::string key;
            if (!parse_string(key, error)) {
                return false;
            }
            skip_ws();
            if (get() != ':') {
                error = "Expected ':' at line " + std::to_string(line_);
                return false;
            }
            JsonValue val;
            if (!parse_value(val, error, depth)) {
                return false;
            }
            obj.insert_or_assign(std::move(key), std::move(val));
            skip_ws();
            int c = get();
            if (c == '}') {
                out.data = std::move(obj);
                return true;
            }
            if (c != ',') {
                error = "Expected ',' or '}' at line " + std::to_string(line_);
                return false;
            }
        }
    }
};

std::string extract_otlp_attr_string(const JsonValue* attrs, const std::string& target_key) {
    if (!attrs || !attrs->is_array()) {
        return "";
    }
    for (const auto& item : *attrs->as_array()) {
        const auto* k = item.get("key");
        const auto* v = item.get("value");
        if (!k || !v || k->to_string_or() != target_key) {
            continue;
        }
        if (const auto* sv = v->get("stringValue")) {
            return sv->to_string_or();
        }
        if (const auto* iv = v->get("intValue")) {
            return iv->to_string_or();
        }
    }
    return "";
}

void append_links(const JsonValue* links_val, Span& span) {
    if (!links_val || !links_val->is_array()) {
        return;
    }
    for (const auto& lv : *links_val->as_array()) {
        SpanLink link;
        if (const auto* tid = lv.get("trace_id")) {
            link.trace_id = tid->to_string_or();
        } else if (const auto* tid2 = lv.get("traceId")) {
            link.trace_id = tid2->to_string_or();
        }
        if (const auto* sid = lv.get("span_id")) {
            link.span_id = sid->to_string_or();
        } else if (const auto* sid2 = lv.get("spanId")) {
            link.span_id = sid2->to_string_or();
        }
        if (const auto* kind = lv.get("kind")) {
            link.kind = kind->to_string_or("follows_from");
        } else if (const auto* attrs = lv.get("attributes")) {
            link.kind = extract_otlp_attr_string(attrs, "link.kind");
            if (link.kind.empty()) {
                link.kind = "follows_from";
            }
        } else {
            link.kind = "follows_from";
        }
        if (!link.span_id.empty()) {
            span.links.push_back(std::move(link));
        }
    }
}

bool decode_compact_span(const JsonValue& obj, Span& out) {
    const auto* trace_id = obj.get("trace_id");
    const auto* span_id = obj.get("span_id");
    const auto* start_v = obj.get("start_ns");
    const auto* end_v = obj.get("end_ns");
    if (!trace_id || !span_id || !start_v || !end_v) {
        return false;
    }
    out.trace_id = trace_id->to_string_or();
    out.span_id = span_id->to_string_or();
    if (out.trace_id.empty() || out.span_id.empty()) {
        return false;
    }
    if (!start_v->to_int64(out.start_ns) || !end_v->to_int64(out.end_ns)) {
        return false;
    }
    if (const auto* pid = obj.get("parent_id")) {
        out.parent_id = pid->to_string_or();
    }
    if (const auto* svc = obj.get("service")) {
        out.service = svc->to_string_or("unknown");
    } else {
        out.service = "unknown";
    }
    if (const auto* op = obj.get("operation")) {
        out.operation = op->to_string_or("op");
    } else if (const auto* name = obj.get("name")) {
        out.operation = name->to_string_or("op");
    } else {
        out.operation = "op";
    }
    if (const auto* cohort = obj.get("cohort")) {
        out.cohort = cohort->to_string_or();
    } else if (const auto* tags = obj.get("tags")) {
        if (const auto* tc = tags->get("cohort")) {
            out.cohort = tc->to_string_or();
        }
    }
    append_links(obj.get("links"), out);
    return true;
}

void ingest_otlp(const JsonValue& root,
                 std::vector<Span>& out_spans,
                 std::size_t& skipped) {
    const auto* rs_arr = root.get("resourceSpans");
    if (!rs_arr || !rs_arr->is_array()) {
        return;
    }
    for (const auto& rs : *rs_arr->as_array()) {
        std::string service = "unknown";
        std::string resource_cohort;
        if (const auto* resource = rs.get("resource")) {
            const auto* attrs = resource->get("attributes");
            std::string svc = extract_otlp_attr_string(attrs, "service.name");
            if (!svc.empty()) {
                service = std::move(svc);
            }
            resource_cohort = extract_otlp_attr_string(attrs, "deployment.cohort");
            if (resource_cohort.empty()) {
                resource_cohort = extract_otlp_attr_string(attrs, "cohort");
            }
        }
        const auto* ss_arr = rs.get("scopeSpans");
        if (!ss_arr) {
            ss_arr = rs.get("instrumentationLibrarySpans");
        }
        if (!ss_arr || !ss_arr->is_array()) {
            continue;
        }
        for (const auto& ss : *ss_arr->as_array()) {
            const auto* spans = ss.get("spans");
            if (!spans || !spans->is_array()) {
                continue;
            }
            for (const auto& sp : *spans->as_array()) {
                const auto* tid = sp.get("traceId");
                const auto* sid = sp.get("spanId");
                const auto* st = sp.get("startTimeUnixNano");
                const auto* et = sp.get("endTimeUnixNano");
                if (!tid || !sid || !st || !et) {
                    ++skipped;
                    continue;
                }
                Span s;
                s.trace_id = tid->to_string_or();
                s.span_id = sid->to_string_or();
                if (s.trace_id.empty() || s.span_id.empty() ||
                    !st->to_int64(s.start_ns) || !et->to_int64(s.end_ns)) {
                    ++skipped;
                    continue;
                }
                if (const auto* pid = sp.get("parentSpanId")) {
                    s.parent_id = pid->to_string_or();
                }
                s.service = service;
                if (const auto* name = sp.get("name")) {
                    s.operation = name->to_string_or("op");
                } else {
                    s.operation = "op";
                }
                std::string span_cohort = extract_otlp_attr_string(sp.get("attributes"), "cohort");
                s.cohort = !span_cohort.empty() ? std::move(span_cohort) : resource_cohort;
                append_links(sp.get("links"), s);
                out_spans.push_back(std::move(s));
            }
        }
    }
}

void group_spans_to_traces(std::vector<Span>&& spans, std::vector<Trace>& traces) {
    std::unordered_map<std::string, std::size_t> index;
    index.reserve(spans.size() / 4 + 1);
    for (auto& s : spans) {
        auto [it, inserted] = index.emplace(s.trace_id, traces.size());
        if (inserted) {
            Trace t;
            t.trace_id = s.trace_id;
            t.cohort = s.cohort;
            traces.push_back(std::move(t));
        } else if (traces[it->second].cohort.empty() && !s.cohort.empty()) {
            traces[it->second].cohort = s.cohort;
        }
        traces[it->second].spans.push_back(std::move(s));
    }
}

}

bool JsonTraceParser::parse_stream(std::istream& in,
                                   std::vector<Trace>& traces,
                                   std::string& error,
                                   ParseStats* stats) {
    traces.clear();
    error.clear();
    StreamReader reader(in);
    std::vector<Span> all_spans;
    ParseStats local_stats;

    while (true) {
        reader.skip_ws();
        if (reader.peek() == EOF) {
            break;
        }
        JsonValue val;
        if (!reader.parse_value(val, error)) {
            return false;
        }
        if (val.is_object()) {
            if (val.get("resourceSpans")) {
                local_stats.detected_otlp = true;
                ingest_otlp(val, all_spans, local_stats.skipped_records);
            } else if (const auto* arr = val.get("spans"); arr && arr->is_array()) {
                for (const auto& item : *arr->as_array()) {
                    Span s;
                    if (decode_compact_span(item, s)) {
                        all_spans.push_back(std::move(s));
                    } else {
                        ++local_stats.skipped_records;
                    }
                }
            } else {
                Span s;
                if (decode_compact_span(val, s)) {
                    all_spans.push_back(std::move(s));
                } else {
                    ++local_stats.skipped_records;
                }
            }
        } else if (val.is_array()) {
            for (const auto& item : *val.as_array()) {
                if (item.is_object() && item.get("resourceSpans")) {
                    local_stats.detected_otlp = true;
                    ingest_otlp(item, all_spans, local_stats.skipped_records);
                } else {
                    Span s;
                    if (decode_compact_span(item, s)) {
                        all_spans.push_back(std::move(s));
                    } else {
                        ++local_stats.skipped_records;
                    }
                }
            }
        } else {
            ++local_stats.skipped_records;
        }
    }

    local_stats.spans_parsed = all_spans.size();
    group_spans_to_traces(std::move(all_spans), traces);
    local_stats.traces_parsed = traces.size();
    if (stats) {
        *stats = local_stats;
    }
    return true;
}

bool JsonTraceParser::parse_string(const std::string& content,
                                   std::vector<Trace>& traces,
                                   std::string& error,
                                   ParseStats* stats) {
    std::istringstream iss(content);
    return parse_stream(iss, traces, error, stats);
}

bool JsonTraceParser::parse_file(const std::string& path,
                                 std::vector<Trace>& traces,
                                 std::string& error,
                                 ParseStats* stats) {
    std::ifstream ifs(path);
    if (!ifs) {
        error = "Failed to open input file: " + path;
        return false;
    }
    return parse_stream(ifs, traces, error, stats);
}

}
