// Mark of Kri launcher: the pictures and sounds of the game's own menus. See launcher_art.h.
//
// .at picture: launcher_look.cpp; here also with 4 bits a pixel and 16 colours.
// .mod model: a FORM with MAT2 (materials: size, name, then from byte 48 pairs of value and GS register) and GEO0 (from
//   byte 32 packets: size, material, then from byte 16 VIF code with triangle strips: places, normals, colours, texture).
// Its textures: pages of GS memory, uploaded 64 pixels wide with 32 bits, used as 8-bit textures with their colours beside.
// .bnk sounds: an SBlk block of sounds, each a list of 40-byte steps; a tone points to PS2 ADPCM.
#include "launcher_art.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <tuple>

namespace mokl
{
namespace
{
using Bytes = std::vector<unsigned char>;

uint32_t le32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
// 0 where the file has ended, so that a cut file cannot be read beyond its end.
uint32_t word(const Bytes &b, size_t at) { return at <= b.size() && b.size() - at >= 4 ? le32(&b[at]) : 0u; }
float number(const Bytes &b, size_t at)
{
    const uint32_t v = word(b, at);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
unsigned paletteOrder(unsigned c) { return (c & 0x18) == 8 || (c & 0x18) == 16 ? c ^ 0x18 : c; } // the PS2 swaps them

constexpr size_t kHead = 96;

// A plain picture. Its size is part of what is expected.
bool plain(const GameFile &file, const std::string &name, int w, int h, ArtPicture &p)
{
    Bytes f;
    if (!file(name, f) || word(f, 64) != static_cast<uint32_t>(w) || word(f, 68) != static_cast<uint32_t>(h))
        return false;
    const uint32_t bits = word(f, 72);
    const size_t n = static_cast<size_t>(w) * h, held = bits == 4 ? n / 2 : n;
    if ((bits != 4 && bits != 8) || f.size() < kHead + held + (bits == 4 ? 64 : 1024))
        return false;
    p = {w, h, Bytes(n * 4)};
    for (size_t i = 0; i < n; ++i)
    {
        const unsigned c = bits == 8 ? paletteOrder(f[kHead + i]) : f[kHead + i / 2] >> (i & 1 ? 4 : 0) & 15u;
        const unsigned char *colour = &f[kHead + held + c * 4];
        std::copy(colour, colour + 3, &p.rgba[i * 4]);
        p.rgba[i * 4 + 3] = static_cast<unsigned char>(std::min(255, colour[3] * 2));
    }
    return true;
}

ArtPicture cut(const ArtPicture &p, int x, int y, int w, int h) // with an empty line all round
{
    ArtPicture o{w + 2, h + 2, Bytes(static_cast<size_t>(w + 2) * (h + 2) * 4)};
    for (int v = 0; v < h; ++v)
        std::copy_n(&p.rgba[(static_cast<size_t>(y + v) * p.w + x) * 4], static_cast<size_t>(w) * 4, &o.rgba[(static_cast<size_t>(v + 1) * o.w + 1) * 4]);
    return o;
}

// ---- the scroll --------------------------------------------------------------------------------

// Where the 32-bit pixel x, y lies in GS memory, for a buffer 64 pixels wide that starts at block.
size_t place32(uint32_t block, uint32_t x, uint32_t y)
{
    static constexpr unsigned char kBlock[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
    const size_t b = (block & 31) + kBlock[y >> 3 & 3][x >> 3 & 7];
    return (static_cast<size_t>(block >> 5) + (y >> 5)) * 8192 + b * 256 + ((y >> 1 & 3) * 16 + (y & 1) * 2 + (x & 1) + (x >> 1 & 3) * 4) * 4;
}
// The same for an 8-bit pixel of a texture 64 x 64.
size_t place8(uint32_t block, uint32_t x, uint32_t y)
{
    static constexpr unsigned char kBlock[4][4] = {{0, 1, 4, 5}, {2, 3, 6, 7}, {8, 9, 12, 13}, {10, 11, 14, 15}};
    static constexpr unsigned char kEven[16] = {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54}, kOdd[16] = {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23};
    const size_t b = (block & 31) + kBlock[y >> 4 & 3][x >> 4 & 3];
    const uint32_t u = (x & 15) ^ (y & 4); // the lower half of a column has its quarters exchanged
    return static_cast<size_t>(block >> 5) * 8192 + b * 256 + (y & 2 ? kOdd : kEven)[u] + (y & 1) * 8 + (y & 4 ? 64 : 0) + (y & 8 ? 128 : 0);
}

struct Part // a material: where its texture and the colours start, in blocks
{
    uint32_t texture = 0, colours = 0;
};

bool readParts(const Bytes &model, std::vector<Part> &parts)
{
    static constexpr char kTag[] = "MAT2";
    const auto at = std::search(model.begin(), model.end(), kTag, kTag + 4);
    size_t p = static_cast<size_t>(at - model.begin()) + 16;
    const uint32_t count = word(model, p - 8);
    if (at == model.end() || count == 0 || count > 16)
        return false;
    while (parts.size() < count)
    {
        const uint32_t size = word(model, p);
        if (size < 16 || size % 16 != 0 || p > model.size() || size > model.size() - p)
            return false;
        bool found = false;
        for (size_t k = p + 48; k + 16 <= p + size && !found; k += 16)
            if (word(model, k + 8) == 6 && word(model, k + 12) == 0) // TEX0
            {
                const uint64_t t = word(model, k) | (static_cast<uint64_t>(word(model, k + 4)) << 32);
                if ((t >> 20 & 63) != 0x13 || (t >> 26 & 15) != 6 || (t >> 30 & 15) != 6) // 8 bits, 64 x 64
                    return false;
                parts.push_back({static_cast<uint32_t>(t & 0x3fff), static_cast<uint32_t>(t >> 37 & 0x3fff)});
                found = true;
            }
        if (!found && size >= 64)
            return false;
        p += size;
    }
    return true;
}

bool readPaper(const Bytes &model, size_t parts, std::vector<ScrollTriangle> &paper)
{
    static constexpr char kTag[] = "GEO0";
    const auto tag = std::search(model.begin(), model.end(), kTag, kTag + 4);
    const size_t at = static_cast<size_t>(tag - model.begin());
    const uint64_t end = static_cast<uint64_t>(at) + 8 + word(model, at + 4);
    if (tag == model.end() || end > model.size())
        return false;
    struct Deep
    {
        ScrollTriangle t;
        float z;
    };
    std::vector<Deep> all;
    for (size_t p = at + 32; p + 16 <= end;)
    {
        const uint32_t size = word(model, p), part = word(model, p + 4) & 0xffffu;
        if (size < 32 || size > end - p || part >= parts)
            break;
        size_t place = 0, colour = 0, texture = 0;
        uint32_t corners = 0;
        for (size_t c = p + 16; c + 4 <= p + size;)
        {
            const uint32_t code = word(model, c), kind = code >> 24 & 127, n = code >> 16 & 255;
            c += 4;
            if (kind >= 0x60) // UNPACK
            {
                const size_t bits = static_cast<size_t>((kind >> 2 & 3) + 1) * (32u >> (kind & 3)) * (n ? n : 256), bytes = (bits + 31) / 32 * 4;
                if (bytes > p + size - c)
                    return false;
                if (kind == 0x68 && place == 0) // the first V3-32; the second holds the normals
                    place = c, corners = n;
                else if (kind == 0x6e && n == corners)
                    colour = c;
                else if (kind == 0x64 && n == corners)
                    texture = c;
                c += bytes;
            }
            else if (kind == 0x20) // STMASK
                c += 4;
            else if (kind == 0x30 || kind == 0x31) // STROW, STCOL
                c += 16;
        }
        if (place && colour && texture)
            for (uint32_t i = 0; i + 2 < corners; ++i)
            {
                Deep d{{static_cast<int>(part), {}}, 0.0f};
                for (uint32_t k = 0; k < 3; ++k)
                {
                    ScrollCorner &q = d.t.corner[k];
                    const size_t from = place + (i + k) * 12ull;
                    q.x = number(model, from), q.y = -number(model, from + 4);
                    q.u = number(model, texture + (i + k) * 8ull), q.v = number(model, texture + (i + k) * 8ull + 4);
                    for (const float f : {q.x, q.y, q.u, q.v, number(model, from + 8)})
                        if (!(std::abs(f) < 1000.0f))
                            return false;
                    d.z += number(model, from + 8);
                    for (size_t c = 0; c < 3; ++c)
                        // The game draws it at half its brightness, for a television. Here small text has to be read on it.
                        q.colour[c] = static_cast<unsigned char>(std::min(255.0f, model[colour + (i + k) * 4ull + c] * 3.1f));
                }
                all.push_back(d);
            }
        p += size;
    }
    if (all.size() < 20 || all.size() > 5000)
        return false;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (const Deep &d : all)
        for (const ScrollCorner &c : d.t.corner)
            x0 = std::min(x0, c.x), y0 = std::min(y0, c.y), x1 = std::max(x1, c.x), y1 = std::max(y1, c.y);
    if (x1 - x0 < 1e-3f || y1 - y0 < 1e-3f)
        return false;
    std::stable_sort(all.begin(), all.end(), [](const Deep &a, const Deep &b) { return a.z < b.z; });
    for (Deep &d : all)
    {
        for (ScrollCorner &c : d.t.corner)
            c.x = (c.x - x0) / (x1 - x0), c.y = (c.y - y0) / (y1 - y0);
        paper.push_back(d.t);
    }
    return true;
}

bool readScroll(const GameFile &file, GameArt &art)
{
    const std::string name = "models\\menuscroll";
    Bytes model, pages;
    std::vector<Part> parts;
    if (!file(name + ".mod", model) || !file(name + "_tex0.at", pages) || !readParts(model, parts) || parts.size() != art.scroll.size() ||
        !readPaper(model, parts.size(), art.paper))
        return false;
    const uint32_t rows = word(pages, 68);
    if (word(pages, 64) != 64 || word(pages, 72) != 32 || rows == 0 || rows > 1024 || rows % 32 != 0 || pages.size() < kHead + rows * 256ull)
        return false;
    Bytes memory(rows * 256ull);
    for (uint32_t y = 0; y < rows; ++y)
        for (uint32_t x = 0; x < 64; ++x)
            std::memcpy(&memory[place32(0, x, y)], &pages[kHead + (static_cast<size_t>(y) * 64 + x) * 4], 4);
    for (size_t i = 0; i < parts.size(); ++i)
    {
        ArtPicture p{64, 64, Bytes(64 * 64 * 4)};
        for (uint32_t y = 0; y < 64; ++y)
            for (uint32_t x = 0; x < 64; ++x)
            {
                const size_t at = place8(parts[i].texture, x, y);
                if (at >= memory.size())
                    return false;
                const unsigned c = paletteOrder(memory[at]);
                const size_t from = place32(parts[i].colours, c & 15, c >> 4);
                if (from + 4 > memory.size())
                    return false;
                unsigned char *to = &p.rgba[(static_cast<size_t>(y) * 64 + x) * 4];
                std::copy_n(&memory[from], 3, to);
                to[3] = static_cast<unsigned char>(std::min(255, memory[from + 3] * 2));
            }
        art.scroll[i] = enlarge(p, 4);
    }
    return true;
}

// ---- small pictures ----------------------------------------------------------------------------

bool readSigns(const GameFile &file, GameArt &art)
{
    ArtPicture sheet;
    Bytes table;
    const std::string name = "fonts\\font8bit";
    if (!plain(file, name + ".at", 256, 256, sheet) || !file(name + ".sdb", table))
        return false;
    for (const auto &[cell, to, light] : {std::tuple("CH1", &art.tick, 1.9f), std::tuple("SQ", &art.square, 1.0f), std::tuple("EX", &art.cross, 1.0f),
                                          std::tuple("TR", &art.triangle, 1.0f), std::tuple("CI", &art.circle, 1.0f)})
    {
        for (size_t i = 0; i + 32 <= table.size(); i += 32)
        {
            const uint32_t w = le32(&table[i + 16]), h = le32(&table[i + 20]), x = le32(&table[i + 24]), y = le32(&table[i + 28]);
            if (std::strncmp(reinterpret_cast<const char *>(&table[i]), cell, 16) != 0 || w == 0 || h == 0 || w > 64 || h > 64 || x > 256 - w || y > 256 - h)
                continue;
            *to = enlarge(cut(sheet, static_cast<int>(x), static_cast<int>(y), static_cast<int>(w), static_cast<int>(h)), 4);
            for (size_t k = 0; k < to->rgba.size(); ++k)
                if (k % 4 != 3)
                    to->rgba[k] = static_cast<unsigned char>(std::min(255.0f, to->rgba[k] * light));
            break;
        }
        if (to->w == 0)
            return false;
    }
    return true;
}

// The game adds the sign to the mist as a very dark picture: here its light becomes how much of it is seen.
bool readSign(const GameFile &file, ArtPicture &sign)
{
    if (!plain(file, "sprite\\tattoo.at", 512, 256, sign))
        return false;
    int most = 0;
    for (size_t i = 0; i < sign.rgba.size(); i += 4)
        most = std::max(most, static_cast<int>(sign.rgba[i]));
    if (most == 0)
        return false;
    for (size_t i = 0; i < sign.rgba.size(); i += 4)
    {
        sign.rgba[i + 3] = static_cast<unsigned char>(sign.rgba[i] * 255 / most);
        sign.rgba[i] = sign.rgba[i + 1] = sign.rgba[i + 2] = 255;
    }
    return true;
}

// On black without transparency: black is what is not sword. A dark line round it keeps it visible on the parchment.
bool readPointer(const GameFile &file, ArtPicture &pointer)
{
    ArtPicture p;
    if (!plain(file, "sprite\\icon_sword.at", 32, 32, p))
        return false;
    const auto solid = [&](int x, int y) {
        if (x < 0 || y < 0 || x > 31 || y > 31)
            return false;
        const unsigned char *c = &p.rgba[(static_cast<size_t>(y) * 32 + x) * 4];
        return c[0] + c[1] + c[2] > 24;
    };
    pointer = {32, 32, Bytes(32 * 32 * 4)};
    int seen = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x)
        {
            unsigned char *to = &pointer.rgba[(static_cast<size_t>(y) * 32 + x) * 4];
            if (solid(x, y))
            {
                for (int k = 0; k < 3; ++k)
                    to[k] = static_cast<unsigned char>(std::min(255, p.rgba[(static_cast<size_t>(y) * 32 + x) * 4 + k] * 3 / 2));
                to[3] = 255, ++seen;
            }
            else if (solid(x - 1, y) || solid(x + 1, y) || solid(x, y - 1) || solid(x, y + 1))
                to[0] = 12, to[1] = 10, to[2] = 22, to[3] = 230;
        }
    if (seen < 40 || seen > 700)
        pointer = {};
    return seen >= 40 && seen <= 700;
}

// ---- sounds ------------------------------------------------------------------------------------

// The first tone of a sound as a .wav file, no longer than seconds, faded out, at volume.
Bytes tone(const Bytes &bank, uint32_t index, double seconds, double volume)
{
    const size_t block = word(bank, 8), samples = word(bank, 16);
    if (word(bank, block) != 0x6b6c4253u /* SBlk */ || index >= (word(bank, block + 0x14) >> 16) || samples >= bank.size())
        return {};
    const size_t sound = block + word(bank, block + 0x1c) + index * 12ull, steps = block + word(bank, block + 0x20) + word(bank, sound + 8);
    const uint32_t count = word(bank, sound + 4) & 255u;
    for (uint32_t i = 0; i < count; ++i)
    {
        const size_t step = steps + i * 40ull;
        if (word(bank, step) != 1)
            continue;
        const uint32_t pitch = word(bank, step + 8);
        const double note = -static_cast<signed char>(pitch >> 16) + (pitch >> 24) / 128.0; // the note at which it plays with 48 kHz
        const double rate = 48000.0 * std::pow(2.0, (60.0 - note) / 12.0);
        if (!(rate > 4000.0 && rate < 96000.0))
            return {};
        static constexpr int kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
        const size_t most = static_cast<size_t>(seconds * rate);
        std::vector<double> wave;
        double last = 0, before = 0;
        for (size_t at = samples + word(bank, step + 24); at < bank.size() && bank.size() - at >= 16 && wave.size() < most; at += 16)
        {
            if ((bank[at + 1] & 7) == 7)
                break;
            const int shift = std::min(bank[at] & 15, 12), filter = std::min(bank[at] >> 4, 4);
            for (int k = 0; k < 28; ++k)
            {
                const int four = bank[at + 2 + k / 2] >> (k & 1 ? 4 : 0) & 15;
                const double v = std::clamp((four > 7 ? four - 16 : four) * static_cast<double>(4096 >> shift) + (last * kFilter[filter][0] + before * kFilter[filter][1]) / 64.0, -32768.0, 32767.0);
                before = last, last = v;
                wave.push_back(v);
            }
            if (bank[at + 1] & 1)
                break;
        }
        if (wave.size() < 200)
            return {};
        wave.resize(std::min(wave.size(), most));
        Bytes wav;
        const auto put = [&](uint32_t v, int bytes) {
            for (int k = 0; k < bytes; ++k)
                wav.push_back(static_cast<unsigned char>(v >> (8 * k)));
        };
        const uint32_t size = static_cast<uint32_t>(wave.size() * 2), hz = static_cast<uint32_t>(rate);
        put(0x46464952u, 4), put(36 + size, 4), put(0x45564157u, 4), put(0x20746d66u, 4), put(16, 4), put(1, 2), put(1, 2);
        put(hz, 4), put(hz * 2, 4), put(2, 2), put(16, 2), put(0x61746164u, 4), put(size, 4);
        for (size_t k = 0; k < wave.size(); ++k)
        {
            const double left = static_cast<double>(wave.size() - k) / wave.size(), fade = std::min(1.0, left * 1.6);
            put(static_cast<uint32_t>(static_cast<int>(std::lround(wave[k] * volume * fade * fade))), 2);
        }
        return wav;
    }
    return {};
}
} // namespace

ArtPicture enlarge(const ArtPicture &p, int times)
{
    ArtPicture o{p.w * times, p.h * times, Bytes(p.rgba.size() * times * times)};
    std::vector<std::array<float, 4>> weight(static_cast<size_t>(times));
    std::vector<int> shift(static_cast<size_t>(times));
    for (int i = 0; i < times; ++i) // Catmull-Rom
    {
        const float at = (i + 0.5f) / times - 0.5f, t = at < 0 ? at + 1 : at;
        shift[i] = at < 0 ? -1 : 0;
        weight[i] = {((-0.5f * t + 1.0f) * t - 0.5f) * t, (1.5f * t - 2.5f) * t * t + 1.0f, ((-1.5f * t + 2.0f) * t + 0.5f) * t, (0.5f * t - 0.5f) * t * t};
    }
    std::vector<float> wide(static_cast<size_t>(o.w) * p.h * 4); // first across, then down
    for (int y = 0; y < p.h; ++y)
        for (int x = 0; x < o.w; ++x)
            for (int k = 0; k < 4; ++k)
            {
                float *from = &wide[(static_cast<size_t>(y) * o.w + x) * 4];
                const int first = x / times + shift[x % times] - 1, u = std::clamp(first + k, 0, p.w - 1);
                const unsigned char *c = &p.rgba[(static_cast<size_t>(y) * p.w + u) * 4];
                for (int i = 0; i < 4; ++i)
                    from[i] += weight[x % times][k] * c[i];
            }
    for (int y = 0; y < o.h; ++y)
        for (int x = 0; x < o.w; ++x)
            for (int i = 0; i < 4; ++i)
            {
                float sum = 0.0f;
                for (int k = 0; k < 4; ++k)
                    sum += weight[y % times][k] * wide[(static_cast<size_t>(std::clamp(y / times + shift[y % times] - 1 + k, 0, p.h - 1)) * o.w + x) * 4 + i];
                o.rgba[(static_cast<size_t>(y) * o.w + x) * 4 + i] = static_cast<unsigned char>(std::clamp(sum + 0.5f, 0.0f, 255.0f));
            }
    return o;
}

void makeMist(double seconds, ArtPicture &mist)
{
    constexpr int kSize = 64;
    mist.w = mist.h = kSize;
    mist.rgba.resize(kSize * kSize * 4);
    // Measured in the game: 117 of 255 in the mean, 24 up and down, clouds about a sixth of the screen wide and an eighth high.
    struct Layer { float across, down, drift, sink, much; };
    static constexpr Layer kLayers[] = {{4.0f, 6.0f, 0.045f, 0.010f, 62.0f}, {7.0f, 11.0f, -0.070f, 0.016f, 46.0f}, {13.0f, 19.0f, 0.110f, -0.020f, 20.0f}};
    const auto dice = [](int x, int y, int layer) { // -1 to 1, the same for the same place
        uint32_t h = static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u + static_cast<uint32_t>(layer) * 2246822519u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return static_cast<float>((h ^ (h >> 16)) & 0xffffu) / 32767.5f - 1.0f;
    };
    std::array<float, kSize * kSize> light;
    light.fill(117.0f);
    for (int l = 0; l < 3; ++l)
        for (int y = 0; y < kSize; ++y)
        {
            const double fy = y * static_cast<double>(kLayers[l].down) / kSize + seconds * kLayers[l].sink;
            const int iy = static_cast<int>(std::floor(fy));
            float ty = static_cast<float>(fy - iy);
            ty = ty * ty * (3 - 2 * ty);
            int have = INT32_MIN;
            float a = 0, b = 0;
            for (int x = 0; x < kSize; ++x)
            {
                const double fx = x * static_cast<double>(kLayers[l].across) / kSize + seconds * kLayers[l].drift;
                const int ix = static_cast<int>(std::floor(fx));
                if (ix != have)
                {
                    a = dice(ix, iy, l) * (1 - ty) + dice(ix, iy + 1, l) * ty;
                    b = dice(ix + 1, iy, l) * (1 - ty) + dice(ix + 1, iy + 1, l) * ty;
                    have = ix;
                }
                float tx = static_cast<float>(fx - ix);
                tx = tx * tx * (3 - 2 * tx);
                light[static_cast<size_t>(y) * kSize + x] += kLayers[l].much * (a + (b - a) * tx);
            }
        }
    for (size_t i = 0; i < light.size(); ++i)
    {
        const unsigned char v = static_cast<unsigned char>(std::clamp(light[i], 40.0f, 200.0f));
        mist.rgba[i * 4] = mist.rgba[i * 4 + 1] = mist.rgba[i * 4 + 2] = v;
        mist.rgba[i * 4 + 3] = 255;
    }
}

bool readGameArt(const GameFile &file, GameArt &art)
{
    art = {};
    if (!readSign(file, art.sign) || !readScroll(file, art) || !readSigns(file, art) || !plain(file, "sprite\\lbnew.at", 32, 8, art.bar))
    {
        art = {};
        return false;
    }
    art.bar = enlarge(art.bar, 4);
    readPointer(file, art.pointer);
    if (Bytes bank; file("sounds\\shell.bnk", bank)) // its list: 3 = moving through a menu, 6 = choosing and going back
    {
        art.move = tone(bank, 3, 0.30, 0.20);
        art.choose = tone(bank, 6, 0.80, 0.16);
    }
    return true;
}
} // namespace mokl
