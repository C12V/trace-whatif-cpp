#pragma once

#include "whatif/dag.hpp"
#include "whatif/engine.hpp"

#include <string>
#include <vector>

namespace whatif {

struct SvgExportOptions {
    int width = 1200;
    int row_height = 28;
    int row_gap = 6;
    int margin_left = 220;
    int margin_right = 36;
    int margin_top = 84;
    int margin_bottom = 52;
    DurationNs overlap_eps_ns = 0;
    std::string title = "Trace Flame-Critical-Path";
};

class SvgExporter {
public:
    static std::string render_trace(const Trace& trace,
                                    const std::vector<WhatIfRule>& rules = {},
                                    const SvgExportOptions& options = {});

    static bool write_trace(const std::string& path,
                            const Trace& trace,
                            const std::vector<WhatIfRule>& rules = {},
                            const SvgExportOptions& options = {},
                            std::string* error = nullptr);
};

}
