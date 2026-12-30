// Mark of Kri launcher: the game's own lettering, logo and icon. See launcher_look.h.
//
// BARB.WAD: count, then {name hash, size, 0, sectors} for each file; the files follow in that order, to the end.
// .at picture: name (64 bytes), width, height, bits (8), 20 bytes, then the pixels and at the end 256 RGBA colours.
// .sdb letters: 32 bytes each: name, width, height, x, y in the picture.
#include "launcher_look.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <system_error>

namespace mokl
{
namespace
{
constexpr uint64_t kSector = 2048;
using Bytes = std::vector<unsigned char>;

uint32_t le32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

class Disc
{
public:
    explicit Disc(const fs::path &iso) : m_in(iso, std::ios::binary)
    {
        std::error_code ec;
        m_size = fs::file_size(iso, ec);
        if (ec)
            m_size = 0;
    }
    bool read(uint64_t offset, uint64_t size, Bytes &out)
    {
        if (!m_in.is_open() || offset > m_size || size > m_size - offset)
            return false;
        out.resize(static_cast<size_t>(size));
        m_in.clear();
        m_in.seekg(static_cast<std::streamoff>(offset));
        m_in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(size));
        return m_in.gcount() == static_cast<std::streamsize>(size);
    }
    // A file of the root directory.
    bool find(const std::string &wanted, uint64_t &offset, uint64_t &size)
    {
        Bytes volume, dir;
        if (!read(16 * kSector, kSector, volume) || std::memcmp(volume.data(), "\x01" "CD001", 6) != 0)
            return false;
        const uint64_t dirSize = le32(&volume[156 + 10]);
        if (dirSize > (16u << 20) || !read(le32(&volume[156 + 2]) * kSector, dirSize, dir))
            return false;
        for (size_t pos = 0; pos < dir.size();)
        {
            const size_t length = dir[pos];
            if (length == 0)
            {
                pos = (pos / kSector + 1) * kSector;
                continue;
            }
            if (length < 34 || pos + length > dir.size() || 33u + dir[pos + 32] > length)
                return false;
            const unsigned char *e = &dir[pos];
            pos += length;
            std::string name(reinterpret_cast<const char *>(e + 33), e[32]);
            if (name.substr(0, name.find(';')) != wanted)
                continue;
            offset = le32(e + 2) * kSector;
            size = le32(e + 10);
            return true;
        }
        return false;
    }

private:
    std::ifstream m_in;
    uint64_t m_size = 0;
};

class Archive
{
public:
    explicit Archive(Disc &disc) : m_disc(disc)
    {
        uint64_t base = 0, size = 0;
        Bytes head, table;
        if (!disc.find("BARB.WAD", base, size) || !disc.read(base, 4, head))
            return;
        const uint32_t count = le32(head.data());
        if (count == 0 || count > 100000 || !disc.read(base + 4, count * 16ull, table))
            return;
        uint64_t sectors = 0;
        for (uint32_t i = 0; i < count; ++i)
            sectors += le32(&table[i * 16 + 12]);
        if (sectors > size / kSector)
            return;
        uint64_t at = base + (size / kSector - sectors) * kSector;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t held = le32(&table[i * 16 + 12]);
            m_files[le32(&table[i * 16])] = {at, std::min<uint64_t>(le32(&table[i * 16 + 4]), held * kSector)};
            at += held * kSector;
        }
    }
    bool read(const char *name, Bytes &out)
    {
        const auto f = m_files.find(archiveNameHash(name));
        return f != m_files.end() && f->second.second <= (4u << 20) && m_disc.read(f->second.first, f->second.second, out);
    }

private:
    Disc &m_disc;
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> m_files; // name hash -> offset, size
};

struct Picture
{
    int w = 0, h = 0;
    Bytes rgba;
    const unsigned char *at(int x, int y) const { return &rgba[(static_cast<size_t>(y) * w + x) * 4]; }
};

bool readPicture(const Bytes &file, Picture &p)
{
    constexpr size_t kHead = 96, kColours = 1024;
    if (file.size() < kHead + kColours)
        return false;
    const uint32_t w = le32(&file[64]), h = le32(&file[68]);
    if (le32(&file[72]) != 8 || w == 0 || h == 0 || w > 1024 || h > 1024 || file.size() < kHead + static_cast<size_t>(w) * h + kColours)
        return false;
    p.w = static_cast<int>(w);
    p.h = static_cast<int>(h);
    const size_t n = static_cast<size_t>(w) * h;
    p.rgba.resize(n * 4);
    for (size_t i = 0; i < n; ++i)
    {
        unsigned c = file[kHead + i];
        if ((c & 0x18) == 8 || (c & 0x18) == 16) // the order the PS2 keeps colours in
            c ^= 0x18;
        const unsigned char *colour = &file[kHead + n + c * 4];
        for (int k = 0; k < 3; ++k)
            p.rgba[i * 4 + k] = colour[k];
        p.rgba[i * 4 + 3] = static_cast<unsigned char>(std::min(255, colour[3] * 2));
    }
    return true;
}

bool readLetters(Archive &archive, std::vector<GameLetter> &letters)
{
    Bytes picture, table;
    Picture p;
    if (!archive.read("fonts\\shellS.at", picture) || !archive.read("fonts\\shellS.sdb", table) || !readPicture(picture, p))
        return false;
    std::array<bool, 128> have{};
    for (size_t i = 0; i + 32 <= table.size(); i += 32)
    {
        unsigned char c = table[i];
        if (c < 32 || c > 126 || table[i + 1] != 0) // names of more letters are pictures: buttons, arrows
            continue;
        if (c == '\'' && have[c])
            c = '`'; // the sheet has it under the same name
        const uint32_t w = le32(&table[i + 16]), h = le32(&table[i + 20]), x = le32(&table[i + 24]), y = le32(&table[i + 28]);
        if (have[c] || w == 0 || h == 0 || w > 64 || h > 64 || x + w > static_cast<uint32_t>(p.w) || y + h > static_cast<uint32_t>(p.h))
            continue;
        have[c] = true;
        GameLetter l;
        l.code = c;
        l.w = static_cast<int>(w);
        l.h = static_cast<int>(h);
        for (int v = 0; v < l.h; ++v)
            for (int u = 0; u < l.w; ++u)
            {
                const unsigned char *t = p.at(static_cast<int>(x) + u, static_cast<int>(y) + v); // white letters with a black edge; 128 = full
                l.cover.push_back(t[3] == 0 ? 0.0f : std::min(1.0f, t[0] / 128.0f));
            }
        letters.push_back(std::move(l));
    }
    for (unsigned char c = 'A'; c <= 'Z'; ++c)
        if (!have[c])
            return false;
    return true;
}

// ---- the letters as outlines -------------------------------------------------------------------

struct Point { float x, y; };
using Outline = std::vector<Point>;

// The lines where the letter is half covered, the letter always on the same side. Pixel units, y down.
std::vector<Outline> trace(const GameLetter &l)
{
    constexpr int kFine = 3; // steps for each pixel of the sheet
    const auto pixel = [&](int x, int y) { return x < 0 || y < 0 || x >= l.w || y >= l.h ? 0.0f : l.cover[static_cast<size_t>(y) * l.w + x]; };
    const auto weight = [](float t, float *w) { // Catmull-Rom
        w[0] = ((-0.5f * t + 1.0f) * t - 0.5f) * t;
        w[1] = (1.5f * t - 2.5f) * t * t + 1.0f;
        w[2] = ((-1.5f * t + 2.0f) * t + 0.5f) * t;
        w[3] = (0.5f * t - 0.5f) * t * t;
    };
    const int gw = (l.w + 3) * kFine + 1, gh = (l.h + 3) * kFine + 1; // from pixel centre -2 to w + 1
    std::vector<float> g(static_cast<size_t>(gw) * gh);
    for (int j = 0; j < gh; ++j)
        for (int i = 0; i < gw; ++i)
        {
            float wx[4], wy[4], sum = 0.0f;
            weight(static_cast<float>(i % kFine) / kFine, wx);
            weight(static_cast<float>(j % kFine) / kFine, wy);
            for (int v = 0; v < 4; ++v)
                for (int u = 0; u < 4; ++u)
                    sum += wx[u] * wy[v] * pixel(i / kFine - 3 + u, j / kFine - 3 + v);
            // Never exactly on the line, and nothing at the rim.
            g[static_cast<size_t>(j) * gw + i] = i == 0 || j == 0 || i == gw - 1 || j == gh - 1 ? -0.5f : (sum - 0.5f == 0.0f ? 1e-4f : sum - 0.5f);
        }
    const auto value = [&](int i, int j) { return g[static_cast<size_t>(j) * gw + i]; };
    // Each edge of the grid that the line crosses: 2 * node for the edge to the right, + 1 for the one down.
    const auto crossing = [&](int edge) {
        const int i = edge / 2 % gw, j = edge / 2 / gw, down = edge & 1;
        const float a = value(i, j), b = value(i + !down, j + down), t = a / (a - b);
        const auto place = [](float s) { return s / kFine - 2.0f + 0.5f; };
        return Point{place(i + (down ? 0.0f : t)), place(j + (down ? t : 0.0f))};
    };
    std::map<int, int> next;
    for (int j = 0; j + 1 < gh; ++j)
        for (int i = 0; i + 1 < gw; ++i)
        {
            const bool in[4] = {value(i, j) > 0, value(i + 1, j) > 0, value(i + 1, j + 1) > 0, value(i, j + 1) > 0};
            const int node = j * gw + i;
            const int side[4] = {node * 2, (node + 1) * 2 + 1, (node + gw) * 2, node * 2 + 1}; // top, right, bottom, left
            int enter[2], leave[2], ne = 0, nl = 0;
            for (int k = 0; k < 4; ++k) // around the square: side k lies between corners k and k + 1
                if (in[k] != in[(k + 1) & 3])
                    (in[k] ? leave[nl++] : enter[ne++]) = side[k];
            if (nl == 2)
            {
                // Two opposite corners: joined when the middle is covered.
                const bool joined = value(i, j) + value(i + 1, j) + value(i + 1, j + 1) + value(i, j + 1) > 0;
                const bool turned = !in[0]; // then the first side crossed is an entry
                // Going round, entries and exits alternate; a line cuts off either a covered or an empty corner.
                next[leave[0]] = enter[joined == turned ? 1 : 0];
                next[leave[1]] = enter[joined == turned ? 0 : 1];
            }
            else if (nl == 1)
                next[leave[0]] = enter[0];
        }
    std::vector<Outline> out;
    while (!next.empty())
    {
        Outline o;
        for (auto at = next.begin(); at != next.end();)
        {
            const int to = at->second;
            o.push_back(crossing(at->first));
            next.erase(at);
            at = next.find(to);
        }
        float area = 0.0f;
        for (size_t i = 0; i < o.size(); ++i)
        {
            const Point &a = o[i], &b = o[(i + 1) % o.size()];
            area += (a.x * b.y - b.x * a.y) * 0.5f;
        }
        if (o.size() >= 6 && std::abs(area) > 0.4f) // not the specks of the sheet
            out.push_back(std::move(o));
    }
    return out;
}

void be16(Bytes &b, int v)
{
    b.push_back(static_cast<unsigned char>(v >> 8));
    b.push_back(static_cast<unsigned char>(v));
}
void be32(Bytes &b, uint32_t v)
{
    be16(b, static_cast<int>(v >> 16));
    be16(b, static_cast<int>(v & 0xffffu));
}

// ---- logo and icon -----------------------------------------------------------------------------

struct Box { int x0, y0, x1, y1; };

// The logo is on black. The darker a pixel, the more is seen through it, but its own dark blues stay solid.
void clearBlack(Picture &p)
{
    for (size_t i = 0; i < p.rgba.size(); i += 4)
    {
        const int top = std::max({p.rgba[i], p.rgba[i + 1], p.rgba[i + 2]});
        p.rgba[i + 3] = static_cast<unsigned char>(std::clamp((top - 12) * 5, 0, 255));
        for (int k = 0; k < 3; ++k) // made for a black screen, too dark on slate
            p.rgba[i + k] = static_cast<unsigned char>(std::min(255, p.rgba[i + k] * 8 / 5 + 6));
    }
}
bool visibleBox(const Picture &p, Box &b)
{
    b = {p.w, p.h, 0, 0};
    for (int y = 0; y < p.h; ++y)
        for (int x = 0; x < p.w; ++x)
            if (p.at(x, y)[3] > 32)
                b = {std::min(b.x0, x), std::min(b.y0, y), std::max(b.x1, x + 1), std::max(b.y1, y + 1)};
    return b.x1 > b.x0 && b.y1 > b.y0;
}

// The first letter: the part that hangs together with the logo's leftmost pixel, on a tile of the title screen's slate.
Bytes makeIcon(const Picture &logo)
{
    Picture m = logo;
    std::vector<char> part(static_cast<size_t>(m.w) * m.h);
    std::vector<int> todo;
    for (int x = 0; x < m.w && todo.empty(); ++x)
        for (int y = 0; y < m.h && todo.empty(); ++y)
            if (m.at(x, y)[3] > 200)
                todo.push_back(y * m.w + x);
    for (const int i : todo)
        part[i] = 1;
    while (!todo.empty())
    {
        const int i = todo.back(), x = i % m.w, y = i / m.w;
        todo.pop_back();
        for (int v = std::max(0, y - 1); v <= std::min(m.h - 1, y + 1); ++v)
            for (int u = std::max(0, x - 1); u <= std::min(m.w - 1, x + 1); ++u)
                if (char &seen = part[static_cast<size_t>(v) * m.w + u]; !seen && m.at(u, v)[3] > 60)
                    seen = 1, todo.push_back(v * m.w + u);
    }
    for (size_t i = 0; i < part.size(); ++i)
        if (!part[i])
            m.rgba[i * 4 + 3] = 0;
    Box b;
    if (!visibleBox(m, b))
        return {};
    const float side = std::max(b.x1 - b.x0, b.y1 - b.y0) * 1.14f, left = (b.x0 + b.x1 - side) * 0.5f, top = (b.y0 + b.y1 - side) * 0.5f;

    static const int kSizes[] = {256, 64, 48, 32, 24, 16};
    Bytes head, body;
    const auto put16 = [](Bytes &o, unsigned v) { o.push_back(static_cast<unsigned char>(v)); o.push_back(static_cast<unsigned char>(v >> 8)); };
    const auto put32 = [&](Bytes &o, unsigned v) { put16(o, v & 0xffffu); put16(o, v >> 16); };
    put16(head, 0), put16(head, 1), put16(head, static_cast<unsigned>(std::size(kSizes)));
    for (const int n : kSizes)
    {
        const size_t start = body.size();
        put32(body, 40), put32(body, n), put32(body, n * 2), put16(body, 1), put16(body, 32);
        for (int k = 0; k < 6; ++k)
            put32(body, 0);
        const float step = side / n;
        const int taps = std::max(4, static_cast<int>(std::ceil(step * 2.0f))); // samples each way for a pixel
        for (int y = n - 1; y >= 0; --y)
            for (int x = 0; x < n; ++x)
            {
                float sum[4] = {}, tile = 0.0f;
                for (int v = 0; v < taps; ++v)
                    for (int u = 0; u < taps; ++u)
                    {
                        const float px = x + (u + 0.5f) / taps, py = y + (v + 0.5f) / taps;
                        const float r = n * 0.18f, dx = std::max({r - px, px - (n - r), 0.0f}), dy = std::max({r - py, py - (n - r), 0.0f});
                        tile += dx * dx + dy * dy <= r * r ? 1.0f : 0.0f;
                        const float sx = left + px * step - 0.5f, sy = top + py * step - 0.5f;
                        const int ix = static_cast<int>(std::floor(sx)), iy = static_cast<int>(std::floor(sy));
                        for (int k = 0; k < 4; ++k)
                        {
                            const int qx = ix + (k & 1), qy = iy + (k >> 1);
                            if (qx < 0 || qy < 0 || qx >= m.w || qy >= m.h)
                                continue;
                            const float share = (k & 1 ? sx - ix : 1 - sx + ix) * (k >> 1 ? sy - iy : 1 - sy + iy);
                            const unsigned char *t = m.at(qx, qy);
                            const float a = share * t[3] / 255.0f;
                            for (int c = 0; c < 3; ++c)
                                sum[c] += a * t[c];
                            sum[3] += a;
                        }
                    }
                const float all = static_cast<float>(taps * taps), a = sum[3] / all, down = static_cast<float>(y) / n;
                const float mist[3] = {74.0f - 46.0f * down, 77.0f - 48.0f * down, 108.0f - 62.0f * down};
                for (int c = 2; c >= 0; --c)
                    body.push_back(static_cast<unsigned char>(std::clamp(sum[c] / all * (n <= 48 ? 1.3f : 1.0f) + mist[c] * (1.0f - a), 0.0f, 255.0f)));
                body.push_back(static_cast<unsigned char>(tile / all * 255.0f + 0.5f));
            }
        body.insert(body.end(), static_cast<size_t>((n + 31) / 32 * 4) * n, 0); // the old mask: the alpha counts
        head.push_back(static_cast<unsigned char>(n)); // 256 is written as 0
        head.push_back(static_cast<unsigned char>(n));
        put16(head, 0), put16(head, 1), put16(head, 32);
        put32(head, static_cast<unsigned>(body.size() - start));
        put32(head, static_cast<unsigned>(6 + 16 * std::size(kSizes) + start));
    }
    head.insert(head.end(), body.begin(), body.end());
    return head;
}
} // namespace

uint32_t archiveNameHash(const char *name)
{
    uint32_t h = 0;
    for (; *name; ++name)
    {
        const char c = *name == '/' ? '\\' : *name >= 'a' && *name <= 'z' ? static_cast<char>(*name - 32) : *name;
        h = h * 131 + static_cast<unsigned char>(c);
    }
    return h;
}

Bytes makeFont(const std::vector<GameLetter> &letters)
{
    constexpr float kUnits = 64.0f;                 // for a pixel of the sheet
    constexpr int kEm = 23 * 64, kBase = 14, kUp = 18 * 64, kDown = -5 * 64; // capitals stand on line 14 and are 13 high
    constexpr int kFirst = 32, kCodes = 95;
    Bytes glyf, loca, hmtx, cmap;
    std::array<int, kCodes> glyphOf{};
    int glyphs = 0, xMinAll = 0, yMinAll = 0, xMaxAll = 0, yMaxAll = 0, wide = 0, mostPoints = 0, mostLines = 0;
    const auto add = [&](const GameLetter *l, float scale) {
        be32(loca, static_cast<uint32_t>(glyf.size()));
        const float narrow = l && l->code == '-' ? 0.55f : 1.0f; // the game's is as long as a dash
        const std::vector<Outline> lines = l ? trace(*l) : std::vector<Outline>();
        std::vector<std::vector<std::array<int, 2>>> o;
        int x0 = 32767, y0 = 32767, x1 = -32768, y1 = -32768, points = 0;
        for (const Outline &line : lines)
        {
            o.emplace_back();
            for (const Point &p : line)
            {
                const std::array<int, 2> q = {static_cast<int>(std::lround(p.x * kUnits * scale * narrow)), static_cast<int>(std::lround((kBase - p.y) * kUnits * scale))};
                if (!o.back().empty() && o.back().back() == q)
                    continue;
                o.back().push_back(q);
                x0 = std::min(x0, q[0]), y0 = std::min(y0, q[1]), x1 = std::max(x1, q[0]), y1 = std::max(y1, q[1]);
            }
            points += static_cast<int>(o.back().size());
        }
        const int advance = l ? static_cast<int>((l->code == ' ' ? 7.0f : l->w * scale * narrow - 0.5f) * kUnits) : kEm / 2;
        be16(hmtx, advance);
        be16(hmtx, points ? x0 : 0);
        wide = std::max(wide, advance);
        if (points)
        {
            be16(glyf, static_cast<int>(o.size()));
            be16(glyf, x0), be16(glyf, y0), be16(glyf, x1), be16(glyf, y1);
            int end = -1;
            for (const auto &line : o)
                be16(glyf, end += static_cast<int>(line.size()));
            be16(glyf, 0);
            // All points off the line: the outline is the smooth curve between them.
            glyf.insert(glyf.end(), static_cast<size_t>(points), 0);
            for (int axis = 0; axis < 2; ++axis)
            {
                int last = 0;
                for (const auto &line : o)
                    for (const auto &q : line)
                        be16(glyf, q[axis] - last), last = q[axis];
            }
            while (glyf.size() % 4)
                glyf.push_back(0);
            xMinAll = std::min(xMinAll, x0), yMinAll = std::min(yMinAll, y0), xMaxAll = std::max(xMaxAll, x1), yMaxAll = std::max(yMaxAll, y1);
            mostPoints = std::max(mostPoints, points), mostLines = std::max(mostLines, static_cast<int>(o.size()));
        }
        ++glyphs;
    };
    add(nullptr, 1.0f); // the glyph for what is missing
    for (const GameLetter &l : letters)
        if (l.code >= kFirst && l.code < kFirst + kCodes && l.w > 0 && l.h > 0 && l.cover.size() == static_cast<size_t>(l.w) * l.h)
        {
            glyphOf[l.code - kFirst] = glyphs;
            add(&l, 1.0f);
        }
    // The game writes in capitals only. Small capitals for lower case keep longer texts readable.
    for (const GameLetter &l : letters)
        if (l.code >= 'A' && l.code <= 'Z' && glyphOf[l.code - kFirst] != 0 && glyphOf[l.code + 32 - kFirst] == 0)
        {
            glyphOf[l.code + 32 - kFirst] = glyphs;
            add(&l, 0.8f);
        }
    be32(loca, static_cast<uint32_t>(glyf.size()));
    // One table, format 6: a run of codes.
    be16(cmap, 0), be16(cmap, 1), be16(cmap, 3), be16(cmap, 1), be32(cmap, 12);
    be16(cmap, 6), be16(cmap, 10 + kCodes * 2), be16(cmap, 0), be16(cmap, kFirst), be16(cmap, kCodes);
    for (const int g : glyphOf)
        be16(cmap, g);

    Bytes headT, hhea, maxp;
    be32(headT, 0x10000), be32(headT, 0x10000), be32(headT, 0), be32(headT, 0x5F0F3CF5), be16(headT, 3), be16(headT, kEm);
    for (int i = 0; i < 4; ++i)
        be32(headT, 0); // dates
    be16(headT, xMinAll), be16(headT, yMinAll), be16(headT, xMaxAll), be16(headT, yMaxAll);
    be16(headT, 0), be16(headT, 8), be16(headT, 2), be16(headT, 1), be16(headT, 0);
    be32(hhea, 0x10000), be16(hhea, kUp), be16(hhea, kDown), be16(hhea, 0), be16(hhea, wide);
    be16(hhea, xMinAll), be16(hhea, 0), be16(hhea, xMaxAll), be16(hhea, 1);
    for (int i = 0; i < 7; ++i)
        be16(hhea, 0);
    be16(hhea, glyphs);
    be32(maxp, 0x10000), be16(maxp, glyphs), be16(maxp, mostPoints), be16(maxp, mostLines), be16(maxp, 0), be16(maxp, 0), be16(maxp, 1);
    for (int i = 0; i < 8; ++i)
        be16(maxp, 0);

    const std::pair<const char *, const Bytes *> tables[] = {{"cmap", &cmap}, {"glyf", &glyf}, {"head", &headT}, {"hhea", &hhea},
                                                             {"hmtx", &hmtx}, {"loca", &loca}, {"maxp", &maxp}};
    constexpr int kTables = static_cast<int>(std::size(tables));
    Bytes file;
    be32(file, 0x10000), be16(file, kTables), be16(file, 64), be16(file, 2), be16(file, kTables * 16 - 64);
    size_t at = 12 + 16 * kTables;
    for (const auto &[tag, data] : tables)
    {
        file.insert(file.end(), tag, tag + 4);
        be32(file, 0), be32(file, static_cast<uint32_t>(at)), be32(file, static_cast<uint32_t>(data->size()));
        at += (data->size() + 3) / 4 * 4;
    }
    for (const auto &[tag, data] : tables)
    {
        file.insert(file.end(), data->begin(), data->end());
        while (file.size() % 4)
            file.push_back(0);
    }
    return file;
}

bool loadGameLook(const fs::path &iso, GameLook &look)
{
    look = {};
    std::error_code ec;
    if (iso.empty() || !fs::is_regular_file(iso, ec))
        return false;
    Disc disc(iso);
    Archive archive(disc);
    std::vector<GameLetter> letters;
    Bytes file;
    Picture logo;
    Box b;
    if (!readLetters(archive, letters) || !archive.read("sprite\\logo0.at", file) || !readPicture(file, logo))
        return false;
    clearBlack(logo);
    if (!visibleBox(logo, b))
        return false;
    look.icon = makeIcon(logo);
    look.font = makeFont(letters);
    look.logoW = b.x1 - b.x0;
    look.logoH = b.y1 - b.y0;
    for (int y = b.y0; y < b.y1; ++y)
        look.logo.insert(look.logo.end(), logo.at(b.x0, y), logo.at(b.x0, y) + static_cast<size_t>(look.logoW) * 4);
    look.native = readGameArt([&](const std::string &name, Bytes &content) { return archive.read(name.c_str(), content); }, look.art);
    return true;
}

bool writeGameIcon(const GameLook &look, const fs::path &file)
{
    if (look.icon.empty())
        return false;
    {
        std::ifstream in(file, std::ios::binary);
        if (in && Bytes(std::istreambuf_iterator<char>(in), {}) == look.icon)
            return true;
    }
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path part = fs::path(file) += L".new"; // whole or not at all: the shortcut may read it at any time
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(look.icon.data()), static_cast<std::streamsize>(look.icon.size()));
        out.close();
        if (!out)
            return false;
    }
    fs::rename(part, file, ec);
    return !ec;
}

fs::path gameIconPath(const fs::path &elf) { return elf.parent_path() / "look" / "MarkOfKri_emblem.ico"; } // Windows keeps showing the old picture of a name it knows
} // namespace mokl
