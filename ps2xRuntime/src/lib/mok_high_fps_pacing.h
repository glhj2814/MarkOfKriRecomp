#pragma once
// When extra pictures are due (mok_high_fps.cpp). No dependencies and no clock of its own: times are seconds, passed in.
//
// With vsync a picture appears at a refresh of the display, whenever it was presented. So the extra pictures of a vblank
// are planned on refreshes, and where each one stands between two real pictures is worked out from the refresh that
// shows it. That keeps motion even on displays that 60 does not divide. audits/high_fps/VULKAN.md, section 4.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace mokhfps
{
    // The display's refreshes: one at `at`, and every `period` before and after it.
    struct Refresh
    {
        bool valid = false;
        double period = 0.0, at = 0.0;
    };

    // Period and phase from the times at which a waiting thread woke up (late by a varying little, sometimes a lot).
    class RefreshFit
    {
    public:
        const Refresh &get() const { return m_fit; }
        void reset() { *this = RefreshFit{}; }
        void add(double t)
        {
            if (!m_fit.valid)
            {
                m_times.push_back(t);
                if (m_times.size() >= kWarmup)
                {
                    fit();
                    m_times.clear();
                }
                return;
            }
            const double n = std::round((t - m_fit.at) / m_fit.period);
            if (n < 1.0)
                return;
            const double off = t - (m_fit.at + n * m_fit.period);
            if (std::fabs(off) > 0.2 * m_fit.period || n > 1000.0)
            {
                if (++m_bad > 48u) // another mode, or variable refresh: start over
                    reset();
                return;
            }
            m_bad -= m_bad > 0u ? 1u : 0u;
            m_fit.at += n * m_fit.period + 0.04 * off;
            m_fit.period += 0.0004 * off / n;
        }

    private:
        static constexpr size_t kWarmup = 96u;
        void fit()
        {
            std::vector<double> gaps;
            for (size_t i = 1; i < m_times.size(); ++i)
                gaps.push_back(m_times[i] - m_times[i - 1u]);
            std::nth_element(gaps.begin(), gaps.begin() + gaps.size() / 2u, gaps.end());
            const double guess = gaps[gaps.size() / 2u];
            if (!(guess > 0.0015 && guess < 0.05))
                return;
            // Straight line through (refresh number, time).
            double k = 0.0, sk = 0.0, st = 0.0, skk = 0.0, skt = 0.0;
            size_t good = 0;
            const double t0 = m_times[0];
            for (size_t i = 0; i < m_times.size(); ++i)
            {
                if (i > 0u)
                {
                    const double steps = (m_times[i] - m_times[i - 1u]) / guess;
                    good += std::fabs(steps - std::round(steps)) < 0.15 && steps > 0.5 ? 1u : 0u;
                    k += std::round(steps);
                }
                const double t = m_times[i] - t0;
                sk += k;
                st += t;
                skk += k * k;
                skt += k * t;
            }
            const double n = static_cast<double>(m_times.size()), d = n * skk - sk * sk;
            if (good * 10u < gaps.size() * 8u || d <= 0.0)
                return;
            m_fit.period = (n * skt - sk * st) / d;
            m_fit.at = t0 + (st - m_fit.period * sk) / n + k * m_fit.period;
            m_fit.valid = std::fabs(m_fit.period - guess) < 0.05 * guess;
        }
        std::vector<double> m_times;
        Refresh m_fit;
        uint32_t m_bad = 0;
    };

    // Refreshes per vblank: 4 at 240 Hz, 12/5 at 144, 61/15 at 244. Within 0.15% the vblanks follow the display (59.94 for
    // 60); beyond that the number stays as measured, and real pictures almost never fall on a refresh.
    inline double refreshesPerVblank(double period, double vblank)
    {
        const double q = vblank / period;
        for (int d = 1; d <= 15; ++d)
        {
            const double n = std::round(q * d) / d;
            if (n > 0.0 && std::fabs(n - q) <= 0.0015 * q)
                return n;
        }
        return q;
    }

    // Where the vblanks lie among the refreshes. The GS thread plans with it and the window thread shows by it.
    struct Grid
    {
        bool valid = false;
        double perVblank = 0.0; // refreshes
        uint64_t origin = 0;    // a vblank that falls on a refresh
        double position(uint64_t tick) const { return static_cast<double>(static_cast<int64_t>(tick - origin)) * perVblank; }
    };

    // The extra pictures of vblank interval `tick` as fractions of it, for `hz` pictures a second. first: whether the real
    // picture at the start of the interval is one of the pictures shown.
    inline std::vector<double> phasesOnGrid(const Grid &g, uint64_t tick, int hz, bool &first)
    {
        constexpr double kNear = 0.03; // of a refresh
        std::vector<double> out;
        first = false;
        const double from = g.position(tick), to = from + g.perVblank, q = g.perVblank, m = hz / 60.0;
        const auto take = [&](double k) {
            if (k < from - kNear || k >= to - kNear)
                return;
            if (k <= from + kNear)
                first = true;
            else
                out.push_back((k - from) / q);
        };
        if (m >= q * 0.97) // every refresh
            for (double k = std::ceil(from - kNear); k < to - kNear; k += 1.0)
                take(k);
        else // the first refresh at or after each multiple of 1/hz
            for (double j = std::floor(from / q * m) - 1.0; j * q / m < to; j += 1.0)
                take(std::ceil(j * q / m - kNear));
        return out;
    }

    // Without a grid: 1/hz apart. Counting over the whole run keeps rates such as 144 even.
    inline std::vector<double> phasesByClock(uint64_t tick, int hz, bool &first)
    {
        std::vector<double> out;
        first = false;
        const uint64_t rate = static_cast<uint64_t>(hz);
        for (uint64_t j = (tick * rate + 59u) / 60u; j * 60u < (tick + 1u) * rate; ++j)
        {
            const uint64_t at = j * 60u - tick * rate;
            if (at == 0u)
                first = true;
            else
                out.push_back(static_cast<double>(at) / hz);
        }
        return out;
    }

    // The time nearest to t at which interval `tick` can start so that its pictures, presented `ahead` before their
    // refreshes, meet them.
    inline double alignToGrid(const Grid &g, const Refresh &r, uint64_t tick, double t, double ahead)
    {
        const double x = (t + ahead - r.at) / r.period - g.position(tick);
        return t - (x - std::round(x)) * r.period;
    }
    // Early enough for the window's own drawing, late enough to miss the refresh before.
    inline double presentAhead(const Refresh &r) { return std::clamp(r.period * 0.5, 0.0015, 0.004); }
}
