#pragma once

#include "whatif/span.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace whatif {

struct ContentionMetric {
    std::string key;
    std::size_t span_count = 0;
    double mean_concurrency = 0.0;
    double max_concurrency = 0.0;
    double spearman_rho = 0.0;
    double ols_slope_ms_per_conc = 0.0;
    double ols_intercept_ms = 0.0;
    double r_squared = 0.0;
    bool suspected_contention = false;
};

struct ContentionSample {
    double avg_concurrency = 0.0;
    double latency_ns = 0.0;
};

class ContentionDetector {
public:
    static std::vector<double> compute_mid_ranks(const std::vector<double>& values);
    static double spearman_correlation(const std::vector<double>& xs,
                                       const std::vector<double>& ys);
    static std::vector<ContentionSample> compute_concurrency_samples(
        const std::vector<const Span*>& spans);

    std::vector<ContentionMetric> analyze(const std::vector<Trace>& traces,
                                          std::size_t min_samples = 5,
                                          double rho_threshold = 0.5) const;
};

}
