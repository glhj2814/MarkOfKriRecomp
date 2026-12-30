#pragma once
#include "decide.h"

namespace mokpc_check
{
    // No user name, computer name, path, serial number or LUID goes in here.
    std::string json(const Facts &f, const Decision &d);
    // The decision as an .ini file, for the setup (NSIS reads those, not JSON), mokbuild.py and the launcher.
    std::string ini(const Facts &f, const Decision &d);
}
