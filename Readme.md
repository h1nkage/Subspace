# Subspace - Rollback for Brawl Online NetPlay

Subspace is a rollback netcode core for online play of Super Smash Bros. Brawl. It is a fork of the Dolphin emulator (Dolphin x64 ver 2609) using Orca netcode: the emulator saves the gamestate each frame and rewinds as necessary. Currently Windows only.



## How To Play:
1. Download the Subspace .zip from Releases, extract it.
2. Get a Brawl file.
3. Drag it into Subspace.
4. Click NetPlay button.
5. Host or connect.

Note: If you've never used a GameCube Controller USB Adapter on your computer, you will need:
- [Zadig](https://zadig.akeo.ie/)
- [Tutorial](https://dolphin-emu.org/docs/guides/how-use-official-gc-controller-adapter-wii-u/)

**To build it yourself:** Download this source, then run `build-subspace.bat` to create the .exe (make sure you have Visual Studio 2026 with the "Desktop development with C++" workload). See "Optional" section near end for instructions on incorporating ffmpeg.





## Features

### Gameplay
- Supports up to 4 player games
- Casual/Ranked matchmaking
- No tripping
- Random input delay fix
- Default rules set to 3 stock, 8 min, Team Attack on
- Moves stale in Training Mode [offline only]
- Spectate rooms
- With Friends Tournament Mode for 2/3 and 3/5 matches with built-in striking/bans/MK clause
- View hitboxes/hurtboxes/angles/ECB anywhere offline, in Training Mode online (they're displayed to everyone in the room too); adjustable using in-game controls or hotkeys, and can be displayed in replays

### Replays
- All games are automatically recorded and saved as .sse files and use an organized file system so you can easily find any game provided you have some idea of the month/day/year you played it, or even just who you played with
- Easy to use: Simply double-click the .sse file to watch a replay--Subspace links itself to .sse files automatically
- Replays are stored using the same method the Wii does, so they're extremely light on memory--meaning you won't run out of space for millions of years
- Replays preserve your NetPlay Display Name, in-game tag, game winner(s), stage, character colors, IRL date/time, in-game time, and stock counts
- Full controls: +/-10 second skips, frame by frame, rendering to videos, clipping
- See "Changes from Dolphin" for more info on replay storage

### QoL 
- Custom controls on CSS (press Y), edit existing tags (Z), and toggle rumble (X) [NetPlay only]
- Tags save between NetPlay sessions/each player gets his own tag list [NetPlay only]
- Sfx/music slider locked [NetPlay only]
- Boots to main menu (skips safety info/etc.) [offline]; boots directly to CSS [NetPlay]
- Faster load times on menus--in match load times emulate disc
- Disable Music option in Audio Settings
- NetPlay/Replay/Spectator boot screens indicate load progress
- Custom texture support streamlined

### Connections
- Buffer is automatically calculated (High/Average/Low methods) with optional overrides for a minimum room buffer, your buffer, or rollback frames
- Improved memory saving/reading/input handling allows for fewer + cheaper rollbacks, and thus lower buffer
- Connection indicator in top left uses Brawl's classic icon; also displays the numerical value of your ping with the slowest player in the room (e.g. in a 1v1 it's with your opp, in a 2v2 it could be with any of the other 3 players)
- Connection indicators for every other player in the room so you can see how it is from their end(s)
- "Connect directly with other players" option in Settings allows for smoother connections (Right now there is no reason to turn it off--when Matchmaking goes live, turning off this option will force your inputs through the server rather than sending them directly to your opponent(s).)

### Extra
- Works with both (unmodified) USA Rev 1 and Rev 2 discs (currently only tested with .iso format)
- Fully unlocked save/included Gecko codes for identical offline play (includes a backup "everything unlocked" code in case save file is corrupted/missing)
- Added the songs Boss Battle Song 1 to Battlefield, Boss Battle Song 2 to FD, DJ KK to Smashville, and Online Practice Stage/Coin Launcher/Tournament Grid to Menu
- The main menu's Wi-Fi button functionality is restored, and With Friends/With Anyone lead to the CSS (irrelevant for now, will matter for future matchmaking) [NetPlay only]
- Use JP Voices option in Audio Settings (requires jp-voices.brsar--not included)


## Changes From Dolphin
- Simply drag your Brawl disc image into Subspace and you're ready to play--so easy! (You can still double-click to choose the file directory yourself if you'd like, or choose the filepath in Settings->Paths)
- GameCube Controller Adapter is now the default option in Controller Settings
- NetPlay button is now on the main menu
- "Connection Type" now defaults to "Traversal Server"
- "NetPlay" tab in Settings that lets you adjust all the new NetPlay displays/options
- NetPlay Display Names/opponent connection indicators are now shown in-game; by default they are displayed below the damage HUD, but there are a few other cool options you can try. You can also turn them off entirely--they fade when the damage HUD fades and disappear when paused so they never get in the way
- A player whose connection has been lost may rejoin if the host clicks "Start" again--no need to close the game window and restart (does not currently work mid-game)
- Full Replays/Renders/Clips submenus with lots of filter/organization options


## NetPlay/Rollback Limitations
- Wiimote + Nunchuk not supported
- Ports may not be reassigned while the game window is open


## Future Plans
- Linux/Mac support
- Wiimote + Nunchuk support
- Allow disconnected player(s) to rejoin mid-game and not just on menus 
- Fix bugs


## Bugs
- Changing specific Display Name Settings while the game window is open causes certain immaterial HUD textures to stay hidden once they're disabled--closing and reopening the window fixes this
-Player 3/4 can't join if the game was started with only 2 players initially, only drop
-Replays before version 1.1.0 will desync. View them with Subspace-1.0.10 if you want to record.
- "Solo" modes (Classic, All-Star, etc.) only accept A presses on the CSS if there are 2 players (therefore, Training mode does not work); this glitch is NOT present for offline play--so you can still use Training Mode, or play Boss Battles by yourself if you really want to


## Optional
**For replay clips (FFmpeg + x264):** the build uses the folder `Externals\FFmpeg-x264\x64` when it exists. It is not part of this source (about 50 MB); without it the build still works, without the Clip button in replays. To create it:
1. Get vcpkg into a folder whose path does not hold your Windows user name, since the libraries record the path they were built in: `git clone https://github.com/microsoft/vcpkg C:\vcpkg`, then run `C:\vcpkg\bootstrap-vcpkg.bat`.
2. Create `C:\vcpkg\triplets\x64-windows-static-md-rel.cmake` with these four lines: `set(VCPKG_TARGET_ARCHITECTURE x64)`, `set(VCPKG_CRT_LINKAGE dynamic)`, `set(VCPKG_LIBRARY_LINKAGE static)`, `set(VCPKG_BUILD_TYPE release)`.
3. Make a cut-down FFmpeg recipe, so only what clips use is built (the x264 and AAC encoders, the mp4 writer, file output): copy `C:\vcpkg\ports\ffmpeg` to `C:\vcpkg-overlay\ffmpeg`, and in its `portfile.cmake` add ` --disable-everything --enable-encoder=libx264 --enable-encoder=aac --enable-muxer=mp4 --enable-protocol=file` to the end of the first `set(OPTIONS "...")` line, inside the quotes. Without this step the build also works, with every codec included and `SubspaceNoGUI.exe` about 20 MB larger.
4. In `C:\vcpkg` run `vcpkg install "ffmpeg[core,avcodec,avformat,swscale,swresample,x264,gpl]:x64-windows-static-md-rel" --overlay-ports=C:\vcpkg-overlay --no-binarycaching` (one time, a few minutes).
5. Copy `include` and `lib` (without `lib\pkgconfig`) from `C:\vcpkg\installed\x64-windows-static-md-rel` into `Externals\FFmpeg-x264\x64`.
6. Build Subspace, make a clip in a replay and check it plays: a piece missing from the cut-down build shows up when a clip is made, not when building.
Last made on 2026-12-17 with FFmpeg 9.1 and x264 build 165.


## Credits/Licenses
- **[Dolphin](https://github.com/dolphin-emu/dolphin)**: the emulator Subspace is built on.
- **YouGame's Orca**: the rollback netcode Subspace is a fork of.
- **[Brawlback](https://github.com/Brawlback-Team)**: Orca's first prototype was a fork of Brawlback's Dolphin rollback branch. Orca uses its Brawl memory addresses and findings, and one block in `Source/Core/Core/HW/Memmap.cpp` follows its code (credited there). Additional code built upon: Dual-core graphics FIFO, skipping-render register loads, texture memory (TMEM) rollback, EFB copying into game RAM, VI timing guard, snapshot memory skipping.
- **[Brawlonline.net](https://github.com/sarahkittyy/brawlonline.net)**: Parts of the frame-end present code adapted, test code for TextureCacheBase::CopyEFBForPresent (unused for gameplay), ping ranges for auto buffer, and `GameplayRegion.h`, `LoopTop.h` and `MatchSync.h` in `Source/Core/Core/Rollback`.
- **Fonts:** [Liberation Serif](https://github.com/liberationfonts/liberation-fonts) (SIL Open Font License 1.1) and Roboto (Apache License 2.0); license files are in `Sys/Subspace/Fonts`.
- **[FFmpeg](https://ffmpeg.org)** and **[x264](https://www.videolan.org/developers/x264.html)**: replay clips (mp4), when Subspace is built with `Externals\FFmpeg-x264`. FFmpeg (9.1, built with its GPL parts enabled) and x264 (build 165) are both used under the GNU General Public License, version 2 or later. The full license text is [LICENSES/GPL-2.0-or-later.txt](LICENSES/GPL-2.0-or-later.txt), which ships in the `Licenses` folder. Their source code: [ffmpeg.org](https://ffmpeg.org) (release 9.1) and [x264](https://www.videolan.org/developers/x264.html).
- **License:** like Dolphin, GPL-2.0-or-later, with per-file SPDX tags; in aggregate the repository is GPLv3-compatible ([COPYING](COPYING), [LICENSES/](LICENSES)).

Subspace is not affiliated with or endorsed by the Dolphin project, YouGame, Brawl Online (Project+ / Project Melee / P+ / PM), Brawlback, or Nintendo.
