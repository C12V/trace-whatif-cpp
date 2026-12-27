#include "whatif/contention.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <unordered_map>

namespace whatif {

std::vector<double> ContentionDetector::compute_mid_ranks(const std::vector<double>& values) {
    const std::size_t n = values.size();
    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return values[a] < values[b];
    });

    std::vector<double> ranks(n, 0.0);
    std::size_t i = 0;
    while (i < n) {
        std::size_t j = i + 1;
        while (j < n && values[order[j]] == values[order[i]]) {
            ++j;
        }
        double avg_rank = 0.5 * (static_cast<double>(i + 1) + static_cast<double>(j));
        for (std::size_t k = i; k < j; ++k) {
            ranks[order[k]] = avg_rank;
        }
        i = j;
    }
    return ranks;
}

double ContentionDetector::spearman_correlation(const std::vector<double>& xs,
                                                  const std::vector<double>& ys) {
    const std::size_t n = xs.size();
    if (n < 2 || ys.size() != n) {
        return 0.0;
    }
    auto rx = compute_mid_ranks(xs);
    auto ry = compute_mid_ranks(ys);
    double mx = 0.0;
    double my = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        mx += rx[i];
        my += ry[i];
    }
    mx /= static_cast<double>(n);
    my /= static_cast<double>(n);

    double cov = 0.0;
    double vx = 0.0;
    double vy = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        double dx = rx[i] - mx;
        double dy = ry[i] - my;
        cov += dx * dy;
        vx += dx * dx;
        vy += dy * dy;
    }
    double denom = std::sqrt(vx * vy);
    if (denom <= 1e-18) {
        return 0.0;
    }
    return std::clamp(cov / denom, -1.0, 1.0);
}

std::vector<ContentionSample> ContentionDetector::compute_concurrency_samples(
    const std::vector<const Span*>& spans) {
    std::vector<ContentionSample> samples(spans.size());
    if (spans.empty()) {
        return samples;
    }

    TimestampNs min_ts = std::numeric_limits<TimestampNs>::max();
    for (const Span* s : spans) {
        min_ts = std::min(min_ts, s->start_ns);
    }

    struct Event {
        TimestampNs ts;
        int delta;
    };

    std::vector<Event> events;
    events.reserve(spans.size() * 2);
    for (const Span* s : spans) {
        if (s->end_ns <= s->start_ns) {
            continue;
        }
        events.push_back(Event{s->start_ns - min_ts, +1});
        events.push_back(Event{s->end_ns - min_ts, -1});
    }

    if (events.empty()) {
        return samples;
    }

    // Tie-break -1 before +1 so back-to-back intervals do not inflate concurrency.
    std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
        if (a.ts != b.ts) {
            return a.ts < b.ts;
        }
        return a.delta < b.delta;
    });

    std::vector<TimestampNs> knots;
    std::vector<long double> prefix_integral;
    knots.reserve(events.size());
    prefix_integral.reserve(events.size());

    long double acc = 0.0L;
    int64_t active = 0;
    std::size_t idx = 0;
    TimestampNs prev_ts = events.front().ts;

    while (idx < events.size()) {
        TimestampNs cur_ts = events[idx].ts;
        if (cur_ts > prev_ts) {
            acc += static_cast<long double>(active) * static_cast<long double>(cur_ts - prev_ts);
            prev_ts = cur_ts;
        }
        knots.push_back(cur_ts);
        prefix_integral.push_back(acc);
        while (idx < events.size() && events[idx].ts == cur_ts) {
            active += events[idx].delta;
            ++idx;
        }
    }

    for (std::size_t i = 0; i < spans.size(); ++i) {
        const Span* s = spans[i];
        DurationNs dur = s->raw_duration_ns();
        samples[i].latency_ns = static_cast<double>(dur);
        if (dur <= 0) {
            samples[i].avg_concurrency = 0.0;
            continue;
        }
        TimestampNs rs = s->start_ns - min_ts;
        TimestampNs re = s->end_ns - min_ts;
        auto it_s = std::lower_bound(knots.begin(), knots.end(), rs);
        auto it_e = std::lower_bound(knots.begin(), knots.end(), re);
        std::size_t ps = static_cast<std::size_t>(it_s - knots.begin());
        std::size_t pe = static_cast<std::size_t>(it_e - knots.begin());
        long double area = prefix_integral[pe] - prefix_integral[ps];
        long double avg_total = area / static_cast<long double>(re - rs);
        samples[i].avg_concurrency = std::max(0.0, static_cast<double>(avg_total - 1.0L));
    }

    return samples;
}

std::vector<ContentionMetric> ContentionDetector::analyze(const std::vector<Trace>& traces,
                                                          std::size_t min_samples,
                                                          double rho_threshold) const {
    std::unordered_map<std::string, std::vector<const Span*>> groups;
    for (const auto& t : traces) {
        for (const auto& s : t.spans) {
            if (s.end_ns > s.start_ns) {
                groups[s.key()].push_back(&s);
            }
        }
    }

    std::vector<ContentionMetric> results;
    for (const auto& [key, spans] : groups) {
        if (spans.size() < min_samples) {
            continue;
        }
        auto samples = compute_concurrency_samples(spans);
        std::vector<double> cs;
        std::vector<double> lms;
        cs.reserve(samples.size());
        lms.reserve(samples.size());

        double sum_c = 0.0;
        double sum_l = 0.0;
        double max_c = 0.0;
        for (const auto& smp : samples) {
            double lm = smp.latency_ns / 1e6;
            cs.push_back(smp.avg_concurrency);
            lms.push_back(lm);
            sum_c += smp.avg_concurrency;
            sum_l += lm;
            max_c = std::max(max_c, smp.avg_concurrency);
        }

        double n = static_cast<double>(samples.size());
        double mc = sum_c / n;
        double ml = sum_l / n;
        double cov = 0.0;
        double vc = 0.0;
        double vl = 0.0;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            double dc = cs[i] - mc;
            double dl = lms[i] - ml;
            cov += dc * dl;
            vc += dc * dc;
            vl += dl * dl;
        }

        ContentionMetric metric;
        metric.key = key;
        metric.span_count = spans.size();
        metric.mean_concurrency = mc;
        metric.max_concurrency = max_c;
        metric.spearman_rho = spearman_correlation(cs, lms);
        if (vc > 1e-18) {
            metric.ols_slope_ms_per_conc = cov / vc;
            metric.ols_intercept_ms = ml - metric.ols_slope_ms_per_conc * mc;
            if (vl > 1e-18) {
                double r = cov / std::sqrt(vc * vl);
                metric.r_squared = std::clamp(r * r, 0.0, 1.0);
            }
        } else {
            metric.ols_intercept_ms = ml;
        }
        metric.suspected_contention =
            (metric.spearman_rho >= rho_threshold && metric.ols_slope_ms_per_conc > 0.0);
        results.push_back(std::move(metric));
    }

    std::sort(results.begin(), results.end(),
              [](const ContentionMetric& a, const ContentionMetric& b) {
                  if (a.suspected_contention != b.suspected_contention) {
                      return a.suspected_contention > b.suspected_contention;
                  }
                  if (std::fabs(a.spearman_rho - b.spearman_rho) > 1e-9) {
                      return a.spearman_rho > b.spearman_rho;
                  }
                  return a.key < b.key;
              });

    return results;
}

}
