#pragma once
#include "pc_facts.h"

namespace mokpc_check
{
    // Asks Windows and the drivers. Every driver question runs in a child process of this same exe ("--probe <what>"), at most
    // limitMs long, so that a driver that crashes or hangs costs only its own answer. fault: "<what>=crash|hang|missing", for tests.
    Facts query(unsigned limitMs, const std::wstring &fault);

    // The child's side: prints lines for the parent and returns the exit code.
    int runProbe(const std::wstring &what, const std::wstring &fault);
}
