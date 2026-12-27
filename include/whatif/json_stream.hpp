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
};

class JsonTraceParser {
public:
    bool parse_stream(std::istream& in, std::vector<Trace>& traces, std::string& error,
                      ParseStats* stats = nullptr);
    bool parse_string(const std::string& content, std::vector<Trace>& traces, std::string& error,
                      ParseStats* stats = nullptr);
    bool parse_file(const std::string& path, std::vector<Trace>& traces, std::string& error,
                    ParseStats* stats = nullptr);
};

}
