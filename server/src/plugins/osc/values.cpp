// =============================================================================
// plugins/osc/values.cpp — see values.hpp
// =============================================================================
#include "values.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace liveplay::plugins::osc {

std::string cue_number(const std::vector<int>& index, int start) {
    std::string out;
    for (const int k : index) {
        if (!out.empty()) out += '.';
        out += std::to_string(k + start);
    }
    return out;
}

double trimmed_length(double duration, double in_point, double out_point) {
    if (!std::isfinite(duration) || !std::isfinite(in_point) || !std::isfinite(out_point)) return 0.0;
    const double end = out_point > in_point ? out_point : duration;
    return std::max(0.0, end - in_point);
}

std::string elapsed_text(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0) seconds = 0;
    // Floored to the tenth, with a hair of slack so 83.4 stays 83.4 when it
    // arrives as 83.39999…
    const long long tenths = static_cast<long long>(std::floor(seconds * 10.0 + 1e-6));
    if (tenths < 36'000) {
        const long long s = tenths / 10;
        return std::format("{:02}:{:02}.{}", s / 60, s % 60, tenths % 10);
    }
    const long long s = tenths / 10;
    return std::format("{}:{:02}:{:02}", s / 3600, (s % 3600) / 60, s % 60);
}

std::string remaining_text(double seconds) { return "-" + elapsed_text(seconds); }

double volume_db(double linear) {
    if (!std::isfinite(linear) || linear <= 0.0001) return -120.0;
    return 20.0 * std::log10(linear);
}

double db_to_volume(double db) { return std::pow(10.0, db / 20.0); }

double fader_position(double db) {
    if (!std::isfinite(db)) return db > 0 ? 1.0 : 0.0;
    return std::clamp((db - kFaderMinDb) / (kFaderMaxDb - kFaderMinDb), 0.0, 1.0);
}

} // namespace liveplay::plugins::osc
