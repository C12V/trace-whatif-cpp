#include "whatif/svg_export.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <unordered_set>

namespace whatif {

namespace {

std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string truncate_label(const std::string& s, std::size_t max_len) {
    if (s.size() <= max_len) {
        return s;
    }
    if (max_len <= 3) {
        return s.substr(0, max_len);
    }
    return s.substr(0, max_len - 3) + "...";
}

}

std::string SvgExporter::render_trace(const Trace& trace,
                                      const std::vector<WhatIfRule>& rules,
                                      const SvgExportOptions& options) {
    TraceDag dag = TraceDag::build(trace);
    DagAnalysis base = dag.analyze(true);

    DagAnalysis mod = base;
    if (!rules.empty()) {
        auto weights = dag.extract_weights();
        const auto& adj = dag.adj();
        const auto& spans = dag.spans();
        for (std::size_t u = 0; u < adj.size(); ++u) {
            for (std::size_t ei = 0; ei < adj[u].size(); ++ei) {
                const auto& e = adj[u][ei];
                if ((e.kind != EdgeKind::SpanDuration && e.kind != EdgeKind::SelfGap) ||
                    e.span_index < 0) {
                    continue;
                }
                DurationNs w = e.weight_ns;
                bool matched = false;
                for (const auto& r : rules) {
                    if (r.matches(spans[e.span_index])) {
                        w = r.apply(w);
                        matched = true;
                    }
                }
                if (matched) {
                    weights[u][ei] = w;
                }
            }
        }
        mod = dag.analyze_with_weights(weights, false);
    }

    const auto& spans = dag.spans();
    std::vector<std::size_t> order(spans.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto& ta = base.span_timings[a];
        const auto& tb = base.span_timings[b];
        if (ta.effective_start_ns != tb.effective_start_ns) {
            return ta.effective_start_ns < tb.effective_start_ns;
        }
        if (ta.depth != tb.depth) {
            return ta.depth < tb.depth;
        }
        return spans[a].span_id < spans[b].span_id;
    });

    std::unordered_set<int> shadow_limiters;
    for (const auto& st : base.span_timings) {
        if (st.shadow_limiter_span >= 0) {
            shadow_limiters.insert(st.shadow_limiter_span);
        }
    }

    const int plot_width = std::max(200, options.width - options.margin_left - options.margin_right);
    const int row_step = options.row_height + options.row_gap;
    const int body_height = std::max(row_step, static_cast<int>(order.size()) * row_step);
    const int height = options.margin_top + body_height + options.margin_bottom;
    const double total_ns = std::max(1.0, static_cast<double>(base.total_duration_ns));

    std::ostringstream svg;
    svg << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    svg << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << options.width
        << "\" height=\"" << height << "\" viewBox=\"0 0 " << options.width
        << " " << height << "\" font-family=\"ui-monospace, SFMono-Regular, Menlo, monospace\">\n";

    svg << "<defs>\n"
        << "  <linearGradient id=\"critGrad\" x1=\"0\" y1=\"0\" x2=\"1\" y2=\"0\">\n"
        << "    <stop offset=\"0%\" stop-color=\"#dc2626\"/>\n"
        << "    <stop offset=\"100%\" stop-color=\"#ea580c\"/>\n"
        << "  </linearGradient>\n"
        << "  <linearGradient id=\"normGrad\" x1=\"0\" y1=\"0\" x2=\"1\" y2=\"0\">\n"
        << "    <stop offset=\"0%\" stop-color=\"#334155\"/>\n"
        << "    <stop offset=\"100%\" stop-color=\"#475569\"/>\n"
        << "  </linearGradient>\n"
        << "</defs>\n";

    svg << "<rect width=\"" << options.width << "\" height=\"" << height << "\" fill=\"#0f172a\"/>\n";

    svg << "<text x=\"24\" y=\"32\" fill=\"#f8fafc\" font-size=\"17\" font-weight=\"700\">"
        << xml_escape(options.title) << " — " << xml_escape(trace.trace_id) << "</text>\n";

    std::ostringstream subtitle;
    subtitle << "Baseline: " << format_duration_ns(static_cast<double>(base.total_duration_ns));
    if (!rules.empty()) {
        double saved = static_cast<double>(base.total_duration_ns - mod.total_duration_ns);
        subtitle << " | What-If: " << format_duration_ns(static_cast<double>(mod.total_duration_ns))
                 << " (delta " << (saved >= 0 ? "-" : "+") << format_duration_ns(std::fabs(saved)) << ")";
    }
    subtitle << " | Spans: " << spans.size()
             << " | Critical: " << base.critical_span_indices.size();
    svg << "<text x=\"24\" y=\"52\" fill=\"#94a3b8\" font-size=\"12\">"
        << xml_escape(subtitle.str()) << "</text>\n";

    int lx = options.width - 420;
    svg << "<rect x=\"" << lx << "\" y=\"20\" width=\"12\" height=\"12\" rx=\"2\" fill=\"url(#critGrad)\"/>\n"
        << "<text x=\"" << (lx + 17) << "\" y=\"30\" fill=\"#e2e8f0\" font-size=\"11\">Critical</text>\n"
        << "<rect x=\"" << (lx + 84) << "\" y=\"20\" width=\"12\" height=\"12\" rx=\"2\" fill=\"url(#normGrad)\"/>\n"
        << "<text x=\"" << (lx + 101) << "\" y=\"30\" fill=\"#e2e8f0\" font-size=\"11\">Parallel</text>\n"
        << "<rect x=\"" << (lx + 170) << "\" y=\"20\" width=\"12\" height=\"12\" rx=\"2\" fill=\"#1e293b\" stroke=\"#f59e0b\" stroke-width=\"1.5\" stroke-dasharray=\"3,2\"/>\n"
        << "<text x=\"" << (lx + 187) << "\" y=\"30\" fill=\"#e2e8f0\" font-size=\"11\">Shadow Limiter</text>\n";
    if (!rules.empty()) {
        svg << "<rect x=\"" << (lx + 298) << "\" y=\"20\" width=\"12\" height=\"12\" rx=\"2\" fill=\"#22c55e\" fill-opacity=\"0.35\" stroke=\"#22c55e\"/>\n"
            << "<text x=\"" << (lx + 315) << "\" y=\"30\" fill=\"#e2e8f0\" font-size=\"11\">What-If</text>\n";
    }

    const int ticks = 6;
    for (int t = 0; t <= ticks; ++t) {
        double frac = static_cast<double>(t) / static_cast<double>(ticks);
        int x = options.margin_left + static_cast<int>(std::round(frac * plot_width));
        svg << "<line x1=\"" << x << "\" y1=\"" << (options.margin_top - 10)
            << "\" x2=\"" << x << "\" y2=\"" << (options.margin_top + body_height)
            << "\" stroke=\"#1e293b\" stroke-width=\"1\"/>\n";
        svg << "<text x=\"" << x << "\" y=\"" << (options.margin_top - 16)
            << "\" fill=\"#64748b\" font-size=\"10\" text-anchor=\"middle\">"
            << xml_escape(format_duration_ns(frac * total_ns)) << "</text>\n";
    }

    for (std::size_t row = 0; row < order.size(); ++row) {
        std::size_t idx = order[row];
        const auto& sp = spans[idx];
        const auto& bt = base.span_timings[idx];
        const auto& mt = mod.span_timings[idx];
        int y = options.margin_top + static_cast<int>(row) * row_step;

        if (row % 2 == 1) {
            svg << "<rect x=\"12\" y=\"" << (y - 2) << "\" width=\"" << (options.width - 24)
                << "\" height=\"" << (options.row_height + 4) << "\" fill=\"#111c33\" fill-opacity=\"0.55\" rx=\"3\"/>\n";
        }

        std::string indent(std::min<int>(bt.depth * 2, 10), ' ');
        std::string label = truncate_label(indent + sp.service + ":" + sp.operation, 29);
        svg << "<text x=\"20\" y=\"" << (y + options.row_height / 2 + 4)
            << "\" fill=\"" << (bt.is_critical ? "#fca5a5" : "#cbd5e1")
            << "\" font-size=\"11\">" << xml_escape(label) << "</text>\n";

        double dur_ns = static_cast<double>(std::max<DurationNs>(0, bt.effective_end_ns - bt.effective_start_ns));
        double bx = options.margin_left + (static_cast<double>(bt.effective_start_ns) / total_ns) * plot_width;
        double bw = std::max(3.0, (dur_ns / total_ns) * plot_width);

        bool is_limiter = shadow_limiters.count(static_cast<int>(idx)) > 0;
        std::ostringstream tip;
        tip << sp.service << ":" << sp.operation
            << " | dur=" << format_duration_ns(dur_ns)
            << " | slack=" << format_duration_ns(static_cast<double>(bt.slack_ns))
            << " | critical=" << (bt.is_critical ? "yes" : "no");
        if (bt.is_critical && bt.is_leaf) {
            tip << " | max_saving=" << format_duration_ns(static_cast<double>(bt.max_saving_ns));
            if (bt.shadow_limiter_span >= 0) {
                tip << " | limited_by=" << spans[bt.shadow_limiter_span].key();
            }
        }
        if (bt.skew_adjusted) {
            tip << " | skew_adjusted=yes";
        }

        svg << "<g><title>" << xml_escape(tip.str()) << "</title>";
        svg << "<rect x=\"" << std::fixed << std::setprecision(1) << bx
            << "\" y=\"" << y << "\" width=\"" << bw
            << "\" height=\"" << options.row_height << "\" rx=\"4\" fill=\""
            << (bt.is_critical ? "url(#critGrad)" : "url(#normGrad)") << "\"";
        if (is_limiter) {
            svg << " stroke=\"#f59e0b\" stroke-width=\"2\" stroke-dasharray=\"5,3\"";
        } else if (bt.is_critical) {
            svg << " stroke=\"#fecaca\" stroke-opacity=\"0.45\" stroke-width=\"1\"";
        }
        svg << "/>";

        if (!rules.empty()) {
            double mdur = static_cast<double>(std::max<DurationNs>(0, mt.effective_end_ns - mt.effective_start_ns));
            double mx = options.margin_left + (static_cast<double>(mt.effective_start_ns) / total_ns) * plot_width;
            double mw = std::max(2.0, (mdur / total_ns) * plot_width);
            if (std::fabs(mw - bw) > 1.0 || std::fabs(mx - bx) > 1.0) {
                svg << "<rect x=\"" << std::fixed << std::setprecision(1) << mx
                    << "\" y=\"" << (y + options.row_height - 7)
                    << "\" width=\"" << mw << "\" height=\"6\" rx=\"2\" fill=\"#22c55e\" fill-opacity=\"0.85\"/>";
            }
        }

        std::string bar_text = format_duration_ns(dur_ns);
        if (bt.is_critical && bt.is_leaf && bt.max_saving_ns < static_cast<DurationNs>(dur_ns)) {
            bar_text += " (cap " + format_duration_ns(static_cast<double>(bt.max_saving_ns)) + ")";
        }
        if (bw >= 62.0) {
            svg << "<text x=\"" << std::fixed << std::setprecision(1) << (bx + 6.0)
                << "\" y=\"" << (y + options.row_height / 2 + 4)
                << "\" fill=\"#ffffff\" font-size=\"10\" font-weight=\"600\">"
                << xml_escape(bar_text) << "</text>";
        } else {
            svg << "<text x=\"" << std::fixed << std::setprecision(1) << (bx + bw + 5.0)
                << "\" y=\"" << (y + options.row_height / 2 + 4)
                << "\" fill=\"#94a3b8\" font-size=\"10\">"
                << xml_escape(bar_text) << "</text>";
        }
        svg << "</g>\n";
    }

    svg << "<text x=\"24\" y=\"" << (height - 18)
        << "\" fill=\"#64748b\" font-size=\"11\">"
        << "Skew corrections: " << dag.skew_corrections()
        << " | Dropped cyclic links: " << dag.dropped_cyclic_links()
        << " | Axis: 0 to " << xml_escape(format_duration_ns(total_ns))
        << "</text>\n";
    svg << "</svg>\n";
    return svg.str();
}

bool SvgExporter::write_trace(const std::string& path,
                              const Trace& trace,
                              const std::vector<WhatIfRule>& rules,
                              const SvgExportOptions& options,
                              std::string* error) {
    std::ofstream ofs(path);
    if (!ofs) {
        if (error) {
            *error = "Failed to open SVG output file: " + path;
        }
        return false;
    }
    ofs << render_trace(trace, rules, options);
    return ofs.good();
}

}
