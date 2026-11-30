#pragma once

#include "ps2_runtime.h"
#include "ps2x/iop/iop_pad.h"

namespace kamite::coop
{
    // Local co-op prototype (KAMITE_COOP=1): a second Gene on controller 2. Before runtime.run().
    void install(PS2Runtime &runtime);
    // Test driver for controller 2 (KAMITE_COOP_TEST_P2=1, headless runs): called by test_mode's pad tap for port 2
    // (IOP thread); walks forward and punches in a 2 s loop. Does nothing otherwise.
    void testPad2(ps2x::iop::PadInputState &state);
}
