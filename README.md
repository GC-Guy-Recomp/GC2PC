# gc2pc: GameCube to PC

**gc2pc turns your own GameCube games into native Windows programs.** It uses static recompilation: each game's PowerPC code is
translated into C and compiled into a normal `.exe`. No emulator runs while you play.

You bring your own games and BIOS files. **Nothing from Nintendo or from any game is included in this repository or its downloads.**

**USA versions only.** gc2pc works with the USA (NTSC-U) releases of GameCube games, whose game ID has `E` as its fourth letter (for example `GALE01`), and with USA Game Boy, Game Boy Color and Game Boy Advance games. European (PAL) and Japanese versions are not supported yet.

Current version: **3.1.1** · Windows 10/11 (64-bit) · early test build

This is a passion project that I've wanted as a reality for most of my adult life. The Gamecube has always been my favorite console and I've always wanted to play my games on pc. I've been working with Claude for months on making a universal re-compiler for every game on the system, but I'm also the only one who has been testing these games. Progress has been a little slow, but I feel like now it's at the point where other people can finally enjoy some of their childhood classics, but in a more modern experience. I work on this when I can and any feedback is appreciated. The more feedback, the sooner I can make this completely universal. I recommend using the Gamecube Menu launcher while using this program for the best experience. Enjoy! 



## Contents
- [Recent changes](#recent-changes)
- [What you get](#what-you-get)
- [What you need](#what-you-need)
- [Setup](#setup)
- [Converting and playing games](#converting-and-playing-games)
- [The GameCube Menu (BIOS launcher)](#the-gamecube-menu-bios-launcher)
- [BIOS files](#bios-files)
- [Game Boy games](#game-boy-games)
- [In-game settings and controls](#in-game-settings-and-controls)
- [Controllers and DualSense](#controllers-and-dualsense)
- [RetroAchievements](#retroachievements)
- [Texture packs](#texture-packs)
- [Saves and memory cards (from Dolphin)](#saves-and-memory-cards-from-dolphin)
- [DLSS setup (optional)](#dlss-setup-optional)
- [Game compatibility](#game-compatibility)
- [Still in progress](#still-in-progress)
- [Reporting a problem](#reporting-a-problem)
- [Credits and licences](#credits-and-licences)

## Recent changes
**3.1.1**
- **RetroAchievements:** earn achievements in your GameCube games (Casual mode). See [RetroAchievements](#retroachievements).
- **Controllers page:** choose who is player 1-4, calibrate your sticks, and set a PlayStation controller light colour for every game
  or for each game. There are now 17 colours, including purple. See [Controllers and DualSense](#controllers-and-dualsense).
- **DualSense adaptive triggers:** L2 and R2 push back before the full press, like the click at the bottom of a GameCube trigger,
  and can rumble when the game rumbles.
- **Plug-and-play controllers:** the controller you press in the GameCube Menu becomes player 1, and the Controllers window
  finds every connected controller by itself.
- **Create memory cards:** make a new, empty memory card and insert it into slot A or slot B for every game, like on a console.
- **Game Boy games:** more of each game is converted ahead of time, including code that a game copies into memory, so fewer games
  go to a black screen. If a game still reaches a part that wasn't converted, the Game Boy Player says so on the screen.
  Converting the game again adds that part.
- **Game Boy Player:** fixed the "Game Boy Player is not attached" message followed by a crash.
- **Texture packs:** the package now has a `gc2pc\TexturePacks` folder.
- **Game fixes:** Shadow the Hedgehog is no longer stretched at 48:9. Ocarina of Time and Majora's Mask in Zelda: Collector's
  Edition are no longer stuck at 4:3. Mario Power Tennis's black boot graphics, squashed players and flashing shadows are fixed.

**Convert your games again after updating** (Game Boy games too) so they get these changes.

## What you get
- **Native Windows versions of your GameCube games.** Each converted game has its own `.exe` and its own settings and save folder.
- **Widescreen, up to 48:9 (triple monitors).** The view is widened and the HUD stays in the 4:3 middle.
- **Any resolution and refresh rate**, plus frame generation, HD texture packs and an FPS counter.
- **Keyboard or controller**, with button mapping, player assignment, stick calibration and DualSense adaptive triggers.
- **RetroAchievements** in Casual mode.
- **An in-game menu (F1)** you can open at any time.
- **The GameCube Menu.** It is the console's own start-up menu, made from your BIOS, used as a launcher with disc art for your games.
- **Game Boy, Game Boy Color and Game Boy Advance games** through the Game Boy Player.
- **Optional NVIDIA DLSS** anti-aliasing and upscaling.

## What you need
- **PC:** Windows 10 or 11, 64-bit, with a graphics card that supports Vulkan or DirectX 12. 16 GB of memory is recommended for converting.
- **Disk and internet:** about 15 GB of free space and an internet connection for the first conversion. gc2pc downloads its build tools then.
- **Your own USA GameCube games:** `.iso` or `.gcm` disc images, or discs you extracted with Dolphin (a folder with `sys` and `files`).
- **BIOS files (optional):** your own dumps, for the GameCube Menu and Game Boy games. See [BIOS files](#bios-files).

## Setup
1. **Get gc2pc.** Download `gc2pc_portable_X.X.X.zip` from the [Releases](../../releases) page and unzip it anywhere, such as `C:\Games\gc2pc`.
2. **Keep the folder layout.** The folders must stay next to each other:
   ```
   gc2pc_portable_X.X.X\
     BIOS\GameCube  BIOS\GBA  BIOS\GBC  BIOS\GB   your BIOS files (each folder has a note saying which file goes there)
     Roms\GC  Roms\GBA  Roms\GBC  Roms\GB         your games
     DLSS\                                         optional: your neural-rendering files (see DLSS setup)
     gc2pc\                                        the program
   ```
3. **Add your files.** Put your games in `Roms\...` and your BIOS files in `BIOS\...`.
4. **Open the launcher.** Double-click `gc2pc\gc2pc.bat`.
   The first time, it installs the build tools it needs: Python, Git, CMake, and Visual Studio 2022 Build Tools with Clang.
   Windows asks once for administrator rights. If `winget` is missing, install those four tools yourself and start again.

## Converting and playing games
1. **Add games.** In the launcher, click **Add game folder...**, which finds every game in a folder, or **Add disc image...** for one game.
2. **Wait for conversion.** A console window converts the games.
   - The first conversion takes 30 to 90 minutes. Later ones are much faster.
   - Two games convert at the same time by default. Change this in `gc2pc\convert.ini` with `parallel_games`.
3. **Play.** Double-click a game marked **Ready** in the list. Each game also gets a `Play - <game>.bat` you can use directly. You may also use the new .exe file itself. 
4. **After a gc2pc update, convert your games again** so they get the fixes.

The launcher's **Compatibility** column shows how each game did in the developer's last test.

**Universal settings** in the launcher sets options for every converted game at once: resolution, aspect ratio, DLSS,
frame generation and more. Each game can still change its own settings in its F1 menu.

## The GameCube Menu (BIOS launcher)
This is the console's own start-up menu, with the spinning cube and the menu cube, used as a launcher. It is made from **your**
GameCube BIOS, so it is never shipped with gc2pc.

### Making it
1. Put your GameCube BIOS dump in `BIOS\GameCube`. See [BIOS files](#bios-files).
2. Double-click `gc2pc\Make GameCube Menu.bat` and choose the BIOS file.
   It is converted like a game and becomes `gc2pc\GameCubeMenu.exe`.
3. Start it with `gc2pc\Play - GameCube Menu.bat`.

### Using it
The BIOS menu works as on a GameCube (Game Play, Options, Calendar, Memory Card), with these changes:

| Where | Button | What it does |
|---|---|---|
| Main menu | **A** on the middle of the cube | Opens **Games**: your converted games as discs or box art |
| Main menu | **X** | Opens **Launcher Settings** (see below) |
| Games | **A** | Spins the disc and puts it in the drive. Game Play shows its banner; press **Start** there to begin |
| Games | **Start** | Plays the game at once |
| Games | **B** | Goes back |
| Games | **L / R** | Jumps by letter |
| Games | **Z** | List options: disc, 2D or 3D box art, carousel or grid |
| Games | **X** on a box | Opens the game case |
| Games, on the Game Boy Player disc | **Y** | Game Boy lists: Game Boy Advance, then Game Boy Color, then Game Boy |

**Launcher Settings** has the gc2pc tools:
- convert games, and add a game folder or a disc image;
- universal settings and texture packs;
- download game art (front cover, 3D box and disc, by game ID from GameTDB), and choose how games are shown;
- **Game Boy games:** choose BIOS files and convert the Game Boy games;
- **ROM folders:** each system's games folder (GameCube, GBA, GBC, GB).
  The defaults are `Roms\GC`, `Roms\GBA`, `Roms\GBC` and `Roms\GB`;
- **Memory card in slot B:** insert a different card, either a Dolphin card image or a folder of `.gci` saves.

**Memory Card** is the BIOS's own card screen. Slot A holds the saves of every converted game; slot B holds the card you inserted.

The disc you put in last stays in the drive when you close and restart the menu, as on a GameCube.

## BIOS files
You need these only for the features listed in the third column. Dump them from your own hardware. They are never included or downloaded.

| Folder | File | Size | Used for | Needed? |
|---|---|---|---|---|
| `BIOS\GameCube` | GameCube BIOS (IPL), for example `gc-ntsc-12.bin` | 2 MB (2,097,152 bytes) | The GameCube Menu | Only for the GameCube Menu |
| `BIOS\GBA` | `gba_bios.bin` | 16 KB (16,384 bytes) | Game Boy Advance games in the Game Boy Player | For GBA games |
| `BIOS\GBC` | `gbc_bios.bin` | 2,304 bytes | Game Boy Color and Game Boy games in the Game Boy Player | For GB / GBC games |
| `BIOS\GB` | `gb_bios.bin` | 256 bytes | "Original green" colours for Game Boy games | Optional |

GameCube games themselves don't need a BIOS file.

## Game Boy games
- **Set up the Game Boy Player first.** Game Boy games play inside the **Game Boy Player Start-Up Disc**, so convert that disc like any GameCube game.
- **Add the games.** Put USA `.gba`, `.gbc`, `.gb` or `.sgb` files in `Roms\GBA`, `Roms\GBC` or `Roms\GB`.
  A save with the same name (`.sav`) next to a game is used.
- **Convert them.** In the GameCube Menu, go to **Launcher Settings > Game Boy games**, choose your BIOS files and convert the Game Boy games.
- **Play.** In **Games**, put the cursor on the Game Boy Player disc and press **Y** to open the Game Boy lists.
  **A** puts a cartridge in and **Start** plays it.
  In the Player, **Z > Change Game Pak** goes back to the list.
- **"This part of the game isn't converted yet":** a few parts of a game can only be found while it is played. When a game reaches
  one, the Player shows this message instead of a black screen and notes the place in `learned.txt` in the game's folder.
  Convert the game again (**Launcher Settings > Game Boy games > Convert**) and that part is added.

## In-game settings and controls
**F1** (or **L1** on a controller) opens the settings menu at any time:
- **Display:** resolution, aspect ratio (including widescreen up to 48:9), frame rate, fullscreen
- **Graphics:** HD textures, frame generation, DLSS, FPS counter
- **Sound and input:** volume, rumble, controller layout, player assignment
- **Reset System**

**Keyboard**

| Key | GameCube | Key | GameCube |
|---|---|---|---|
| W A S D | Control stick | Arrow keys | D-pad |
| Space | A | Left Shift | B |
| E | X | Q | Y |
| Z | Z | 1 / 3 | L / R |
| Enter | Start | I J K L | C-stick |

**Files for each game** (inside `gc2pc\Ports\<game>\`)
- **Settings:** `<Game>.ini`
- **Saves:** `saves\`
- **Log:** `<Game>.log`

**Frame generation** (F1 > Frame generation) makes an extra frame between each two of the game's.
It needs a display refresh rate at least twice the game's frame rate, for example 120 Hz for a 60 fps game.

## Controllers and DualSense
Controllers are plug and play: Xbox, PlayStation, Switch Pro and other controllers work without Steam or extra drivers.

**The Controllers page:** in the launcher, click **Controllers**. In the GameCube Menu, open **Launcher Settings > Controllers...**.
The launcher's window finds the controllers that are plugged in when it opens. Plug one in later, then press **Refresh**.
- **Players 1-4:** **Auto** makes the controller you used last player 1. You can also choose a controller for each player.
  In the GameCube Menu, pressing a button on any controller makes it player 1.
- **Calibrate sticks:** let go of both sticks, then roll them around their edges a few times. This fixes sticks that don't reach
  the edge or drift.
- **Light colour (PS4 and PS5 controllers):** a default colour, and a colour for each game, for example green for Luigi's Mansion.

**DualSense (PS5) adaptive triggers:**
- **Trigger click:** L2 and R2 push back from early in the pull until near the bottom, then give way where the full press counts.
  This works like the click at the bottom of a GameCube trigger. Change it in **F1 > DualSense trigger click**:
  Off / Light / Medium / Strong.
  Some games use a light half-press, such as FLUDD in Super Mario Sunshine or drifting in Mario Kart. For those, you may prefer Off.
- **Rumble in triggers:** when the game rumbles, a trigger you're holding vibrates too. Turn it off in
  **F1 > DualSense rumble in triggers**.
- The effects stop while the F1 menu is open and when the game closes.
- If Steam is running, turn Steam Input off for the DualSense, or Steam takes over the controller.
- Convert your games again to get these features.

## RetroAchievements
[RetroAchievements](https://retroachievements.org) is a free community website that adds achievements to classic games. You earn
them while you play, and they show on your profile there. gc2pc uses RetroAchievements' own library, and it plays in
**Casual mode** only. Hardcore mode isn't available in gc2pc.

**How to add it**
1. **Make a free account** at [retroachievements.org](https://retroachievements.org).
2. **Sign in from gc2pc.** In the launcher, click **RetroAchievements**, or in the GameCube Menu open
   **Launcher Settings > RetroAchievements...**. Enter your user name and password.
   gc2pc keeps only your user name and a sign-in token, in `gc2pc\retroachievements.ini`. Your password is never saved.
   Don't share that file. **Sign out** is in the same window.
3. **Convert your games again** if you converted them before version 3.1.1.
4. **Play.** When a game that has achievements starts, a pop-up shows how many you have. Unlocked achievements pop up in the
   bottom-right corner.

**In a game:** **F1 > RetroAchievements** lists the game's achievements and your progress. You can also turn the pop-ups off there,
or turn RetroAchievements off (from the game's next start).

**If a game says "Unknown game":** RetroAchievements doesn't recognise that copy of the game. The game's log
(`gc2pc\Ports\<game>\<Game>.log`) shows its disc hash on a line starting with `[ra]`. Compare it with the hashes on the game's
page at retroachievements.org.

## Texture packs
gc2pc uses HD texture packs made for Dolphin, unchanged.
1. **Get a pack for the USA version of your game.** Its files are named like `tex1_128x128_<numbers>_14.png`, as PNG or DDS. Packs made for European or Japanese versions don't match.
2. **Put it in `gc2pc\TexturePacks\`,** one folder per game named by its game ID, for example `gc2pc\TexturePacks\GALE01\` for Super Smash Bros. Melee. Subfolders inside it are fine.
   If you already use the pack in Dolphin, copy its folder from Dolphin's `Load\Textures\` (in Dolphin: **File > Open User Folder**).
3. **Turn it on.** Start the game and open **F1 > HD textures**. It shows how many textures were found and turns the pack on or off.

New textures load in the background, so they can appear a moment after a scene starts.

## Saves and memory cards (from Dolphin)
Each converted game keeps its saves as Dolphin-style `.gci` files in `gc2pc\Ports\<game>\saves\`, so saves move between gc2pc and Dolphin both ways.

**Single saves (.gci files)**
1. In Dolphin, open **Tools > Memory Card Manager**, select the save and click **Export**. That gives you a `.gci` file.
   If Dolphin is set to use GCI folders, the files are already there: `GC\USA\Card A\` in Dolphin's user folder (**File > Open User Folder**).
2. Copy the `.gci` files into that game's `saves` folder, for example `gc2pc\Ports\<game>\saves\`. Create the `saves` folder if it isn't there yet.
3. Start the game. The save is on its memory card.

To use a gc2pc save in Dolphin, copy the `.gci` file the other way and use **Import** in Dolphin's Memory Card Manager.

**Creating a memory card**
1. In the GameCube Menu, open **Launcher Settings > Memory cards... > Create a memory card**. In the launcher, use the
   **Memory cards** window.
2. gc2pc makes an empty 2043-block card, `gc2pc\MemoryCards\Memory Card 1.raw`, in Dolphin's card format.
3. Choose where to insert it: **Slot A**, **Slot B** or **Neither**. A card in a slot is used by every game, as on a console.
   With no card in slot A, each game keeps its saves in its own `saves` folder.

**A whole Dolphin memory card**
1. In the GameCube Menu, open **Launcher Settings > Memory card in slot B** and choose your Dolphin card image, for example `MemoryCardA.USA.raw` from the `GC` folder in Dolphin's user folder. A folder of `.gci` saves works too.
2. Open **Memory Card** in the GameCube Menu. Slot B shows the Dolphin card, and slot A holds your converted games' saves.
3. Copy the saves you want from slot B to slot A. Each one goes into the `saves` folder of its own game.

The Dolphin card file itself is never changed.

**Game Boy saves:** put the `.sav` file next to the game, with the same name, in `Roms\GBA`, `Roms\GBC` or `Roms\GB`.

## DLSS setup (optional)
DLSS anti-aliasing and upscaling need an **NVIDIA RTX** graphics card.

1. **Run DLSS Setup.** Double-click `gc2pc\DLSS Setup.bat`, or in the launcher choose **Universal settings > DLSS Setup...**. It:
   - checks your graphics card;
   - uses gc2pc's own build of ReShade 6.8.0 (made from ReShade's source; if it's missing, the setup builds it once in a few minutes);
   - downloads NVIDIA's DLSS file (`nvngx_dlss.dll`) from NVIDIA's own GitHub, plus DLSS5-Feeder and the LumeniteFX shaders
     from their authors' GitHub pages, and checks every file;
   - puts it all into `gc2pc\dlss_pack\` and into every game you've converted. Games you convert later get it too.
2. **Turn it on.** In a game, choose **F1 > DLSS Settings > DLSS: On** and restart the game, or turn on **Universal settings > DLSS** for every game.
   With DLSS on, the game switches to DirectX 11 by itself.

The setup's log is `gc2pc\dlss_setup.log`.

### Neural rendering (DLSS 5): optional, your own files
The **F1 > DLSS Settings > Lighting** option needs two files that gc2pc does **not** include, download or modify:
- **`nvngx_dlssnr.dll`:** NVIDIA's DLSS 5 neural-rendering runtime, version 310.8.0 or newer, about 160 MB.
- **`renodx-dlss5.addon64`:** the RenoDX DLSS 5 ReShade add-on. gc2pc's Lighting settings are made for v4.7.

Which file to use depends on your card:
- **RTX 50 series:** the signed NVIDIA file that comes with a game you own that supports DLSS 5 works.
  DLSS Setup looks for it in your game libraries and asks before copying it.
- **RTX 20/30/40 series:** NVIDIA's file only runs neural rendering on RTX 50 cards.
  Modified versions for older cards exist, but neither NVIDIA nor gc2pc makes or supports them. Use them at your own risk.

To add the files, put them in the `DLSS\` folder (or pick them when DLSS Setup asks), then run DLSS Setup again.
Without them everything else works, including DLSS anti-aliasing and upscaling. F1 shows which file is missing.

> **Driver note:** RenoDX DLSS 5 versions older than v6, including v4.7, are reported to fail with NVIDIA drivers 616.64 and newer.
> If neural rendering stops working after a driver update, go back to an older driver. DLSS anti-aliasing and upscaling aren't affected.

## Game compatibility
These results come from the developer's own testing. Your results may differ.
The **48:9** column shows how well widescreen up to triple monitors works: **Yes**, **Partial** or **No**.

97 games tested: **23** fully working, **64** playable, with known issues, **10** partly working.

### Fully working (23)
No known problems in the developer's tests.

| Game | ID | 48:9 |
|---|---|---|
| Burnout | `GBOE51` | Yes |
| Burnout 2 - Point of Impact | `GB4E51` | Yes |
| Capcom vs. SNK 2 EO | `GEOE08` | Yes |
| Chibi-Robo! Plug into Adventure! | `GGTE01` | Partial |
| Crash Nitro Kart (USA) | `GCNE7D` | Yes |
| Disney-Pixar The Incredibles | `GICE78` | Yes |
| Dragon Ball Z - Budokai (USA) | `GD7E70` | Yes |
| Legend of Zelda, The - The Wind Waker | `GZLE01` | Yes |
| Nickelodeon SpongeBob SquarePants - Lights, Camera, Pants! | `GQQE78` | Yes |
| Pac-Man World Rally (USA) | `G89EAF` | Yes |
| Pikmin 2 | `GPVE01` | Yes |
| Rampage - Total Destruction | `GXNE5D` | Yes |
| Simpsons, The - Hit & Run (USA) | `GHQE7D` | Yes |
| Sonic Riders | `GXEE8P` | Yes |
| Soulcalibur II | `GRSEAF` | Yes |
| Spyro - Enter the Dragonfly | `GS8E7D` | Yes |
| Super Smash Bros. Melee (v1.02) | `GALE01` | Yes |
| Swingerz Golf | `GWGE4F` | Yes |
| Tiger Woods PGA Tour 2005 (Disc 2) | `G5TE69` | Yes |
| Viewtiful Joe | `GVJE08` | Yes |
| WarioWare, Inc. - Mega Party Game$! | `GZWE01` | Partial |
| Worms 3D | `GWMP8P` | Yes |
| Yu-Gi-Oh! - The Falsebound Kingdom | `GYFEA4` | Yes |

### Playable, with known issues (64)
You can play these; the notes say what is still wrong.

| Game | ID | 48:9 | Known issues |
|---|---|---|---|
| Animal Crossing | `GAFE01` | Partial | Widescreen pop-in fix doesn't work |
| Backyard Sports - Baseball 2007 | `GA7E70` | Partial | Character image isn't displayed in ui that shows character info when in gameplay. |
| Beach Spikers - Virtua Beach Volleyball | `GBSE8P` | Yes | Some shadow pop-ins. Widescreen pop-in fix not working |
| Billy Hatcher and the Giant Egg | `GEZE8P` | Yes | Widescreen pop-in fix doesn't work |
| Call of Duty 2 - Big Red One (USA) | `GQCE52` | Partial | Game crashed when loading gameplay. |
| Crash Bandicoot - The Wrath of Cortex | `GCBE7D` | Partial | Framerate drops in levels. Widescreen pop-in fix not working. |
| Crash Tag Team Racing | `G9RE7D` | Partial | Some frame rate drops in gameplay. Widescreen pop-in fix not working. |
| Dave Mirra Freestyle BMX 2 | `GBXE51` | Yes | The boot videos and graphics in-game are a little darker than they should be. |
| Digimon Rumble Arena 2 | `GD6EB2` | Yes | Graphics popin just passed the 4:3 area when playing in 48:9. |
| Digimon World 4 | `GDJEB2` | Partial | Character models don't fit in the menu when in 48:9. |
| Dragon Ball Z - Budokai 2 | `GZ3E70` | Yes | Some UI elements are stretched out in 48:9. |
| Ed, Edd n Eddy - The Mis-Edventures (USA) | `GE9E5D` | Partial | Framerate drops in gameplay. Widescreen pop-in fix not working. |
| F-Zero GX | `GFZE01` | Partial | Main menu has many glitchy, flashing and missing graphics. Huge frame drops and stuttering in gameplay. Black screen during gameplay. |
| Fire Emblem - Path of Radiance | `GFEE01` | Partial | Some screens are solid white on the right. |
| Game Boy Player Start-Up Disc | `UGPE01` | Yes | Some Game Boy games have poor audio. If a game reaches a part that was not converted yet, the Player says so on the screen; converting the game again adds that part. |
| Godzilla - Destroy All Monsters Melee | `GZDE70` | Yes | Graphics popin just passed the 4:3 area when playing in 48:9. |
| Harvest Moon - A Wonderful Life | `GYWEE9` | Yes | Widescreen pop-in fix not working |
| Harvest Moon - Another Wonderful Life | `G4GEE9` | Yes | Graphics popin just passed the 4:3 area when playing in 48:9. |
| Kirby Air Ride | `GKYE01` | Partial | With widescreen pop-in fix: in gameplay, the map isn't in the 4:3 area and arrows over machines aren't staying over the machines. |
| Legend of Zelda, The - Collector's Edition (USA) | `PZLE01` | Yes | Some graphics are incorrect in LoZ and AoL. |
| Legend of Zelda, The - Twilight Princess (USA) | `GZ2E01` | Partial | Some graphical errors in the main menu and gameplay. Ghosting effect around characters when in game play. In gameplay, the map is stretched out when in 48:9. |
| LEGO Star Wars II - The Original Trilogy | `GL7E64` | Yes | Widescreen pop-in fix does not work |
| Luigi's Mansion | `GLME01` | Partial | When navigating the save files, the audio is shortened and glitched. UI elements don't match up quite right on the menu when not in a 4:3 aspect ratio. |
| Madagascar | `GGZE52` | Partial | A vertical line down the middle in 48:9 but it looks mostly fine in 4:3. |
| Madden NFL 08 | `GQ8E69` | Yes | EA boot video is mostly green. Players are darker than they should be when in a match. |
| Mario Golf - Toadstool Tour (USA) | `GFTE01` | Yes | Missing or incorrect graphics. |
| Mario Kart - Double Dash!! | `GM4E01` | Yes | Widescreen pop-in fix not working |
| Mario Party 4 (USA) (v1.01) | `GMPE01` | Yes | Graphics popin just passed the 4:3 area when playing in 48:9. |
| Mario Power Tennis (v1.01) | `GOME01` | Partial | Crashed on a second boot. Score display is darker than it should be. |
| Mario Superstar Baseball | `GYQE01` | Partial | Widescreen pop-in fix not working. |
| Mat Hoffman's Pro BMX 2 | `GMHE52` | Partial | Graphics popin just passed the 4:3 area when playing in 48:9. |
| Mega Man - Network Transmission | `GREE08` | Partial | Frame rate is half when in levels. |
| Metroid Prime (USA) (v1.02) | `GM8E01` | Yes | In game models aren't the right lighting like black meteors, the dark ship, and samus looks dark. |
| Metroid Prime 2 - Echoes | `G2ME01` | Partial | Graphical pop-ins during gameplay. Graphics popin just passed the 4:3 area when playing in 48:9. |
| Naruto Clash of Ninja 2 | `GNUEDA` | Yes | Zooms passed the first screen during boot. |
| NCAA College Basketball 2K3 | `GNKE8P` | Partial | Crashes just before the main menu. |
| NFL Blitz 2003 (USA) | `GO3E5D` | Yes | Huge audio stutters in the main menu. |
| NFL Blitz Pro (USA) | `GFVE5D` | Yes | Graphical popins outside the 4:3 area when playing in 48:9. |
| Nickelodeon Jimmy Neutron - Boy Genius - Attack of the Twonkies | `GJYE78` | Partial | Crashed when loading gameplay. |
| Nickelodeon SpongeBob SquarePants - Battle for Bikini Bottom | `GQPE78` | Yes | Weird shadows in game play. Graphics would popin and disappear when using 48:9. |
| Nickelodeon SpongeBob SquarePants - The Movie | `GGVE78` | Partial | Loading gameplay takes many minutes. Weird shadows in game play. Widescreen pop-in fix not working. |
| Paper Mario - The Thousand-Year Door | `G8ME01` | Partial | With widescreen pop-in fix, the ui is slightly off when in a battle. |
| Pikmin | `GPIE01` | Yes | Zooms passed the nintendo logo at boot. |
| Pokemon Colosseum | `GC6E01` | Yes | Some pokemon models like Sharpedo are weirdly textured. |
| Pokemon XD - Gale of Darkness (USA) | `GXXE01` | Yes | Move animations such as shadow ball produce weird lines. Some pokemon have weird textures like Claydol or Sharpedo. |
| Shadow The Hedgehog | `GUPE8P` | Partial | Main menu doesn't reach the bottom of the screen. Blurry white bar on the top and sides of the screen when in gameplay. |
| Shonen Jump's One Piece - Grand Adventure (USA) | `GOQEAF` | Yes | Framerate is a bit lower than it should be. |
| Shrek 2 (USA) | `G3RE52` | Yes | At the start of gameplay, the cutscene background is solid white. Characters pop-in when getting into gameplay. |
| Sonic Heroes | `G9SE8P` | Yes | Graphical glitches when in game play. |
| Spider-Man 2 | `GK2E52` | Partial | no alphabet showing in main menu keyboard. Crashed when going into gameplay. |
| Spyro - A Hero's Tail (USA) | `G5SE7D` | Partial | Froze on the main menu. |
| SSX 3 | `GXBE69` | Yes | Graphical issues on boot videos. |
| SSX Tricky | `GSTE69` | Partial | No graphics during boot sequence videos, but the audio continues. Shadows are too big when in 48:9. |
| Star Fox Assault | `GF7E01` | Yes | Character images are missing in the text boxes while in game. |
| Super Mario Strikers | `G4QE01` | Partial | Loading screen shows 2 loading bars. Stadium video when starting a match is mostly a blue color with widescreen popin fix enabled. |
| Super Mario Sunshine | `GMSE01` | Yes | Reflections on the water aren't quite right. Widescreen pop-in fix stops working as well after picking up FLUDD - Other characters will pop-in after getting FLUDD. |
| Super Monkey Ball (USA) | `GMBE8P` | Partial | Map isn't within the circle it should be when in levels in 48:9. Widescreen pop-in fix not working. |
| Super Monkey Ball 2 (USA) | `GM2E8P` | Partial | Many graphical glitches in game play. Many graphical glitches in main menu. |
| Tak and the Power of Juju | `GJUE78` | Partial | Boot videos are stretched out in 48:9. Widescreen pop-in fix not working. |
| The Fairly OddParents - Shadow Showdown | `GFOE78` | Yes | Some characters models glitch out for a frame randomly,. |
| Tiger Woods PGA Tour 2005 (Disc 1) | `G5TE69` | Partial | Widescreen pop-in fix not working. |
| Tony Hawk's American Wasteland | `GWJE52` | Partial | I saw a solid grey screen at the beginning of booting before it started showing the actual boot videos. Widescreen pop-in fix not working. |
| Tony Hawk's Underground | `GTDE52` | Partial | Widescreen pop-in fix not working. |
| Wario World (USA) | `GWWE01` | Yes | In gameplay, the shadow is located too far away. |

### Partly working (10)
Boots, but with serious problems.

| Game | ID | 48:9 | Known issues |
|---|---|---|---|
| Call of Duty - Finest Hour (USA) | `GCOE52` | Yes | Huge frame rate drops in gameplay. Game audio randomly turned into a loud glitchy error during gameplay. |
| FIFA Soccer 07 | `G4FE69` | Partial | Crashes after selecting the going into gameplay. Glitchy graphics on ea logo boot. |
| Fight Night Round 2 | `GEYE69` | No | Glitchy graphics on boot logos. Graphics missing in the main menu. When selecting "Fight Now" the game showed a black screen and shot up to 120fps before crashing. |
| Gauntlet - Dark Legacy | `GUNE5D` | Yes | Some audio is missing. UI text is covered in black. |
| Mario Party 5 (USA) | `GP5E01` | No | Can't progress past the opening of the main menu. Main menu looks small. No text on the speech bubble of the main menu. |
| NBA Street V3 | `G3VE69` | Partial | Graphical glitches throughout the game. Audio stutters throughout the game. Crashed at the start of gameplay. |
| Need for Speed - Hot Pursuit 2 | `GH2E69` | Partial | Graphical errors on boot videos and main menu. Crashed when it finished loading gameplay. |
| Resident Evil 4 (Disc 1) | `G4BE08` | No | Black screen most of the time. After mashing buttons, I seemed to reach the main menu but it was playing a video? No longer starts gameplay. |
| Resident Evil 4 (Disc 2) | `G4BE08` | No | Black screen most of the time. After mashing buttons, I seemed to reach the main menu but it was playing a video?. |
| Tony Hawk's Pro Skater 3 | `GT3E52` | Yes | Music stutters in gameplay. Green bar at the top of boot videos. Weird shadows in some levels. |

## Still in progress
- **Game fixes:** the games marked "partly working" above are worked on test round by test round.
- **Game Boy Player Start-Up Disc:** started on its own, it has no way to choose a game yet. Start Game Boy games from the GameCube Menu.
- **Widescreen "pop-in" fix:** this optional fix shows objects at the far edges of a 48:9 view. It doesn't work in every game yet.
- **Pokémon XD and Colosseum:** a fix for lines across the screen and stretched models during battles is being tested.
- **European and Japanese versions:** not supported yet. Only USA games work.
- **Wii games:** not supported yet. GameCube comes first.
- **Netplay:** planned.
- **Neural rendering (DLSS 5) on older cards:** depends on files outside gc2pc. See the DLSS section.
- **Cartridge Art:** Gameboy games within the Gamecube launcher will look like the actual cartridges.
- **Manuals:** Opening the box of a game within the Gamecube launcher will include the game manual.
- **Controllers:** Steam Controller may have binding issues. 
- **GameCube Menu:** Prevent the menu from leaving full screen during conversions when already in full screen mode. 

## Reporting a problem
Open an [issue](../../issues) and include:
- the game's name and ID (shown in the launcher);
- what happened, and when;
- `gc2pc\installer.log` if converting failed, or `gc2pc\Ports\<game>\<Game>.log` if the game had a problem.

**For graphics problems, two captures help most:**
- **A screenshot.** Press **Win+Shift+S**, drag around the game picture only, and paste or attach it to the issue.
- **An F12 capture.** Press **F12** in the game while the problem is on screen. It doesn't save a picture: it records everything the game drew in that frame to `gxtrace_1.txt` in the game's folder (`gc2pc\Ports\<game>\`). Each press writes the next file, up to `gxtrace_6.txt`, then starts again at 1. Attach the newest one with your screenshot: the screenshot shows what went wrong, and the capture shows why.

Logs and F12 captures can show the folders gc2pc is in. If a path includes your Windows user name, replace it before you post.
Please never attach game files, BIOS files or saves.

## Credits and licences
- **Rendering:** [Aurora](https://github.com/encounter/aurora), downloaded when you convert a game, with SDL3 and Dawn (WebGPU).
- **Reference:** [Dolphin](https://dolphin-emu.org/)'s documentation and source, used to understand the hardware. No Dolphin code runs in a converted game.
- **DLSS:** ReShade (crosire, BSD 3-clause), DLSS5-Feeder (Jean-Laurent Rouzies, MIT), LumeniteFX (Afzaal; downloaded from its official GitHub only)
  and NVIDIA DLSS (NVIDIA, DLSS SDK licence). The licence files are in each game's `reshade-shaders\Licenses\` folder after DLSS Setup.
- **Fonts and libraries:** the built-in replacement for the BIOS font is drawn from DejaVu Sans (Bitstream Vera / DejaVu licence).
  The menu title uses Poppins (SIL Open Font License). BC texture decoding uses bcdec (licence in `source/runtime/gx/third_party/`).

gc2pc is a fan project. It isn't affiliated with or endorsed by Nintendo or NVIDIA.
GameCube, Game Boy and the game titles above are trademarks of their owners.
Please use gc2pc only with games and BIOS files you own and dumped yourself.
