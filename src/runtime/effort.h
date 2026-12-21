#pragma once

// Effort in each backend's own vocabulary. Internal: a caller says how much effort they
// are buying (ta_roienc::Effort) and never sees these spellings.

#include "ta_roienc/basics.h"

namespace ta_roienc {

const char* libx26x_preset(Effort p);
const char* qsv_preset(Effort p);
const char* nvenc_preset(Effort p);
/// Media Foundation's quality-versus-speed scale: 0 is the fastest and 100 the best quality.
int media_foundation_quality_vs_speed(Effort p);

} // namespace ta_roienc
