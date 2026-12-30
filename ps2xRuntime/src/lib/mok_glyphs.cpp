// Button icons for the Mark of Kri PC port: see include/runtime/mok_glyphs.h. The artwork is in mok_glyph_art.h.
//
// Guest addresses used here (SCUS_971.40):
//   0x316df0 FontManager::ParseString(this, const char *, TextMessage *)  every text goes through it
//            this+0xC font count, +0x3C[8] texStickerDatabase *
//            database: +0 stickers, +4 count, +8 texAlignedImage * (sheet in EE RAM), +0xC texPS2Image * (sheet in VRAM)
//            sticker: name[16], w, h, u, v
//            image: name[0x40], +0x40 w, +0x44 h, +0x48 bits, +0x50 pixel bytes, +0x54 palette bytes, +0x58 pixels,
//            +0x5C palette (CSM1 order)
//            SpriteManager::SendFontTexture sends the pixels from EE RAM every time a font is drawn, so redrawing
//            the icons there is all a live switch takes.
//   0x317730 FontManager::InitTempImage(this, database, texPS2Image2 *)   sends the font's palette, once
//   0x33e0d8 texPS2Image2::texPS2Image2(this, texAlignedImage *, bool)    sends a texture to VRAM, once
//   0x307e78 SpriteManager::DrawSprite(this, eSpriteTextures, Sprite *, uchar)  this+0x14 texPS2Image2 **, index from 1
//            texPS2Image2: +0x10 PSM, +0x16 w, +0x18 h, +0x1A TBP, +0x1C CBP
//   0x1816c0 ObjManager::AddExtraModelInstanceToDrawList(this, model, matrix, matrix, light matrix *)
//            called at 0x16e1f8 by mscai_drawLockMarker(position, lock) for the spinning marker over a target; there
//            s1 = lock (0 cross, 1 square, 2 circle) and the light matrix's last row is the marker's colour

#include "runtime/mok_glyphs.h"
#include "runtime/mok_controls.h"
#include "runtime/mok_modern_camera.h"
#include "runtime/mok_pad_direct.h"
#include "mok_glyph_art.h"
#include "ps2_mtvu.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_memory.h"

#include "raylib.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>

namespace mokglyph
{
namespace
{
    using art::Glyph;
    using art::Shape;

    // ---------------------------------------------------------------------------------------
    // What to show
    // ---------------------------------------------------------------------------------------
    std::mutex g_sharedMutex;
    ButtonMap g_shared;
    std::atomic<uint32_t> g_sharedGeneration{0};

    // Game thread only from here on.
    ButtonMap g_map;
    uint32_t g_seenGeneration = 0;
    uint32_t g_version = 1; // goes up whenever an icon may have changed
    std::atomic<bool> g_settingsOpen{false};

    void takeMap()
    {
        const uint32_t generation = g_sharedGeneration.load(std::memory_order_acquire);
        if (generation == g_seenGeneration)
            return;
        g_seenGeneration = generation;
        const ButtonMap before = g_map;
        {
            std::lock_guard<std::mutex> lock(g_sharedMutex);
            g_map = g_shared;
        }
        ++g_version;
        if (before.set != g_map.set || g_version == 2)
            std::fprintf(stderr, "[glyphs] button icons: %s\n",
                         g_map.set == Set::Xbox ? "xbox" : g_map.set == Set::Keyboard ? "keyboard" : "playstation");
    }

    void setText(char (&to)[4], const char *from)
    {
        size_t i = 0;
        for (; i < 3 && from[i]; ++i)
            to[i] = from[i];
        to[i] = 0;
    }

    // What a keycap says: one character, up to three small ones, or two lines of up to three.
    void keyLabel(int key, Glyph &g)
    {
        struct Label
        {
            int key;
            const char *top;
            const char *bottom;
        };
        static const Label kLabels[] = {
            {KEY_SPACE, "SPC", ""}, {KEY_ESCAPE, "ESC", ""}, {KEY_ENTER, "ENT", ""}, {KEY_TAB, "TAB", ""},
            {KEY_BACKSPACE, "BK", "SPC"}, {KEY_INSERT, "INS", ""}, {KEY_DELETE, "DEL", ""},
            {KEY_UP, "\1", ""}, {KEY_DOWN, "\2", ""}, {KEY_LEFT, "\3", ""}, {KEY_RIGHT, "\4", ""},
            {KEY_PAGE_UP, "PG", "UP"}, {KEY_PAGE_DOWN, "PG", "DN"}, {KEY_HOME, "HM", ""}, {KEY_END, "END", ""},
            {KEY_CAPS_LOCK, "CAP", "LK"}, {KEY_SCROLL_LOCK, "SCR", "LK"}, {KEY_NUM_LOCK, "NUM", "LK"}, {KEY_PAUSE, "PAU", ""},
            {KEY_LEFT_SHIFT, "L", "SFT"}, {KEY_RIGHT_SHIFT, "R", "SFT"}, {KEY_LEFT_CONTROL, "L", "CTL"},
            {KEY_RIGHT_CONTROL, "R", "CTL"}, {KEY_LEFT_ALT, "L", "ALT"}, {KEY_RIGHT_ALT, "R", "ALT"}, {KEY_KB_MENU, "MNU", ""},
            {KEY_KP_DECIMAL, "NUM", "."}, {KEY_KP_DIVIDE, "NUM", "/"}, {KEY_KP_MULTIPLY, "NUM", "*"},
            {KEY_KP_SUBTRACT, "NUM", "-"}, {KEY_KP_ADD, "NUM", "+"}, {KEY_KP_ENTER, "NUM", "ENT"}, {KEY_KP_EQUAL, "NUM", "="},
        };
        g.top[0] = g.bottom[0] = 0;
        for (const Label &l : kLabels)
            if (l.key == key)
            {
                setText(g.top, l.top);
                setText(g.bottom, l.bottom);
                return;
            }
        if (key >= KEY_F1 && key <= KEY_F12)
        {
            char t[8];
            std::snprintf(t, sizeof(t), "F%d", key - KEY_F1 + 1);
            setText(g.top, t);
        }
        else if (key >= KEY_KP_0 && key <= KEY_KP_9)
        {
            setText(g.top, "NUM");
            g.bottom[0] = static_cast<char>('0' + key - KEY_KP_0);
            g.bottom[1] = 0;
        }
        else if (key > 32 && key < 127) // raylib codes of printable keys are their characters
        {
            g.top[0] = static_cast<char>(key);
            g.top[1] = 0;
        }
    }

    art::Rgb actionColour(int action)
    {
        switch (action)
        {
        case mokctl::kActCross: return art::kBlue;
        case mokctl::kActCircle: return art::kRed;
        case mokctl::kActSquare: return art::kPink;
        case mokctl::kActTriangle: return art::kGreen;
        default: return art::kWhite;
        }
    }

    int defaultPad(int action)
    {
        switch (action)
        {
        case mokctl::kActCross: return mokpad::kA;
        case mokctl::kActCircle: return mokpad::kB;
        case mokctl::kActSquare: return mokpad::kX;
        case mokctl::kActTriangle: return mokpad::kY;
        default: return mokpad::kNone;
        }
    }

    // The icon that stands for one of the four face buttons on the current device.
    Glyph glyphFor(int action)
    {
        Glyph g;
        if (g_map.set == Set::Keyboard)
        {
            g.colour = actionColour(action);
            // In PC SETTINGS left confirms and right goes back, whatever they are bound to.
            if (g_map.mouse && g_settingsOpen && (action == mokctl::kActCross || action == mokctl::kActTriangle))
            {
                g.shape = action == mokctl::kActCross ? Shape::MouseLeft : Shape::MouseRight;
                return g;
            }
            if (const int button = g_settingsOpen ? 0 : g_map.mouseButton[action])
            {
                g.shape = button == 1 ? Shape::MouseLeft : button == 2 ? Shape::MouseRight : button == 3 ? Shape::MouseMiddle : Shape::MouseSide;
                if (button > 3)
                    setText(g.top, button == 4 ? "4" : "5");
                return g;
            }
            g.shape = Shape::Key;
            keyLabel(g_map.key[action], g);
            return g;
        }
        const int pad = g_map.pad[action];
        const bool ps = g_map.set == Set::PlayStation;
        if (ps && pad == defaultPad(action))
            return g; // Keep
        const auto lettered = [&](Shape s, const char *xbox, const char *sony, art::Rgb c = art::kWhite) {
            g.shape = s;
            setText(g.top, ps ? sony : xbox);
            g.colour = c;
        };
        const auto plain = [&](Shape s, art::Rgb c = art::kWhite) {
            g.shape = s;
            g.colour = c;
        };
        switch (pad)
        {
        case mokpad::kA: ps ? plain(Shape::PsCross, art::kBlue) : lettered(Shape::Face, "A", "", art::kGreen); break;
        case mokpad::kB: ps ? plain(Shape::PsCircle, art::kRed) : lettered(Shape::Face, "B", "", art::kRed); break;
        case mokpad::kX: ps ? plain(Shape::PsSquare, art::kPink) : lettered(Shape::Face, "X", "", art::kBlue); break;
        case mokpad::kY: ps ? plain(Shape::PsTriangle, art::kGreen) : lettered(Shape::Face, "Y", "", art::kYellow); break;
        case mokpad::kLB: lettered(Shape::Bumper, "LB", "L1"); break;
        case mokpad::kRB: lettered(Shape::Bumper, "RB", "R1"); break;
        case mokpad::kLT: lettered(Shape::Trigger, "LT", "L2"); break;
        case mokpad::kRT: lettered(Shape::Trigger, "RT", "R2"); break;
        case mokpad::kLS: lettered(Shape::Stick, "LS", "L3"); break;
        case mokpad::kRS: lettered(Shape::Stick, "RS", "R3"); break;
        case mokpad::kBack: plain(Shape::View); break;
        case mokpad::kStart: plain(Shape::Menu); break;
        case mokpad::kGuide: plain(Shape::Guide); break;
        case mokpad::kDUp: plain(Shape::DUp); break;
        case mokpad::kDDown: plain(Shape::DDown); break;
        case mokpad::kDLeft: plain(Shape::DLeft); break;
        case mokpad::kDRight: plain(Shape::DRight); break;
        default: plain(Shape::Blank); break;
        }
        return g;
    }

    // ---------------------------------------------------------------------------------------
    // Guest memory
    // ---------------------------------------------------------------------------------------
    uint32_t rd32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 4);
        return v;
    }
    uint16_t rd16(const uint8_t *rdram, uint32_t a)
    {
        uint16_t v;
        std::memcpy(&v, rdram + (a & PS2_RAM_MASK), 2);
        return v;
    }
    // Main memory, all of it inside the RAM (the scratchpad is not).
    bool inRam(uint32_t a, uint32_t bytes)
    {
        const uint32_t segment = a >> 28;
        if (segment == 7u || segment == 1u)
            return false;
        const uint32_t p = a & 0x1FFFFFFFu;
        return p >= 0x1000u && p < PS2_RAM_SIZE && bytes <= PS2_RAM_SIZE - p;
    }
    // CSM1 palettes keep entries 8-15 and 16-23 of every 32 swapped. The swap is its own inverse.
    int csm1(int i) { return (i & ~0x18) | ((i & 8) << 1) | ((i & 16) >> 1); }

    struct Sheet
    {
        uint32_t w = 0, h = 0, pixels = 0, palette = 0;
    };
    // An 8-bit texAlignedImage with a 32-bit palette, both in main memory.
    bool readImage(const uint8_t *rdram, uint32_t a, Sheet &out)
    {
        if (!inRam(a, 0x60u) || rd32(rdram, a + 0x48u) != 8u || rd32(rdram, a + 0x54u) != 1024u)
            return false;
        out.w = rd32(rdram, a + 0x40u);
        out.h = rd32(rdram, a + 0x44u);
        out.pixels = rd32(rdram, a + 0x58u);
        out.palette = rd32(rdram, a + 0x5Cu);
        return out.w && out.h && out.w <= 1024u && out.h <= 1024u && inRam(out.pixels, out.w * out.h) && inRam(out.palette, 1024u);
    }
    void readPalette(const uint8_t *rdram, uint32_t a, art::Palette &pal)
    {
        const uint8_t *p = rdram + (a & PS2_RAM_MASK);
        for (int i = 0; i < 256; ++i)
            std::memcpy(pal.c[i], p + csm1(i) * 4, 4);
    }

    // ---------------------------------------------------------------------------------------
    // Font sheets
    // ---------------------------------------------------------------------------------------
    constexpr int kIconActions[4] = {mokctl::kActSquare, mokctl::kActCross, mokctl::kActTriangle, mokctl::kActCircle};
    constexpr const char *kIconNames[4] = {"SQ", "EX", "TR", "CI"};
    constexpr int kMaxIcon = 32;

    struct Icon
    {
        bool found = false;
        uint32_t address = 0; // first pixel
        int w = 0, h = 0;
        std::array<uint8_t, kMaxIcon * kMaxIcon> original{};
        std::array<uint8_t, kMaxIcon * kMaxIcon> shown{};
    };
    struct Font
    {
        uint32_t database = 0, stickers = 0, count = 0, image = 0, pixels = 0;
        uint32_t version = 0; // g_version the icons were drawn for
        int stride = 0;
        Icon icons[4];
        art::Palette palette{};
    };
    Font g_fonts[12]; // by database; an entry stays valid while its sheet shows what was drawn last
    uint32_t g_nextFont = 0;
    uint32_t g_fontManager = 0;
    uint32_t g_frame = 1, g_fontsCheckedFrame = 0;

    void copyOut(const uint8_t *rdram, const Font &f, const Icon &icon, std::array<uint8_t, kMaxIcon * kMaxIcon> &to)
    {
        for (int y = 0; y < icon.h; ++y)
            std::memcpy(&to[static_cast<size_t>(y * icon.w)], rdram + ((icon.address + static_cast<uint32_t>(y * f.stride)) & PS2_RAM_MASK),
                        static_cast<size_t>(icon.w));
    }
    bool stillShown(const uint8_t *rdram, const Font &f)
    {
        for (const Icon &icon : f.icons)
            for (int y = 0; icon.found && y < icon.h; ++y)
                if (std::memcmp(&icon.shown[static_cast<size_t>(y * icon.w)],
                                rdram + ((icon.address + static_cast<uint32_t>(y * f.stride)) & PS2_RAM_MASK), static_cast<size_t>(icon.w)) != 0)
                    return false;
        return true;
    }

    // Finds the button icons of a font that was just loaded and keeps their original pixels.
    void learnFont(const uint8_t *rdram, uint32_t database, Font &f)
    {
        f.database = database;
        f.stickers = rd32(rdram, database);
        f.count = rd32(rdram, database + 4u);
        f.image = rd32(rdram, database + 8u);
        f.pixels = 0;
        f.version = 0;
        for (Icon &icon : f.icons)
            icon.found = false;
        Sheet image;
        if (f.count == 0u || f.count > 1024u || !inRam(f.stickers, f.count * 0x20u) || !readImage(rdram, f.image, image))
            return;
        f.pixels = image.pixels;
        f.stride = static_cast<int>(image.w);
        int found = 0;
        for (uint32_t i = 0; i < f.count && found < 4; ++i)
        {
            const uint32_t s = f.stickers + i * 0x20u;
            const char *name = reinterpret_cast<const char *>(rdram + (s & PS2_RAM_MASK));
            for (int k = 0; k < 4; ++k)
            {
                if (std::strncmp(name, kIconNames[k], 3) != 0 || f.icons[k].found)
                    continue;
                const uint32_t w = rd32(rdram, s + 0x10u), h = rd32(rdram, s + 0x14u), u = rd32(rdram, s + 0x18u), v = rd32(rdram, s + 0x1Cu);
                if (w < 8u || h < 8u || w > kMaxIcon || h > kMaxIcon || u > image.w - w || v > image.h - h)
                    continue;
                Icon &icon = f.icons[k];
                icon.found = true;
                icon.w = static_cast<int>(w);
                icon.h = static_cast<int>(h);
                icon.address = image.pixels + v * image.w + u;
                copyOut(rdram, f, icon, icon.original);
                icon.shown = icon.original;
                ++found;
            }
        }
        if (found)
        {
            readPalette(rdram, image.palette, f.palette);
            std::fprintf(stderr, "[glyphs] font sheet %ux%u: %d button icons\n", image.w, image.h, found);
        }
    }

    void drawFont(uint8_t *rdram, Font &f)
    {
        f.version = g_version;
        int clear = -1;
        for (int i = 0; i < 256 && clear < 0; ++i)
            if (f.palette.c[i][3] == 0)
                clear = i;
        for (int k = 0; k < 4; ++k)
        {
            Icon &icon = f.icons[k];
            if (!icon.found)
                continue;
            const Glyph g = glyphFor(kIconActions[k]);
            if (g.shape == Shape::Keep || clear < 0)
                icon.shown = icon.original;
            else
            {
                static std::array<art::Pixel, kMaxIcon * kMaxIcon> drawn;
                art::drawSolid(g, icon.w, icon.h, drawn.data());
                uint32_t lastColour = 0xFFFFFFFFu;
                uint8_t lastIndex = 0;
                for (int i = 0; i < icon.w * icon.h; ++i)
                {
                    const art::Pixel &p = drawn[static_cast<size_t>(i)];
                    if (!p.on)
                    {
                        icon.shown[static_cast<size_t>(i)] = static_cast<uint8_t>(clear);
                        continue;
                    }
                    const uint32_t colour = p.r | (p.g << 8) | (p.b << 16);
                    if (colour != lastColour)
                    {
                        lastColour = colour;
                        lastIndex = static_cast<uint8_t>(std::max(0, art::nearestIndex(f.palette, p.r, p.g, p.b)));
                    }
                    icon.shown[static_cast<size_t>(i)] = lastIndex;
                }
            }
            for (int y = 0; y < icon.h; ++y)
                std::memcpy(rdram + ((icon.address + static_cast<uint32_t>(y * f.stride)) & PS2_RAM_MASK),
                            &icon.shown[static_cast<size_t>(y * icon.w)], static_cast<size_t>(icon.w));
        }
    }

    // Once per frame at most. A sheet whose icons are not what was drawn last has been loaded again, or its memory
    // now holds something else: it is looked at afresh and never written to on old knowledge.
    void updateFonts(uint8_t *rdram)
    {
        if (!g_fontManager || g_fontsCheckedFrame == g_frame)
            return;
        g_fontsCheckedFrame = g_frame;
        const uint32_t count = std::min(rd32(rdram, g_fontManager + 0xCu), 8u);
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t db = rd32(rdram, g_fontManager + 0x3Cu + i * 4u);
            if (!db || !inRam(db, 0x14u))
                continue;
            Font *known = nullptr;
            for (Font &f : g_fonts)
                if (f.database == db)
                    known = &f;
            if (!known)
                known = &g_fonts[g_nextFont++ % std::size(g_fonts)];
            Font &f = *known;
            const uint32_t image = rd32(rdram, db + 8u);
            const bool same = f.database == db && f.stickers == rd32(rdram, db) && f.count == rd32(rdram, db + 4u) && f.image == image &&
                              (!f.pixels || (inRam(image, 0x60u) && f.pixels == rd32(rdram, image + 0x58u)));
            if (!same || !stillShown(rdram, f))
                learnFont(rdram, db, f);
            if (f.version != g_version)
                drawFont(rdram, f);
        }
    }

    // ---------------------------------------------------------------------------------------
    // Icons over enemies: 32x32 textures that live in VRAM for the whole level
    // ---------------------------------------------------------------------------------------
    constexpr int kEnemyActions[4] = {mokctl::kActSquare, mokctl::kActCross, mokctl::kActTriangle, mokctl::kActCircle};
    constexpr char kEnemyLetters[4] = {'S', 'X', 'T', 'O'};
    constexpr uint32_t kEnemySize = 32;

    struct EnemyIcon
    {
        uint32_t texture = 0; // texPS2Image2 *
        uint32_t version = 0; // g_version of what VRAM holds; 0 = the original
        bool original = true; // VRAM holds the original
        std::array<uint8_t, kEnemySize * kEnemySize> pixels{};
        std::array<uint8_t, 1024> palette{};
    };
    EnemyIcon g_enemy[4];

    // "...enemy-x" with nothing but an extension after it.
    int enemyIconIndex(const uint8_t *rdram, uint32_t image)
    {
        char name[0x41];
        std::memcpy(name, rdram + (image & PS2_RAM_MASK), 0x40);
        name[0x40] = 0;
        for (char *c = name; *c; ++c)
            *c = static_cast<char>(std::toupper(static_cast<unsigned char>(*c)));
        const char *p = std::strstr(name, "ENEMY-");
        if (!p || !p[6] || std::isalnum(static_cast<unsigned char>(p[7])))
            return -1;
        for (int k = 0; k < 4; ++k)
            if (p[6] == kEnemyLetters[k])
                return k;
        return -1;
    }

    void putQword(uint8_t *&to, uint64_t lo, uint64_t hi)
    {
        std::memcpy(to, &lo, 8);
        std::memcpy(to + 8, &hi, 8);
        to += 16;
    }
    // The same GIF packet texPS2Image::SendImage makes: an upload of w x h pixels to VRAM.
    void putUpload(uint8_t *&to, uint32_t address, uint32_t bufferWidth, uint32_t psm, uint32_t w, uint32_t h, const uint8_t *data, uint32_t bytes)
    {
        const uint32_t qwords = bytes / 16u;
        putQword(to, 0x1000000000000004ull, 0xEull); // 4 registers by address
        putQword(to, (static_cast<uint64_t>(address) << 32) | (static_cast<uint64_t>(bufferWidth) << 48) | (static_cast<uint64_t>(psm) << 56), 0x50ull);
        putQword(to, 0ull, 0x51ull);
        putQword(to, w | (static_cast<uint64_t>(h) << 32), 0x52ull);
        putQword(to, 0ull, 0x53ull);
        putQword(to, 0x0800000000008000ull | qwords, 0ull); // image data, last tag
        std::memcpy(to, data, bytes);
        to += bytes;
    }

    // The texture is about to be drawn, so its VRAM is certainly its own: bring it up to date.
    void updateEnemyIcon(const uint8_t *rdram, PS2Runtime *runtime, int k)
    {
        EnemyIcon &e = g_enemy[k];
        e.version = g_version;
        const Glyph g = glyphFor(kEnemyActions[k]);
        if (g.shape == Shape::Keep && e.original)
            return;
        const uint32_t t = e.texture;
        const uint32_t tbp = rd16(rdram, t + 0x1Au), cbp = rd16(rdram, t + 0x1Cu);
        if (rd32(rdram, t + 0x10u) != 0x13u || rd16(rdram, t + 0x16u) != kEnemySize || rd16(rdram, t + 0x18u) != kEnemySize || tbp == 0u ||
            tbp >= 0x4000u || cbp == 0u || cbp >= 0x4000u)
            return;

        static std::array<uint8_t, kEnemySize * kEnemySize> pixels;
        static std::array<uint8_t, 1024> palette;
        const uint8_t *sendPixels = e.pixels.data(), *sendPalette = e.palette.data();
        if (g.shape != Shape::Keep)
        {
            // Index = brightness; what is nearly black is see-through, as LoadSpriteTexture makes the originals.
            art::drawOutline(g, kEnemySize, kEnemySize, pixels.data());
            for (int i = 0; i < 256; ++i)
            {
                uint8_t *c = &palette[static_cast<size_t>(csm1(i) * 4)];
                const float f = static_cast<float>(i) / 255.0f;
                c[0] = static_cast<uint8_t>(g.colour.r * f);
                c[1] = static_cast<uint8_t>(g.colour.g * f);
                c[2] = static_cast<uint8_t>(g.colour.b * f);
                c[3] = i < 8 ? 0x00 : 0x80;
            }
            sendPixels = pixels.data();
            sendPalette = palette.data();
        }
        alignas(16) static uint8_t packet[12 * 16 + kEnemySize * kEnemySize + 1024];
        uint8_t *to = packet;
        putUpload(to, tbp, kEnemySize >> 6, 0x13u, kEnemySize, kEnemySize, sendPixels, kEnemySize * kEnemySize);
        putUpload(to, cbp, 1u, 0x00u, 16u, 16u, sendPalette, 1024u);
        // Everything the game has sent so far comes first.
        ps2mtvu::sync("glyphs");
        runtime->memory().processGIFPacket(packet, static_cast<uint32_t>(to - packet));
        e.original = g.shape == Shape::Keep;
    }

    // ---------------------------------------------------------------------------------------
    // Button names in texts
    // ---------------------------------------------------------------------------------------
    // Name of what an action is bound to, in the menu font's characters; null = leave the text alone.
    const char *boundName(int action, char (&buffer)[16])
    {
        if (g_map.set == Set::Keyboard)
        {
            static const char *const kMouse[] = {nullptr, "LEFT MOUSE", "RIGHT MOUSE", "MIDDLE MOUSE", "MOUSE 4", "MOUSE 5"};
            if (const int button = g_map.mouseButton[action])
                return kMouse[button];
            // pc_settings.ini names, with spaces: LEFT_SHIFT -> LEFT SHIFT, KP_0 -> NUM 0.
            const char *n = g_map.key[action] ? mokctl::keyIniName(g_map.key[action]) : nullptr;
            if (!n)
                return nullptr;
            const bool numpad = std::strncmp(n, "KP_", 3) == 0;
            std::snprintf(buffer, sizeof(buffer), "%s%s", numpad ? "NUM " : "", numpad ? n + 3 : n);
            for (char *c = buffer; *c; ++c)
                if (*c == '_')
                    *c = ' ';
            return buffer;
        }
        struct Names
        {
            const char *xbox;
            const char *sony;
        };
        static const Names kNames[mokpad::kBitCount] = {
            {nullptr, nullptr}, {"A", "X"}, {"B", "CIRCLE"}, {"X", "SQUARE"}, {"Y", "TRIANGLE"}, {"LB", "L1"}, {"RB", "R1"}, {"LT", "L2"},
            {"RT", "R2"}, {"VIEW", "SELECT"}, {"MENU", "START"}, {"GUIDE", "PS"}, {"LS", "L3"}, {"RS", "R3"}, {"D-PAD UP", "D-PAD UP"},
            {"D-PAD DOWN", "D-PAD DOWN"}, {"D-PAD LEFT", "D-PAD LEFT"}, {"D-PAD RIGHT", "D-PAD RIGHT"},
        };
        const int pad = g_map.pad[action];
        if (pad <= 0 || pad >= mokpad::kBitCount)
            return nullptr;
        return g_map.set == Set::Xbox ? kNames[pad].xbox : kNames[pad].sony;
    }

    constexpr size_t kMaxText = 96;

    // "R1 BUTTON" -> "RB BUTTON" / "E KEY", within a line of text. Returns false when nothing changes.
    bool renameButtons(const char *in, char (&out)[kMaxText])
    {
        struct Word
        {
            const char *text;
            int action;
            bool alone; // also without BUTTON after it
        };
        static const Word kWords[] = {
            {"L1", mokctl::kActL1, true}, {"R1", mokctl::kActR1, true}, {"L2", mokctl::kActL2, true}, {"R2", mokctl::kActR2, true},
            {"L3", mokctl::kActL3, true}, {"R3", mokctl::kActR3, true}, {"TRIANGLE", mokctl::kActTriangle, false},
            {"SQUARE", mokctl::kActSquare, false}, {"CIRCLE", mokctl::kActCircle, false}, {"CROSS", mokctl::kActCross, false},
            {"X", mokctl::kActCross, false}, {"START", mokctl::kActStart, false}, {"SELECT", mokctl::kActSelect, false},
        };
        const auto wordChar = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '~' || c == '_'; };
        size_t n = 0, cost = 0;
        bool changed = false;
        for (const char *p = in; *p;)
        {
            const Word *hit = nullptr;
            size_t length = 0;
            bool button = false;
            if (p == in || !wordChar(p[-1]))
                for (const Word &w : kWords)
                {
                    const size_t l = std::strlen(w.text);
                    if (std::strncmp(p, w.text, l) != 0 || (wordChar(p[l]) && p[l] != '~'))
                        continue;
                    button = std::strncmp(p + l, " BUTTON", 7) == 0 && !wordChar(p[l + 7]);
                    // START right after PRESS is the button, also without BUTTON after it. Any other START is just the word.
                    const bool pressed = w.action == mokctl::kActStart && p - in >= 6 && std::strncmp(p - 6, "PRESS ", 6) == 0;
                    if (button || w.alone || pressed)
                    {
                        hit = &w;
                        length = l;
                    }
                    break;
                }
            char buffer[16];
            const char *name = hit ? boundName(hit->action, buffer) : nullptr;
            if (name)
            {
                const bool key = g_map.set == Set::Keyboard && button && !g_map.mouseButton[hit->action]; // a mouse has BUTTONs
                const int wrote = std::snprintf(out + n, kMaxText - n, "%s%s", name, key ? " KEY" : "");
                if (wrote < 0 || static_cast<size_t>(wrote) >= kMaxText - n)
                    return false;
                changed = changed || key || std::strlen(name) != length || std::strncmp(name, p, length) != 0;
                n += static_cast<size_t>(wrote);
                cost += static_cast<size_t>(wrote) * 3u;
                p += length + (key ? 7u : 0u);
                continue;
            }
            if (n + 1 >= kMaxText)
                return false;
            out[n++] = *p++;
            cost += 3u;
        }
        out[n] = 0;
        // ParseString spells every character as ~c~ in a buffer of 256.
        return changed && cost < 250u;
    }

    // One hint of the game says to point the right stick at the enemies. With the modern camera that stick turns the
    // camera, and targets only while L1 is held: the two lines saying it are replaced while the option is on. Only this
    // hint has these lines (some level scripts show it without its title). They are found by their hashes, so that this
    // file holds no text of the game. renameButtons() turns L1 into the button or key in use.
    const char *modernCameraText(const char *text)
    {
        static constexpr mokglyph::HintLine kLines[] = {
            {0x4c5649534e362a23ull, "HOLD L1 AND SWEEP THE RIGHT STICK TOWARD THE", "HOLD L1 AND SWEEP THE MOUSE TOWARD THE"},
            {0x646458d48dd5c11eull, "ENEMIES TO SELECT TARGETS AND ASSIGN ATTACK", "ENEMIES TO SELECT TARGETS AND ASSIGN ATTACK"},
        };
        return mokcam::enabled() ? mokglyph::replaceHint(text, kLines, 2, g_map.set == Set::Keyboard) : nullptr;
    }

    // ---------------------------------------------------------------------------------------
    // Hooks
    // ---------------------------------------------------------------------------------------
    PS2Runtime::RecompiledFunction g_parseOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_initTempOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_textureOriginal = nullptr;
    PS2Runtime::RecompiledFunction g_drawSpriteOriginal = nullptr;

    void glyphParseString(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t manager = GPR_U32(ctx, 4), text = GPR_U32(ctx, 5), sp = GPR_U32(ctx, 29);
        if (inRam(manager, 0x90u))
        {
            if (manager != g_fontManager)
            {
                g_fontManager = manager;
                g_fontsCheckedFrame = 0;
            }
            takeMap();
            updateFonts(rdram);
        }
        // Not our own pages: there L1, SQUARE and so on are the names of the PS2's buttons.
        if (!g_settingsOpen && inRam(text, kMaxText) && inRam(sp - 0x1000u, 0x1000u))
        {
            char in[kMaxText], out[kMaxText];
            std::memcpy(in, rdram + (text & PS2_RAM_MASK), kMaxText);
            const void *end = std::memchr(in, 0, kMaxText);
            const size_t length = end ? static_cast<size_t>(static_cast<const char *>(end) - in) : 0u;
            const char *const modern = length > 2u ? modernCameraText(in) : nullptr;
            bool changed = length > 2u && !std::strstr(in, "PRESS POINT") && renameButtons(modern ? modern : in, out);
            if (modern && !changed)
            {
                std::snprintf(out, sizeof(out), "%s", modern);
                changed = true;
            }
            if (changed)
            {
                // Below ParseString's own frame (0x1F0 bytes). It copies the text before it calls anything.
                const uint32_t scratch = (sp - 0x1F0u - 0x200u) & ~15u;
                std::memcpy(rdram + (scratch & PS2_RAM_MASK), out, std::strlen(out) + 1u);
                SET_GPR_U32(ctx, 5, scratch);
            }
        }
        g_parseOriginal(rdram, ctx, runtime);
    }

    // A font was loaded and its palette goes to VRAM now, for good: give the palette the colours the icons need.
    void glyphInitTempImage(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t database = GPR_U32(ctx, 5);
        for (Font &f : g_fonts)
            if (f.database == database)
                f.database = 0; // a fresh sheet at the address of an old one
        g_fontsCheckedFrame = 0;
        if (inRam(database, 0x14u) && rd32(rdram, database + 0xCu) == 0u)
        {
            static Font probe;
            learnFont(rdram, database, probe);
            Sheet image;
            if ((probe.icons[0].found || probe.icons[1].found) && readImage(rdram, probe.image, image))
            {
                const int added = art::addGlyphColours(rdram + (image.pixels & PS2_RAM_MASK), image.w * image.h, probe.palette);
                uint8_t *p = rdram + (image.palette & PS2_RAM_MASK);
                for (int i = 0; i < 256; ++i)
                    std::memcpy(p + csm1(i) * 4, probe.palette.c[i], 4);
                std::fprintf(stderr, "[glyphs] font palette: %d icon colours added\n", added);
            }
        }
        g_initTempOriginal(rdram, ctx, runtime);
    }

    void glyphTexture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t texture = GPR_U32(ctx, 4), source = GPR_U32(ctx, 5);
        for (EnemyIcon &e : g_enemy)
            if (e.texture == texture)
                e.texture = 0; // the object's memory is used for another texture
        Sheet image;
        if (inRam(texture, 0x28u) && readImage(rdram, source, image) && image.w == kEnemySize && image.h == kEnemySize)
            if (const int k = enemyIconIndex(rdram, source); k >= 0)
            {
                EnemyIcon &e = g_enemy[k];
                e.texture = texture;
                e.version = 0;
                e.original = true;
                std::memcpy(e.pixels.data(), rdram + (image.pixels & PS2_RAM_MASK), e.pixels.size());
                std::memcpy(e.palette.data(), rdram + (image.palette & PS2_RAM_MASK), e.palette.size());
                std::fprintf(stderr, "[glyphs] enemy icon %c loaded\n", kEnemyLetters[k]);
            }
        g_textureOriginal(rdram, ctx, runtime);
    }

    void glyphDrawSprite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // Particles come through here too: nothing but four comparisons unless an icon is out of date.
        for (int k = 0; k < 4; ++k)
        {
            const EnemyIcon &e = g_enemy[k];
            if (!e.texture || e.version == g_version)
                continue;
            const uint32_t manager = GPR_U32(ctx, 4), index = GPR_U32(ctx, 5);
            if (index == 0u || index > 1024u || !inRam(manager, 0x20u) || index > rd16(rdram, manager + 0x1Eu))
                break;
            const uint32_t textures = rd32(rdram, manager + 0x14u);
            if (inRam(textures, index * 4u) && rd32(rdram, textures + (index - 1u) * 4u) == e.texture)
            {
                updateEnemyIcon(rdram, runtime, k);
                break;
            }
        }
        g_drawSpriteOriginal(rdram, ctx, runtime);
    }

    // The marker over a target has the colour of the button that attacks it. The game's own colours are the PlayStation's.
    PS2Runtime::RecompiledFunction g_addModelOriginal = nullptr;
    void glyphAddModel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr int kLockActions[3] = {mokctl::kActCross, mokctl::kActSquare, mokctl::kActCircle};
        const uint32_t lock = GPR_U32(ctx, 17), light = GPR_U32(ctx, 8);
        if (GPR_U32(ctx, 31) == 0x16E200u && lock < 3u && g_map.set != Set::Keyboard && inRam(light, 0x40u))
        {
            const Glyph g = glyphFor(kLockActions[lock]);
            if (g.shape != Shape::Keep && g.shape != Shape::Blank)
            {
                // As bright as the original ones.
                const float scale = 0.82f / std::max({g.colour.r, g.colour.g, g.colour.b, 1.0f});
                const float colour[3] = {g.colour.r * scale, g.colour.g * scale, g.colour.b * scale};
                std::memcpy(rdram + ((light + 0x30u) & PS2_RAM_MASK), colour, sizeof(colour));
                static uint32_t s_told[3] = {};
                if (s_told[lock] != g_version)
                {
                    s_told[lock] = g_version;
                    std::fprintf(stderr, "[glyphs] target marker %u: colour %.2f %.2f %.2f\n", lock, colour[0], colour[1], colour[2]);
                }
            }
        }
        g_addModelOriginal(rdram, ctx, runtime);
    }

    bool hook(PS2Runtime *rt, uint32_t address, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &original)
    {
        if (!rt->hasFunction(address))
            return false;
        const PS2Runtime::RecompiledFunction current = rt->lookupFunction(address);
        if (current == fn)
            return original != nullptr; // already installed (the port restarted the game)
        original = current;
        return original && rt->registerFunction(address, fn);
    }
} // namespace

void publish(const ButtonMap &map)
{
    std::lock_guard<std::mutex> lock(g_sharedMutex);
    if (g_sharedGeneration.load(std::memory_order_relaxed) != 0u && g_shared == map)
        return;
    g_shared = map;
    g_sharedGeneration.fetch_add(1u, std::memory_order_release);
}

bool settingsOpen()
{
    return g_settingsOpen;
}

void install(PS2Runtime *runtime)
{
    if (const char *v = std::getenv("PS2X_GLYPHS"); v && v[0] == '0')
        return;
    // A map with nothing bound would draw empty buttons: until the pad is read, everything is as on the PS2.
    for (int a : kIconActions)
        g_map.pad[a] = static_cast<uint8_t>(defaultPad(a));
    // The game may have been restarted: nothing known about its memory holds any more.
    g_fontManager = 0;
    for (Font &f : g_fonts)
        f.database = 0;
    for (EnemyIcon &e : g_enemy)
        e.texture = 0;
    const bool text = hook(runtime, 0x316DF0u, &glyphParseString, g_parseOriginal);
    const bool palette = hook(runtime, 0x317730u, &glyphInitTempImage, g_initTempOriginal);
    const bool texture = hook(runtime, 0x33E0D8u, &glyphTexture, g_textureOriginal);
    const bool sprite = hook(runtime, 0x307E78u, &glyphDrawSprite, g_drawSpriteOriginal);
    const bool marker = hook(runtime, 0x1816C0u, &glyphAddModel, g_addModelOriginal);
    std::fprintf(stderr, "[glyphs] hooks: text=%d palette=%d texture=%d sprite=%d marker=%d\n", text, palette, texture, sprite, marker);
}

void endFrame(uint8_t *rdram, bool settingsOpen)
{
    if (!g_parseOriginal)
        return;
    ++g_frame;
    if (settingsOpen != g_settingsOpen)
    {
        g_settingsOpen = settingsOpen;
        if (g_map.mouse)
            ++g_version;
    }
    takeMap();
    updateFonts(rdram);
}
} // namespace mokglyph
