#pragma once

// QUIT TO DESKTOP: the entry in the game's title and pause menus and its YES / NO question.
//
// mok_pc_settings.cpp adds the entry and the script below to the game's own menu scripts and runs the question
// through it. YES only asks for the end: the window loop (PS2Runtime::run) closes the game the way the window's
// close button does, once no memory card write is running (quitNow).

#include <atomic>
#include <cstdint>
#include <sstream>
#include <string>

namespace mokquit
{
    // Where the question stands, in the game's text coordinates (640 x 448, origin in the middle).
    struct Layout
    {
        int titleX, titleY;
        int yesX, noX, answerY;
    };
    inline Layout layout(bool pause)
    {
        // Pause: YES and NO where the game's own questions have them. Title: under the logo.
        return pause ? Layout{-109, -60, -40, 25, 50} : Layout{-106, 64, -52, 25, 112};
    }

    // Buttons, in the bit order of "Print PcKey<bit>" (mok_pc_settings.cpp).
    enum : uint32_t
    {
        kKeyLeft = 4,
        kKeyRight = 8,
        kKeyConfirm = 16,
        kKeyBack = 32,
        kKeysUsed = kKeyLeft | kKeyRight | kKeyConfirm | kKeyBack
    };

    enum class Answer
    {
        None,
        No,
        Yes
    };

    struct Input
    {
        uint32_t keys = 0; // buttons down now
        float mouseX = 0.0f, mouseY = 0.0f;
        uint32_t moves = 0, clicksLeft = 0, clicksRight = 0; // counters that only go up
    };

    struct Result
    {
        Answer answer = Answer::None;
        int sound = 0; // the game's menu sounds: 469 move, 470 select, 471 back
        bool redraw = false;
    };

    class Question
    {
    public:
        void open(bool pause)
        {
            *this = Question();
            m_pause = pause;
        }
        bool yesSelected() const { return m_yes; }

        // Once per menu step. An answer is given once; after it nothing happens until the next open().
        Result step(const Input &in)
        {
            Result r;
            if (m_answered)
                return r;
            const Input last = m_last;
            m_last = in;
            if (m_first) // what is still held from the press that opened the question does not count
            {
                m_first = false;
                m_last.keys |= kKeyConfirm;
                return r;
            }
            uint32_t pressed = in.keys & ~last.keys & kKeysUsed;
            const int over = answerAt(in.mouseX, in.mouseY);
            if (over >= 0 && in.moves != last.moves)
                select(over == 1, r, false);
            if (over >= 0 && in.clicksLeft != last.clicksLeft)
            {
                select(over == 1, r, false);
                pressed |= kKeyConfirm;
            }
            if (in.clicksRight != last.clicksRight)
                pressed |= kKeyBack;

            if (pressed & kKeyBack) // before confirm: with both pressed the game stays open
                answer(Answer::No, 471, r);
            else if (pressed & kKeyConfirm)
                answer(m_yes ? Answer::Yes : Answer::No, m_yes ? 470 : 471, r);
            else if ((pressed & (kKeyLeft | kKeyRight)) == kKeyLeft)
                select(true, r, true);
            else if ((pressed & (kKeyLeft | kKeyRight)) == kKeyRight)
                select(false, r, true);
            return r;
        }

    private:
        // 1 YES, 0 NO, -1 neither.
        int answerAt(float x, float y) const
        {
            const Layout l = layout(m_pause);
            if (y < l.answerY - 8.0f || y > l.answerY + 26.0f)
                return -1;
            if (x >= l.yesX - 10.0f && x <= l.yesX + 52.0f)
                return 1;
            return x >= l.noX - 10.0f && x <= l.noX + 42.0f ? 0 : -1;
        }
        void select(bool yes, Result &r, bool sound)
        {
            if (yes == m_yes)
                return;
            m_yes = yes;
            r.redraw = true;
            if (sound)
                r.sound = 469;
        }
        void answer(Answer a, int sound, Result &r)
        {
            m_answered = true;
            r.answer = a;
            r.sound = sound;
        }

        bool m_pause = false;
        bool m_yes = false;
        bool m_first = true;
        bool m_answered = false;
        Input m_last;
    };

    // YES asks once; the window loop closes once, and never while a memory card write is running.
    class Request
    {
    public:
        bool ask() { return !m_asked.exchange(true); } // true: the first time
        bool asked() const { return m_asked.load(); }
        bool closeNow(bool cardBusy) const { return m_asked.load() && !cardBusy; }

    private:
        std::atomic<bool> m_asked{false};
    };

    // Is a save being written? A save is several commands with pauses between them, so it counts as running while a
    // file is open for writing and for a moment after the last change. A file the game leaves open without touching
    // it does not hold up the end for ever: every write is already on the disk (sceMcWrite flushes).
    class CardWatch
    {
    public:
        static constexpr int64_t kQuietMs = 1000;
        static constexpr int64_t kForgottenMs = 10000;
        void changed(int64_t nowMs)
        {
            m_any = true;
            m_lastMs = nowMs;
        }
        bool busy(int64_t nowMs, bool openForWriting) const
        {
            return m_any && nowMs - m_lastMs < (openForWriting ? kForgottenMs : kQuietMs);
        }

    private:
        bool m_any = false;
        int64_t m_lastMs = 0;
    };

    // The question in the game's script language, for Gosub PcQuitAsk. Comes back after NO; after YES it waits for
    // the window loop to end the game. It needs 6 script variables and up to 9 texts, far fewer than PC SETTINGS.
    inline std::string script(bool pause)
    {
        const Layout l = layout(pause);
        std::ostringstream s;
        const auto L = [&s](const std::string &line) { s << line << "\n"; };
        const auto text = [&](const std::string &name, int x, int y, const std::string &words, const char *scale) {
            L("Text " + name + "," + std::to_string(x) + "," + std::to_string(y) + "," + words);
            if (scale)
                L("TextSetScale " + name + "," + scale);
        };
        const auto colour = [&](const std::string &name, const std::string &rgba) {
            L("TextFXRGBA " + name + "," + rgba);
            L("TextFXFadeInRGBA " + name + ",0.01," + rgba);
        };
        // The colours of the PC SETTINGS pages: ink on the pause scroll, light on the dark title screen.
        const std::string plain = pause ? "52,38,38,128" : "255,255,255,22";
        const std::string chosen = pause ? "150,24,24,128" : "255,255,255,64";
        const std::string heading = pause ? plain : "255,255,255,48";
        const char *const texts[] = {"PcQTitle", "PcQWarn0", "PcQWarn1", "PcQYes", "PcQNo", "PcQP0", "PcQP1", "PcQP2", "PcQP3"};
        const char *const variables[] = {"pc_snd", "pc_act", "pc_dirty", "pc_sel", "pc_k", "pc_ctx"};
        const auto drawn = [&](const std::string &name) { return pause || name.compare(0, 7, "PcQWarn") != 0; };

        L("");
        L(":PcQuitAsk");
        for (const char *v : {"pc_snd", "pc_act", "pc_dirty", "pc_sel", "pc_k"})
            L(std::string("Set ") + v + ",0");
        L("Print PcQuitOpen");
        // The title list has the game's other font, whose question mark the game itself never uses.
        text("PcQTitle", l.titleX, l.titleY, pause ? "QUIT TO DESKTOP?" : "QUIT TO DESKTOP", nullptr);
        colour("PcQTitle", heading);
        if (pause)
        {
            text("PcQWarn0", -88, -22, "UNSAVED PROGRESS", "0.75");
            colour("PcQWarn0", heading);
            text("PcQWarn1", -65, -2, "WILL BE LOST", "0.75");
            colour("PcQWarn1", heading);
        }
        text("PcQYes", l.yesX, l.answerY, "YES", nullptr);
        text("PcQNo", l.noX, l.answerY, "NO", nullptr);
        // Button icons and their places as in the game's own menus; mok_glyphs.cpp draws the controller's icons.
        text("PcQP0", -125, 161, "~TR~", nullptr);
        text("PcQP1", -100, 165, "BACK", nullptr);
        text("PcQP2", 35, 161, "~EX~", nullptr);
        text("PcQP3", 60, 165, "SELECT", nullptr);
        L("Gosub PcQuitMark");
        L(":PcQuitLoop");
        L("Wait 0.01");
        const char *const pads[] = {"PadLleft", "PadLright", "PadX", "PadTriangle"};
        for (int i = 0; i < 4; ++i)
        {
            L(std::string("GetPad pc_k,") + pads[i] + ",0");
            L("Print PcKey" + std::to_string(i + 2));
        }
        L("Print PcQuitInput");
        for (const char *n : {"469", "470", "471"})
        {
            L(std::string("ifneq pc_snd,") + n + ",PcQuitSnd" + n);
            L(std::string("Sound ") + n);
            L(std::string(":PcQuitSnd") + n);
        }
        L("ifeq pc_dirty,0,PcQuitSame");
        L("Gosub PcQuitMark");
        L(":PcQuitSame");
        L("ifeq pc_act,0,PcQuitLoop");
        L("ifeq pc_act,1,PcQuitClose");
        L(":PcQuitWait");
        L("Wait 0.1");
        L("Goto PcQuitWait");
        L(":PcQuitClose");
        for (const char *t : texts)
            if (drawn(t))
                L(std::string("TextFadeOut ") + t + ",0.2");
        L("Wait 0.2");
        for (const char *t : texts)
            if (drawn(t))
                L(std::string("Delete ") + t);
        for (const char *v : variables)
            L(std::string("Delete ") + v);
        L("End");
        L("");
        L(":PcQuitMark");
        L("ifeq pc_sel,1,PcQuitMarkYes");
        colour("PcQYes", plain);
        colour("PcQNo", chosen);
        L("End");
        L(":PcQuitMarkYes");
        colour("PcQYes", chosen);
        colour("PcQNo", plain);
        L("End");
        L("");
        return s.str();
    }
}

namespace mokpc
{
    // Implemented in mok_pc_settings.cpp. The window loop asks quitNow() next to WindowShouldClose().
    void requestQuit();
    bool quitNow();
}
