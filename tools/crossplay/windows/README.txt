BRAWL ONLINE 0.2.77 WITH CROSS-PLAY (Windows, 64-bit)

This build looks for Orca and Brawlback players on YouGame's test site,
staging.yougame.co. The 0.2.77 package still needs testing on Windows.
AI agents wrote the cross-play changes and these instructions.

HOW TO START
1. Install and set up Brawl Online 0.2.77. Sign in through your usual launcher
   to play online. Without an account you can still choose Play offline.
2. Unpack the whole ZIP into a new folder. Keep all the files together.
3. Close the Brawl Online launcher completely.
4. Check Settings > Dolphin in the launcher. A custom Dolphin takes priority
   over this build. If you reset that choice, remember it so you can restore it.
5. Open "Start test build.cmd" in the new folder. Press Play in the launcher.
   Windows may warn you because the files are unsigned.

HOW TO GO BACK
Close the launcher and open it normally. Restore any custom Dolphin choice you
changed. Press Play, then delete the unpacked folder when you no longer need it.
The start file sets the game and menu paths for that launch only. Each time you
press Play, the launcher puts the selected menu on its copy of the SD card.
The two builds share settings, saves and sign-in. Removing the folder can leave
YouGame entries in Windows Credential Manager, files in %LOCALAPPDATA%\yougame-online
and match recordings in Dolphin's user folder.

CROSS-PLAY
- Unranked searches Brawl Online and YouGame at the same time. The first match
  wins the search. Cross-play does not affect your Brawl Online rating.
- Join Room accepts four-letter cross-play room codes starting with Y.
- DIRECT / CUP accepts YouGame tournament codes.
- After cross-play, your local Versus rules should return. Your name tag's
  button layout works with compatible opponents. Older opponents may require
  both players to use the default layout.
- Reset and speed keys are disabled during online matches.
Brawl Online's own matches and rooms still use its servers. Cross-play does
not support Direct, 2v2, free-for-all or rooms with Brawlback players.

PLAYER ONE
With default controller settings, a controller in GameCube adapter port 1
takes priority. Otherwise press a button on a supported pad or the keyboard
in the menus. The device stays fixed during a match. Custom settings take priority.
On a standard pad, the bottom, left, right and top buttons give A, B, X and Y.
Either bumper gives Z. Use the triggers for L and R and the right stick for C.
On the keyboard, move with WASD or the arrows. Hold Alt for half tilt.
Space or Z gives A, C gives B, X gives X, V gives Y and Q or E gives Z.
Shift or B gives L, F gives R and Enter gives Start. Use IJKL for the C-stick
and U, G, R and Y for D-pad up, down, left and right.

GOOD TO KNOW
- The test site can go offline and names and matches there can be deleted.
- A direct connection lets your opponent see your internet (IP) address.
  When a direct connection fails, a relay carries the match.
- A search sends the site your display name, a random player identifier,
  mode, game file fingerprint and version.
- Cross-play Unranked sends the result and, when both games agree, a recording
  of both players' inputs. Recordings can be public. Cup matches can send inputs
  live for spectators. Rooms by code do not publish recordings.
- A newer mandatory Brawl Online release may stop this build playing online.
- To turn off cross-play, close Dolphin and set sharedPool=false under [online]
  in Dolphin's Qt.ini.

SOURCE
This build uses YouGame library v0.1.34 with our adapter fixes.
Source\crossplay-0.2.77.patch contains the changes to Brawl Online commit
41240e3622081c7bf3190ba360336395034ffae8. See Source\BUILD.txt for instructions.
Licenses includes the libjuice MPL-2.0 text. Its modified source is in the patch
under dolphin/Externals/yougame/online/vendor/libjuice.
