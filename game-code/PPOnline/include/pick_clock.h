#pragma once
// The last seconds of the time to pick against another game (LOCAL.readySeconds, readyPorts). When it
// runs out both games end the match, so just before that the menu picks for the player: the fighter
// their coin is on, and a random legal stage where the stage is theirs to pick. 0 seconds: no clock.
namespace PickClock {
    static const int FIGHTER_SECONDS = 5;
    static const int STAGE_SECONDS = 8;   // the stage select still has to close first

    inline bool own(unsigned char readyPorts, unsigned char port)
    {
        return port < 8 && ((readyPorts >> port) & 1);
    }
    inline bool fighterDue(unsigned char left, unsigned char readyPorts, unsigned char port)
    {
        return left && left <= FIGHTER_SECONDS && port < 8 && !own(readyPorts, port);
    }
    inline bool stageDue(unsigned char left, unsigned char readyPorts, unsigned char port)
    {
        return left && left <= STAGE_SECONDS && own(readyPorts, port);
    }
}
