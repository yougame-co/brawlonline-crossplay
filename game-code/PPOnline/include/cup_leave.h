#pragma once

// The question before a player leaves a running or waiting tournament match from the character
// select (online_menu.cpp tickCupLeave, drawn by match_hud.cpp). Holding B, A on LEAVE, and B or Z
// during the wait used to end it at once. Only the buttons' logic is here, with nothing of the
// game, so that it compiles on any computer (harness/tests/cup_leave.cpp).
namespace CupLeave {
    static const unsigned BTN_RIGHT = 0x1, BTN_LEFT = 0x2, BTN_Z = 0x10, BTN_A = 0x100, BTN_B = 0x200;
    static const unsigned HOLD_FRAMES = 30;    // Brawl's own hold-B counter leaves after 31
    static const unsigned GUARD_FRAMES = 30;   // the question takes no answer in its first frames
    enum Cursor { STAY = 0, LEAVE = 1 };
    enum Sound { QUIET = 0, OPENED = 1, MOVED = 2, STAYED = 3 };

    struct State {
        bool up;            // the question is on the screen
        bool waiting;       // it asks about the wait, not about a connected match
        unsigned char cursor;
        signed char stick;  // the stick's last side
        unsigned frames;    // since it came up
        unsigned buttons;   // the controllers' buttons in the last frame
        unsigned release;   // held as the question closed: taken out until let go
        unsigned held;      // frames B has been held
    };

    struct Input {
        bool match;         // in a tournament match or its wait: leaving has to be asked
        bool waiting;       // waiting for it or getting back into it, not connected
        bool leaving;       // the screen is already on its way to the match or the stage select
        bool onBack;        // the hand is on the BACK / LEAVE button
        unsigned now;       // the buttons down
        unsigned pressed;   // the game's own presses of this frame
        int stick;          // -1 left, 1 right, 0 neither
    };

    struct Output {
        unsigned mask;      // buttons to take out of this frame, held and pressed
        bool freeze;        // nothing of any controller reaches the game
        bool leave;         // the player chose LEAVE
        Sound sound;
    };

    inline void close(State& s, unsigned now)
    {
        s.up = false;
        s.release = now;
        s.held = 0;
    }

    inline Output step(State& s, const Input& in)
    {
        Output out = {0, false, false, QUIET};
        if (!in.match) {
            // The match began, ended or was lost for good. What is still held does nothing there.
            if (s.up) close(s, in.now);
            else if (s.held > 1) s.release |= in.now & BTN_B;
            s.held = 0;
        }
        s.release &= in.now;
        out.mask = s.release;
        if (!in.match) return out;

        if (s.up && in.leaving) {
            close(s, in.now);
            out.mask = s.release;
        } else if (s.up && s.waiting != in.waiting) {
            // Another question now ("stop waiting" became "leave the match"): from the start again.
            s.waiting = in.waiting;
            s.cursor = STAY;
            s.frames = 0;
        }
        if (!s.up) {
            // The first frame of a B is a short press, which takes the character back. The rest of
            // the hold never reaches the game's own counter. (With B taken out of the last frame the
            // game sees a held B as pressed again: `mask` takes that out as well.)
            s.held = in.now & ~s.release & BTN_B ? s.held + 1 : 0;
            if (s.held > 1) out.mask |= BTN_B;
            const unsigned pressed = in.pressed & ~out.mask;
            const bool back = in.onBack && (pressed & BTN_A);
            if (back) out.mask |= BTN_A;
            if (in.leaving) return out;
            if (!back && s.held < HOLD_FRAMES && !(in.waiting && (pressed & (BTN_B | BTN_Z)))) return out;
            s.up = true;
            s.waiting = in.waiting;
            s.cursor = STAY;
            s.stick = (signed char)in.stick;   // what is held as it comes up is no press
            s.buttons = in.now;
            s.frames = 0;
            s.held = 0;
            out.sound = OPENED;
        }
        out.freeze = true;
        const unsigned fresh = in.now & ~s.buttons;
        s.buttons = in.now;
        const bool tilted = in.stick && in.stick != s.stick;
        s.stick = (signed char)in.stick;
        if (++s.frames <= GUARD_FRAMES) return out;
        if ((fresh & (BTN_LEFT | BTN_RIGHT)) || tilted) {
            s.cursor ^= 1;
            out.sound = MOVED;
        }
        if (fresh & BTN_B) {
            close(s, in.now);
            out.sound = STAYED;
        } else if (fresh & BTN_A) {
            out.leave = s.cursor == LEAVE;
            close(s, in.now);
            out.sound = STAYED;
        }
        return out;
    }
}
