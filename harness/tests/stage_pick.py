#!/usr/bin/env python3
"""The loser's stage pick after a lost connection, on the menu's own code.

The link ended while the loser's stage select was open: the pick made there was stored, and the
first START after the way back sent it, so the loser never chose the next game's stage. Needs no
game and no console compiler: the functions are taken out of online_menu.cpp and online_match.cpp
as they are and compiled for this computer against small stand-ins.

  python3 stage_pick.py [game-code/PPOnline/source] [compiler]     exit 0 = passed
"""
import os, re, shutil, subprocess, sys, tempfile
from pathlib import Path

source = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'game-code/PPOnline/source'
menu = (source / 'online_menu.cpp').read_text(encoding='utf-8')
legal = (source / 'stage_legal.cpp').read_text(encoding='utf-8')
match = (source / 'online_match.cpp').read_text(encoding='utf-8')


def function(text, start):
    """The whole function whose definition starts with this line."""
    a = text.index('\n    ' + start + '\n    {') + 1
    return text[a:text.index('\n    }\n', a) + 7]


def line(text, start):
    found, = [l for l in text.splitlines() if l.strip().startswith(start)]
    return found + '\n'


closes = re.search(r'\n        (s_lostLeave = g_onlinePickStage.*?\n        \}\n)', legal, re.S)
any_stage = re.search(r'\n        (if \(s_lostLeave\) \{\n            // Any stage.*?\n        \}\n)', legal, re.S)
ready = re.search(r'\} else if \((!roomLockedForNext\(\) && \(waiting \|\| ownGame\)[^\n]*)\) \{\n(.*?)\n                \}\n', menu, re.S)
parts = dict(
    STATE=function(menu, 'static void onMatchState(const PPOM::MatchState& m)'),
    LEAVE=function(legal, 'static u32 leaveWithA(u8* task, u32 buttons)'),
    CLOSES=closes[1],
    ANY_STAGE=any_stage[1],
    CLEAR=line(match, 'void clearPickedStage()'),
    AFTER=function(match, 'int afterSelStage(u8* seq)'),
    UNLOCK=function(menu, 'static void unlock()'),
    PICK=function(menu, 'static void lockInPick(int game, u16 pick, u16 asl)'),
    CONNECTED=function(menu, 'static void tickConnected(u32 pressed)'),
    ROOM=function(menu, 'static void roomMatch()'),
    READY=f'if ({ready[1]}) {{\n{ready[2]}\n}}\n')

code = r'''
#include <cstdio>
#include <cstdint>
#include <initializer_list>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;
enum { PH_IDLE, PH_SEARCHING, PH_CONNECTING, PH_CONNECTED, PH_ERROR, BTN_START = 0x1000, BTN_B = 0x200 };
u8 g_onlineMatchGame, g_onlinePickStage, g_onlineStageLost, g_onlineCss = 1;
static u8 s_manager[0x290], s_global[0x40];
static u8* sceneManager() { return s_manager; }
static u8* gg(int) { return s_global; }
static void backToCss(u8*) {}
static u16 s_pickedStage = 0xFFFF, s_pickedAsl, s_sssAsl;
namespace PPOM {
    enum { MM_IDLE, MM_INITIALIZING, MM_MATCHMAKING, MM_OPPONENT_CONNECTING, MM_CONNECTION_SUCCESS, MM_ERROR, ERROR_LEN = 4, NAME_LEN = 4 };
    struct MatchState { int mmState, percent, role; u16 errorText[4], peerName[4], peerCode[4]; };
    static void u16ToUtf8(char* out, int, const u16*, int) { *out = 0; }
    static void u16ToAscii(char* out, const u16*, int) { *out = 0; }
    enum { MODE_DIRECT = 1, MODE_RANKED = 2, MODE_TWOS = 3, SS_CONNECTED = 1, SS_MATCH_READY = 2, STAGE_PENDING = 0xFFFE };
    struct LockIn { bool ready; u8 game; u16 stagePick; };
    struct Session { int state, game; };
    struct { Session session; struct { bool remoteReady; u8 lockPad; LockIn lockIn; } local; struct { u32 scratch[16]; } debug; } g_block;
    static void writeLockIn(bool on, int, int, int, u16 stage, u16, u8 game, void*, int) { g_block.local.lockIn = {on, game, stage}; }
    static void setLockInStage(u16 stage, u16) { g_block.local.lockIn.stagePick = stage; }
}
static struct { int phase, mode, lockedGame, startPad; u16 lockStage;
    bool cup, cupPlayed, otherVersion, pingRequeue; int searchSeq, pingNoticeFrames, cupSeat, cupFoundFrames; char cupLine[8], peerName[8], peerCode[8], pingNotice[8], error[8];
    struct { bool active, toSss, mayLock, timeUp; } step; } s;
namespace OnlineMenu {
    static bool stepsDecideStage() { return false; }
}
namespace OnlineMatch {
    enum { PICK_CANCELLED = 0xFFFD };
    static u16 pickedStage() { return s_pickedStage; }
    static u16 pickedAsl() { return s_pickedAsl; }
@CLEAR@@AFTER@}
static int s_left;   // the character select was left (in the frame of START in a room, in the next one in Direct)
static bool s_mine = true;
static void leaveCss(int) { ++s_left; }
static int sessionGame() { return PPOM::g_block.session.game; }
static int roomGame() { return PPOM::g_block.session.game; }
static bool lockedForNext() { return s.lockedGame == sessionGame(); }
static bool roomLockedForNext() { return roomGame() && s.lockedGame == roomGame(); }
static bool quitHolding(u32, int, bool) { return false; }
static bool stepFresh() { return true; }
static bool anyonePicksHere() { return false; }
static bool picksStage() { return s_mine; }
static bool roomPicksStage() { return s_mine; }
static int lockChar() { return 1; }
static void lockIn(int game, u16 stage, u16 asl)
{
    PPOM::writeLockIn(true, 1, 1, 0, stage, asl, (u8)game, NULL, 0);
    s.lockedGame = game;
    s.lockStage = stage;
}
enum { SE_BACK, SE_ERROR, STATUS_BREAK, CUP_FOUND_FRAMES = 240 };
static void playSE(int) {}
static void twosEnded(int, const char*) {}
static bool twosParty() { return false; }
static bool startsWith(const char*, const char*) { return false; }
static void cupEnded(bool) { s.cup = false; }
@UNLOCK@static void cleanup() { s.phase = PH_IDLE; unlock(); }
@STATE@static void matchState(int state) { PPOM::MatchState m{}; m.mmState = state; onMatchState(m); }
@PICK@@CONNECTED@@ROOM@
static void roomTick(u32 pressed)
{
    const bool waiting = true, ownGame = false;
    if (pressed & BTN_START) { @READY@ }
    roomMatch();
}
// The stage select's two hooks, as far as they close it.
namespace Build { static int stageCurrentPage() { return 0; } }
namespace StageLegal { static int kindAt(int, int pos) { return pos == 2 ? 33 : -1; } }
static bool s_lostLeave;
@LEAVE@
static u8 s_task[0x300];
static u32 buttons(u32 pressed) { u8* const task = s_task; @CLOSES@ return pressed; }
static int selection(int pos) { @ANY_STAGE@ return pos; }
static int s_failed;
static void check(bool ok, const char* what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); s_failed += !ok; }
static void stageSelect(int code, u16 stage)
{
    *(int*)(s_manager + 0x284) = code;
    *(u16*)(s_global + 0x22) = stage;
    u8 seq = 0;
    OnlineMatch::afterSelStage(&seq);
}
static void run(void (*tick)(u32), int gameAfter, const char* name)
{
    printf("%s\n", name);
    s = {}; s.phase = PH_CONNECTED; s.mode = PPOM::MODE_DIRECT; s.lockStage = 0xFFFF;
    PPOM::g_block = {}; PPOM::g_block.session = {PPOM::SS_CONNECTED, 2}; PPOM::g_block.local.remoteReady = true;
    s_pickedStage = 0xFFFF; g_onlineMatchGame = g_onlinePickStage = g_onlineStageLost = 0; s_left = 0;
    const PPOM::LockIn& l = PPOM::g_block.local.lockIn;
    // The normal way: START, the stage select, the pick goes out with the lock-in.
    tick(BTN_START); tick(0);
    check(g_onlinePickStage == 1 && s_left && l.stagePick == PPOM::STAGE_PENDING, "START opens the stage select");
    stageSelect(1, 7); tick(0);
    check(l.ready && l.stagePick == 7, "the stage picked there is sent");
    // Back with B: unlocked, and START opens it again.
    unlock(); tick(BTN_START); tick(0); stageSelect(0, 0); tick(0);
    check(!l.ready, "B on the stage select takes the lock-in back");
    s_left = 0; tick(BTN_START); tick(0);
    check(g_onlinePickStage == 1 && s_left, "START after B opens it again");
    // The link ends with the stage select open; the player still picks there. Then the way back.
    unlock();
    stageSelect(1, 9);
    PPOM::g_block.session.game = gameAfter; s_left = 0;
    tick(0);
    check(!l.ready, "back on the character select: not locked in");
    tick(BTN_START); tick(0);
    check(l.stagePick == PPOM::STAGE_PENDING && g_onlinePickStage == 1 && s_left, "the first START opens the stage select, nothing old is sent");
    stageSelect(1, 11); tick(0);
    check(l.ready && l.stagePick == 11, "the new pick is sent");
    // The same with nobody pressing anything: a tournament match's stage select closes by itself.
    const auto open = [&] { unlock(); s_left = 0; tick(BTN_START); tick(0); return g_onlinePickStage == 1 && s_left && buttons(BTN_B) == BTN_B && selection(-1) == -1; };
    u32& hovered = *(u32*)(s_task + 0x244);
    PPOM::g_block.local.lockPad = 4;
    s.phase = PH_CONNECTED;
    check(open(), "the stage select opens, and stays open");
    matchState(PPOM::MM_CONNECTION_SUCCESS); hovered = 0x35;
    check(buttons(0) == 0 && selection(-1) == -1 && hovered == 0x35, "with its link it stays open");
    s.cup = false; matchState(PPOM::MM_MATCHMAKING);
    check(buttons(0) == 0 && selection(-1) == -1, "another match: not closed by this");
    s.cup = true; s.phase = PH_CONNECTED; open(); hovered = 0x35;
    matchState(PPOM::MM_MATCHMAKING);
    check(buttons(BTN_START | BTN_B) == 0x100 && !hovered && *(u32*)(s_task + 0x278) == 4 && selection(-1) == 2, "the link is gone: it closes");
    stageSelect(1, 33);
    check(s_pickedStage == OnlineMatch::PICK_CANCELLED && !g_onlinePickStage && !g_onlineStageLost, "and picks nothing");
    matchState(PPOM::MM_CONNECTION_SUCCESS); s_left = 0; tick(0); tick(0);
    check(!l.ready && !s_left, "back on the character select: not locked in");
    check(open(), "START opens the stage select, and it stays open");
    stageSelect(1, 12); tick(0);
    check(l.ready && l.stagePick == 12, "the pick after the way back is sent");
    // The link is back while the stage select still closes: that exit is no pick either.
    open(); matchState(PPOM::MM_MATCHMAKING); matchState(PPOM::MM_CONNECTION_SUCCESS);
    check(buttons(0) == 0x100 && selection(-1) == 2, "the link is back meanwhile: it goes on closing");
    stageSelect(1, 33); s_left = 0; tick(0); tick(0);
    check(!l.ready && l.stagePick != 33 && !s_left, "nothing is sent, not locked in");
    check(open(), "START opens it, and it stays open");
    stageSelect(1, 13); tick(0);
    check(l.ready && l.stagePick == 13, "the new pick is sent");
    // Gone right after the player's own pick there, and back at once.
    open(); matchState(PPOM::MM_MATCHMAKING); matchState(PPOM::MM_CONNECTION_SUCCESS); stageSelect(1, 14); tick(0);
    check(!l.ready && l.stagePick != 14, "gone right after the pick: it isn't sent");
    // The organizer decided meanwhile, or there is no way back: it closes too.
    for (int over : {PPOM::MM_IDLE, PPOM::MM_ERROR}) {
        s.cup = true; s.phase = PH_CONNECTED; open(); matchState(over);
        check(buttons(0) == 0x100, "the match is over: it closes");
        stageSelect(1, 33); tick(0);
        check(!l.ready && !g_onlineStageLost, "and picks nothing");
    }
}
int main()
{
    run(tickConnected, 2, "Direct, tournament match, the same game again");
    run(roomTick, 3, "private room, the next game");
    printf(s_failed ? "%d FAILED\n" : "all passed\n", s_failed);
    return s_failed != 0;
}
'''
for name, text in parts.items():
    code = code.replace(f'@{name}@', text)
assert not re.search('@[A-Z]+@', code)
compiler = sys.argv[2] if len(sys.argv) > 2 else next((c for c in ('clang++', 'g++', 'cl') if shutil.which(c)), None)
if not compiler:
    sys.exit('no C++ compiler')
with tempfile.TemporaryDirectory() as folder:
    cpp, exe = Path(folder, 'stage_pick.cpp'), Path(folder, 'stage_pick.exe')
    cpp.write_text(code, encoding='utf-8')
    flags = ['/nologo', '/std:c++17', '/utf-8', f'/Fe{exe}', f'/Fo{folder}{os.sep}'] if Path(compiler).stem == 'cl' else ['-std=c++17', '-w', '-o', str(exe)]
    built = subprocess.run([compiler, *flags, str(cpp)], cwd=folder, capture_output=True, text=True)
    if built.returncode:
        sys.exit(built.stdout + built.stderr)
    sys.exit(subprocess.run([str(exe)]).returncode)
