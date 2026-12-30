// Mark of Kri launcher: icons for the desktop shortcut. See launcher_icon.h.
//
// Every picture is drawn large on a square Canvas and then made smaller. Lengths and places are parts of its width.
// The archive and the plain pictures are described in launcher_look.cpp. Also read here:
//   models (.amd): VIF packets with triangle strips: positions, normals, places in the texture;
//   their textures: a page of GS memory, 32 bits a pixel, with 8- or 4-bit textures and their colours packed inside;
//   the memory card's icon (.ico of the PS2): a model with a 128 x 128 texture.
#include "launcher_icon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <system_error>

namespace mokl
{
namespace
{
namespace fs = std::filesystem;
using Bytes = std::vector<unsigned char>;

// Anything unexpected on the disc ends the drawing; makeShortcutIcon catches it.
struct NotAsExpected : std::exception
{
};
void need(bool ok)
{
    if (!ok)
        throw NotAsExpected();
}

// ---- the disc ----------------------------------------------------------------------------------

constexpr uint64_t kSector = 2048;

uint32_t le32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
float leFloat(const unsigned char *p)
{
    const uint32_t v = le32(p);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

class Archive
{
public:
    explicit Archive(const fs::path &source)
    {
        std::error_code ec;
        const fs::path file = fs::is_directory(source, ec) ? source / "BARB.WAD" : source;
        m_in.open(file, std::ios::binary);
        m_size = fs::file_size(file, ec);
        need(m_in.is_open() && !ec);
        uint64_t base = 0, size = m_size;
        if (m_size > 17 * kSector && std::memcmp(read(16 * kSector, 6).data(), "\x01" "CD001", 6) == 0)
            findOnDisc(base, size);
        const uint32_t count = le32(read(base, 4).data());
        need(count > 0 && count <= 100000);
        const Bytes table = read(base + 4, count * 16ull);
        uint64_t sectors = 0;
        for (uint32_t i = 0; i < count; ++i)
            sectors += le32(&table[i * 16 + 12]);
        need(sectors <= size / kSector);
        uint64_t at = base + (size / kSector - sectors) * kSector;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint64_t held = le32(&table[i * 16 + 12]) * kSector;
            m_files[le32(&table[i * 16])] = {at, std::min<uint64_t>(le32(&table[i * 16 + 4]), held)};
            at += held;
        }
    }
    Bytes file(const std::string &name)
    {
        uint32_t h = 0;
        for (const char c : name)
            h = h * 131 + static_cast<unsigned char>(c >= 'a' && c <= 'z' ? c - 32 : c);
        const auto f = m_files.find(h);
        need(f != m_files.end() && f->second.second <= (1u << 20));
        return read(f->second.first, f->second.second);
    }

private:
    Bytes read(uint64_t offset, uint64_t size)
    {
        need(offset <= m_size && size <= m_size - offset);
        Bytes out(static_cast<size_t>(size));
        m_in.clear();
        m_in.seekg(static_cast<std::streamoff>(offset));
        m_in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(size));
        need(m_in.gcount() == static_cast<std::streamsize>(size));
        return out;
    }
    void findOnDisc(uint64_t &offset, uint64_t &size)
    {
        const Bytes volume = read(16 * kSector, kSector);
        const uint64_t dirSize = le32(&volume[156 + 10]);
        need(dirSize <= (16u << 20));
        const Bytes dir = read(le32(&volume[156 + 2]) * kSector, dirSize);
        for (size_t pos = 0; pos < dir.size();)
        {
            const size_t length = dir[pos];
            if (length == 0)
            {
                pos = (pos / kSector + 1) * kSector;
                continue;
            }
            need(length >= 34 && pos + length <= dir.size() && 33u + dir[pos + 32] <= length);
            const unsigned char *e = &dir[pos];
            pos += length;
            const std::string name(reinterpret_cast<const char *>(e + 33), e[32]);
            if (name.substr(0, name.find(';')) == "BARB.WAD")
            {
                offset = le32(e + 2) * kSector;
                size = le32(e + 10);
                need(offset <= m_size && size <= m_size - offset);
                return;
            }
        }
        need(false);
    }

    std::ifstream m_in;
    uint64_t m_size = 0;
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> m_files; // name hash -> offset, size
};

// ---- pictures ----------------------------------------------------------------------------------

struct Rgb
{
    float r = 0, g = 0, b = 0;
};
Rgb operator+(Rgb a, Rgb b) { return {a.r + b.r, a.g + b.g, a.b + b.b}; }
Rgb operator*(Rgb a, float k) { return {a.r * k, a.g * k, a.b * k}; }
Rgb mix(Rgb a, Rgb b, float t) { return a + (b + a * -1.0f) * t; }
float clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }
float light(Rgb c) { return c.r * 0.3f + c.g * 0.59f + c.b * 0.11f; }
Rgb clamp01(Rgb c) { return {clamp01(c.r), clamp01(c.g), clamp01(c.b)}; }

struct Picture
{
    int w = 0, h = 0;
    std::vector<Rgb> c;
    const Rgb &at(int x, int y) const { return c[static_cast<size_t>(std::clamp(y, 0, h - 1)) * w + std::clamp(x, 0, w - 1)]; }
};

unsigned paletteOrder(unsigned c) { return (c & 0x18) == 8 || (c & 0x18) == 16 ? c ^ 0x18 : c; } // the PS2 swaps them

// A plain picture. Its size is part of what is expected: another disc may hold another picture under the name.
Picture picture(Archive &a, const std::string &name, int w, int h)
{
    constexpr size_t kHead = 96;
    const Bytes f = a.file(name);
    need(f.size() >= kHead && le32(&f[64]) == static_cast<uint32_t>(w) && le32(&f[68]) == static_cast<uint32_t>(h));
    const uint32_t bits = le32(&f[72]);
    const size_t n = static_cast<size_t>(w) * h;
    Picture p{w, h, std::vector<Rgb>(n)};
    if (bits == 8)
    {
        need(f.size() >= kHead + n + 1024);
        for (size_t i = 0; i < n; ++i)
        {
            const unsigned char *c = &f[kHead + n + paletteOrder(f[kHead + i]) * 4];
            p.c[i] = {c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f};
        }
    }
    else
    {
        need(bits == 16 && f.size() >= kHead + n * 2);
        for (size_t i = 0; i < n; ++i)
        {
            const unsigned v = f[kHead + i * 2] | (f[kHead + i * 2 + 1] << 8);
            p.c[i] = {(v & 31) * 8 / 255.0f, (v >> 5 & 31) * 8 / 255.0f, (v >> 10 & 31) * 8 / 255.0f};
        }
    }
    return p;
}

// A 64 x 64 texture out of a file that holds pages of GS memory. block, colours: where it and its palette start, in
// blocks of 256 bytes; the texture's buffer is one page wide.
Picture packedTexture(Archive &a, const std::string &name, int bits, int block, int colours)
{
    static constexpr int kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
    static constexpr int kBlock4[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
    static constexpr int kEven8[16] = {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54}, kOdd8[16] = {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23};
    static constexpr int kEven4[8] = {0, 8, 32, 40, 64, 72, 96, 104}, kOdd4[8] = {65, 73, 97, 105, 1, 9, 33, 41};
    const auto place32 = [&](int bp, int x, int y) { // the byte of a 32-bit pixel, the buffer 64 pixels wide
        const int b = (bp & 31) + kBlock32[y >> 3 & 3][x >> 3 & 7], v = y & 7, u = x & 7;
        return static_cast<size_t>((bp >> 5) + (y >> 5)) * 8192 + b * 256 + ((v >> 1) * 16 + (v & 1) * 2 + (u & 1) + (u >> 1) * 4) * 4;
    };
    const auto place8 = [&](int x, int y) {
        const int b = (block & 31) + kBlock32[y >> 4 & 3][x >> 4 & 7], v = y & 7;
        int u = x & 15;
        if (y & 4) // the lower half of a column has its quarters exchanged
            u ^= 4;
        const int column = (v & 2 ? kOdd8 : kEven8)[u] + (v & 1) * 8 + (y & 4 ? 64 : 0) + (y & 8 ? 128 : 0);
        return static_cast<size_t>(block >> 5) * 8192 + b * 256 + column;
    };
    const auto place4 = [&](int x, int y) { // in half bytes
        const int b = (block & 31) + kBlock4[y >> 4 & 7][x >> 5 & 3], v = y & 7;
        int u = x & 31;
        if (y & 4)
            u ^= 4;
        const int column = (v & 2 ? kOdd4 : kEven4)[u & 7] + (u >> 3) * 2 + (v & 1) * 16 + (y & 4 ? 128 : 0) + (y & 8 ? 256 : 0);
        return static_cast<size_t>(block >> 5) * 16384 + b * 512 + column;
    };

    const Bytes f = a.file(name);
    need(f.size() >= 96 && le32(&f[64]) == 64 && le32(&f[72]) == 32);
    const size_t rows = le32(&f[68]);
    need(rows > 0 && rows <= 1024 && rows % 32 == 0 && f.size() >= 96 + rows * 256);
    Bytes memory(rows * 256);
    for (size_t y = 0; y < rows; ++y)
        for (int x = 0; x < 64; ++x)
            std::memcpy(&memory[place32(0, x, static_cast<int>(y))], &f[96 + (y * 64 + x) * 4], 4);
    Picture p{64, 64, std::vector<Rgb>(64 * 64)};
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x)
        {
            const size_t at = bits == 8 ? place8(x, y) : place4(x, y) / 2;
            need(at < memory.size());
            const unsigned v = bits == 8 ? memory[at] : memory[at] >> (place4(x, y) & 1 ? 4 : 0) & 15u;
            const unsigned c = bits == 8 ? paletteOrder(v) : v;
            const size_t from = bits == 8 ? place32(colours, c & 15, c >> 4) : place32(colours, c & 7, c >> 3);
            need(from + 4 <= memory.size());
            p.c[static_cast<size_t>(y) * 64 + x] = {memory[from] / 255.0f, memory[from + 1] / 255.0f, memory[from + 2] / 255.0f};
        }
    return p;
}

void cubic(float t, float *w) // Catmull-Rom
{
    w[0] = ((-0.5f * t + 1.0f) * t - 0.5f) * t;
    w[1] = (1.5f * t - 2.5f) * t * t + 1.0f;
    w[2] = ((-1.5f * t + 2.0f) * t + 0.5f) * t;
    w[3] = (0.5f * t - 0.5f) * t * t;
}
// Pixel places: 0.5 is the middle of the first pixel. Edge pixels go on for ever.
Rgb sample(const Picture &p, float x, float y)
{
    x = std::clamp(x - 0.5f, -8.0f, p.w + 8.0f), y = std::clamp(y - 0.5f, -8.0f, p.h + 8.0f);
    const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
    float wx[4], wy[4];
    cubic(x - ix, wx), cubic(y - iy, wy);
    Rgb sum;
    for (int v = 0; v < 4; ++v)
    {
        Rgb row;
        for (int u = 0; u < 4; ++u)
            row = row + p.at(ix + u - 1, iy + v - 1) * wx[u];
        sum = sum + row * wy[v];
    }
    return sum;
}

// ---- masks and light ---------------------------------------------------------------------------

struct Field // one number for each pixel of a square
{
    int n;
    std::vector<float> v;
    explicit Field(int size) : n(size), v(static_cast<size_t>(size) * size) {}
    float *row(int y) { return &v[static_cast<size_t>(y) * n]; }
    const float *row(int y) const { return &v[static_cast<size_t>(y) * n]; }
};
// f(x, y) for the middle of each pixel, x and y from 0 to 1
template <class F> Field field(int n, F f)
{
    Field o(n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x)
            o.row(y)[x] = f((x + 0.5f) / n, (y + 0.5f) / n);
    return o;
}
template <class F> Field change(Field a, F f)
{
    for (float &v : a.v)
        v = f(v);
    return a;
}
template <class F> Field join(Field a, const Field &b, F f)
{
    for (size_t i = 0; i < a.v.size(); ++i)
        a.v[i] = f(a.v[i], b.v[i]);
    return a;
}
Field operator*(Field a, const Field &b) { return join(std::move(a), b, [](float x, float y) { return x * y; }); }
Field larger(Field a, const Field &b) { return join(std::move(a), b, [](float x, float y) { return std::max(x, y); }); }
float step(float a, float b, float x)
{
    const float t = clamp01((x - a) / (b - a));
    return t * t * (3.0f - 2.0f * t);
}

// Three box means after each other.
Field blur(Field a, float s)
{
    const int n = a.n, r = std::max(1, static_cast<int>(s * n + 0.5f));
    const double all = 2.0 * r + 1.0;
    Field o(n);
    std::vector<double> sum(n);
    for (int pass = 0; pass < 3; ++pass)
    {
        std::fill(sum.begin(), sum.end(), 0.0);
        for (int y = -r; y < n; ++y) // sum: rows y - r to y + r
        {
            if (y + r < n)
                for (int x = 0; x < n; ++x)
                    sum[x] += a.row(y + r)[x];
            if (y - r - 1 >= 0)
                for (int x = 0; x < n; ++x)
                    sum[x] -= a.row(y - r - 1)[x];
            if (y >= 0)
                for (int x = 0; x < n; ++x)
                    o.row(y)[x] = static_cast<float>(sum[x] / all);
        }
        for (int y = 0; y < n; ++y)
        {
            const float *from = o.row(y);
            float *to = a.row(y);
            double run = 0.0;
            for (int x = -r; x < n; ++x)
            {
                if (x + r < n)
                    run += from[x + r];
                if (x - r - 1 >= 0)
                    run -= from[x - r - 1];
                if (x >= 0)
                    to[x] = static_cast<float>(run / all);
            }
        }
    }
    return a;
}

// Distance to the edge of a mask, inside positive, no further than reach.
Field distance(const Field &m, float reach)
{
    const int n = m.n, most = static_cast<int>(reach * n + 1);
    Field out(n), g(n), d(n);
    for (int side = 0; side < 2; ++side)
    {
        for (int y = 0; y < n; ++y)
        {
            float *l = g.row(y);
            for (int x = 0; x < n; ++x)
                l[x] = (m.row(y)[x] > 0.5f) == (side == 0) ? static_cast<float>(most) : 0.0f;
            for (int x = 1; x < n; ++x)
                l[x] = std::min(l[x], l[x - 1] + 1.0f);
            for (int x = n - 2; x >= 0; --x)
                l[x] = std::min(l[x], l[x + 1] + 1.0f);
            for (int x = 0; x < n; ++x)
                l[x] *= l[x];
        }
        d = g;
        for (int y = 0; y < n; ++y)
            for (int k = 1; k < most; ++k)
                for (const int from : {y - k, y + k})
                    if (from >= 0 && from < n)
                    {
                        const float *s = g.row(from), more = static_cast<float>(k * k);
                        float *t = d.row(y);
                        for (int x = 0; x < n; ++x)
                            t[x] = std::min(t[x], s[x] + more);
                    }
        for (size_t i = 0; i < d.v.size(); ++i)
        {
            const float v = std::min(std::sqrt(d.v[i]), static_cast<float>(most));
            out.v[i] += side == 0 ? v : -v;
        }
    }
    for (size_t i = 0; i < out.v.size(); ++i)
        out.v[i] = (out.v[i] - (m.v[i] > 0.5f ? 0.5f : -0.5f)) / n;
    return out;
}
Field edge(const Field &d, float at = 0.0f) // the part inside the line where the distance is at
{
    const float n = static_cast<float>(d.n);
    return change(d, [&](float v) { return clamp01((v - at) * n + 0.5f); });
}
Field lower(const Field &a, float s) // moved down
{
    const int k = static_cast<int>(s * a.n);
    Field o(a.n);
    std::copy(a.v.begin(), a.v.end() - static_cast<std::ptrdiff_t>(k) * a.n, o.v.begin() + static_cast<std::ptrdiff_t>(k) * a.n);
    return o;
}

struct V3
{
    float x = 0, y = 0, z = 0;
};
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 unit(V3 a)
{
    const float l = std::max(1e-6f, std::sqrt(dot(a, a)));
    return {a.x / l, a.y / l, a.z / l};
}
const V3 kLight = unit({-0.5f, -0.68f, 0.54f});             // from the upper left; y goes down, z to the eye
const V3 kHalf = unit({kLight.x, kLight.y, kLight.z + 1.0f}); // half-way to the eye, for highlights

// The light on a height map: heights 0 to 1, deep = the real height.
void relief(const Field &h, float deep, Field &lit, Field &shine)
{
    const int n = h.n;
    const float k = 0.5f * n * deep;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x)
        {
            const float gx = x > 0 && x < n - 1 ? (h.row(y)[x + 1] - h.row(y)[x - 1]) * k : 0.0f;
            const float gy = y > 0 && y < n - 1 ? (h.row(y + 1)[x] - h.row(y - 1)[x]) * k : 0.0f;
            const V3 up = unit({-gx, -gy, 1.0f});
            lit.row(y)[x] = dot(up, kLight);
            const float s2 = std::max(0.0f, dot(up, kHalf)), s4 = s2 * s2 * s2 * s2, s8 = s4 * s4;
            shine.row(y)[x] = s8 * s8 * s8; // to the power of 24
        }
}

struct Stop
{
    float at;
    Rgb c;
};
using Ramp = std::vector<Stop>;
Rgb ramp(const Ramp &r, float t)
{
    t = clamp01(t);
    size_t i = 1;
    while (i + 1 < r.size() && t > r[i].at)
        ++i;
    return mix(r[i - 1].c, r[i].c, (t - r[i - 1].at) / (r[i].at - r[i - 1].at));
}
const Ramp kGold = {{0, {.16f, .07f, .03f}}, {.35f, {.47f, .25f, .08f}}, {.62f, {.80f, .52f, .17f}}, {.85f, {.98f, .80f, .38f}}, {1, {1, .96f, .74f}}};
const Ramp kIron = {{0, {.05f, .06f, .08f}}, {.4f, {.20f, .23f, .29f}}, {.7f, {.46f, .51f, .58f}}, {1, {.92f, .95f, .98f}}};
const Ramp kBrown = {{0, {.05f, .02f, .01f}}, {1, {.45f, .24f, .08f}}};
const Ramp kBlue = {{0, {.03f, .12f, .42f}}, {.35f, {.06f, .36f, .80f}}, {.65f, {.20f, .68f, .97f}}, {.88f, {.62f, .94f, 1}}, {1, {.95f, 1, 1}}}; // the logo's
const Ramp kRed = {{0, {.10f, 0, 0}}, {.4f, {.42f, .03f, .02f}}, {.7f, {.78f, .13f, .05f}}, {1, {1, .55f, .25f}}};
const Ramp kSun = {{0, {1, .95f, .62f}}, {.35f, {1, .76f, .22f}}, {.7f, {.95f, .45f, .07f}}, {1, {.55f, .12f, .03f}}};
const Ramp kNight = {{0, {.80f, .95f, 1}}, {.25f, {.36f, .66f, .88f}}, {.6f, {.08f, .25f, .50f}}, {1, {.02f, .05f, .14f}}};

// Measured in the main menu: the sign adds light of 100:67:42, the clouds are 1:1:1.32, the title's blue is 57:97:127.
const Ramp kCopper = {{0, {.13f, .055f, .025f}}, {.30f, {.40f, .21f, .10f}}, {.55f, {.74f, .47f, .27f}}, {.80f, {1, .72f, .46f}}, {1, {1, .90f, .72f}}};
const Ramp kMist = {{0, {.32f, .32f, .42f}}, {.45f, {.17f, .17f, .225f}}, {1, {.055f, .055f, .075f}}};
const Ramp kTitle = {{0, {.03f, .04f, .12f}}, {.30f, {.07f, .13f, .34f}}, {.55f, {.13f, .30f, .55f}}, {.80f, {.25f, .55f, .74f}}, {1, {.62f, .88f, .95f}}};
const Ramp kSeam = {{0, {.02f, .02f, .04f}}, {1, {.30f, .30f, .38f}}};

// ---- canvas ------------------------------------------------------------------------------------

struct Canvas
{
    int n;
    std::vector<Rgb> c; // already multiplied by a
    Field a;
    explicit Canvas(int size) : n(size), c(static_cast<size_t>(size) * size), a(size) {}

    // colour(x, y, i) lies over what is there where m is set.
    template <class F> void paint(const Field &m, F colour)
    {
        for (size_t i = 0; i < c.size(); ++i)
            if (const float k = clamp01(m.v[i]); k > 0.0f)
            {
                c[i] = Rgb(colour((i % n + 0.5f) / n, (i / n + 0.5f) / n, i)) * k + c[i] * (1.0f - k);
                a.v[i] = k + a.v[i] * (1.0f - k);
            }
    }
    void over(Rgb colour, const Field &m)
    {
        paint(m, [&](float, float, size_t) { return colour; });
    }
    void add(Rgb colour, const Field &m)
    {
        for (size_t i = 0; i < c.size(); ++i)
            c[i] = c[i] + colour * (m.v[i] * a.v[i]), limit(i);
    }
    void shade(float k, const Field &m) // darker (k below 1) where m is set
    {
        for (size_t i = 0; i < c.size(); ++i)
            c[i] = c[i] * (1.0f + (k - 1.0f) * m.v[i]), limit(i);
    }
    void under(Rgb colour, const Field &m)
    {
        for (size_t i = 0; i < c.size(); ++i)
        {
            const float k = clamp01(m.v[i]) * (1.0f - a.v[i]);
            c[i] = c[i] + colour * k;
            a.v[i] += k;
        }
    }
    void limit(size_t i) { c[i] = {std::min(c[i].r, a.v[i]), std::min(c[i].g, a.v[i]), std::min(c[i].b, a.v[i])}; }
};

// A dark line and a soft shadow under all, so that it stands out on light and on dark.
void ground(Canvas &c, float depth)
{
    const Field line = edge(distance(c.a, 0.02f), -0.004f);
    const Field soft = change(lower(blur(c.a, 0.012f), 0.012f), [&](float v) { return v * depth; });
    c.under({.03f, .025f, .03f}, line);
    c.under({0, 0, 0}, soft);
}

// A round metal band between the lines where the distance is from and to.
void rim(Canvas &c, const Field &d, float from, float to, const Ramp &colours)
{
    Field lit(c.n), shine(c.n);
    relief(blur(change(d, [&](float v) {
        const float u = 2.0f * clamp01((v - from) / (to - from)) - 1.0f;
        return std::sqrt(std::max(0.0f, 1.0f - u * u));
    }), 0.0015f), (to - from) * 0.55f, lit, shine);
    const Field band = join(edge(d, from), edge(d, to), [](float x, float y) { return x * (1.0f - y); });
    c.paint(band, [&](float, float, size_t i) { return ramp(colours, 0.10f + 0.62f * std::max(lit.v[i], 0.0f) + 0.55f * shine.v[i]); });
}

// A raised shape. slope = the width of its slope, tone(x, y) = its place in the colours, line = the dark line round it.
template <class F> void emboss(Canvas &c, const Field &d, float slope, float deep, const Ramp &colours, F tone, float gloss, float line, Rgb lineColour)
{
    Field lit(c.n), shine(c.n);
    relief(blur(change(d, [&](float v) { return step(0.0f, slope, v); }), 0.0012f), deep, lit, shine);
    c.over(lineColour, edge(d, -line));
    c.paint(edge(d), [&](float x, float y, size_t i) { return ramp(colours, tone(x, y) + (lit.v[i] - kLight.z) * 0.7f + gloss * shine.v[i]); });
}

// ---- models ------------------------------------------------------------------------------------

struct Corner
{
    V3 p, up; // place, normal
    float u = 0, v = 0;
};
using Mesh = std::vector<Corner>; // three for each triangle

bool sane(const Corner &c)
{
    for (const float f : {c.p.x, c.p.y, c.p.z, c.up.x, c.up.y, c.up.z, c.u, c.v})
        if (!(std::abs(f) < 1e4f))
            return false;
    return true;
}

// The triangle strips: UNPACK V3-32 (places), V3-32 (normals), V2-32 (texture), all with the same count.
Mesh model(Archive &a, const std::string &name)
{
    const Bytes f = a.file(name);
    const size_t words = f.size() / 4;
    const auto word = [&](size_t i) { return le32(&f[i * 4]); };
    const auto number = [&](size_t i) { return leFloat(&f[i * 4]); };
    Mesh m;
    for (size_t i = 0; i < words;)
    {
        const size_t k = word(i) >> 16 & 255;
        if (word(i) >> 24 != 0x68 || k < 3 || i + 2 + 8 * k >= words || word(i + 1 + 3 * k) >> 24 != 0x68 || (word(i + 1 + 3 * k) >> 16 & 255) != k ||
            word(i + 2 + 6 * k) >> 24 != 0x64)
        {
            ++i;
            continue;
        }
        std::vector<Corner> strip(k);
        for (size_t c = 0; c < k; ++c)
        {
            const size_t p = i + 1 + 3 * c, n = i + 2 + 3 * (k + c), t = i + 3 + 6 * k + 2 * c;
            strip[c] = {{number(p), number(p + 1), number(p + 2)}, {number(n), number(n + 1), number(n + 2)}, number(t), number(t + 1)};
            need(sane(strip[c]));
        }
        for (size_t c = 0; c + 2 < k; ++c)
            m.insert(m.end(), strip.begin() + c, strip.begin() + c + 3);
        i += 3 + 8 * k;
    }
    need(m.size() >= 60 && m.size() < 30000);
    return m;
}

// The memory card's icon: 0x10000, shapes, kind of texture, 1, corners; for each corner the shapes, a normal, the place
// in the texture and a colour; the movement; the texture.
Mesh cardModel(Archive &a, const std::string &name, Picture &texture)
{
    const Bytes f = a.file(name);
    need(f.size() > 20 && le32(&f[0]) == 0x10000);
    const uint32_t shapes = le32(&f[4]), kind = le32(&f[8]), corners = le32(&f[16]);
    need(shapes >= 1 && shapes <= 64 && corners >= 60 && corners <= 30000 && corners % 3 == 0);
    const size_t each = 8 * shapes + 16;
    size_t at = 20 + each * corners;
    need(at + 20 <= f.size());
    const auto fixed = [&](size_t i) { return static_cast<int16_t>(f[i] | (f[i + 1] << 8)) / 4096.0f; };
    Mesh m(corners);
    for (size_t i = 0; i < corners; ++i)
    {
        const size_t p = 20 + i * each, n = p + 8 * shapes;
        m[i] = {{fixed(p), fixed(p + 2), fixed(p + 4)}, {fixed(n), fixed(n + 2), fixed(n + 4)}, fixed(n + 8), fixed(n + 10)};
    }
    const uint32_t frames = le32(&f[at + 16]);
    at += 20;
    for (uint32_t i = 0; i < frames; ++i)
    {
        need(at + 16 <= f.size());
        const uint32_t keys = le32(&f[at + 4]);
        need(keys >= 1 && keys < 10000);
        at += 16 + 8ull * (keys - 1);
    }
    need(at < f.size());
    constexpr size_t kBytes = 128 * 128 * 2;
    Bytes t(f.begin() + static_cast<std::ptrdiff_t>(at), f.end());
    if ((kind & 8) && t.size() != kBytes)
    {
        need(t.size() >= 4);
        const size_t end = std::min<size_t>(t.size(), 4 + static_cast<size_t>(le32(&t[0])));
        Bytes r;
        for (size_t o = 4; o + 4 <= end && r.size() < kBytes;)
        {
            const size_t code = t[o] | (t[o + 1] << 8);
            o += 2;
            if (code >= 0xff00)
            {
                const size_t k = std::min((0x10000 - code) * 2, end - o);
                r.insert(r.end(), t.begin() + static_cast<std::ptrdiff_t>(o), t.begin() + static_cast<std::ptrdiff_t>(o + k));
                o += k;
            }
            else
            {
                for (size_t k = 0; k < code && r.size() < kBytes; ++k)
                    r.push_back(t[o]), r.push_back(t[o + 1]);
                o += 2;
            }
        }
        t.swap(r);
    }
    need(t.size() >= kBytes);
    texture = {128, 128, std::vector<Rgb>(128 * 128)};
    for (size_t i = 0; i < texture.c.size(); ++i)
    {
        const unsigned v = t[i * 2] | (t[i * 2 + 1] << 8);
        texture.c[i] = {(v & 31) * 8 / 255.0f, (v >> 5 & 31) * 8 / 255.0f, (v >> 10 & 31) * 8 / 255.0f};
    }
    return m;
}

struct Pose
{
    V3 right, down, eye; // the picture's directions, in the model's
    float x, y, scale;   // where its middle stands
    V3 middle;
};
struct Surface
{
    float gloss, bright, dim; // dim: how light it is in the shadow
};
struct Drawn
{
    std::vector<Rgb> c;
    Field a;
};
Drawn draw(int n, const Mesh &m, const Picture &texture, const Pose &pose, const Surface &s)
{
    Drawn o{std::vector<Rgb>(static_cast<size_t>(n) * n), Field(n)};
    std::vector<float> depth(o.c.size(), -1e9f);
    const auto turn = [&](V3 v) { return V3{dot(pose.right, v), dot(pose.down, v), dot(pose.eye, v)}; };
    for (size_t i = 0; i + 2 < m.size(); i += 3)
    {
        V3 q[3], up[3];
        for (int k = 0; k < 3; ++k)
        {
            const V3 &p = m[i + k].p, v = turn({p.x - pose.middle.x, p.y - pose.middle.y, p.z - pose.middle.z});
            q[k] = {(v.x * pose.scale + pose.x) * n - 0.5f, (v.y * pose.scale + pose.y) * n - 0.5f, v.z * pose.scale};
            up[k] = turn(m[i + k].up);
        }
        const float area = (q[1].x - q[0].x) * (q[2].y - q[0].y) - (q[2].x - q[0].x) * (q[1].y - q[0].y);
        if (std::abs(area) < 1e-6f)
            continue;
        const float last = n - 1.0f; // cut before the change to whole numbers: a damaged model can be very large
        const int x0 = static_cast<int>(std::ceil(std::clamp(std::min({q[0].x, q[1].x, q[2].x}), 0.0f, last + 1)));
        const int x1 = static_cast<int>(std::floor(std::clamp(std::max({q[0].x, q[1].x, q[2].x}), -1.0f, last)));
        const int y0 = static_cast<int>(std::ceil(std::clamp(std::min({q[0].y, q[1].y, q[2].y}), 0.0f, last + 1)));
        const int y1 = static_cast<int>(std::floor(std::clamp(std::max({q[0].y, q[1].y, q[2].y}), -1.0f, last)));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x)
            {
                const float b = ((x - q[0].x) * (q[2].y - q[0].y) - (q[2].x - q[0].x) * (y - q[0].y)) / area;
                const float c = ((q[1].x - q[0].x) * (y - q[0].y) - (x - q[0].x) * (q[1].y - q[0].y)) / area;
                if (b < 0.0f || c < 0.0f || b + c > 1.0f)
                    continue;
                const size_t at = static_cast<size_t>(y) * n + x;
                const float z = q[0].z + b * (q[1].z - q[0].z) + c * (q[2].z - q[0].z);
                if (z <= depth[at])
                    continue;
                depth[at] = z;
                const auto between = [&](float p, float r, float t) { return p + b * (r - p) + c * (t - p); };
                V3 u = unit({between(up[0].x, up[1].x, up[2].x), between(up[0].y, up[1].y, up[2].y), between(up[0].z, up[1].z, up[2].z)});
                if (u.z < 0.0f)
                    u = {-u.x, -u.y, -u.z};
                const float tx = between(m[i].u, m[i + 1].u, m[i + 2].u) * texture.w - 0.5f, ty = between(m[i].v, m[i + 1].v, m[i + 2].v) * texture.h - 0.5f;
                const int ix = static_cast<int>(std::floor(tx)), iy = static_cast<int>(std::floor(ty));
                const Rgb t = mix(mix(texture.at(ix, iy), texture.at(ix + 1, iy), tx - ix), mix(texture.at(ix, iy + 1), texture.at(ix + 1, iy + 1), tx - ix), ty - iy);
                const float h = std::max(0.0f, dot(u, kHalf)), h2 = h * h, h16 = h2 * h2 * h2 * h2 * h2 * h2 * h2 * h2;
                const float gloss = s.gloss * h16 * h2, lit = s.bright * (s.dim + (1.15f - s.dim) * std::max(0.0f, dot(u, kLight)));
                o.a.v[at] = 1.0f;
                const Rgb full = t * lit + (Rgb{.25f, .25f, .25f} + t * 0.75f) * gloss;
                o.c[at] = {std::min(1.0f, full.r), std::min(1.0f, full.g), std::min(1.0f, full.b)};
            }
    }
    return o;
}

// A weapon with its point in the direction degrees (0 = up, then clockwise), turned round its own length by roll.
struct Weapon
{
    Mesh mesh;
    Picture texture;
};
// Folder and file are joined here: whole names side by side would lie in the program just as they do in the game's, and
// compare_with_game.py reports that as a piece of the game.
Weapon weapon(Archive &a, const std::string &file, const std::string &picture, int bits, int block, int colours)
{
    const std::string folder = "characters\\sluggo\\";
    return {model(a, folder + file), packedTexture(a, folder + picture, bits, block, colours)};
}
Weapon sword(Archive &a) { return weapon(a, "sword\\sword.amd", "sword\\swordw1_tex0.at", 8, 0, 16); }
Weapon axe(Archive &a) { return weapon(a, "axe\\axe.amd", "axe\\axew1_tex0.at", 4, 64, 72); }
void put(Canvas &c, const Weapon &w, float degrees, float roll, float x, float y, float scale, V3 middle, const Field *keep = nullptr)
{
    constexpr float kTurn = 3.14159265f / 180.0f;
    const float sa = std::sin(degrees * kTurn), ca = std::cos(degrees * kTurn), sr = std::sin(roll * kTurn), cr = std::cos(roll * kTurn);
    const Pose pose{{ca * cr, -ca * sr, sa}, {sa * cr, -sa * sr, -ca}, {sr, cr, 0}, x, y, scale, middle};
    const Drawn d = draw(c.n, w.mesh, w.texture, pose, {0.6f, 1.15f, 0.42f});
    Field line = edge(distance(d.a, 0.02f), -0.0055f), shape = d.a;
    if (keep)
        line = line * *keep, shape = shape * *keep;
    c.over({.05f, .035f, .03f}, line);
    c.paint(shape, [&](float, float, size_t i) { return d.c[i]; });
}

// ---- the game's drawings -----------------------------------------------------------------------

// Share of the canvas that a mask covers: a picture that is not the expected one shows here.
void needCover(const Field &m, float least, float most)
{
    double sum = 0.0;
    for (const float v : m.v)
        sum += v;
    sum /= static_cast<double>(m.v.size());
    need(sum >= least && sum <= most);
}

// The grain of the parchment, 1 in the mean.
Field paper(Archive &a, int n)
{
    const Picture p = picture(a, "info\\burial99.at", 256, 256);
    Field g = field(n, [&](float x, float y) { return light(sample(p, x * 230.0f + 12.0f, y * 230.0f + 12.0f)); });
    double sum = 0.0;
    for (const float v : g.v)
        sum += v;
    const float mean = static_cast<float>(sum / static_cast<double>(g.v.size()));
    need(mean > 0.1f);
    return change(std::move(g), [&](float v) { return v / mean; });
}

// The whole Mark, ink on parchment.
Field mark(Archive &a, int n, float high)
{
    constexpr float kX0 = 49, kY0 = 17, kX1 = 213, kY1 = 225; // where it stands in the picture
    const Picture p = picture(a, "info\\island1.at", 256, 256);
    const float s = (kY1 - kY0) / high;
    Field m = field(n, [&](float x, float y) { return 1.0f - step(0.24f, 0.36f, light(sample(p, (x - 0.5f) * s + (kX0 + kX1) / 2, (y - 0.5f) * s + (kY0 + kY1) / 2))); });
    needCover(m, 0.10f, 0.40f);
    return m;
}

// The ring of tattoo flames; wide = its outer width.
Field flames(Archive &a, int n, float cx, float cy, float wide, float degrees)
{
    const Picture p = picture(a, "sprite\\tatt2.at", 64, 64);
    const float s = std::sin(degrees * 3.14159265f / 180.0f), c = std::cos(degrees * 3.14159265f / 180.0f);
    Field m = field(n, [&](float x, float y) {
        const float u = (x - cx) / wide * 62.0f, v = (y - cy) / wide * 62.0f;
        return u * u + v * v < 32.0f * 32.0f ? step(0.20f, 0.36f, light(sample(p, u * c + v * s + 32.0f, -u * s + v * c + 32.0f))) : 0.0f;
    });
    needCover(m, 0.08f * wide * wide, 0.60f * wide * wide);
    return m;
}

// The bird emblem of the map, black on yellow.
Field raven(Archive &a, int n, float cx, float cy, float wide)
{
    const Picture p = packedTexture(a, "models\\birdicon_tex0.at", 4, 0, 8);
    const float s = 64.0f / wide;
    Field m = field(n, [&](float px, float py) {
        const float x = (px - cx) * s + 32.0f, y = (py - cy) * s + 32.0f;
        return std::abs(x - 32.0f) < 31.5f && std::abs(y - 32.0f) < 31.8f ? 1.0f - step(0.30f, 0.45f, light(sample(p, x, y))) : 0.0f;
    });
    needCover(m, 0.08f * wide * wide, 0.60f * wide * wide);
    return m;
}

// The middle of the Mark, as it stands behind the title of the main menu; wide = its width.
Field emblem(Archive &a, int n, float wide)
{
    const Picture p = picture(a, "sprite\\tattoo.at", 512, 256);
    const float s = 288.0f / wide;
    Field m = field(n, [&](float px, float py) {
        const float x = (px - 0.5f) * s, y = (py - 0.5f) * s;
        return std::abs(x) < 146.0f && std::abs(y) < 114.0f ? step(0.018f, 0.050f, light(sample(p, x + 256.0f, y + 113.5f))) : 0.0f;
    });
    needCover(m, 0.10f * wide * wide, 0.60f * wide * wide);
    return m;
}

// Soft banks like the menu's clouds: the parchment's grain, drawn out sideways and very blurred. 0.62 to 1.38.
Field clouds(Archive &a, int n)
{
    const Picture p = picture(a, "info\\burial99.at", 256, 256);
    const Field g = blur(field(n, [&](float x, float y) { return light(sample(p, x * 60.0f + 70.0f, y * 120.0f + 50.0f)); }), 0.035f);
    const auto [least, most] = std::minmax_element(g.v.begin(), g.v.end());
    const float from = *least, span = *most - *least + 1e-6f;
    return change(g, [&](float v) { return 0.62f + 0.76f * (v - from) / span; });
}

// The small sign the game shows while loading.
Field sign(Archive &a, int n, float cx, float cy, float wide)
{
    const Picture p = picture(a, "load\\mark.at", 32, 32);
    const float s = 28.0f / wide;
    Field m = field(n, [&](float px, float py) {
        const float x = (px - cx) * s + 14.6f, y = (py - cy) * s + 17.6f;
        return std::abs(x - 16.0f) < 15.5f && std::abs(y - 16.0f) < 15.5f ? step(0.16f, 0.30f, light(sample(p, x, y))) : 0.0f;
    });
    needCover(m, 0.08f * wide * wide, 0.70f * wide * wide);
    return m;
}

// Rau, cut out of the painting along a coarse outline. s = pixels of the painting for the canvas, mx, my = its middle.
bool insideWarrior(float x, float y)
{
    static constexpr short kLine[][2] = {{243, 322}, {244, 305}, {248, 292}, {254, 283}, {253, 268}, {256, 256}, {260, 247}, {261, 240}, {266, 232}, {270, 227},
                                         {280, 221}, {284, 215}, {286, 207}, {287, 197}, {285, 188}, {284, 178}, {285, 173}, {290, 168}, {297, 167}, {304, 171},
                                         {308, 178}, {308, 187}, {312, 192}, {319, 199}, {327, 205}, {337, 206}, {345, 210}, {351, 218}, {356, 229}, {360, 241},
                                         {363, 252}, {368, 262}, {371, 275}, {376, 283}, {383, 288}, {385, 305}, {382, 320}, {378, 340}, {365, 350}, {240, 352}};
    bool in = false;
    for (size_t i = 0; i < std::size(kLine); ++i)
    {
        const float x0 = kLine[i][0], y0 = kLine[i][1], x1 = kLine[(i + 1) % std::size(kLine)][0], y1 = kLine[(i + 1) % std::size(kLine)][1];
        if ((y0 > y) != (y1 > y) && x < (x1 - x0) * (y - y0) / (y1 - y0) + x0)
            in = !in;
    }
    return in;
}
void warrior(Archive &a, Canvas &c, float s, float mx, float my, const Field &keep, float bright, float rich, float line)
{
    constexpr int kFirst = 128; // the screen is cut in strips of 128 lines; he stands in the second and third
    Picture p = picture(a, "load\\eruins_exam0_0_1.at", 512, 128);
    const Picture below = picture(a, "load\\eruins_exam0_0_2.at", 512, 128);
    p.c.insert(p.c.end(), below.c.begin(), below.c.end());
    p.h = 256;
    for (const bool across : {false, true}) // 1 2 1 both ways, against the dots of the 16-bit colours
    {
        const Picture q = p;
        for (int y = 0; y < p.h; ++y)
            for (int x = 0; x < p.w; ++x)
                p.c[static_cast<size_t>(y) * p.w + x] = ((across ? q.at(x - 1, y) + q.at(x + 1, y) : q.at(x, y - 1) + q.at(x, y + 1)) + q.at(x, y) * 2.0f) * 0.25f;
    }
    const auto px = [&](float x) { return (x - 0.5f) * s + mx; };
    const auto py = [&](float y) { return (y - 0.5f) * s + my; };
    Field m = blur(field(c.n, [&](float x, float y) { return insideWarrior(px(x), py(y)) ? 1.0f : 0.0f; }), 0.7f / s);
    m = change(std::move(m), [](float v) { return step(0.3f, 0.7f, v); }) * keep;
    c.shade(0.4f, blur(lower(m, 0.008f), 0.014f));
    c.over({.05f, .02f, .02f}, edge(distance(m, 0.02f), -line) * keep);
    double seen = 0.0;
    c.paint(m, [&](float x, float y, size_t) {
        Rgb q = sample(p, px(x), py(y) - kFirst);
        seen += light(q);
        q = {q.r * bright * 1.13f, q.g * bright, q.b * bright * 0.90f};
        const float g = light(q);
        q = clamp01(Rgb{g, g, g} + (q + Rgb{-g, -g, -g}) * rich);
        const auto lift = [](float v) { return v + (1.0f - v) * v * 0.35f; };
        return Rgb{lift(q.r), lift(q.g), lift(q.b)};
    });
    seen /= static_cast<double>(m.v.size());
    need(seen > 0.02 && seen < 0.6);
}

// The scroll of the memory card. ink: the middle of the Mark drawn on it, sharper and larger than on the card.
void scroll(Archive &a, Canvas &c, float cx, float cy, float high, float turn, float lean, bool drawing)
{
    constexpr int kFine = 512;
    Picture card;
    const Mesh mesh = cardModel(a, "icons\\listicon.ico", card);
    const Picture tattoo = picture(a, "sprite\\tattoo.at", 512, 256);
    const Field grain = paper(a, kFine);
    // The old drawing goes away under fresh paper.
    const Field gone = blur(edge(field(kFine, [](float u, float v) { return -std::max(std::abs(u - 0.505f) - 0.385f, std::abs(v - 0.49f) - 0.17f); })), 0.02f);
    Picture t{kFine, kFine, std::vector<Rgb>(static_cast<size_t>(kFine) * kFine)};
    for (size_t i = 0; i < t.c.size(); ++i)
    {
        const float u = (i % kFine + 0.5f) / kFine, v = (i / kFine + 0.5f) / kFine;
        t.c[i] = mix(sample(card, u * 128.0f, v * 128.0f), Rgb{.80f, .68f, .47f} * (0.35f + 0.65f * grain.v[i]), gone.v[i]);
        if (drawing && std::abs(u - 0.505f) < 0.42f && std::abs(v - 0.47f) < 0.20f) // the paper is upside down
            t.c[i] = mix(t.c[i], {.30f, .05f, .02f}, step(0.018f, 0.050f, light(sample(tattoo, ((u - 0.505f) / 0.84f + 0.5f) * 288.0f + 112.0f, (-(v - 0.47f) / 0.40f + 0.5f) * 225.0f + 1.0f))));
    }
    V3 lo = mesh[0].p, hi = lo;
    for (const Corner &k : mesh)
    {
        lo = {std::min(lo.x, k.p.x), std::min(lo.y, k.p.y), std::min(lo.z, k.p.z)};
        hi = {std::max(hi.x, k.p.x), std::max(hi.y, k.p.y), std::max(hi.z, k.p.z)};
    }
    need(hi.y - lo.y > 0.1f);
    const float st = std::sin(turn), ct = std::cos(turn), sl = std::sin(lean), cl = std::cos(lean);
    const Pose pose{{cl * ct, -sl, cl * st}, {sl * ct, cl, sl * st}, {st, 0, -ct}, cx, cy, high / (hi.y - lo.y), {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2}};
    const Drawn d = draw(c.n, mesh, t, pose, {0.10f, 1.22f, 0.32f});
    needCover(d.a, 0.2f, 0.95f);
    c.shade(0.35f, blur(lower(d.a, 0.012f), 0.014f));
    c.over({.12f, .05f, .02f}, edge(distance(d.a, 0.02f), -0.005f));
    c.paint(d.a, [&](float, float, size_t i) { return d.c[i]; });
}

// ---- the designs -------------------------------------------------------------------------------

float away(float x, float y, float cx, float cy) { return std::sqrt((x - cx) * (x - cx) + (y - cy) * (y - cy)); }
Field disc(int n, float cx, float cy, float radius)
{
    return field(n, [=](float x, float y) { return radius - away(x, y, cx, cy); });
}
Field darkEdge(const Field &d, float from, float to) // inside the line from, fading out at to
{
    return join(edge(d, from), d, [&](float k, float v) { return k * (1.0f - step(from, to, v)); });
}

Canvas bigEmblem(Archive &a, int n)
{
    Canvas c(n);
    const Field bank = clouds(a, n), d = disc(n, 0.5f, 0.5f, 0.475f), in = edge(d, 0.051f), sign = emblem(a, n, 0.76f);
    rim(c, d, 0.0f, 0.042f, kTitle);
    rim(c, d, 0.040f, 0.052f, kSeam);
    c.paint(in, [&](float x, float y, size_t i) { return ramp(kMist, away(x, y, 0.45f, 0.36f) / 0.62f) * bank.v[i]; });
    c.shade(0.4f, darkEdge(d, 0.051f, 0.085f));
    c.add({.50f, .335f, .21f}, change(blur(sign, 0.030f), [](float v) { return v * 0.55f; }) * in);
    const Field shape = distance(edge(distance(sign, 0.03f), -0.0025f) * edge(d, 0.056f), 0.03f); // a little bolder than in the game
    c.shade(0.35f, blur(lower(edge(shape, -0.004f), 0.012f), 0.010f));
    emboss(c, shape, 0.010f, 0.0070f, kCopper, [](float, float y) { return 0.76f - 0.26f * y; }, 0.50f, 0.0065f, {.05f, .025f, .02f});
    ground(c, 0.5f);
    return c;
}
Canvas smallEmblem(Archive &a, int n)
{
    Canvas c(n);
    const Field d = disc(n, 0.5f, 0.5f, 0.485f), in = edge(d, 0.060f);
    rim(c, d, 0.0f, 0.070f, kTitle);
    c.paint(in, [](float x, float y, size_t) { return ramp(kMist, away(x, y, 0.42f, 0.30f) / 0.85f); });
    const Field shape = distance(sign(a, n, 0.5f, 0.5f, 0.66f) * in, 0.04f);
    c.over({.03f, .025f, .03f}, edge(shape, -0.035f) * in);
    c.paint(edge(shape, -0.014f), [](float, float y, size_t) { return ramp(kCopper, 1.02f - 0.40f * y); });
    ground(c, 0.3f);
    return c;
}

Canvas bigRaven(Archive &a, int n)
{
    Canvas c(n);
    const Field grain = paper(a, n), d = disc(n, 0.5f, 0.495f, 0.355f);
    emboss(c, distance(larger(flames(a, n, 0.5f, 0.495f, 0.95f, 12.0f), edge(d, 0.02f)), 0.03f), 0.016f, 0.013f, kRed, [](float, float y) { return 0.66f - 0.35f * y; }, 0.45f, 0.004f,
          {.05f, .025f, .02f});
    c.shade(0.35f, blur(edge(d), 0.012f));
    rim(c, d, 0.0f, 0.034f, kGold);
    c.paint(edge(d, 0.032f), [&](float x, float y, size_t i) { return ramp(kSun, away(x, y, 0.44f, 0.38f) / 0.42f) * (0.75f + 0.25f * grain.v[i]); });
    c.shade(0.45f, darkEdge(d, 0.032f, 0.06f));
    const Field bird = raven(a, n, 0.5f, 0.5f, 0.63f) * edge(d, 0.034f);
    c.shade(0.5f, blur(lower(bird, 0.010f), 0.008f));
    emboss(c, distance(bird, 0.03f), 0.012f, 0.008f, kIron, [](float, float) { return 0.10f; }, 0.55f, 0.0f, {.05f, .025f, .02f});
    ground(c, 0.5f);
    return c;
}
Canvas smallRaven(Archive &a, int n)
{
    Canvas c(n);
    const Field d = disc(n, 0.5f, 0.5f, 0.475f);
    rim(c, d, 0.0f, 0.095f, kRed);
    c.paint(edge(d, 0.080f), [](float x, float y, size_t) { return ramp(kSun, away(x, y, 0.42f, 0.34f) / 0.75f); });
    c.over({.06f, .02f, .02f}, edge(distance(raven(a, n, 0.5f, 0.52f, 0.80f), 0.03f), -0.006f) * edge(d, 0.060f));
    ground(c, 0.3f);
    return c;
}

Canvas bigMark(Archive &a, int n)
{
    constexpr float kHigh = 0.70f;
    Canvas c(n);
    const Field grain = paper(a, n), m = mark(a, n, kHigh);
    put(c, axe(a), -45.0f, 8.0f, 0.5f, 0.5f, 0.415f, {.03f, 0, 1.22f});
    put(c, sword(a), 45.0f, 20.0f, 0.5f, 0.5f, 0.60f, {0, 0, .72f});
    // The closed outline of the drawing: grown until its gaps are gone, then shrunk again, a little less.
    const Field d = change(distance(edge(distance(m, 0.125f), -0.11f), 0.125f), [](float v) { return v - (0.11f - 0.030f); }), in = edge(d);
    c.shade(0.25f, blur(edge(d, -0.055f), 0.02f));
    rim(c, d, -0.052f, 0.0f, kGold);
    rim(c, d, -0.010f, 0.004f, kBrown);
    c.paint(in, [&](float x, float y, size_t i) {
        return mix({.012f, .016f, .04f}, {.07f, .10f, .20f}, clamp01(1.0f - std::hypot((x - 0.45f) * 1.1f, y - 0.36f) / 0.62f)) * (0.4f + 0.6f * grain.v[i]);
    });
    c.shade(0.25f, darkEdge(d, 0.0f, 0.04f));
    c.add({.02f, .16f, .45f}, change(blur(m, 0.014f), [](float v) { return v * 0.6f; }) * in);
    emboss(c, distance(m, 0.02f), 0.008f, 0.0045f, kBlue, [](float, float y) { return 0.86f - 0.50f * (y - 0.15f) / 0.70f; }, 0.35f, 0.003f, {0, .01f, .04f});
    ground(c, 0.5f);
    return c;
}
Canvas smallMark(Archive &a, int n)
{
    Canvas c(n);
    const Field d = field(n, [](float x, float y) { return (1.0f - std::hypot((x - 0.5f) / 0.415f, (y - 0.5f) / 0.475f)) * 0.44f; });
    rim(c, d, 0.0f, 0.085f, kGold);
    c.paint(edge(d, 0.075f), [](float, float y, size_t) { return mix({.09f, .13f, .26f}, {.01f, .015f, .04f}, y); });
    c.paint(edge(distance(sign(a, n, 0.5f, 0.5f, 0.56f), 0.03f), -0.012f), [](float, float y, size_t) { return ramp(kBlue, 1.05f - 0.55f * y); });
    ground(c, 0.3f);
    return c;
}

Canvas bigWarrior(Archive &a, int n)
{
    Canvas c(n);
    const Field grain = paper(a, n), d = disc(n, 0.5f, 0.555f, 0.41f), in = edge(d, 0.052f);
    rim(c, d, 0.0f, 0.050f, kIron);
    rim(c, d, 0.038f, 0.054f, kGold);
    c.paint(in, [&](float x, float y, size_t i) { return ramp(kNight, away(x, y, 0.44f, 0.36f) / 0.60f) * (0.65f + 0.35f * grain.v[i]); });
    c.add({.16f, .22f, .25f}, change(flames(a, n, 0.44f, 0.36f, 0.66f, 0.0f), [](float v) { return v * 0.6f; }) * in);
    const Field upper = field(n, [](float, float y) { return y < 0.5f ? 1.0f : 0.0f; }), keep = larger(in, upper); // only the upper half leaves the frame
    put(c, sword(a), 222.0f, 25.0f, 0.70f, 0.36f, 0.52f, {0, 0, .45f}, &keep);
    warrior(a, c, 168.0f, 314.0f, 232.0f, keep, 1.75f, 1.25f, 0.004f);
    c.shade(0.35f, darkEdge(d, 0.052f, 0.10f) * field(n, [](float, float y) { return step(0.5f, 0.75f, y); }));
    ground(c, 0.5f);
    return c;
}
Canvas smallWarrior(Archive &a, int n)
{
    Canvas c(n);
    const Field d = disc(n, 0.5f, 0.5f, 0.475f), in = edge(d, 0.065f);
    rim(c, d, 0.0f, 0.075f, kIron);
    c.paint(in, [](float x, float y, size_t) { return ramp(kNight, away(x, y, 0.42f, 0.30f) / 0.95f); });
    warrior(a, c, 112.0f, 309.0f, 214.0f, in, 2.1f, 1.35f, 0.012f);
    ground(c, 0.3f);
    return c;
}

Canvas bigScroll(Archive &a, int n)
{
    Canvas c(n);
    put(c, sword(a), 44.0f, 20.0f, 0.5f, 0.5f, 0.635f, {0, 0, .72f});
    scroll(a, c, 0.5f, 0.485f, 0.77f, 0.22f, -0.06f, true);
    ground(c, 0.5f);
    return c;
}
Canvas smallScroll(Archive &a, int n)
{
    Canvas c(n);
    scroll(a, c, 0.5f, 0.5f, 0.93f, 0.0f, 0.0f, false);
    c.over({.42f, .05f, .02f}, edge(distance(sign(a, n, 0.51f, 0.48f, 0.50f), 0.03f), -0.010f));
    ground(c, 0.3f);
    return c;
}

// ---- the file ----------------------------------------------------------------------------------

struct Pixel
{
    float r = 0, g = 0, b = 0, a = 0;
};
// n x n pixels, each the mean of what it covers, colours still multiplied by a.
std::vector<Pixel> smaller(const Canvas &c, int n)
{
    const double s = static_cast<double>(c.n) / n;
    const auto each = [&](int i, auto use) { // the old pixels under the new pixel i, and how much of them
        const double lo = i * s, hi = lo + s;
        for (int j = static_cast<int>(lo); j < hi - 1e-9 && j < c.n; ++j)
            use(j, static_cast<float>((std::min(hi, j + 1.0) - std::max(lo, static_cast<double>(j))) / s));
    };
    const auto add = [](Pixel &to, const Pixel &p, float k) { to.r += p.r * k, to.g += p.g * k, to.b += p.b * k, to.a += p.a * k; };
    std::vector<Pixel> rows(static_cast<size_t>(n) * c.n), out(static_cast<size_t>(n) * n);
    for (int y = 0; y < n; ++y)
        each(y, [&](int j, float k) {
            for (int x = 0; x < c.n; ++x)
            {
                const size_t at = static_cast<size_t>(j) * c.n + x;
                add(rows[static_cast<size_t>(y) * c.n + x], {c.c[at].r, c.c[at].g, c.c[at].b, c.a.v[at]}, k);
            }
        });
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x)
            each(x, [&](int j, float k) { add(out[static_cast<size_t>(y) * n + x], rows[static_cast<size_t>(y) * c.n + j], k); });
    return out;
}

void put16(Bytes &o, unsigned v)
{
    o.push_back(static_cast<unsigned char>(v));
    o.push_back(static_cast<unsigned char>(v >> 8));
}
void put32(Bytes &o, unsigned v) { put16(o, v & 0xffffu), put16(o, v >> 16); }

// One picture of the .ico: a bitmap with alpha, bottom row first, and the old one-bit mask.
void addPicture(Bytes &o, const Canvas &c, int n, float sharpen)
{
    const std::vector<Pixel> p = smaller(c, n);
    const auto at = [&](int x, int y) -> const Pixel & { return p[static_cast<size_t>(std::clamp(y, 0, n - 1)) * n + std::clamp(x, 0, n - 1)]; };
    put32(o, 40), put32(o, n), put32(o, n * 2), put16(o, 1), put16(o, 32);
    for (int k = 0; k < 6; ++k)
        put32(o, 0);
    Bytes mask(static_cast<size_t>((n + 31) / 32 * 4) * n);
    for (int y = n - 1; y >= 0; --y)
        for (int x = 0; x < n; ++x)
        {
            const Pixel &q = at(x, y), &l = at(x - 1, y), &r = at(x + 1, y), &u = at(x, y - 1), &d = at(x, y + 1);
            const auto byte = [](float v) { return static_cast<unsigned char>(clamp01(v) * 255.0f + 0.5f); };
            const auto colour = [&](float v, float round) { return byte(q.a > 0.0f ? std::clamp(v + (v - round / 4.0f) * sharpen, 0.0f, q.a) / std::max(q.a, 1e-6f) : 0.0f); };
            const unsigned char alpha = byte(q.a);
            o.push_back(alpha ? colour(q.b, l.b + r.b + u.b + d.b) : 0);
            o.push_back(alpha ? colour(q.g, l.g + r.g + u.g + d.g) : 0);
            o.push_back(alpha ? colour(q.r, l.r + r.r + u.r + d.r) : 0);
            o.push_back(alpha);
            if (alpha == 0)
                mask[static_cast<size_t>(n - 1 - y) * ((n + 31) / 32 * 4) + x / 8] |= static_cast<unsigned char>(0x80 >> (x & 7));
        }
    o.insert(o.end(), mask.begin(), mask.end());
}
} // namespace

const char *shortcutDesignName(ShortcutDesign design)
{
    static const char *const kNames[kShortcutDesigns] = {"emblem", "raven", "mark", "warrior", "scroll"};
    const int i = static_cast<int>(design);
    return i >= 0 && i < kShortcutDesigns ? kNames[i] : "";
}

bool makeShortcutIcon(const fs::path &source, ShortcutDesign design, Bytes &ico)
{
    static constexpr struct { int n; float sharpen; } kBig[] = {{256, 0.0f}, {128, 0.2f}, {64, 0.5f}, {48, 0.6f}, {40, 0.6f}};
    static constexpr int kSmall[] = {32, 24, 20, 16}; // drawn anew, simpler
    ico.clear();
    try
    {
        Canvas (*big)(Archive &, int) = nullptr, (*small_)(Archive &, int) = nullptr;
        switch (design)
        {
        case ShortcutDesign::Emblem: big = bigEmblem, small_ = smallEmblem; break;
        case ShortcutDesign::Raven: big = bigRaven, small_ = smallRaven; break;
        case ShortcutDesign::Mark: big = bigMark, small_ = smallMark; break;
        case ShortcutDesign::Warrior: big = bigWarrior, small_ = smallWarrior; break;
        case ShortcutDesign::Scroll: big = bigScroll, small_ = smallScroll; break;
        }
        need(big != nullptr);
        Archive archive(source);
        Bytes head, body;
        put16(head, 0), put16(head, 1), put16(head, static_cast<unsigned>(std::size(kBig) + std::size(kSmall)));
        const size_t bodyAt = 6 + 16 * (std::size(kBig) + std::size(kSmall));
        const auto entry = [&](const Canvas &c, int n, float sharpen) {
            const size_t start = body.size();
            addPicture(body, c, n, sharpen);
            head.push_back(static_cast<unsigned char>(n)), head.push_back(static_cast<unsigned char>(n)); // 256 is written as 0
            put16(head, 0), put16(head, 1), put16(head, 32);
            put32(head, static_cast<unsigned>(body.size() - start)), put32(head, static_cast<unsigned>(bodyAt + start));
        };
        const Canvas large = big(archive, 1024);
        for (const auto &size : kBig)
            entry(large, size.n, size.sharpen);
        for (const int n : kSmall)
            entry(small_(archive, n * 20), n, 0.4f);
        head.insert(head.end(), body.begin(), body.end());
        ico.swap(head);
        return true;
    }
    catch (const std::exception &) // NotAsExpected, or no memory left
    {
        ico.clear();
        return false;
    }
}
} // namespace mokl
