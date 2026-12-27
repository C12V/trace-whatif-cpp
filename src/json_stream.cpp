#include "whatif/json_stream.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <unordered_map>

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

    std::string num_str(text.substr(0, pos));
    std::string_view unit = text.substr(pos);
    while (!unit.empty() && std::isspace(static_cast<unsigned char>(unit.front()))) {
        unit.remove_prefix(1);
    }

    errno = 0;
    char* endp = nullptr;
    double value = std::strtod(num_str.c_str(), &endp);
    if (!endp || *endp != '\0' || errno == ERANGE || !std::isfinite(value)) {
        return false;
    }

    double mult = 1.0;
    if (unit.empty() || unit == "ns") {
        mult = 1.0;
    } else if (unit == "us" || unit == "\xc2\xb5s") {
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
    if (!std::isfinite(ns) ||
        ns > static_cast<double>(std::numeric_limits<DurationNs>::max()) ||
        ns < static_cast<double>(std::numeric_limits<DurationNs>::min())) {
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

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    static constexpr char kHex[] = "0123456789abcdef";
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0F]);
                    out.push_back(kHex[c & 0x0F]);
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    return out;
}

namespace {

constexpr int kMaxDepth = 64;

bool parse_int64_str(const std::string& raw, bool allow_duration, int64_t& out) noexcept {
    if (raw.empty()) {
        return false;
    }
    errno = 0;
    char* endp = nullptr;
    long long iv = std::strtoll(raw.c_str(), &endp, 10);
    if (endp && *endp == '\0') {
        if (errno == ERANGE) {
            return false;
        }
        out = static_cast<int64_t>(iv);
        return true;
    }
    errno = 0;
    double dv = std::strtod(raw.c_str(), &endp);
    if (endp && *endp == '\0') {
        if (errno == ERANGE || !std::isfinite(dv)) {
            return false;
        }
        if (dv > static_cast<double>(std::numeric_limits<int64_t>::max()) ||
            dv < static_cast<double>(std::numeric_limits<int64_t>::min())) {
            return false;
        }
        out = static_cast<int64_t>(std::llround(dv));
        return true;
    }
    if (allow_duration) {
        return parse_duration_ns(raw, out);
    }
    return false;
}

bool checked_us_to_ns(int64_t us, int64_t& ns) noexcept {
    constexpr int64_t kMaxUs = std::numeric_limits<int64_t>::max() / 1000;
    constexpr int64_t kMinUs = std::numeric_limits<int64_t>::min() / 1000;
    if (us > kMaxUs || us < kMinUs) {
        return false;
    }
    ns = us * 1000;
    return true;
}

bool checked_add_i64(int64_t a, int64_t b, int64_t& out) noexcept {
    if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) {
        return false;
    }
    if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) {
        return false;
    }
    out = a + b;
    return true;
}

class BufferedReader {
public:
    explicit BufferedReader(std::istream& in)
        : in_(in), buf_(JsonTraceParser::kBufferSize) {}

    int peek() {
        if (pos_ >= len_ && !refill()) {
            return EOF;
        }
        return static_cast<unsigned char>(buf_[pos_]);
    }

    int get() {
        if (pos_ >= len_ && !refill()) {
            return EOF;
        }
        int c = static_cast<unsigned char>(buf_[pos_++]);
        if (c == '\n') {
            ++line_;
        }
        return c;
    }

    void skip_ws() {
        while (true) {
            if (pos_ >= len_ && !refill()) {
                return;
            }
            while (pos_ < len_) {
                char c = buf_[pos_];
                if (c == ' ' || c == '\t' || c == '\r') {
                    ++pos_;
                } else if (c == '\n') {
                    ++pos_;
                    ++line_;
                } else {
                    return;
                }
            }
        }
    }

    std::size_t line() const noexcept { return line_; }

    bool read_string(std::string& out, std::string& error) {
        skip_ws();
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
                        if (!read_hex4(cp)) {
                            error = "Invalid unicode escape at line " + std::to_string(line_);
                            return false;
                        }
                        if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            error = "Orphan UTF-16 low surrogate at line " + std::to_string(line_);
                            return false;
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (get() != '\\' || get() != 'u') {
                                error = "Orphan UTF-16 high surrogate at line " + std::to_string(line_);
                                return false;
                            }
                            uint32_t low = 0;
                            if (!read_hex4(low) || low < 0xDC00 || low > 0xDFFF) {
                                error = "Invalid UTF-16 low surrogate at line " + std::to_string(line_);
                                return false;
                            }
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        error = "Invalid escape sequence at line " + std::to_string(line_);
                        return false;
                }
            } else if (c < 0x20) {
                error = "Unescaped control character in string at line " + std::to_string(line_);
                return false;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }

    bool read_number_raw(std::string& raw, std::string& error) {
        skip_ws();
        raw.clear();
        if (peek() == '-') {
            raw.push_back(static_cast<char>(get()));
        }
        bool has_digit = false;
        while (true) {
            int c = peek();
            if (c != EOF && std::isdigit(static_cast<unsigned char>(c))) {
                has_digit = true;
                raw.push_back(static_cast<char>(get()));
            } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
                if ((c == '+' || c == '-') &&
                    (raw.empty() || (raw.back() != 'e' && raw.back() != 'E'))) {
                    break;
                }
                raw.push_back(static_cast<char>(get()));
            } else {
                break;
            }
        }
        if (!has_digit || raw.empty() || raw == "-") {
            error = "Invalid number at line " + std::to_string(line_);
            return false;
        }
        return true;
    }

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

    bool read_scalar_as_string(std::string& out, bool& valid, std::string& error) {
        skip_ws();
        int c = peek();
        if (c == '"') {
            valid = true;
            return read_string(out, error);
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            valid = true;
            return read_number_raw(out, error);
        }
        if (c == 't') {
            if (!consume_literal("true", error)) return false;
            out = "true";
            valid = true;
            return true;
        }
        if (c == 'f') {
            if (!consume_literal("false", error)) return false;
            out = "false";
            valid = true;
            return true;
        }
        if (c == 'n') {
            if (!consume_literal("null", error)) return false;
            out.clear();
            valid = false;
            return true;
        }
        valid = false;
        return skip_value(error, 1);
    }

    bool read_int64_field(int64_t& out, bool& ok, bool allow_duration, std::string& error) {
        skip_ws();
        int c = peek();
        if (c == 'n') {
            if (!consume_literal("null", error)) return false;
            ok = false;
            return true;
        }
        std::string raw;
        if (c == '"') {
            if (!read_string(raw, error)) return false;
        } else if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            if (!read_number_raw(raw, error)) return false;
        } else {
            ok = false;
            return skip_value(error, 1);
        }
        if (!parse_int64_str(raw, allow_duration, out)) {
            error = "Integer overflow or invalid integer '" + raw + "' at line " + std::to_string(line_);
            return false;
        }
        ok = true;
        return true;
    }

    bool skip_value(std::string& error, int depth = 0) {
        if (depth > kMaxDepth) {
            error = "JSON nesting depth exceeded at line " + std::to_string(line_);
            return false;
        }
        skip_ws();
        int c = peek();
        if (c == EOF) {
            error = "Unexpected EOF at line " + std::to_string(line_);
            return false;
        }
        if (c == '"') {
            std::string discard;
            return read_string(discard, error);
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            std::string discard;
            return read_number_raw(discard, error);
        }
        if (c == 't') return consume_literal("true", error);
        if (c == 'f') return consume_literal("false", error);
        if (c == 'n') return consume_literal("null", error);
        if (c == '[') {
            get();
            skip_ws();
            if (peek() == ']') {
                get();
                return true;
            }
            while (true) {
                if (!skip_value(error, depth + 1)) return false;
                skip_ws();
                int sep = get();
                if (sep == ']') return true;
                if (sep != ',') {
                    error = "Expected ',' or ']' at line " + std::to_string(line_);
                    return false;
                }
            }
        }
        if (c == '{') {
            get();
            skip_ws();
            if (peek() == '}') {
                get();
                return true;
            }
            std::string k;
            while (true) {
                if (!read_string(k, error)) return false;
                skip_ws();
                if (get() != ':') {
                    error = "Expected ':' at line " + std::to_string(line_);
                    return false;
                }
                if (!skip_value(error, depth + 1)) return false;
                skip_ws();
                int sep = get();
                if (sep == '}') return true;
                if (sep != ',') {
                    error = "Expected ',' or '}' at line " + std::to_string(line_);
                    return false;
                }
            }
        }
        error = std::string("Unexpected character '") + static_cast<char>(c) +
                "' at line " + std::to_string(line_);
        return false;
    }

    template <typename Fn>
    bool for_each_object_field(Fn&& fn, std::string& error, int depth = 0) {
        if (depth > kMaxDepth) {
            error = "JSON nesting depth exceeded at line " + std::to_string(line_);
            return false;
        }
        skip_ws();
        if (get() != '{') {
            error = "Expected '{' at line " + std::to_string(line_);
            return false;
        }
        skip_ws();
        if (peek() == '}') {
            get();
            return true;
        }
        std::string key;
        while (true) {
            if (!read_string(key, error)) return false;
            skip_ws();
            if (get() != ':') {
                error = "Expected ':' at line " + std::to_string(line_);
                return false;
            }
            if (!fn(key, error, depth + 1)) return false;
            skip_ws();
            int sep = get();
            if (sep == '}') return true;
            if (sep != ',') {
                error = "Expected ',' or '}' at line " + std::to_string(line_);
                return false;
            }
        }
    }

    template <typename Fn>
    bool for_each_array_elem(Fn&& fn, std::string& error, int depth = 0) {
        if (depth > kMaxDepth) {
            error = "JSON nesting depth exceeded at line " + std::to_string(line_);
            return false;
        }
        skip_ws();
        if (get() != '[') {
            error = "Expected '[' at line " + std::to_string(line_);
            return false;
        }
        skip_ws();
        if (peek() == ']') {
            get();
            return true;
        }
        while (true) {
            if (!fn(error, depth + 1)) return false;
            skip_ws();
            int sep = get();
            if (sep == ']') return true;
            if (sep != ',') {
                error = "Expected ',' or ']' at line " + std::to_string(line_);
                return false;
            }
        }
    }

private:
    std::istream& in_;
    std::vector<char> buf_;
    std::size_t pos_ = 0;
    std::size_t len_ = 0;
    std::size_t line_ = 1;

    bool refill() {
        if (!in_) {
            return false;
        }
        in_.read(buf_.data(), static_cast<std::streamsize>(buf_.size()));
        len_ = static_cast<std::size_t>(in_.gcount());
        pos_ = 0;
        return len_ > 0;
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

    bool read_hex4(uint32_t& value) {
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
};

class StreamingTraceDecoder {
public:
    StreamingTraceDecoder(BufferedReader& r, std::vector<Span>& out_spans, ParseStats& stats)
        : r_(r), out_spans_(out_spans), stats_(stats) {}

    bool parse_root(std::string& error) {
        while (true) {
            r_.skip_ws();
            int c = r_.peek();
            if (c == EOF) {
                return true;
            }
            if (c == '{') {
                if (!parse_top_object(error, 0)) return false;
            } else if (c == '[') {
                if (!r_.for_each_array_elem([&](std::string& err, int depth) {
                    r_.skip_ws();
                    if (r_.peek() == '{') {
                        return parse_top_object(err, depth);
                    }
                    ++stats_.skipped_records;
                    return r_.skip_value(err, depth);
                }, error, 0)) {
                    return false;
                }
            } else {
                ++stats_.skipped_records;
                if (!r_.skip_value(error, 0)) return false;
            }
        }
    }

private:
    BufferedReader& r_;
    std::vector<Span>& out_spans_;
    ParseStats& stats_;

    struct PendingSpan {
        Span span;
        bool has_start_ns = false;
        bool has_end_ns = false;
        bool has_timestamp_us = false;
        bool has_duration_us = false;
        bool has_zipkin_hint = false;
        int64_t timestamp_us = 0;
        int64_t duration_us = 0;
        std::string process_id;
    };

    bool parse_otlp_attr_value(std::string& val, std::string& error, int depth) {
        val.clear();
        r_.skip_ws();
        if (r_.peek() != '{') {
            return r_.skip_value(error, depth);
        }
        return r_.for_each_object_field([&](const std::string& k, std::string& err, int d) {
            if (k == "stringValue" || k == "intValue") {
                bool valid = false;
                std::string tmp;
                if (!r_.read_scalar_as_string(tmp, valid, err)) return false;
                if (valid) val = std::move(tmp);
                return true;
            }
            return r_.skip_value(err, d);
        }, error, depth);
    }

    bool parse_otlp_attributes(std::string& service_name,
                               std::string& cohort,
                               std::string& link_kind,
                               std::string& error,
                               int depth) {
        r_.skip_ws();
        if (r_.peek() != '[') {
            return r_.skip_value(error, depth);
        }
        return r_.for_each_array_elem([&](std::string& err, int d) {
            r_.skip_ws();
            if (r_.peek() != '{') return r_.skip_value(err, d);
            std::string attr_key;
            std::string attr_val;
            if (!r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                if (k == "key") {
                    bool valid = false;
                    return r_.read_scalar_as_string(attr_key, valid, e2);
                }
                if (k == "value") {
                    return parse_otlp_attr_value(attr_val, e2, d2);
                }
                return r_.skip_value(e2, d2);
            }, err, d)) {
                return false;
            }
            if (attr_key == "service.name" && !attr_val.empty()) {
                service_name = std::move(attr_val);
            } else if ((attr_key == "deployment.cohort" || attr_key == "cohort") && !attr_val.empty()) {
                cohort = std::move(attr_val);
            } else if (attr_key == "link.kind" && !attr_val.empty()) {
                link_kind = std::move(attr_val);
            }
            return true;
        }, error, depth);
    }

    bool parse_links_array(std::vector<SpanLink>& links, std::string& error, int depth) {
        r_.skip_ws();
        if (r_.peek() != '[') {
            return r_.skip_value(error, depth);
        }
        return r_.for_each_array_elem([&](std::string& err, int d) {
            r_.skip_ws();
            if (r_.peek() != '{') return r_.skip_value(err, d);
            SpanLink link;
            std::string attr_kind;
            if (!r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                if (k == "trace_id" || k == "traceId") {
                    bool v = false;
                    return r_.read_scalar_as_string(link.trace_id, v, e2);
                }
                if (k == "span_id" || k == "spanId") {
                    bool v = false;
                    return r_.read_scalar_as_string(link.span_id, v, e2);
                }
                if (k == "kind") {
                    bool v = false;
                    return r_.read_scalar_as_string(link.kind, v, e2);
                }
                if (k == "attributes") {
                    std::string unused_svc, unused_cohort;
                    return parse_otlp_attributes(unused_svc, unused_cohort, attr_kind, e2, d2);
                }
                return r_.skip_value(e2, d2);
            }, err, d)) {
                return false;
            }
            if (link.kind.empty()) {
                link.kind = attr_kind.empty() ? "follows_from" : std::move(attr_kind);
            }
            if (!link.span_id.empty()) {
                links.push_back(std::move(link));
            }
            return true;
        }, error, depth);
    }

    bool parse_tags_cohort(std::string& cohort, std::string& error, int depth) {
        r_.skip_ws();
        if (r_.peek() == '{') {
            return r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                if (k == "cohort") {
                    bool v = false;
                    std::string tmp;
                    if (!r_.read_scalar_as_string(tmp, v, e2)) return false;
                    if (v && !tmp.empty()) cohort = std::move(tmp);
                    return true;
                }
                return r_.skip_value(e2, d2);
            }, error, depth);
        }
        if (r_.peek() == '[') {
            return r_.for_each_array_elem([&](std::string& e2, int d2) {
                r_.skip_ws();
                if (r_.peek() != '{') return r_.skip_value(e2, d2);
                std::string tk, tv;
                if (!r_.for_each_object_field([&](const std::string& k, std::string& e3, int d3) {
                    if (k == "key") {
                        bool v = false;
                        return r_.read_scalar_as_string(tk, v, e3);
                    }
                    if (k == "value") {
                        bool v = false;
                        return r_.read_scalar_as_string(tv, v, e3);
                    }
                    return r_.skip_value(e3, d3);
                }, e2, d2)) {
                    return false;
                }
                if (tk == "cohort" && !tv.empty()) {
                    cohort = std::move(tv);
                }
                return true;
            }, error, depth);
        }
        return r_.skip_value(error, depth);
    }

    bool parse_otlp_resource_spans(std::string& error, int depth) {
        r_.skip_ws();
        if (r_.peek() != '[') {
            return r_.skip_value(error, depth);
        }
        stats_.detected_otlp = true;
        return r_.for_each_array_elem([&](std::string& err, int d) {
            r_.skip_ws();
            if (r_.peek() != '{') return r_.skip_value(err, d);
            std::string service = "unknown";
            std::string resource_cohort;
            std::vector<Span> pending_rs;
            if (!r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                if (k == "resource") {
                    r_.skip_ws();
                    if (r_.peek() != '{') return r_.skip_value(e2, d2);
                    return r_.for_each_object_field([&](const std::string& rk, std::string& e3, int d3) {
                        if (rk == "attributes") {
                            std::string unused_lk;
                            return parse_otlp_attributes(service, resource_cohort, unused_lk, e3, d3);
                        }
                        return r_.skip_value(e3, d3);
                    }, e2, d2);
                }
                if (k == "scopeSpans" || k == "instrumentationLibrarySpans") {
                    r_.skip_ws();
                    if (r_.peek() != '[') return r_.skip_value(e2, d2);
                    return r_.for_each_array_elem([&](std::string& e3, int d3) {
                        r_.skip_ws();
                        if (r_.peek() != '{') return r_.skip_value(e3, d3);
                        return r_.for_each_object_field([&](const std::string& sk, std::string& e4, int d4) {
                            if (sk == "spans") {
                                return parse_otlp_spans_array(pending_rs, e4, d4);
                            }
                            return r_.skip_value(e4, d4);
                        }, e3, d3);
                    }, e2, d2);
                }
                return r_.skip_value(e2, d2);
            }, err, d)) {
                return false;
            }
            for (auto& sp : pending_rs) {
                if (sp.service.empty()) sp.service = service;
                if (sp.cohort.empty()) sp.cohort = resource_cohort;
                out_spans_.push_back(std::move(sp));
            }
            return true;
        }, error, depth);
    }

    bool parse_otlp_spans_array(std::vector<Span>& dst, std::string& error, int depth) {
        r_.skip_ws();
        if (r_.peek() != '[') {
            return r_.skip_value(error, depth);
        }
        return r_.for_each_array_elem([&](std::string& err, int d) {
            r_.skip_ws();
            if (r_.peek() != '{') {
                ++stats_.skipped_records;
                return r_.skip_value(err, d);
            }
            Span s;
            bool has_start = false;
            bool has_end = false;
            if (!r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                if (k == "traceId") {
                    bool v = false;
                    return r_.read_scalar_as_string(s.trace_id, v, e2);
                }
                if (k == "spanId") {
                    bool v = false;
                    return r_.read_scalar_as_string(s.span_id, v, e2);
                }
                if (k == "parentSpanId") {
                    bool v = false;
                    return r_.read_scalar_as_string(s.parent_id, v, e2);
                }
                if (k == "name") {
                    bool v = false;
                    return r_.read_scalar_as_string(s.operation, v, e2);
                }
                if (k == "startTimeUnixNano") {
                    return r_.read_int64_field(s.start_ns, has_start, true, e2);
                }
                if (k == "endTimeUnixNano") {
                    return r_.read_int64_field(s.end_ns, has_end, true, e2);
                }
                if (k == "attributes") {
                    std::string unused_svc, unused_lk;
                    return parse_otlp_attributes(unused_svc, s.cohort, unused_lk, e2, d2);
                }
                if (k == "links") {
                    return parse_links_array(s.links, e2, d2);
                }
                return r_.skip_value(e2, d2);
            }, err, d)) {
                return false;
            }
            if (s.trace_id.empty() || s.span_id.empty() || !has_start || !has_end) {
                ++stats_.skipped_records;
                return true;
            }
            if (s.operation.empty()) s.operation = "op";
            dst.push_back(std::move(s));
            return true;
        }, error, depth);
    }

    bool parse_jaeger_data(std::string& error, int depth) {
        r_.skip_ws();
        if (r_.peek() != '[') {
            return r_.skip_value(error, depth);
        }
        stats_.detected_jaeger = true;
        return r_.for_each_array_elem([&](std::string& err, int d) {
            r_.skip_ws();
            if (r_.peek() != '{') {
                ++stats_.skipped_records;
                return r_.skip_value(err, d);
            }
            std::string trace_id;
            std::unordered_map<std::string, std::string> processes;
            std::vector<PendingSpan> pending;
            if (!r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                if (k == "traceID" || k == "traceId") {
                    bool v = false;
                    return r_.read_scalar_as_string(trace_id, v, e2);
                }
                if (k == "processes") {
                    r_.skip_ws();
                    if (r_.peek() != '{') return r_.skip_value(e2, d2);
                    return r_.for_each_object_field([&](const std::string& pid, std::string& e3, int d3) {
                        r_.skip_ws();
                        if (r_.peek() != '{') return r_.skip_value(e3, d3);
                        std::string svc;
                        if (!r_.for_each_object_field([&](const std::string& pk, std::string& e4, int d4) {
                            if (pk == "serviceName") {
                                bool v = false;
                                return r_.read_scalar_as_string(svc, v, e4);
                            }
                            return r_.skip_value(e4, d4);
                        }, e3, d3)) {
                            return false;
                        }
                        if (!svc.empty()) {
                            processes.insert_or_assign(pid, std::move(svc));
                        }
                        return true;
                    }, e2, d2);
                }
                if (k == "spans") {
                    return parse_jaeger_spans(pending, e2, d2);
                }
                return r_.skip_value(e2, d2);
            }, err, d)) {
                return false;
            }
            for (auto& ps : pending) {
                if (ps.span.trace_id.empty()) ps.span.trace_id = trace_id;
                if (ps.span.service.empty()) {
                    auto it = processes.find(ps.process_id);
                    ps.span.service = (it != processes.end()) ? it->second : "unknown";
                }
                if (ps.span.operation.empty()) ps.span.operation = "op";
                int64_t start_ns = 0;
                int64_t dur_ns = 0;
                int64_t end_ns = 0;
                if (ps.span.trace_id.empty() || ps.span.span_id.empty() || !ps.has_timestamp_us ||
                    !checked_us_to_ns(ps.timestamp_us, start_ns) ||
                    !checked_us_to_ns(ps.has_duration_us ? ps.duration_us : 0, dur_ns) ||
                    !checked_add_i64(start_ns, dur_ns, end_ns)) {
                    ++stats_.skipped_records;
                    continue;
                }
                ps.span.start_ns = start_ns;
                ps.span.end_ns = end_ns;
                out_spans_.push_back(std::move(ps.span));
            }
            return true;
        }, error, depth);
    }

    bool parse_jaeger_spans(std::vector<PendingSpan>& pending, std::string& error, int depth) {
        r_.skip_ws();
        if (r_.peek() != '[') {
            return r_.skip_value(error, depth);
        }
        return r_.for_each_array_elem([&](std::string& err, int d) {
            r_.skip_ws();
            if (r_.peek() != '{') {
                ++stats_.skipped_records;
                return r_.skip_value(err, d);
            }
            PendingSpan ps;
            if (!r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                if (k == "traceID" || k == "traceId") {
                    bool v = false;
                    return r_.read_scalar_as_string(ps.span.trace_id, v, e2);
                }
                if (k == "spanID" || k == "spanId") {
                    bool v = false;
                    return r_.read_scalar_as_string(ps.span.span_id, v, e2);
                }
                if (k == "operationName" || k == "name") {
                    bool v = false;
                    return r_.read_scalar_as_string(ps.span.operation, v, e2);
                }
                if (k == "processID") {
                    bool v = false;
                    return r_.read_scalar_as_string(ps.process_id, v, e2);
                }
                if (k == "startTime") {
                    return r_.read_int64_field(ps.timestamp_us, ps.has_timestamp_us, false, e2);
                }
                if (k == "duration") {
                    return r_.read_int64_field(ps.duration_us, ps.has_duration_us, false, e2);
                }
                if (k == "tags") {
                    return parse_tags_cohort(ps.span.cohort, e2, d2);
                }
                if (k == "references") {
                    r_.skip_ws();
                    if (r_.peek() != '[') return r_.skip_value(e2, d2);
                    return r_.for_each_array_elem([&](std::string& e3, int d3) {
                        r_.skip_ws();
                        if (r_.peek() != '{') return r_.skip_value(e3, d3);
                        std::string ref_type, ref_tid, ref_sid;
                        if (!r_.for_each_object_field([&](const std::string& rk, std::string& e4, int d4) {
                            if (rk == "refType") {
                                bool v = false;
                                return r_.read_scalar_as_string(ref_type, v, e4);
                            }
                            if (rk == "traceID" || rk == "traceId") {
                                bool v = false;
                                return r_.read_scalar_as_string(ref_tid, v, e4);
                            }
                            if (rk == "spanID" || rk == "spanId") {
                                bool v = false;
                                return r_.read_scalar_as_string(ref_sid, v, e4);
                            }
                            return r_.skip_value(e4, d4);
                        }, e3, d3)) {
                            return false;
                        }
                        if (ref_type == "CHILD_OF" && ps.span.parent_id.empty() && !ref_sid.empty()) {
                            ps.span.parent_id = std::move(ref_sid);
                        } else if (ref_type == "FOLLOWS_FROM" && !ref_sid.empty()) {
                            ps.span.links.push_back(SpanLink{std::move(ref_tid), std::move(ref_sid), "follows_from"});
                        }
                        return true;
                    }, e2, d2);
                }
                return r_.skip_value(e2, d2);
            }, err, d)) {
                return false;
            }
            pending.push_back(std::move(ps));
            return true;
        }, error, depth);
    }

    bool finalize_pending_span(PendingSpan& ps) {
        if (ps.has_start_ns && ps.has_end_ns) {
            if (ps.span.trace_id.empty() || ps.span.span_id.empty()) {
                ++stats_.skipped_records;
                return false;
            }
            if (ps.span.service.empty()) ps.span.service = "unknown";
            if (ps.span.operation.empty()) ps.span.operation = "op";
            out_spans_.push_back(std::move(ps.span));
            return true;
        }
        if (ps.has_timestamp_us && ps.has_zipkin_hint) {
            int64_t start_ns = 0;
            int64_t dur_ns = 0;
            int64_t end_ns = 0;
            if (ps.span.trace_id.empty() || ps.span.span_id.empty() ||
                !checked_us_to_ns(ps.timestamp_us, start_ns) ||
                !checked_us_to_ns(ps.has_duration_us ? ps.duration_us : 0, dur_ns) ||
                !checked_add_i64(start_ns, dur_ns, end_ns)) {
                ++stats_.skipped_records;
                return false;
            }
            stats_.detected_zipkin = true;
            ps.span.start_ns = start_ns;
            ps.span.end_ns = end_ns;
            if (ps.span.service.empty()) ps.span.service = "unknown";
            if (ps.span.operation.empty()) ps.span.operation = "op";
            out_spans_.push_back(std::move(ps.span));
            return true;
        }
        ++stats_.skipped_records;
        return false;
    }

    bool read_span_object_field(PendingSpan& ps,
                                const std::string& k,
                                std::string& error,
                                int depth) {
        if (k == "trace_id") {
            bool v = false;
            return r_.read_scalar_as_string(ps.span.trace_id, v, error);
        }
        if (k == "traceId") {
            bool v = false;
            ps.has_zipkin_hint = true;
            return r_.read_scalar_as_string(ps.span.trace_id, v, error);
        }
        if (k == "span_id") {
            bool v = false;
            return r_.read_scalar_as_string(ps.span.span_id, v, error);
        }
        if (k == "id") {
            bool v = false;
            ps.has_zipkin_hint = true;
            return r_.read_scalar_as_string(ps.span.span_id, v, error);
        }
        if (k == "parent_id") {
            bool v = false;
            return r_.read_scalar_as_string(ps.span.parent_id, v, error);
        }
        if (k == "parentId") {
            bool v = false;
            ps.has_zipkin_hint = true;
            return r_.read_scalar_as_string(ps.span.parent_id, v, error);
        }
        if (k == "service") {
            bool v = false;
            return r_.read_scalar_as_string(ps.span.service, v, error);
        }
        if (k == "operation" || k == "name") {
            bool v = false;
            return r_.read_scalar_as_string(ps.span.operation, v, error);
        }
        if (k == "cohort") {
            bool v = false;
            return r_.read_scalar_as_string(ps.span.cohort, v, error);
        }
        if (k == "start_ns") {
            return r_.read_int64_field(ps.span.start_ns, ps.has_start_ns, true, error);
        }
        if (k == "end_ns") {
            return r_.read_int64_field(ps.span.end_ns, ps.has_end_ns, true, error);
        }
        if (k == "timestamp") {
            ps.has_zipkin_hint = true;
            return r_.read_int64_field(ps.timestamp_us, ps.has_timestamp_us, false, error);
        }
        if (k == "duration") {
            ps.has_zipkin_hint = true;
            return r_.read_int64_field(ps.duration_us, ps.has_duration_us, false, error);
        }
        if (k == "localEndpoint") {
            ps.has_zipkin_hint = true;
            r_.skip_ws();
            if (r_.peek() != '{') return r_.skip_value(error, depth);
            return r_.for_each_object_field([&](const std::string& ek, std::string& e2, int d2) {
                if (ek == "serviceName") {
                    bool v = false;
                    return r_.read_scalar_as_string(ps.span.service, v, e2);
                }
                return r_.skip_value(e2, d2);
            }, error, depth);
        }
        if (k == "tags") {
            return parse_tags_cohort(ps.span.cohort, error, depth);
        }
        if (k == "links") {
            return parse_links_array(ps.span.links, error, depth);
        }
        return r_.skip_value(error, depth);
    }

    bool parse_compact_or_zipkin_array(std::string& error, int depth) {
        r_.skip_ws();
        if (r_.peek() != '[') {
            return r_.skip_value(error, depth);
        }
        return r_.for_each_array_elem([&](std::string& err, int d) {
            r_.skip_ws();
            if (r_.peek() != '{') {
                ++stats_.skipped_records;
                return r_.skip_value(err, d);
            }
            PendingSpan ps;
            if (!r_.for_each_object_field([&](const std::string& k, std::string& e2, int d2) {
                return read_span_object_field(ps, k, e2, d2);
            }, err, d)) {
                return false;
            }
            finalize_pending_span(ps);
            return true;
        }, error, depth);
    }

    bool parse_top_object(std::string& error, int depth) {
        bool handled_container = false;
        PendingSpan ps;
        bool saw_span_fields = false;
        if (!r_.for_each_object_field([&](const std::string& k, std::string& err, int d) {
            if (k == "resourceSpans") {
                handled_container = true;
                return parse_otlp_resource_spans(err, d);
            }
            if (k == "data") {
                handled_container = true;
                return parse_jaeger_data(err, d);
            }
            if (k == "spans") {
                handled_container = true;
                return parse_compact_or_zipkin_array(err, d);
            }
            saw_span_fields = true;
            return read_span_object_field(ps, k, err, d);
        }, error, depth)) {
            return false;
        }
        if (!handled_container) {
            if (saw_span_fields) {
                finalize_pending_span(ps);
            } else {
                ++stats_.skipped_records;
            }
        }
        return true;
    }
};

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
    BufferedReader reader(in);
    std::vector<Span> all_spans;
    ParseStats local_stats;

    StreamingTraceDecoder decoder(reader, all_spans, local_stats);
    if (!decoder.parse_root(error)) {
        return false;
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
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        error = "Failed to open input file: " + path;
        return false;
    }
    return parse_stream(ifs, traces, error, stats);
}

}
