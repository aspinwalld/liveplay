#pragma once
// =============================================================================
// plugins/osc/values.hpp — how the API's numbers read over OSC
// -----------------------------------------------------------------------------
// The conversions every leaf shares, kept apart from any API or socket so
// they are tested on their own (tests/osc_state_test.cpp):
//   * a cue's number is what the operator reads on screen: each part of its
//     zero-based index path plus the show's indexDisplayStart, dotted (D-06);
//   * a cue's length is its trimmed length, as the state summary counts it
//     (durationSec): the out point, or the file's end, less the in point
//     (D-38), so elapsed + remaining = duration;
//   * time text is "01:23.4", and "1:02:05" from an hour; remaining time
//     reads "-01:23.4" (D-27). Tenths are floored, as the desktop floors;
//   * an item's volume is stored linear and read in dB the way the server
//     reads it: 0.0001 (−80 dB) and below is −120 dB;
//   * a fader position is the desktop's travel: linear in dB from −60 (0) to
//     +12 (1) (D-08, client/app/utils/meterScale.ts).
// =============================================================================
#include <string>
#include <vector>

namespace liveplay::plugins::osc {

inline constexpr double kFaderMinDb = -60.0;
inline constexpr double kFaderMaxDb = 12.0;
// The most EQ bands a bus has (D-25; the server's kBusEqBands).
inline constexpr int kMaxEqBands = 32;

// "2.35" for the index path [1, 34] when the show counts from 1.
std::string cue_number(const std::vector<int>& index, int start);

// The summary's trimmed length: (out > in ? out : duration) − in, at least 0.
// A file whose length isn't known yet (duration 0) has none.
double trimmed_length(double duration, double in_point, double out_point);

// D-27: "00:00.0" to "59:59.9", then "1:00:00".
std::string elapsed_text(double seconds);
// The same, after a minus sign: "-01:23.4".
std::string remaining_text(double seconds);

// The item's linear volume in dB, as the server reads it.
double volume_db(double linear);
// dB to the linear volume an item stores.
double db_to_volume(double db);

// D-08: the fader's position, 0..1, for a level in dB.
double fader_position(double db);

} // namespace liveplay::plugins::osc
