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
    double mean_avg_concurrency = 0.0;
    double spearman_rho = 0.0;
    double spearman_rho_avg = 0.0;
    double spearman_t_stat = 0.0;
    double spearman_p_value = 1.0;
    double ols_slope_ms_per_conc = 0.0;
    double ols_intercept_ms = 0.0;
    double r_squared = 0.0;
    bool knee_detected = false;
    double saturation_knee_c = -1.0;
    double knee_post_slope_ms_per_conc = 0.0;
    double knee_r_squared = 0.0;
    bool suspected_contention = false;
};

struct ContentionSample {
    double avg_concurrency = 0.0;
    double arrival_concurrency = 0.0;
    double latency_ns = 0.0;
};

class ContentionDetector {
public:
    static std::vector<double> compute_mid_ranks(const std::vector<double>& values);
    static double spearman_correlation(const std::vector<double>& xs,
                                       const std::vector<double>& ys);
    static double spearman_p_value(double rho, std::size_t n, double& t_stat) noexcept;
    static std::vector<ContentionSample> compute_concurrency_samples(
        const std::vector<const Span*>& spans);

    std::vector<ContentionMetric> analyze(const std::vector<Trace>& traces,
                                          std::size_t min_samples = 5,
                                          double rho_threshold = 0.5,
                                          double p_threshold = 0.05) const;
};

}
