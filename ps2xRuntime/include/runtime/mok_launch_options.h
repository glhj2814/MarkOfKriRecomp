#pragma once

// Options of the Mark of Kri PC port on the game program's command line:
//
//   ps2EntryRunner.exe [--reset-pc-settings] [<executable> [<disc image>]]
//
// --reset-pc-settings may stand anywhere. It is taken out, so the two positional arguments keep their places.
// With an executable given the game starts afterwards; alone, the program resets the settings and ends.

#include <cstring>
#include <vector>

namespace moklaunch
{
    struct Options
    {
        bool resetSettings = false;
        std::vector<char *> args; // program name and positional arguments, null-terminated as argv

        int argc() const { return static_cast<int>(args.size()) - 1; }
        char **argv() { return args.data(); }
        bool resetOnly() const { return resetSettings && argc() < 2; }
    };

    inline Options parse(int argc, char *argv[])
    {
        Options o;
        for (int i = 0; i < argc; ++i)
        {
            if (i > 0 && argv[i] && std::strcmp(argv[i], "--reset-pc-settings") == 0)
                o.resetSettings = true;
            else
                o.args.push_back(argv[i]);
        }
        o.args.push_back(nullptr);
        return o;
    }
}
