#pragma once

#include <span>

#include "frame_header.hpp"
#include "nbtv/nbtv.h"

namespace nbtv {

bool valid_contact_tag(nbtv_contact_tag tag);

// A complementary amplitude change on the two copies of each header axis.
// The normal decoder still sums the original QPSK signs. No image cell changes.
void add_contact_tag(const Mode& mode, const FrameHeader& header, nbtv_contact_tag tag, std::span<cf> header_cells);
nbtv_contact_tag read_contact_tag(const Mode& mode, const FrameHeader& header,
                                  std::span<const cf> header_cells, std::span<const float> noise);

}  // namespace nbtv
