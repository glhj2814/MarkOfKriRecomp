#pragma once

// Modern camera, the part without any guest memory: the orbit rig and the L1 (LB) button logic.
// mok_modern_camera.cpp feeds it from the game; the design is in audits/modern_camera/DESIGN.md.
//
// Units are the game's (Rau is about 2.5 high, the original camera stands about 6.4 behind him). Angles are radians.
// The game's angles grow to the left: angle = atan2(x, z), and "stick left" is look direction + 90 degrees.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mokcam
{
    constexpr float kPi = 3.14159265f;
    constexpr float rad(float deg) { return deg * (kPi / 180.0f); }

    struct V3
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };
    inline V3 operator+(const V3 &a, const V3 &b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
    inline V3 operator-(const V3 &a, const V3 &b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
    inline V3 operator*(const V3 &a, float s) { return {a.x * s, a.y * s, a.z * s}; }
    inline float length(const V3 &a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
    inline bool finite(const V3 &a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }

    // -pi .. pi
    inline float wrap(float a) { return std::remainder(a, 2.0f * kPi); }
    // Share of the way covered in dt by an exponential approach: the same path at every frame rate.
    inline float approach(float dt, float tau) { return tau <= 0.0f ? 1.0f : 1.0f - std::exp(-dt / tau); }

    // ------------------------------------------------------------------------------------------
    // L1 and the right stick: who gets them.
    // ------------------------------------------------------------------------------------------
    enum class Scene : uint8_t
    {
        Original, // menus, cutscenes, bow aiming, scouting: nothing is changed
        Orbit,    // normal play and combat: the camera has the right stick
        Busy,     // a combo or grab camera for a moment in between: nobody has the stick, so it cannot target by accident
        Fixed,    // wall and roof stealth, where the game holds the camera: the stick targets, L1 as in Orbit
        Look      // Rau's own first-person look
    };
    enum class L1Role : uint8_t // what the game's controller layout puts on L1
    {
        Look,
        Bird,
        Other // block, inventory: needed at once, so it is never held back
    };

    struct GateIn
    {
        bool l1 = false;      // the button itself
        float stick = 0.0f;   // right stick tilt, 0..1
        bool mouse = false;   // the mouse was moved far enough for a sweep while L1 is held
        bool flick = false;   // and so far at once that it cannot be meant as aiming
        bool face = false;    // cross, circle, square or triangle is down
        Scene scene = Scene::Original;
        L1Role role = L1Role::Look;
        bool bow = false;     // the bow is in hand, so holding L1 means aiming
        bool locked = false;  // enemies are targeted
        double now = 0.0;     // seconds
        uint32_t frame = 0;   // camera updates so far
    };
    struct GateOut
    {
        bool l1 = false;          // what the game sees
        bool stickToGame = true;
        bool stickToCamera = false;
        bool sweeping = false;    // L1 is held for targeting: the camera keeps its direction
        bool mouseToGame = false; // the mouse is the targeting stick (never while L1 aims the bow or looks)
    };

    class PadGate
    {
    public:
        static constexpr float kSweepTilt = 0.3f;
        static bool modern(Scene s) { return s == Scene::Orbit || s == Scene::Busy || s == Scene::Fixed; }
        static constexpr double kTapTime = 0.35;    // a longer hold without a sweep does nothing
        static constexpr double kBowWait = 0.15;    // with the bow, how long a sweep may take to start
        static constexpr double kLookTimeout = 0.6; // the game did not go into its look mode

        void reset() { *this = PadGate{}; }

        GateOut step(const GateIn &in)
        {
            const bool edge = in.l1 && !m_prev;
            m_prev = in.l1;
            switch (m_state)
            {
            case State::Idle:
                if (edge)
                {
                    m_since = in.now;
                    m_swept = in.stick > kSweepTilt;
                    if (!modern(in.scene) || in.role == L1Role::Other)
                        m_state = State::Pass;
                    else if (in.role == L1Role::Look && in.bow && !in.locked && !m_swept)
                        m_state = State::BowWait;
                    else
                        m_state = State::Capture;
                }
                break;
            case State::Pass:
            case State::Drain:
                if (!in.l1)
                    m_state = State::Idle;
                break;
            case State::BowWait:
                if (!in.l1)
                    m_state = State::Idle;
                else if (in.stick > kSweepTilt || in.flick)
                {
                    m_swept = true;
                    m_state = State::Capture;
                }
                else if (in.now - m_since >= kBowWait)
                    m_state = State::Pass;
                break;
            case State::Capture:
                m_swept = m_swept || in.stick > kSweepTilt || in.mouse;
                if (!in.l1)
                {
                    const bool tap = !m_swept && in.now - m_since < kTapTime && modern(in.scene);
                    m_state = State::Idle;
                    m_since = in.now;
                    m_frame = in.frame;
                    m_seenLook = false;
                    if (tap && in.role == L1Role::Bird)
                        m_state = State::Pulse;
                    else if (tap && in.role == L1Role::Look && !in.locked)
                        m_state = State::LookOn;
                }
                break;
            case State::Pulse: // long enough for the game to read it at any frame rate
                if (in.frame - m_frame >= 3u || in.now - m_since > 0.5)
                    m_state = in.l1 ? State::Drain : State::Idle;
                break;
            case State::LookOn:
                m_seenLook = m_seenLook || in.scene == Scene::Look;
                if (edge)
                    m_state = State::Drain;
                else if (in.face || (m_seenLook ? in.scene != Scene::Look : in.now - m_since > kLookTimeout))
                    m_state = State::Idle;
                break;
            }

            GateOut out;
            out.l1 = m_state == State::Pass || m_state == State::Pulse || m_state == State::LookOn;
            const bool held = in.l1 && m_state != State::Idle;
            out.sweeping = held && in.scene == Scene::Orbit;
            out.stickToGame = held || (in.scene != Scene::Orbit && in.scene != Scene::Busy);
            out.stickToCamera = !held && in.scene == Scene::Orbit;
            out.mouseToGame = in.l1 && modern(in.scene) &&
                              (m_state == State::Capture || (m_state == State::Pass && in.role == L1Role::Other));
            return out;
        }

    private:
        enum class State : uint8_t
        {
            Idle,
            Pass,    // the game has L1 until it is let go
            Drain,   // hidden from the game until it is let go
            BowWait, // bow in hand: sweep or aim, not decided yet
            Capture, // held for targeting, or a tap in the making
            Pulse,   // the tap as a short press
            LookOn   // the tap as a held button: first-person look
        };
        State m_state = State::Idle;
        bool m_prev = false;
        bool m_swept = false;
        bool m_seenLook = false;
        double m_since = 0.0;
        uint32_t m_frame = 0;
    };

    // ------------------------------------------------------------------------------------------
    // Mouse
    // ------------------------------------------------------------------------------------------
    constexpr float kMouseTurn = rad(0.05f); // camera angle per mouse count at sensitivity 1

    // The mouse as the targeting stick while L1 is held. The movement drags a point around inside a circle, and the
    // stick is held over fully in its direction: a short push points the beam, going on or back sweeps it, and the beam
    // stays where it was left. Counts are given with the sensitivity applied.
    class MouseSweep
    {
    public:
        static constexpr float kCircle = 150.0f; // counts from the middle to the rim
        static constexpr float kStart = 0.35f;   // share of the circle before the stick counts as held over
        static constexpr float kFlick = 2.0f;    // circles travelled: certainly a sweep

        void reset() { *this = MouseSweep{}; }
        void add(float x, float y)
        {
            x /= kCircle;
            y /= kCircle;
            m_travel += std::sqrt(x * x + y * y);
            m_x += x;
            m_y += y;
            const float far_ = std::sqrt(m_x * m_x + m_y * m_y);
            if (far_ > 1.0f)
            {
                m_x /= far_;
                m_y /= far_;
            }
        }
        // Right and down positive, length 0 or 1.
        bool stick(float &x, float &y) const
        {
            const float far_ = std::sqrt(m_x * m_x + m_y * m_y);
            const bool on = far_ >= kStart;
            x = on ? m_x / far_ : 0.0f;
            y = on ? m_y / far_ : 0.0f;
            return on;
        }
        bool flick() const { return m_travel >= kFlick; }

    private:
        float m_x = 0.0f, m_y = 0.0f, m_travel = 0.0f;
    };

    // ------------------------------------------------------------------------------------------
    // Orbit rig
    // ------------------------------------------------------------------------------------------
    struct RigIn
    {
        float dt = 1.0f / 60.0f;
        V3 pivot;                 // the point above the player the camera turns around
        float facing = 0.0f;      // where the player faces
        V3 eyeNow, toNow;         // the camera as the last picture had it
        bool seed = false;        // take over from eyeNow/toNow (new, cut, scripted for a moment)
        bool keepDirection = false; // with seed: go back to the direction from before the interruption
        float stickX = 0.0f, stickY = 0.0f; // right and down positive, -1..1; speed and invert options applied after the curve
        float gainX = 1.0f, gainY = 1.0f;   // speed options, negative = inverted
        float mouseX = 0.0f, mouseY = 0.0f; // mouse movement since the last picture as an angle, right and down positive
        bool sweeping = false;
        bool alert = false;       // enemies are targeted somewhere: no drifting back
        bool combat = false;      // the current target group is near
        V3 target;                // centre of the current target group
        float spread = 0.0f;      // distance to the farthest targeted enemy
        float distance = 6.42f;   // the game's own framing
        float pitch = rad(4.5f);
    };

    struct RigOut
    {
        V3 eye, to;
    };

    class Rig
    {
    public:
        static constexpr float kYawSpeed = rad(200.0f), kPitchSpeed = rad(120.0f);
        static constexpr float kPitchMin = rad(-20.0f), kPitchMax = rad(60.0f);
        static constexpr float kMargin = 0.35f;   // the picture's near corners stay out of the wall
        static constexpr float kMinLength = 0.6f;
        static constexpr float kBlendTime = 0.45f;
        static constexpr float kMaxDistance = 10.0f; // as far as the game's own combat camera goes

        void reset() { *this = Rig{}; }
        float yaw() const { return m_yaw; }
        float pitch() const { return m_pitch; }
        float boom() const { return m_length; }

        // ray(from, to, hitPoint) -> true when something solid is in between.
        template <typename Ray>
        RigOut step(const RigIn &in, Ray &&ray)
        {
            const float dt = std::clamp(in.dt, 1.0f / 1000.0f, 0.05f);
            if (!m_live || in.seed)
                seed(in);
            else
                followPivot(in, dt);

            turn(in, dt);
            frame(in, dt);

            // Scripted cameras, aiming and scouting blend into the orbit around the player, not across him.
            m_blend = std::min(1.0f, m_blend + dt / kBlendTime);
            const float s = m_blend * m_blend * (3.0f - 2.0f * m_blend);
            const float yaw = m_yaw - wrap(m_yaw - m_fromYaw) * (1.0f - s);
            const float pitch = m_pitch + (m_fromPitch - m_pitch) * (1.0f - s);
            const float distance = m_distance + (m_fromDistance - m_distance) * (1.0f - s);
            const V3 shift = m_shift * s;

            const V3 ideal = m_pivot + shift + direction(yaw, pitch) * distance;
            const float full = std::max(length(ideal - m_pivot), 1e-3f);
            const float reach = collide(ideal, full, yaw, pitch, distance, shift, dt, ray);
            const float share = reach / full;

            RigOut out;
            out.eye = m_pivot + (ideal - m_pivot) * share;
            out.to = m_pivot + shift * share + m_fromTo * (1.0f - s);
            m_length = reach;
            return out;
        }

    private:
        static V3 direction(float yaw, float pitch)
        {
            const float c = std::cos(pitch);
            return {std::sin(yaw) * c, std::sin(pitch), std::cos(yaw) * c};
        }

        void seed(const RigIn &in)
        {
            const bool keep = m_live && in.keepDirection;
            m_live = true;
            m_pivot = in.pivot;
            m_rawPivot = in.pivot;
            V3 arm = in.eyeNow - in.pivot;
            m_fromDistance = length(arm);
            if (m_fromDistance < 1.5f) // inside the head (first-person look): the view direction says more
                arm = in.eyeNow - in.toNow;
            const float flat = std::sqrt(arm.x * arm.x + arm.z * arm.z);
            m_fromYaw = flat > 1e-4f ? std::atan2(arm.x, arm.z) : in.facing + kPi;
            m_fromPitch = std::atan2(arm.y, std::max(flat, 1e-4f));
            m_fromTo = in.toNow - in.pivot;
            if (!keep)
            {
                m_yaw = m_fromYaw;
                m_pitch = std::clamp(m_fromPitch, kPitchMin, kPitchMax);
                m_distance = in.distance;
            }
            m_shift = V3{};
            m_blend = 0.0f;
            m_yawRate = m_pitchRate = 0.0f;
            m_speed = 0.0f;
            m_idle = 0.0f;
            m_recenter = 0.0f;
            m_assist = false;
            m_assistRate = 0.0f;
            m_byMouse = false;
            m_blocked = false;
            m_holdOut = 0.0f;
            m_latch = 0.0f;
            m_sweptBefore = in.sweeping;
        }

        void followPivot(const RigIn &in, float dt)
        {
            const V3 moved = in.pivot - m_rawPivot;
            m_rawPivot = in.pivot;
            if (length(in.pivot - m_pivot) > 4.0f) // the player was put somewhere else
            {
                m_pivot = in.pivot;
                m_speed = 0.0f;
                return;
            }
            const float speed = std::sqrt(moved.x * moved.x + moved.z * moved.z) / dt;
            m_speed += (speed - m_speed) * approach(dt, 0.1f);
            // Takes the jolts of steps, stairs and attack animations out without letting him run away.
            const float flat = approach(dt, 0.06f), up = approach(dt, 0.12f);
            m_pivot.x += (in.pivot.x - m_pivot.x) * flat;
            m_pivot.y += (in.pivot.y - m_pivot.y) * up;
            m_pivot.z += (in.pivot.z - m_pivot.z) * flat;
        }

        void turn(const RigIn &in, float dt)
        {
            float x = in.stickX, y = in.stickY;
            float tilt = std::min(std::sqrt(x * x + y * y), 1.0f);
            // After a sweep the stick is still held over: it must come back, or stay for a moment, before it turns.
            if (m_sweptBefore && !in.sweeping)
                m_latch = 0.3f;
            m_sweptBefore = in.sweeping;
            m_latch = tilt < 0.2f ? 0.0f : std::max(0.0f, m_latch - dt);
            if (in.sweeping || m_latch > 0.0f || tilt < 1e-3f)
                x = y = tilt = 0.0f;
            const float curve = tilt > 0.0f ? std::pow(tilt, 0.6f) : 0.0f; // with the tilt in x and y: tilt^1.6
            const float wantYaw = -x * curve * kYawSpeed * in.gainX;
            const float wantPitch = y * curve * kPitchSpeed * in.gainY;
            const float yaw0 = m_yawRate, pitch0 = m_pitchRate;
            m_yawRate += (wantYaw - m_yawRate) * approach(dt, std::fabs(wantYaw) > std::fabs(m_yawRate) ? 0.045f : 0.03f);
            m_pitchRate += (wantPitch - m_pitchRate) * approach(dt, std::fabs(wantPitch) > std::fabs(m_pitchRate) ? 0.045f : 0.03f);
            if (tilt == 0.0f && std::fabs(m_yawRate) < rad(0.5f))
                m_yawRate = 0.0f;
            if (tilt == 0.0f && std::fabs(m_pitchRate) < rad(0.5f))
                m_pitchRate = 0.0f;
            m_yaw = wrap(m_yaw + (yaw0 + m_yawRate) * 0.5f * dt);
            m_pitch += (pitch0 + m_pitchRate) * 0.5f * dt;
            m_pitch = std::clamp(m_pitch, kPitchMin, kPitchMax);

            // The mouse is an angle, not a speed: all of it, in this picture, whatever the frame rate. The start of a
            // running blend turns along, so that the blend does not hold it back.
            const bool mouse = !in.sweeping && (in.mouseX != 0.0f || in.mouseY != 0.0f);
            if (mouse)
            {
                const float pitch = std::clamp(m_pitch + in.mouseY, kPitchMin, kPitchMax);
                m_fromPitch += pitch - m_pitch;
                m_pitch = pitch;
                m_yaw = wrap(m_yaw - in.mouseX);
                m_fromYaw = wrap(m_fromYaw - in.mouseX);
                m_byMouse = true;
            }
            else if (tilt > 0.0f)
                m_byMouse = false;

            if (tilt > 0.0f || in.sweeping || mouse)
            {
                m_idle = 0.0f;
                m_recenter = 0.0f;
                m_assist = false;
                m_assistRate = 0.0f;
                return;
            }
            m_idle += dt;
            if (in.combat)
            {
                m_peace = 0.0f;
                m_recenter = 0.0f;
                keepTarget(in, dt);
                return;
            }
            m_assist = false;
            m_assistRate = 0.0f;
            m_peace = in.alert ? 0.0f : m_peace + dt;
            recenter(in, dt);
        }

        // Back behind the player: only while he moves, and least when he runs towards the camera, where a full
        // swing would turn his way around (movement follows the camera). Never after the mouse: a mouse at rest means
        // that the camera is to stay as it is.
        void recenter(const RigIn &in, float dt)
        {
            const bool wanted = !m_byMouse && m_idle > 1.2f && m_peace > 3.0f && m_speed > 1.5f;
            m_recenter = std::clamp(m_recenter + (wanted ? dt / 0.8f : -dt / 0.25f), 0.0f, 1.0f);
            if (m_recenter <= 0.0f)
                return;
            const float diff = wrap(in.facing + kPi - m_yaw);
            const float away = std::fabs(diff);
            const float rate = std::min(rad(50.0f) * std::sin(std::min(away, kPi)), away * 1.5f) * m_recenter;
            m_yaw = wrap(m_yaw + std::copysign(std::min(rate * dt, away), diff));
            const float dp = in.pitch - m_pitch;
            m_pitch += std::copysign(std::min(rad(12.0f) * m_recenter * dt, std::fabs(dp)), dp);
        }

        // Combat: turns only when the current target is about to leave the picture, and stops when it is well inside.
        void keepTarget(const RigIn &in, float dt)
        {
            const V3 eye = m_pivot + direction(m_yaw, m_pitch) * m_distance;
            const V3 to = in.target - eye;
            const float diff = wrap(std::atan2(to.x, to.z) - (m_yaw + kPi)); // left positive
            const float away = std::fabs(diff);
            if (m_idle > (m_byMouse ? 1.5f : 0.8f) && away > rad(27.0f))
                m_assist = true;
            if (away < rad(17.0f))
                m_assist = false;
            const float want = m_assist ? std::copysign(std::min(rad(80.0f), (away - rad(12.0f)) * 3.0f), diff) : 0.0f;
            m_assistRate += (want - m_assistRate) * approach(dt, 0.15f);
            m_yaw = wrap(m_yaw + m_assistRate * dt);
        }

        void frame(const RigIn &in, float dt)
        {
            float distance = in.distance;
            V3 shift;
            if (in.combat)
            {
                distance = std::clamp(in.distance + (in.spread - 3.0f) * 0.35f, in.distance, std::max(in.distance, kMaxDistance));
                shift = (in.target - m_pivot) * 0.3f;
                const float flat = std::sqrt(shift.x * shift.x + shift.z * shift.z);
                if (flat > 2.0f)
                    shift = {shift.x * 2.0f / flat, shift.y, shift.z * 2.0f / flat};
                shift.y = std::clamp(shift.y, -0.8f, 0.8f);
            }
            m_distance += (distance - m_distance) * approach(dt, 0.4f);
            m_shift = m_shift + (shift - m_shift) * approach(dt, 0.35f);
        }

        template <typename Ray>
        float free(const V3 &to, float full, Ray &ray) const
        {
            const V3 dir = (to - m_pivot) * (1.0f / std::max(length(to - m_pivot), 1e-4f));
            V3 hit;
            if (!ray(m_pivot, to + dir * kMargin, hit) || !finite(hit))
                return full;
            return std::clamp(length(hit - m_pivot) - kMargin, std::min(kMinLength, full), full);
        }

        // How far out the camera may stand. In at once when something is in the way, a little before that when the
        // stick is swinging it into a wall, and slowly out again.
        template <typename Ray>
        float collide(const V3 &ideal, float full, float yaw, float pitch, float distance, const V3 &shift, float dt, Ray &ray)
        {
            const V3 right{std::cos(yaw), 0.0f, -std::sin(yaw)};
            float hard = free(ideal, full, ray);
            hard = std::min(hard, free(ideal + right * 0.3f, full, ray));
            hard = std::min(hard, free(ideal - right * 0.3f, full, ray));
            hard = std::min(hard, free(ideal + V3{0.0f, 0.22f, 0.0f}, full, ray));
            hard = std::min(hard, free(ideal - V3{0.0f, 0.22f, 0.0f}, full, ray));
            float soon = hard;
            if (std::fabs(m_yawRate) > rad(15.0f) || std::fabs(m_pitchRate) > rad(15.0f))
            {
                const float ahead = 0.15f;
                const float p = std::clamp(pitch + m_pitchRate * ahead, kPitchMin, kPitchMax);
                soon = std::min(hard, free(m_pivot + shift + direction(yaw + m_yawRate * ahead, p) * distance, full, ray));
            }
            if (soon < full)
            {
                if (!m_blocked)
                    m_length = std::min(full, m_length > 0.0f ? m_length : full);
                m_blocked = true;
            }
            if (!m_blocked)
                return full;
            if (soon < m_length)
            {
                m_holdOut = 0.15f;
                m_length += (soon - m_length) * approach(dt, 0.06f);
                m_length = std::min(m_length, hard);
                return m_length;
            }
            m_holdOut = std::max(0.0f, m_holdOut - dt);
            if (m_holdOut <= 0.0f)
                m_length += (soon - m_length) * approach(dt, 0.35f);
            if (soon >= full && full - m_length < 0.02f)
            {
                m_blocked = false;
                return full;
            }
            return std::min(m_length, hard);
        }

        bool m_live = false;
        V3 m_pivot, m_rawPivot, m_shift;
        float m_yaw = 0.0f, m_pitch = 0.0f, m_distance = 6.42f; // where the player wants the camera
        float m_yawRate = 0.0f, m_pitchRate = 0.0f;
        float m_speed = 0.0f;
        float m_idle = 0.0f, m_peace = 10.0f, m_recenter = 0.0f, m_latch = 0.0f, m_assistRate = 0.0f;
        bool m_assist = false, m_sweptBefore = false, m_byMouse = false;
        float m_blend = 1.0f, m_fromYaw = 0.0f, m_fromPitch = 0.0f, m_fromDistance = 0.0f;
        V3 m_fromTo;
        bool m_blocked = false;
        float m_length = 0.0f, m_holdOut = 0.0f;
    };
}
