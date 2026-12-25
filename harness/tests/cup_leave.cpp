// Standalone, offline: the question before leaving a tournament match (game-code cup_leave.h).
// c++ -std=c++17 -Wall -Wextra -I game-code/PPOnline/include harness/tests/cup_leave.cpp -o cup_leave
#include "cup_leave.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using namespace CupLeave;

#define CHECK(x)                                                                                   \
  do                                                                                               \
  {                                                                                                \
    if (!(x))                                                                                      \
    {                                                                                              \
      std::printf("line %d: %s\n", __LINE__, #x);                                                  \
      std::exit(1);                                                                                \
    }                                                                                              \
  } while (0)

// The pad system as the game sees it: `pressed` compares with what was left of the last frame.
struct Game
{
  State s{};
  Input in{};
  unsigned left = 0;
  unsigned seen = 0, seen_pressed = 0;
  int back_counter = 0;  // Brawl's own hold-B counter: it leaves the screen at 31
  int opened = 0;

  Output Frame(unsigned buttons)
  {
    in.now = buttons;
    in.pressed = buttons & ~left;
    const Output out = step(s, in);
    seen = out.freeze ? 0 : buttons & ~out.mask;
    seen_pressed = out.freeze ? 0 : in.pressed & ~out.mask;
    left = seen;
    back_counter = seen & BTN_B ? back_counter + 1 : 0;
    CHECK(!in.match || back_counter < 31);
    CHECK(out.freeze == s.up || out.sound == STAYED);
    opened += out.sound == OPENED;
    return out;
  }
  void Frames(int n, unsigned buttons)
  {
    while (n--)
      CHECK(!Frame(buttons).leave);
  }
};

static Game Connected()
{
  Game g;
  g.in.match = true;
  return g;
}

static Game Waiting()
{
  Game g = Connected();
  g.in.waiting = true;
  return g;
}

int main()
{
  {  // Outside a tournament match nothing changes: a held B reaches the game and leaves.
    Game g;
    g.in.onBack = true;
    for (int i = 0; i < 40; i++)
    {
      const Output out = g.Frame(BTN_B | BTN_A);
      CHECK(!out.mask && !out.freeze && out.sound == QUIET && g.seen == (BTN_B | BTN_A));
    }
    CHECK(g.back_counter == 40);
  }
  {  // A short B takes the character back once, however long it is, and asks nothing.
    Game g = Connected();
    int presses = 0;
    for (int i = 0; i < 29; i++)
    {
      g.Frame(BTN_B);
      presses += (g.seen_pressed & BTN_B) != 0;
    }
    g.Frames(5, 0);
    CHECK(presses == 1 && !g.opened);
    g.Frames(29, BTN_B);
    CHECK(!g.opened);  // the frames of two presses do not add up
  }
  {  // Two seconds of B: one question, the cursor on STAY, and the match goes on.
    Game g = Connected();
    g.Frames(29, BTN_B);
    CHECK(!g.s.up);
    CHECK(g.Frame(BTN_B).sound == OPENED && g.s.up && g.s.cursor == STAY && !g.s.waiting);
    g.Frames(90, BTN_B);
    CHECK(g.s.up && g.opened == 1);
    g.Frame(0);
    CHECK(g.Frame(BTN_B).sound == STAYED && !g.s.up);
    g.Frames(120, BTN_B);  // still held: no second question, nothing for the game
    CHECK(g.opened == 1 && !(g.seen & BTN_B));
    g.Frame(0);
    g.Frame(BTN_B);
    CHECK(g.seen_pressed & BTN_B);  // a new press works again
  }
  {  // A on LEAVE asks. That A, held, chooses nothing; neither does one in the first frames.
    Game g = Connected();
    g.Frame(BTN_A);
    CHECK(!g.s.up && g.seen_pressed == BTN_A);  // elsewhere A is the game's
    g.Frame(0);
    g.in.onBack = true;
    CHECK(g.Frame(BTN_A).sound == OPENED && !g.seen);
    g.Frames(100, BTN_A);
    CHECK(g.s.up);
    g = Connected();
    g.in.onBack = true;
    g.Frame(BTN_A);
    g.Frames(5, 0);
    g.Frames(60, BTN_RIGHT | BTN_A);
    CHECK(g.s.up && g.s.cursor == STAY);
  }
  {  // A on STAY stays; LEAVE needs a move and a new A. Held directions move once.
    Game g = Connected();
    g.Frames(30, BTN_B);
    g.Frames(30, 0);
    CHECK(!g.Frame(BTN_A).leave && !g.s.up);
    g.Frames(3, 0);
    g.Frames(30, BTN_B);
    g.Frames(30, 0);
    CHECK(g.Frame(BTN_RIGHT).sound == MOVED && g.s.cursor == LEAVE);
    g.Frames(20, BTN_RIGHT);
    CHECK(g.s.cursor == LEAVE);
    CHECK(g.Frame(BTN_A).leave && !g.s.up);
    g.in.match = false;
    g.Frames(10, BTN_A);
    CHECK(!g.seen);  // the A that chose is not a press on the screen
    g.Frame(0);
    g.Frame(BTN_A);
    CHECK(g.seen_pressed == BTN_A);
  }
  {  // The stick moves the cursor once per tilt; a tilt already there moves nothing.
    Game g = Connected();
    g.in.stick = 1;
    g.Frames(30, BTN_B);
    g.Frames(60, 0);
    CHECK(g.s.cursor == STAY);
    g.in.stick = 0;
    g.Frame(0);
    g.in.stick = 1;
    g.Frames(20, 0);
    CHECK(g.s.cursor == LEAVE);
  }
  {  // During the wait one press of B or Z asks.
    for (const unsigned button : {BTN_B, BTN_Z})
    {
      Game g = Waiting();
      CHECK(g.Frame(button).sound == OPENED && g.s.waiting && !g.seen);
      g.Frames(100, button);
      g.Frame(0);
      g.Frame(BTN_B);
      CHECK(!g.s.up);
      g.Frames(60, BTN_B);
      CHECK(g.opened == 1);
    }
    Game g = Connected();
    g.Frames(60, BTN_Z);
    CHECK(!g.opened && g.seen == BTN_Z);  // connected, Z does nothing and stays the game's
  }
  {  // The opponent connects under "Stop waiting?": the other question, from the start.
    Game g = Waiting();
    g.Frame(BTN_B);
    g.Frames(40, 0);
    g.Frame(BTN_RIGHT);
    CHECK(g.s.cursor == LEAVE);
    g.in.waiting = false;
    CHECK(!g.Frame(BTN_A).leave && g.s.up && !g.s.waiting && g.s.cursor == STAY);
    g.Frames(20, 0);
    g.Frame(BTN_A);
    CHECK(g.s.up);
  }
  {  // The match starts, or ends, under the question: it closes and nobody left.
    for (const bool starts : {true, false})
    {
      Game g = Connected();
      g.Frames(30, BTN_B);
      g.Frames(40, 0);
      g.Frame(BTN_RIGHT);
      g.Frame(0);
      (starts ? g.in.leaving : g.in.match) = starts;
      CHECK(!g.Frame(BTN_A).leave && !g.s.up && !g.seen);
      g.Frames(100, BTN_A);
      CHECK(!g.seen);
    }
    Game g = Connected();  // on its way out of the screen a B or A on LEAVE does nothing
    g.in.leaving = g.in.onBack = true;
    g.Frames(100, BTN_B);
    g.Frames(2, 0);
    g.Frame(BTN_A);
    CHECK(!g.opened && !g.seen);
  }
  {  // The match ends for good while B is held: that hold does not leave the screen.
    Game g = Connected();
    g.Frames(20, BTN_B);
    g.in.match = false;
    g.Frames(100, BTN_B);
    CHECK(!g.back_counter);
    g.Frame(0);
    for (int i = 0; i < 40; i++)
      g.Frame(BTN_B);
    CHECK(g.back_counter == 40);
  }
  std::puts("cup_leave: ok");
}
