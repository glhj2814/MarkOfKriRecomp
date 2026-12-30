// Mark of Kri launcher: checks the user's own disc image and copies the game's executable out of it.
// Method and expected hashes are those of external/PS2Recomp/tools/byog/byog.py. No GUI.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

namespace mokl
{
namespace fs = std::filesystem;

struct DiscExpect
{
    std::string elfName;   // file in the root directory of the disc
    std::string elfSha256; // required
    std::string isoSha256; // the tested image; another image with the right executable is only warned about
};
// The Mark of Kri, USA (SCUS-97140): ELF_NAME, ELF_SHA256 and ISO_SHA256 of byog.py.
const DiscExpect &markOfKriDisc();

std::string sha256Hex(const void *data, size_t size);

enum class DiscStatus
{
    Ok,
    OtherImage, // the executable is right and was written, but the image differs from the tested one
    Missing,
    NotIso,
    Damaged, // incomplete or unreadable
    WrongRegion,
    WrongExecutable,
    WriteError,
    Cancelled,
};
struct DiscResult
{
    DiscStatus status = DiscStatus::Missing;
    std::string message;
    // The executable is in place and the image can be used.
    bool usable() const { return status == DiscStatus::Ok || status == DiscStatus::OtherImage; }
};
struct DiscProgress
{
    std::atomic<uint64_t> done{0};
    std::atomic<uint64_t> total{0}; // 0 until the image hash starts
    std::atomic<bool> cancel{false};
};

// Only whether the image has the right executable: a moment. The rest of it is not read.
DiscResult checkDisc(const fs::path &iso, const DiscExpect &expect);

// Checks the image (which is only read) and writes the executable to elfTarget. An existing elfTarget
// with other content is kept as <elfTarget>.bak. Nothing is written when the check fails.
DiscResult setUpFromDisc(const fs::path &iso, const fs::path &elfTarget, const DiscExpect &expect, DiscProgress &progress);

// setUpFromDisc on a worker thread.
class DiscJob
{
public:
    DiscJob() = default;
    DiscJob(const DiscJob &) = delete;
    DiscJob &operator=(const DiscJob &) = delete;
    ~DiscJob() { stop(); }
    void start(const fs::path &iso, const fs::path &elfTarget, const DiscExpect &expect);
    bool active() const { return m_state != nullptr; } // started and the result not taken yet
    bool done() const { return m_state && m_state->done.load(); }
    float fraction() const; // of the image hash, 0..1
    void cancel();
    DiscResult take(); // only when done()
    void stop();       // cancels and waits

private:
    struct State
    {
        DiscProgress progress;
        DiscResult result;
        std::atomic<bool> done{false};
    };
    std::unique_ptr<State> m_state;
    std::thread m_thread;
};
} // namespace mokl
