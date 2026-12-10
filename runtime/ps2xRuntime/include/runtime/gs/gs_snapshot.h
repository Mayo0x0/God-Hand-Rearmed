#pragma once

#include <cstdint>
#include <string>

// The GS image on request (PCSX2's GS only): written as a BMP to the path at the next present. For the test control
// port (kamite/test_control.cpp). Its own header so that adding it does not rebuild the generated code.
namespace ps2x::gs
{
    // False without PCSX2's GS (nothing will be written).
    bool requestSnapshot(const std::string &path);
    // Requests handed to the GS so far (one more each present that took one).
    uint64_t snapshotsTaken();
}
