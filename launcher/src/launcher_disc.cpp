// Mark of Kri launcher: disc image check and executable extraction (port of byog.py's extract_elf).
#include "launcher_disc.h"
#include "launcher_core.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <vector>

namespace mokl
{
namespace
{
constexpr uint64_t kSector = 2048;
constexpr uint64_t kMaxDirectory = 16u << 20;
constexpr uint64_t kMaxExecutable = 64u << 20;

class Sha256
{
public:
    Sha256()
    {
        if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &m_hash, nullptr, 0, nullptr, 0, 0) != 0)
            m_hash = nullptr;
    }
    ~Sha256()
    {
        if (m_hash)
            BCryptDestroyHash(m_hash);
    }
    Sha256(const Sha256 &) = delete;
    Sha256 &operator=(const Sha256 &) = delete;
    void add(const void *data, size_t size)
    {
        if (m_hash && BCryptHashData(m_hash, static_cast<PUCHAR>(const_cast<void *>(data)), static_cast<ULONG>(size), 0) != 0)
        {
            BCryptDestroyHash(m_hash);
            m_hash = nullptr;
        }
    }
    std::string hex() // "" on failure
    {
        unsigned char d[32];
        if (!m_hash || BCryptFinishHash(m_hash, d, sizeof(d), 0) != 0)
            return {};
        static const char *digits = "0123456789abcdef";
        std::string s;
        for (unsigned char b : d)
        {
            s += digits[b >> 4];
            s += digits[b & 15];
        }
        return s;
    }

private:
    BCRYPT_HASH_HANDLE m_hash = nullptr;
};

uint32_t le32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
bool readAt(std::ifstream &in, uint64_t fileSize, uint64_t offset, uint64_t size, std::vector<unsigned char> &out)
{
    if (offset > fileSize || size > fileSize - offset)
        return false;
    out.resize(static_cast<size_t>(size));
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset));
    in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(size));
    return in.gcount() == static_cast<std::streamsize>(size);
}
// "SLUS_123.45" and alike: the executable of a PS2 disc.
bool isPs2ExecutableName(const std::string &n)
{
    return n.size() == 11 && n[0] == 'S' && n[4] == '_' && n[8] == '.' && std::isdigit(static_cast<unsigned char>(n[5])) &&
           std::isdigit(static_cast<unsigned char>(n[10]));
}
std::string fileSha256(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    if (!in)
        return {};
    Sha256 h;
    std::vector<char> buf(1u << 16);
    while (in.read(buf.data(), static_cast<std::streamsize>(buf.size())) || in.gcount() > 0)
        h.add(buf.data(), static_cast<size_t>(in.gcount()));
    return h.hex();
}

DiscResult fail(DiscStatus s, std::string message) { return {s, std::move(message)}; }
const char *kIncomplete = "The disc image ends too early: it is incomplete or damaged. Make the image from your disc again.";
const char *kNeeded = "This port needs The Mark of Kri, USA version (SCUS-97140).";

// Finds the executable in the root directory and reads it.
DiscResult readExecutable(const fs::path &iso, const DiscExpect &expect, std::vector<unsigned char> &elf)
{
    std::error_code ec;
    if (!fs::is_regular_file(iso, ec))
        return fail(DiscStatus::Missing, "Disc image not found: " + toUtf8(iso));
    const uint64_t fileSize = fs::file_size(iso, ec);
    std::ifstream in(iso, std::ios::binary);
    if (ec || !in)
        return fail(DiscStatus::Damaged, "The disc image could not be opened: " + toUtf8(iso));
    std::vector<unsigned char> volume;
    if (!readAt(in, fileSize, 16 * kSector, kSector, volume) || std::memcmp(volume.data(), "\x01" "CD001", 6) != 0)
        return fail(DiscStatus::NotIso, "This is not a plain .iso disc image (2048 bytes per sector). Unpack .7z / .zip "
                                        "files, and convert .cso / .chd / .bin images to .iso first.");
    if (static_cast<uint64_t>(le32(&volume[80])) * kSector > fileSize)
        return fail(DiscStatus::Damaged, kIncomplete);
    const uint64_t dirOffset = static_cast<uint64_t>(le32(&volume[156 + 2])) * kSector;
    const uint64_t dirSize = le32(&volume[156 + 10]);
    std::vector<unsigned char> dir;
    if (dirSize > kMaxDirectory || !readAt(in, fileSize, dirOffset, dirSize, dir))
        return fail(DiscStatus::Damaged, kIncomplete);

    std::string other;
    uint64_t offset = 0, size = 0;
    bool found = false;
    for (size_t pos = 0; pos < dir.size();)
    {
        const size_t length = dir[pos];
        if (length == 0) // records do not cross sectors: the rest of this one is padding
        {
            pos = (pos / kSector + 1) * kSector;
            continue;
        }
        if (length < 34 || pos + length > dir.size() || 33u + dir[pos + 32] > length)
            return fail(DiscStatus::Damaged, "The disc image's file list is damaged.");
        const unsigned char *e = &dir[pos];
        pos += length;
        if (e[25] & 2) // directory
            continue;
        std::string name(reinterpret_cast<const char *>(e + 33), e[32]);
        name = name.substr(0, name.find(';'));
        for (char &c : name)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (name == expect.elfName)
        {
            found = true;
            offset = static_cast<uint64_t>(le32(e + 2)) * kSector;
            size = le32(e + 10);
        }
        else if (isPs2ExecutableName(name))
            other += (other.empty() ? "" : ", ") + name;
    }
    if (!found)
    {
        if (!other.empty())
            return fail(DiscStatus::WrongRegion, "This is another game or region (found " + other + ", not " +
                                                     expect.elfName + "). " + kNeeded);
        return fail(DiscStatus::WrongRegion, std::string("This is not a PlayStation 2 game disc. ") + kNeeded);
    }
    if (size > kMaxExecutable || !readAt(in, fileSize, offset, size, elf))
        return fail(DiscStatus::Damaged, kIncomplete);
    if (sha256Hex(elf.data(), elf.size()) != expect.elfSha256)
        return fail(DiscStatus::WrongExecutable, expect.elfName + " on this disc is not the version the port was made "
                                                 "for. The image is patched or damaged. " + kNeeded);
    return {DiscStatus::Ok, {}};
}

bool writeExecutable(const fs::path &target, const std::vector<unsigned char> &elf, const std::string &sha)
{
    std::error_code ec;
    if (fs::exists(target, ec))
    {
        if (fileSha256(target) == sha)
            return true;
        fs::path backup = target;
        backup += L".bak";
        if (!fs::copy_file(target, backup, fs::copy_options::overwrite_existing, ec) || ec)
            return false;
    }
    fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
        if (!out.flush())
            return false;
    }
    return MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}
} // namespace

const DiscExpect &markOfKriDisc()
{
    static const DiscExpect e = {"SCUS_971.40", "10eb2236a43dc07daf32cb2e9372c902811019fa898a9b3d2f59bd4b577fcb58",
                                 "c3e039b928c179233378c67e483ec2b735d205b546d13cbf278801d1c633459b"};
    return e;
}

std::string sha256Hex(const void *data, size_t size)
{
    Sha256 h;
    h.add(data, size);
    return h.hex();
}

DiscResult checkDisc(const fs::path &iso, const DiscExpect &expect)
{
    std::vector<unsigned char> elf;
    return readExecutable(iso, expect, elf);
}

DiscResult setUpFromDisc(const fs::path &iso, const fs::path &elfTarget, const DiscExpect &expect, DiscProgress &progress)
{
    std::vector<unsigned char> elf;
    DiscResult r = readExecutable(iso, expect, elf);
    if (r.status != DiscStatus::Ok)
        return r;

    std::error_code ec;
    progress.total = fs::file_size(iso, ec);
    std::ifstream in(iso, std::ios::binary);
    if (ec || !in)
        return fail(DiscStatus::Damaged, "The disc image could not be opened: " + toUtf8(iso));
    Sha256 h;
    std::vector<char> buf(4u << 20);
    uint64_t done = 0;
    while (done < progress.total.load())
    {
        if (progress.cancel.load())
            return fail(DiscStatus::Cancelled, "Cancelled.");
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const size_t n = static_cast<size_t>(in.gcount());
        if (n == 0)
            return fail(DiscStatus::Damaged, "The disc image could not be read to the end (bad drive sectors, or the "
                                             "file changed). Make the image from your disc again.");
        h.add(buf.data(), n);
        done += n;
        progress.done = done;
    }
    const std::string isoSha = h.hex();
    if (progress.cancel.load())
        return fail(DiscStatus::Cancelled, "Cancelled.");

    if (!writeExecutable(elfTarget, elf, expect.elfSha256))
        return fail(DiscStatus::WriteError, "Could not write " + toUtf8(elfTarget) +
                                                ". Check that the game folder is not read-only.");
    if (isoSha != expect.isoSha256)
        return {DiscStatus::OtherImage, "The game program on this disc is right, but the image differs from the one the "
                                        "port is tested with. It may be damaged or modified: if data is missing, the "
                                        "game can fail later."};
    return {DiscStatus::Ok, "Disc image verified."};
}

void DiscJob::start(const fs::path &iso, const fs::path &elfTarget, const DiscExpect &expect)
{
    stop();
    m_state = std::make_unique<State>();
    State *s = m_state.get();
    m_thread = std::thread([s, iso, elfTarget, expect] {
        try
        {
            s->result = setUpFromDisc(iso, elfTarget, expect, s->progress);
        }
        catch (const std::exception &e)
        {
            s->result = {DiscStatus::Damaged, std::string("The disc image could not be checked: ") + e.what()};
        }
        s->done = true;
    });
}

float DiscJob::fraction() const
{
    if (!m_state)
        return 0.0f;
    const uint64_t total = m_state->progress.total.load();
    return total ? static_cast<float>(static_cast<double>(m_state->progress.done.load()) / static_cast<double>(total)) : 0.0f;
}

void DiscJob::cancel()
{
    if (m_state)
        m_state->progress.cancel = true;
}

DiscResult DiscJob::take()
{
    if (m_thread.joinable())
        m_thread.join();
    DiscResult r = m_state ? m_state->result : DiscResult{};
    m_state.reset();
    return r;
}

void DiscJob::stop()
{
    cancel();
    if (m_thread.joinable())
        m_thread.join();
    m_state.reset();
}
} // namespace mokl
