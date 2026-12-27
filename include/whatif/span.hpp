#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace whatif {

using TimestampNs = int64_t;
using DurationNs = int64_t;

struct SpanLink {
    std::string trace_id;
    std::string span_id;
    std::string kind;
};

struct Span {
    std::string trace_id;
    std::string span_id;
    std::string parent_id;
    std::string service;
    std::string operation;
    std::string cohort;
    TimestampNs start_ns = 0;
    TimestampNs end_ns = 0;
    std::vector<SpanLink> links;

    DurationNs raw_duration_ns() const noexcept {
        return end_ns >= start_ns ? (end_ns - start_ns) : 0;
    }

    std::string key() const {
        return service + ":" + operation;
    }
};

struct Trace {
    std::string trace_id;
    std::string cohort;
    std::vector<Span> spans;
};

bool parse_duration_ns(std::string_view text, DurationNs& out) noexcept;
std::string format_duration_ns(double ns);
bool wildcard_match(std::string_view pattern, std::string_view text) noexcept;

}
