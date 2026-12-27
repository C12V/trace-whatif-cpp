#include "whatif/contention.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <unordered_map>

namespace whatif {

namespace {

double betacf(double a, double b, double x) noexcept {
    constexpr int kMaxIter = 200;
    constexpr double kEps = 3e-12;
    constexpr double kFpMin = 1e-30;

    double qab = a + b;
    double qap = a + 1.0;
    double qam = a - 1.0;
    double c = 1.0;
    double d = 1.0 - qab * x / qap;
    if (std::fabs(d) < kFpMin) d = kFpMin;
    d = 1.0 / d;
    double h = d;

    for (int m = 1; m <= kMaxIter; ++m) {
        int m2 = 2 * m;
        double dm = static_cast<double>(m);
        double aa = dm * (b - dm) * x / ((qam + m2) * (a + m2));
        d = 1.0 + aa * d;
        if (std::fabs(d) < kFpMin) d = kFpMin;
        c = 1.0 + aa / c;
        if (std::fabs(c) < kFpMin) c = kFpMin;
        d = 1.0 / d;
        h *= d * c;

        aa = -(a + dm) * (qab + dm) * x / ((a + m2) * (qap + m2));
        d = 1.0 + aa * d;
        if (std::fabs(d) < kFpMin) d = kFpMin;
        c = 1.0 + aa / c;
        if (std::fabs(c) < kFpMin) c = kFpMin;
        d = 1.0 / d;
        double del = d * c;
        h *= del;
        if (std::fabs(del - 1.0) < kEps) {
            break;
        }
    }
    return h;
}

double regularized_betainc(double a, double b, double x) noexcept {
    if (x <= 0.0) return 0.0;
    if (x >= 1.0) return 1.0;
    double bt = std::exp(std::lgamma(a + b) - std::lgamma(a) - std::lgamma(b) +
                         a * std::log(x) + b * std::log(1.0 - x));
    if (x < (a + 1.0) / (a + b + 2.0)) {
        return bt * betacf(a, b, x) / a;
    }
    return 1.0 - bt * betacf(b, a, 1.0 - x) / b;
}

void detect_saturation_knee(const std::vector<double>& cs,
                            const std::vector<double>& lms,
                            ContentionMetric& metric) {
    const std::size_t n = cs.size();
    if (n < 8) {
        return;
    }

    double sum_y = 0.0;
    for (double y : lms) sum_y += y;
    double mean_y = sum_y / static_cast<double>(n);
    double sse_null = 0.0;
    for (double y : lms) {
        double dy = y - mean_y;
        sse_null += dy * dy;
    }
    if (sse_null <= 1e-18) {
        return;
    }

    std::vector<double> uniq = cs;
    std::sort(uniq.begin(), uniq.end());
    uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
    if (uniq.size() < 3) {
        return;
    }

    std::vector<double> candidates;
    if (uniq.size() <= 100) {
        candidates.reserve(uniq.size() - 1);
        for (std::size_t i = 0; i + 1 < uniq.size(); ++i) {
            candidates.push_back(uniq[i]);
        }
    } else {
        candidates.reserve(99);
        for (std::size_t i = 0; i < 99; ++i) {
            std::size_t idx = (i * (uniq.size() - 2)) / 98;
            candidates.push_back(uniq[idx]);
        }
    }

    double best_sse = std::numeric_limits<double>::infinity();
    double best_c = -1.0;
    double best_b = 0.0;

    for (double c_star : candidates) {
        std::size_t n_left = 0;
        std::size_t n_right = 0;
        double sum_x = 0.0;
        for (double c : cs) {
            if (c <= c_star) {
                ++n_left;
            } else {
                ++n_right;
                sum_x += (c - c_star);
            }
        }
        if (n_left < 3 || n_right < 3) {
            continue;
        }
        double mean_x = sum_x / static_cast<double>(n);
        double cov = 0.0;
        double vx = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            double x = cs[i] > c_star ? (cs[i] - c_star) : 0.0;
            double dx = x - mean_x;
            cov += dx * (lms[i] - mean_y);
            vx += dx * dx;
        }
        if (vx <= 1e-18) {
            continue;
        }
        double b = cov / vx;
        if (b <= 0.0) {
            continue;
        }
        double a = mean_y - b * mean_x;
        double sse = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            double x = cs[i] > c_star ? (cs[i] - c_star) : 0.0;
            double resid = lms[i] - (a + b * x);
            sse += resid * resid;
        }
        if (sse < best_sse) {
            best_sse = sse;
            best_c = c_star;
            best_b = b;
        }
    }

    if (best_c >= 0.0 && best_sse < sse_null) {
        double r2 = std::clamp(1.0 - (best_sse / sse_null), 0.0, 1.0);
        if (r2 > 0.1) {
            metric.knee_detected = true;
            metric.saturation_knee_c = best_c;
            metric.knee_post_slope_ms_per_conc = best_b;
            metric.knee_r_squared = r2;
        }
    }
}

}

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

double ContentionDetector::spearman_p_value(double rho, std::size_t n, double& t_stat) noexcept {
    if (n < 3) {
        t_stat = 0.0;
        return 1.0;
    }
    double abs_rho = std::fabs(rho);
    if (abs_rho >= 1.0 - 1e-12) {
        t_stat = rho >= 0.0 ? std::numeric_limits<double>::infinity()
                            : -std::numeric_limits<double>::infinity();
        return 0.0;
    }
    double df = static_cast<double>(n - 2);
    t_stat = rho * std::sqrt(df / (1.0 - rho * rho));
    double x = df / (df + t_stat * t_stat);
    return std::clamp(regularized_betainc(0.5 * df, 0.5, x), 0.0, 1.0);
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
    std::vector<int64_t> active_after_knot;
    knots.reserve(events.size());
    prefix_integral.reserve(events.size());
    active_after_knot.reserve(events.size());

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
        active_after_knot.push_back(active);
    }

    for (std::size_t i = 0; i < spans.size(); ++i) {
        const Span* s = spans[i];
        DurationNs dur = s->raw_duration_ns();
        samples[i].latency_ns = static_cast<double>(dur);
        if (dur <= 0) {
            samples[i].avg_concurrency = 0.0;
            samples[i].arrival_concurrency = 0.0;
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
        // Concurrency at arrival excludes spans arriving strictly later (Inspection Paradox).
        samples[i].arrival_concurrency = std::max(0.0, static_cast<double>(active_after_knot[ps] - 1));
    }

    return samples;
}

std::vector<ContentionMetric> ContentionDetector::analyze(const std::vector<Trace>& traces,
                                                          std::size_t min_samples,
                                                          double rho_threshold,
                                                          double p_threshold) const {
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
        std::vector<double> c_arr;
        std::vector<double> c_avg;
        std::vector<double> lms;
        c_arr.reserve(samples.size());
        c_avg.reserve(samples.size());
        lms.reserve(samples.size());

        double sum_c = 0.0;
        double sum_cavg = 0.0;
        double sum_l = 0.0;
        double max_c = 0.0;
        for (const auto& smp : samples) {
            double lm = smp.latency_ns / 1e6;
            c_arr.push_back(smp.arrival_concurrency);
            c_avg.push_back(smp.avg_concurrency);
            lms.push_back(lm);
            sum_c += smp.arrival_concurrency;
            sum_cavg += smp.avg_concurrency;
            sum_l += lm;
            max_c = std::max(max_c, smp.arrival_concurrency);
        }

        double n = static_cast<double>(samples.size());
        double mc = sum_c / n;
        double ml = sum_l / n;
        double cov = 0.0;
        double vc = 0.0;
        double vl = 0.0;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            double dc = c_arr[i] - mc;
            double dl = lms[i] - ml;
            cov += dc * dl;
            vc += dc * dc;
            vl += dl * dl;
        }

        ContentionMetric metric;
        metric.key = key;
        metric.span_count = spans.size();
        metric.mean_concurrency = mc;
        metric.mean_avg_concurrency = sum_cavg / n;
        metric.max_concurrency = max_c;
        metric.spearman_rho = spearman_correlation(c_arr, lms);
        metric.spearman_rho_avg = spearman_correlation(c_avg, lms);
        metric.spearman_p_value = spearman_p_value(metric.spearman_rho, samples.size(),
                                                   metric.spearman_t_stat);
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
        detect_saturation_knee(c_arr, lms, metric);
        metric.suspected_contention =
            (metric.spearman_rho >= rho_threshold &&
             metric.ols_slope_ms_per_conc > 0.0 &&
             metric.spearman_p_value < p_threshold);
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
