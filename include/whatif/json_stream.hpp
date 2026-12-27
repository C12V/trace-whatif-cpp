#pragma once

#include "whatif/span.hpp"

#include <cstddef>
#include <istream>
#include <string>
#include <vector>

namespace whatif {

struct ParseStats {
    std::size_t spans_parsed = 0;
    std::size_t traces_parsed = 0;
    std::size_t skipped_records = 0;
    bool detected_otlp = false;
    bool detected_jaeger = false;
    bool detected_zipkin = false;
};

std::string json_escape(std::string_view s);

class JsonTraceParser {
public:
    static constexpr std::size_t kBufferSize = 65536;

    bool parse_stream(std::istream& in, std::vector<Trace>& traces, std::string& error,
                      ParseStats* stats = nullptr);
    bool parse_string(const std::string& content, std::vector<Trace>& traces, std::string& error,
                      ParseStats* stats = nullptr);
    bool parse_file(const std::string& path, std::vector<Trace>& traces, std::string& error,
                    ParseStats* stats = nullptr);
};

}
