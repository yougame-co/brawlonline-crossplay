#pragma once

// The 16:9 camera of every cross-play match, however it started, and the player's own afterwards.
// A screen KO places the fighter from the camera, so every player's has to have one shape. The
// online character select's matches get it in OnlineMatch::setupMatch. A match that a friend's room
// hands over (an invite, a link, a room code) goes through Brawl's own Versus menus and never runs
// that: a player on Options > Screen > Standard kept their 4:3 camera in it.
// The steps are here, with nothing of the game, so that the offline room test runs these very lines
// (Externals/omc/tests/dolphin_find/bo.cpp); online_match.cpp gives them the game's camera.
namespace MatchCamera {
    static const float NARROW = 1.5f;   // between 4/3 and 16/9

    // LOCAL.crossPlay, from Dolphin every frame.
    static const unsigned char MATCH_ON = 1;   // a cross-play match, from meeting the other player to its end
    static const unsigned char SET_ON = 2;     // a tournament set that isn't decided, also between its links

    // `Camera`: ready(), aspect(), set(standard), as the game's gfCameraManager.
    // `ours`: this machine's camera was 4:3 and a match made it 16:9.

    // As Brawl's setup makes the match's players, before anything of the match is loaded; and on the
    // match scene's first frame, long before the first counted one, for a match that was only met
    // in the very frame of that setup (LOCAL is written at a frame's end). A 16:9 camera is left
    // alone, so nothing happens on a match's later frames or after setupMatch.
    template <class Camera> inline void widen(Camera& camera, bool& ours, unsigned char crossPlay)
    {
        if (!(crossPlay & MATCH_ON) || !camera.ready() || !(camera.aspect() < NARROW)) return;
        ours = true;
        camera.set(0);
    }

    // Every frame outside a match: true when the player's own camera is due back. On the main menu,
    // where no game can be running and where Options > Screen changes it too; never while a match or
    // a set is on.
    inline bool giveBack(bool ours, unsigned char crossPlay, bool mainMenu)
    {
        return ours && !crossPlay && mainMenu;
    }
}
