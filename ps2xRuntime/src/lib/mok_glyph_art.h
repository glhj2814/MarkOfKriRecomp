#pragma once

// Button glyph artwork for the Mark of Kri PC port, drawn entirely by this code (no image files): Xbox style face
// buttons, bumpers, triggers and sticks, keyboard keycaps, a mouse, and PlayStation style shapes for remapped pads.
//
// Pure functions without any dependency on the runtime, so that a small stand-alone program can preview them.
// Shapes are signed distance functions evaluated at each pixel centre, so edges are smooth at any icon size.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mokglyph::art
{
    struct Rgb
    {
        float r = 0, g = 0, b = 0;
    };

    enum class Shape : uint8_t
    {
        Keep, // the game's own icon
        Face, // round button with a letter
        PsCross,
        PsCircle,
        PsSquare,
        PsTriangle,
        Bumper,
        Trigger,
        Stick,
        View,
        Menu,
        Guide,
        DUp,
        DDown,
        DLeft,
        DRight,
        Key,
        MouseLeft,
        MouseRight,
        MouseMiddle,
        MouseSide, // the number of the button in `top`
        Blank // nothing bound: an empty button
    };

    struct Glyph
    {
        Shape shape = Shape::Keep;
        char top[4] = {0, 0, 0, 0};    // first line of a keycap, or the only line
        char bottom[4] = {0, 0, 0, 0}; // second line of a keycap
        Rgb colour{230, 230, 230};     // the symbol's colour (outline icons: everything)
    };

    struct Pixel
    {
        uint8_t r = 0, g = 0, b = 0;
        bool on = false;
    };

    constexpr bool isMouse(Shape s) { return s >= Shape::MouseLeft && s <= Shape::MouseSide; }

    constexpr int kMaxSize = 64;

    constexpr Rgb kGreen{97, 230, 100}, kRed{252, 60, 70}, kBlue{80, 165, 240}, kYellow{252, 205, 0}, kPink{238, 135, 171},
        kWhite{225, 225, 220};

    // Up, down, left and right arrow keys inside Glyph::top.
    constexpr char kArrowUp = '\1', kArrowDown = '\2', kArrowLeft = '\3', kArrowRight = '\4';

    namespace detail
    {
        inline float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
        inline float cover(float distance) { return clamp01(0.5f - distance); }
        inline Rgb mix(Rgb a, Rgb b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }

        inline float segment(float px, float py, float ax, float ay, float bx, float by)
        {
            const float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
            const float len = vx * vx + vy * vy;
            const float t = len > 0.0f ? clamp01((wx * vx + wy * vy) / len) : 0.0f;
            return std::hypot(wx - vx * t, wy - vy * t);
        }
        inline float roundBox(float px, float py, float cx, float cy, float hw, float hh, float radius)
        {
            const float qx = std::fabs(px - cx) - hw + radius, qy = std::fabs(py - cy) - hh + radius;
            return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - radius;
        }

        // Large letters: strokes on a grid of 0..4 by 0..6 (y down). "xy xy|xy xy" = two lines.
        inline const char *strokes(char c)
        {
            switch (c)
            {
            case 'A': return "06 20 46|14 34";
            case 'B': return "00 06 36 45 44 33 03|33 42 41 30 00";
            case 'C': return "41 30 10 01 05 16 36 45";
            case 'D': return "00 06 26 44 42 20 00";
            case 'E': return "40 00 06 46|03 33";
            case 'F': return "40 00 06|03 33";
            case 'G': return "41 30 10 01 05 16 36 45 43 23";
            case 'H': return "00 06|40 46|03 43";
            case 'I': return "10 30|20 26|16 36";
            case 'J': return "40 45 36 16 05 04";
            case 'K': return "00 06|40 03 46";
            case 'L': return "00 06 46";
            case 'M': return "06 00 23 40 46";
            case 'N': return "06 00 46 40";
            case 'O': return "10 30 41 45 36 16 05 01 10";
            case 'P': return "06 00 30 41 42 33 03";
            case 'Q': return "10 30 41 45 36 16 05 01 10|24 46";
            case 'R': return "06 00 30 41 42 33 03|23 46";
            case 'S': return "41 30 10 01 02 13 33 44 45 36 16 05";
            case 'T': return "00 40|20 26";
            case 'U': return "00 05 16 36 45 40";
            case 'V': return "00 26 40";
            case 'W': return "00 16 22 36 40";
            case 'X': return "00 46|40 06";
            case 'Y': return "00 23 40|23 26";
            case 'Z': return "00 40 06 46";
            case '0': return "10 30 41 45 36 16 05 01 10|32 14";
            case '1': return "11 20 26|16 36";
            case '2': return "01 10 30 41 42 06 46";
            case '3': return "00 40 23 33 44 45 36 16 05";
            case '4': return "36 30 04 44";
            case '5': return "40 00 02 32 43 45 36 06";
            case '6': return "30 20 02 05 16 36 45 44 33 13 04";
            case '7': return "00 40 16";
            case '8': return "10 30 41 42 33 13 02 01 10|33 44 45 36 16 05 04 13";
            case '9': return "42 33 13 02 01 10 30 41 44 26 16";
            case '\'': return "20 22";
            case ',': return "25 16";
            case '-': return "03 43";
            case '.': return "26 26";
            case '/': return "40 06";
            case ';': return "22 22|25 16";
            case '=': return "02 42|04 44";
            case '[': return "30 10 16 36";
            case ']': return "10 30 36 16";
            case '\\': return "00 46";
            case '`': return "10 22";
            case '+': return "03 43|21 25";
            case '*': return "21 25|02 44|42 04";
            case kArrowUp: return "26 20|02 20 42";
            case kArrowDown: return "20 26|04 26 44";
            case kArrowLeft: return "03 43|21 03 25";
            case kArrowRight: return "03 43|21 43 25";
            default: return "";
            }
        }
        // Distance to the centre line of letter c drawn in the box x0,y0 .. x0+w,y0+h.
        inline float letter(char c, float px, float py, float x0, float y0, float w, float h)
        {
            float best = 1e9f;
            bool have = false;
            float lx = 0, ly = 0;
            for (const char *s = strokes(c); *s;)
            {
                if (*s == ' ' || *s == '|')
                {
                    have = have && *s == ' ';
                    ++s;
                    continue;
                }
                const float x = x0 + static_cast<float>(s[0] - '0') * w / 4.0f, y = y0 + static_cast<float>(s[1] - '0') * h / 6.0f;
                if (have)
                    best = std::min(best, segment(px, py, lx, ly, x, y));
                lx = x;
                ly = y;
                have = true;
                s += 2;
            }
            return best;
        }

        // Small letters: 5 rows of 4 pixels, left pixel = 8. Returns the width (3 or 4), 0 = unknown.
        inline int smallLetter(char c, uint32_t &rows)
        {
            struct Entry
            {
                char c;
                uint8_t width;
                uint32_t rows;
            };
            static const Entry kLetters[] = {
                {'A', 4, 0x69F99}, {'B', 4, 0xE9E9E}, {'C', 4, 0x78887}, {'D', 4, 0xE999E}, {'E', 4, 0xF8E8F}, {'F', 4, 0xF8E88},
                {'G', 4, 0x78B97}, {'H', 4, 0x99F99}, {'I', 3, 0xE444E}, {'J', 4, 0x11196}, {'K', 4, 0x9ACA9}, {'L', 4, 0x8888F},
                {'M', 4, 0x9FF99}, {'N', 4, 0x9DFB9}, {'O', 4, 0x69996}, {'P', 4, 0xE9E88}, {'Q', 4, 0x699A5}, {'R', 4, 0xE9EA9},
                {'S', 4, 0x7861E}, {'T', 3, 0xE4444}, {'U', 4, 0x99996}, {'V', 4, 0x999A4}, {'W', 4, 0x99FF9}, {'X', 4, 0x99699},
                {'Y', 3, 0xAA444}, {'Z', 4, 0xF168F}, {'0', 4, 0x69996}, {'1', 3, 0x4C44E}, {'2', 4, 0xE168F}, {'3', 4, 0xE161E},
                {'4', 4, 0x99F11}, {'5', 4, 0xF8E1E}, {'6', 4, 0x68E96}, {'7', 4, 0xF1244}, {'8', 4, 0x69696}, {'9', 4, 0x69716},
                {'+', 3, 0x04E40}, {'-', 3, 0x00E00}, {'*', 3, 0x0A4A0}, {'/', 4, 0x11244}, {'.', 3, 0x00004}, {'=', 3, 0x0E0E0},
            };
            for (const Entry &e : kLetters)
                if (e.c == c)
                {
                    rows = e.rows;
                    return e.width;
                }
            return 0;
        }
        inline float smallWidth(const char *t)
        {
            uint32_t rows = 0;
            int w = 0;
            for (; *t; ++t)
                w += smallLetter(*t, rows) + 1;
            return static_cast<float>(w ? w - 1 : 0);
        }
        // Coverage of the pixel x,y by small text whose top left corner is x0,y0, each dot k pixels wide.
        inline float smallText(const char *t, float x, float y, float x0, float y0, float k)
        {
            float sum = 0.0f;
            for (int s = 0; s < 16; ++s)
            {
                const float u = (x + (static_cast<float>(s & 3) + 0.5f) * 0.25f - x0) / k;
                const float v = (y + (static_cast<float>(s >> 2) + 0.5f) * 0.25f - y0) / k;
                if (u < 0.0f || v < 0.0f || v >= 5.0f)
                    continue;
                int col = static_cast<int>(u);
                const int row = static_cast<int>(v);
                for (const char *p = t; *p; ++p)
                {
                    uint32_t rows = 0;
                    const int w = smallLetter(*p, rows);
                    if (col < w)
                    {
                        sum += static_cast<float>((rows >> ((4 - row) * 4 + 3 - col)) & 1u);
                        break;
                    }
                    col -= w + 1;
                    if (col < 0)
                        break;
                }
            }
            return sum / 16.0f;
        }

        // Coverage of the glyph's text inside the box cx,cy (centre), w,h (room).
        inline float text(const Glyph &g, float x, float y, float cx, float cy, float w, float h, float size)
        {
            const float px = x + 0.5f, py = y + 0.5f;
            const size_t n = std::strlen(g.top);
            if (n == 0)
                return 0.0f;
            const float stroke = std::max(1.5f, size * 0.088f);
            if (g.bottom[0])
            {
                const float k = size >= 30.0f ? 1.5f : 1.0f;
                const float gap = k;
                const float y0 = std::round(cy - (10.0f * k + gap) * 0.5f);
                const float a = smallText(g.top, x, y, std::round(cx - smallWidth(g.top) * k * 0.5f), y0, k);
                const float b = smallText(g.bottom, x, y, std::round(cx - smallWidth(g.bottom) * k * 0.5f), y0 + 5.0f * k + gap, k);
                return std::max(a, b);
            }
            if (n == 1)
            {
                const float lh = std::round(h * 0.68f), lw = std::round(std::min(w * 0.62f, lh * 0.72f));
                return cover(letter(g.top[0], px, py, cx - lw * 0.5f, cy - lh * 0.5f, lw, lh) - stroke * 0.5f);
            }
            if (n == 2)
            {
                const float lw = std::round(w * 0.30f), lh = std::round(std::min(h * 0.62f, lw * 1.7f)), gap = stroke + 1.0f;
                const float d = std::min(letter(g.top[0], px, py, cx - gap * 0.5f - lw, cy - lh * 0.5f, lw, lh),
                                         letter(g.top[1], px, py, cx + gap * 0.5f, cy - lh * 0.5f, lw, lh));
                return cover(d - stroke * 0.42f);
            }
            const float k = size >= 30.0f ? 1.5f : 1.0f;
            return smallText(g.top, x, y, std::round(cx - smallWidth(g.top) * k * 0.5f), std::round(cy - 2.5f * k), k);
        }

        // Coverage of the symbol of a pad button (not keycaps) around cx,cy; r = the button's radius.
        inline float symbol(const Glyph &g, float x, float y, float cx, float cy, float r, float size)
        {
            const float px = x + 0.5f, py = y + 0.5f, dx = px - cx, dy = py - cy;
            const float half = std::max(1.5f, size * 0.088f) * 0.5f;
            switch (g.shape)
            {
            case Shape::PsCross:
            {
                const float a = r * 0.5f;
                return cover(std::min(segment(dx, dy, -a, -a, a, a), segment(dx, dy, -a, a, a, -a)) - half);
            }
            case Shape::PsCircle:
                return cover(std::fabs(std::hypot(dx, dy) - r * 0.55f) - half);
            case Shape::PsSquare:
                return cover(std::fabs(roundBox(dx, dy, 0, 0, r * 0.5f, r * 0.5f, 0.0f)) - half);
            case Shape::PsTriangle:
            {
                const float a = r * 0.6f, top = -r * 0.62f, low = r * 0.4f;
                return cover(std::min({segment(dx, dy, 0, top, a, low), segment(dx, dy, a, low, -a, low), segment(dx, dy, -a, low, 0, top)}) - half);
            }
            case Shape::Menu:
            {
                const float a = r * 0.45f, s = std::max(3.0f, std::round(r * 0.36f));
                return cover(std::min({segment(dx, dy, -a, -s, a, -s), segment(dx, dy, -a, 0, a, 0), segment(dx, dy, -a, s, a, s)}) - half * 0.8f);
            }
            case Shape::View:
            {
                const float a = r * 0.32f, o = r * 0.17f;
                const float back = std::fabs(roundBox(dx, dy, -o, -o, a, a * 0.8f, 0.5f)) - half * 0.7f;
                const float front = roundBox(dx, dy, o, o, a, a * 0.8f, 0.5f);
                return std::max(cover(std::fabs(front) - half * 0.7f), cover(back) * (1.0f - cover(front - half)));
            }
            case Shape::Guide:
                return cover(std::hypot(dx, dy) - r * 0.4f);
            case Shape::DUp:
            case Shape::DDown:
            case Shape::DLeft:
            case Shape::DRight:
            {
                const float a = r * 0.72f, t = r * 0.25f;
                const float whole = std::min(roundBox(dx, dy, 0, 0, a, t, 1.0f), roundBox(dx, dy, 0, 0, t, a, 1.0f));
                const float ux = g.shape == Shape::DLeft ? -1.0f : g.shape == Shape::DRight ? 1.0f : 0.0f;
                const float uy = g.shape == Shape::DUp ? -1.0f : g.shape == Shape::DDown ? 1.0f : 0.0f;
                const float along = dx * ux + dy * uy, across = std::fabs(dx * uy) + std::fabs(dy * ux);
                const bool lit = along > t && across < t + 1.0f;
                return cover(whole) * (lit ? 1.0f : 0.38f);
            }
            default:
                return text(g, x, y, cx, cy, r * 1.62f, r * 1.62f, size);
            }
        }

        // Signed distance to the outside of the button.
        inline float outline(const Glyph &g, float px, float py, float w, float h, float inset)
        {
            const float cx = w * 0.5f, cy = h * 0.5f, hw = cx - inset, hh = cy - inset;
            switch (g.shape)
            {
            case Shape::Key:
                return roundBox(px, py, cx, cy, hw, hh, std::min(w, h) * 0.17f);
            case Shape::Bumper:
                return roundBox(px, py, cx, cy, hw, hh * 0.72f, hh * 0.34f);
            case Shape::Trigger:
                // Rounded at the top, straight at the bottom.
                return std::max(roundBox(px, py, cx, cy + hh * 0.35f, hw * 0.88f, hh * 1.35f, hh * 0.8f), py - (cy + hh));
            case Shape::MouseLeft:
            case Shape::MouseRight:
            case Shape::MouseMiddle:
            case Shape::MouseSide:
                return roundBox(px, py, cx, cy, hw * 0.72f, hh, hw * 0.72f);
            default:
                return std::hypot(px - cx, py - cy) - std::min(hw, hh);
            }
        }
        inline float mouseButton(const Glyph &g, float px, float py, float w, float h, float inset)
        {
            // The pressed button: the upper left or right part of the mouse, inside its outline.
            if (g.shape == Shape::MouseSide) // on the left edge, at the thumb
                return std::max({outline(g, px, py, w, h, inset), px - w * 0.27f, std::fabs(py - h * 0.5f) - h * 0.2f});
            if (g.shape == Shape::MouseMiddle)
                return roundBox(px, py, w * 0.5f, h * 0.27f, std::max(1.5f, w * 0.085f), h * 0.15f, 1.0f);
            const float side = g.shape == Shape::MouseLeft ? px - w * 0.5f : w * 0.5f - px;
            return std::max({outline(g, px, py, w, h, inset), side + 0.6f, py - h * 0.46f});
        }
    } // namespace detail

    // Icon for the game's font sheets: a solid button on nothing. Pixels are opaque or empty, as in the sheet.
    inline void drawSolid(const Glyph &g, int w, int h, Pixel *out)
    {
        using namespace detail;
        const float fw = static_cast<float>(w), fh = static_cast<float>(h), size = std::min(fw, fh);
        const float cx = fw * 0.5f, cy = fh * 0.5f;
        const bool key = g.shape == Shape::Key, mouse = isMouse(g.shape), side = g.shape == Shape::MouseSide;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
                Pixel &p = out[y * w + x];
                p = Pixel{};
                const float d = outline(g, px, py, fw, fh, 0.0f);
                if (d > 0.0f)
                    continue;
                const float down = py / fh;
                Rgb c;
                if (key)
                {
                    const float lip = std::max(2.0f, std::round(size * 0.11f));
                    c = {20, 18, 16};                                                              // edge
                    c = mix(c, Rgb{112, 106, 98}, cover(d + 1.5f));                                 // side of the cap
                    const float face = roundBox(px, py, cx, cy - lip * 0.5f, cx - 2.0f, cy - 1.0f - lip * 0.5f, size * 0.12f);
                    c = mix(c, mix(Rgb{226, 220, 210}, Rgb{178, 172, 164}, down), cover(face));     // top of the cap
                    c = mix(c, Rgb{12, 12, 14}, text(g, static_cast<float>(x), static_cast<float>(y), cx, cy - lip * 0.5f, fw - 4.0f, fh - 2.0f - lip, size));
                }
                else if (mouse)
                {
                    c = {20, 18, 16};
                    c = mix(c, mix(Rgb{214, 208, 198}, Rgb{160, 154, 148}, down), cover(d + 1.5f));
                    if (side)
                        c = mix(c, Rgb{12, 12, 14}, text(g, static_cast<float>(x), static_cast<float>(y), cx + fw * 0.04f, cy, fw * 0.52f, fh * 0.66f, size));
                    else
                    {
                        c = mix(c, Rgb{40, 38, 36}, cover(std::max(std::fabs(py - fh * 0.46f) - 0.5f, d + 1.0f)));
                        c = mix(c, Rgb{40, 38, 36}, cover(std::max(std::fabs(px - cx) - 0.5f, py - fh * 0.46f)));
                    }
                    c = mix(c, kRed, cover(mouseButton(g, px, py, fw, fh, 1.8f)));
                }
                else
                {
                    // Dark, slightly domed button, lit from above.
                    const float light = clamp01(1.0f - std::hypot(px - cx * 1.15f, py - cy * 0.65f) / (size * 0.62f));
                    c = mix(Rgb{24, 24, 27}, Rgb{92, 92, 98}, light);
                    c = mix(c, Rgb{6, 6, 8}, 1.0f - cover(d + 1.0f));
                    const float s = symbol(g, static_cast<float>(x), static_cast<float>(y), cx, cy + (g.shape == Shape::Trigger ? size * 0.06f : 0.0f), size * 0.5f, size);
                    c = mix(c, g.colour, s);
                }
                p.r = static_cast<uint8_t>(std::clamp(c.r, 0.0f, 255.0f));
                p.g = static_cast<uint8_t>(std::clamp(c.g, 0.0f, 255.0f));
                p.b = static_cast<uint8_t>(std::clamp(c.b, 0.0f, 255.0f));
                p.on = true;
            }
    }

    // Icon over an enemy's head: bright lines of one colour, drawn as brightness 0..255.
    inline void drawOutline(const Glyph &g, int w, int h, uint8_t *out)
    {
        using namespace detail;
        const float fw = static_cast<float>(w), fh = static_cast<float>(h), size = std::min(fw, fh);
        const float cx = fw * 0.5f, cy = fh * 0.5f;
        const bool key = g.shape == Shape::Key, mouse = isMouse(g.shape);
        const bool ps = g.shape >= Shape::PsCross && g.shape <= Shape::PsTriangle;
        const float half = size * 0.036f;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const float fx = static_cast<float>(x), fy = static_cast<float>(y);
                const float d = outline(g, fx + 0.5f, fy + 0.5f, fw, fh, 1.5f + half);
                float v = ps ? 0.0f : cover(std::fabs(d) - half);
                if (key)
                    v = std::max(v, text(g, fx, fy, cx, cy, fw - 6.0f, fh - 5.0f, size));
                else if (mouse)
                {
                    v = std::max(v, cover(mouseButton(g, fx + 0.5f, fy + 0.5f, fw, fh, 1.5f + half)));
                    if (g.shape == Shape::MouseSide)
                        v = std::max(v, text(g, fx, fy, cx + fw * 0.02f, cy, fw * 0.46f, fh * 0.58f, size));
                }
                else
                    v = std::max(v, symbol(g, fx, fy, cx, cy + (g.shape == Shape::Trigger ? size * 0.06f : 0.0f), size * (ps ? 0.62f : 0.46f), size));
                out[y * w + x] = static_cast<uint8_t>(std::lround(clamp01(v) * 255.0f));
            }
    }

    // ---- Palettes of the font sheets -------------------------------------------------------------------------
    struct Palette
    {
        uint8_t c[256][4]; // r g b a (a: 0..128), in index order
    };

    inline float colourDistance(const uint8_t *p, float r, float g, float b)
    {
        // A wrong hue is worse than a wrong brightness: grey stays grey, yellow does not become red.
        const float dr = p[0] - r, dg = p[1] - g, db = p[2] - b;
        const float dl = 0.3f * dr + 0.59f * dg + 0.11f * db;
        const float cr = dr - dl, cg = dg - dl, cb = db - dl;
        return dl * dl + 2.0f * (cr * cr + cg * cg + cb * cb);
    }
    inline int nearestIndex(const Palette &pal, float r, float g, float b)
    {
        int best = -1;
        float bestD = 1e30f;
        for (int i = 0; i < 256; ++i)
        {
            if (pal.c[i][3] < 0x40)
                continue;
            const float d = colourDistance(pal.c[i], r, g, b);
            if (d < bestD)
            {
                bestD = d;
                best = i;
            }
        }
        return best;
    }

    // Makes room in a full palette for the glyph colours it lacks: two nearly equal entries become one, and the
    // freed entry takes the new colour. Pixels move by a barely visible step at most. Returns the colours added.
    inline int addGlyphColours(uint8_t *pixels, size_t count, Palette &pal)
    {
        static const Rgb kWanted[] = {kYellow, {202, 196, 187}, {224, 218, 208}, {180, 174, 166}, {112, 106, 98}, kGreen, kBlue, kRed,
                                      {138, 114, 14}, {128, 122, 116}};
        constexpr float kMaxMerge = 110.0f; // colourDistance of entries that may be merged
        uint32_t used[256] = {};
        for (size_t i = 0; i < count; ++i)
            ++used[pixels[i]];
        uint8_t to[256];
        bool locked[256] = {};
        for (int i = 0; i < 256; ++i)
            to[i] = static_cast<uint8_t>(i);
        int added = 0;
        bool moved = false;
        for (const Rgb &want : kWanted)
        {
            const int have = nearestIndex(pal, want.r, want.g, want.b);
            if (have >= 0 && colourDistance(pal.c[have], want.r, want.g, want.b) < 150.0f)
            {
                locked[have] = true;
                continue;
            }
            int from = -1, into = -1;
            float bestCost = 1e30f;
            for (int a = 0; a < 256; ++a)
            {
                if (locked[a] || pal.c[a][3] < 0x40)
                    continue;
                for (int b = 0; b < 256; ++b)
                {
                    if (a == b || pal.c[b][3] != pal.c[a][3])
                        continue;
                    const float d = colourDistance(pal.c[b], pal.c[a][0], pal.c[a][1], pal.c[a][2]);
                    if (d > kMaxMerge)
                        continue;
                    const float cost = (d + 0.01f) * static_cast<float>(used[a]);
                    if (cost < bestCost)
                    {
                        bestCost = cost;
                        from = a;
                        into = b;
                    }
                }
            }
            if (from < 0)
                break;
            for (uint8_t &t : to)
                if (t == from)
                {
                    t = static_cast<uint8_t>(into);
                    moved = true;
                }
            used[into] += used[from];
            used[from] = 0;
            locked[from] = locked[into] = true;
            pal.c[from][0] = static_cast<uint8_t>(want.r);
            pal.c[from][1] = static_cast<uint8_t>(want.g);
            pal.c[from][2] = static_cast<uint8_t>(want.b);
            ++added;
        }
        if (moved)
            for (size_t i = 0; i < count; ++i)
                pixels[i] = to[pixels[i]];
        return added;
    }
} // namespace mokglyph::art
