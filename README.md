# Star Wars: Dark Forces Remaster LAN Co-op

Play the 14 campaign missions in LAN co-op with 2–8 players on the Steam Windows x64 edition. Create or join a game from the main menu, choose a character, and see your teammates in the world and on the automap.

## Screenshots

### LAN multiplayer and lobby

![LAN multiplayer in the main menu](docs/screenshots/19_multiplayer_main_menu.png)
![Co-op lobby with two players and a custom map ready to launch](docs/screenshots/20_custom_map_lobby.png)

### Co-op in a mission

![A blue teammate and matching marker on the native TAB automap](docs/screenshots/21_coop_automap.png)
![The mission-complete vote drawn with the game's orange HUD font](docs/screenshots/22_mission_complete_vote.png)

[Mission-complete vote in Spanish](docs/screenshots/23_mission_complete_es.png)

## Features

- Host a LAN lobby or join through automatic discovery or direct IPv4. You can also join a match in progress.
- Choose one of four armed characters, preview its animated sprites and set a color other players can see on your sprite and automap marker. The host can select the mission, difficulty and lobby rules, including friendly fire, Doom-style respawns, weapons stay and shared keys and campaign cutscenes.
- Play the full campaign, the Vault's Avenger prototype or a custom GOB map. The lobby starts the mission for everyone and can transfer a missing map from the host.
- Share objectives, keys and world events such as doors and elevators. The mod synchronizes enemies, projectiles and explosions. Teammates appear on the TAB and PDA automaps.
- Chat in the lobby or press **T** or **Y** in a mission. Press **Enter** to send and **Esc** to cancel. Press **F9** or **Insert** for the quick menu.
- Press **Enter** after completing a mission to vote to continue. A unanimous vote advances immediately. When at least half the team is ready, a 30-second countdown starts. The team carries on through the campaign, a custom campaign or the host's mission list, and returns to the lobby when nothing is left. After Arc Hammer, the ending and credits play first.
- Queue several missions with **Mission list** in the lobby: any mix of campaign missions, the Avenger and custom maps, in the order you choose.
- Campaign cutscenes can be turned off in the lobby settings. When they play, everyone watching has to press **Enter** to skip one; a counter in the bottom right shows how many have.
- Open the co-op pause menu while the match and audio continue. The main menus share a clean starfield and the original artwork appears on the initial title screen.
- The mod follows the game's active language for English, Spanish, French, German and Italian. DirectX 11 uses the integrated overlay and Vulkan uses a transparent companion overlay.

## Installation

1. Download the Windows x64 mod ZIP from [the latest GitHub release](https://github.com/Ruler774rula/dark-forces-coop/releases/latest). Extract `dxgi.dll` and `df_coop.dll` into the Steam game folder. The ZIP includes [installation instructions](INSTALL.txt).

   ```text
   .../steamapps/common/STAR WARS Dark Forces Remaster/
   ```

2. Launch **STAR WARS: Dark Forces Remaster** through Steam and select **Multiplayer** from the main menu. You can also open the quick menu with **F9**.
3. Host a game and have your teammates join with the same mod version: lobbies from other versions are not listed and cannot be joined. The default game port is UDP **27015**. LAN discovery uses UDP **27016**.

This mod targets the Steam Windows x64 build documented in the [engine map](docs/engine-map.md). To uninstall it, remove `dxgi.dll`, `df_coop.dll`, `df_coop.ini` and `df_coop.log` from the game folder.

## Custom maps

1. Put a `.gob` file in the game's `df_maps/` directory, or beside the game executable.
2. Select the map under **Custom maps** in the lobby mission dropdown.
3. Guests who lack the map can select **Download map**. Once the transfer finishes, they can mark themselves ready.

A GOB with several levels is a custom campaign: pick the level to start from and the team plays on to its last one. The levels come from the GOB's `JEDI.LVL`, or from the campaign missions it replaces. A single-level map returns the team to the lobby on completion. In the mission list you can add a whole custom campaign at once; a list holds up to 32 missions from up to eight custom maps, and guests download every map they are missing. Custom maps and the Avenger play without cutscenes. Downloads use TCP on the same port number as the game, default **27015**. The mod checks the downloaded file by SHA-256, accepts maps up to 64 MiB, and saves each download without replacing an existing map.

## Build and test

Use Windows x64 with CMake 3.25+, Ninja and a C++20 compiler such as MinGW-w64 or MSVC 2022.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 6
ctest --test-dir build --output-on-failure
```

Generate the test maps with Python.

```powershell
python tools/make_test_map.py
```

Copy `build/testmap/TESTMAP.gob` to `df_maps/` and select **TESTMAP** in the lobby. Step backward from the spawn point to finish the mission. `TESTDUO.gob` is a two-level custom campaign for testing the transition between them.

Use the included bot to fill a local lobby or serve a custom map for transfer testing.

```powershell
.\build\coop_bot.exe --mode client --host 127.0.0.1 --port 27015 --count 7 --pattern follow --name Rebel
.\build\coop_bot.exe --mode host --port 27015 --lobby --start-when-ready 2 --map build/testmap/TESTMAP.gob
```

## Source layout

- `src/game/` and `src/sdk/` contain the engine bridge, co-op simulation, interpolation and native layouts.
- `src/net/` contains the wire protocol, UDP sessions and LAN discovery, plus TCP map downloads.
- `src/ui/` contains the multiplayer screens, HUD and in-game asset loaders. The translations are in [`src/common/strings.inc`](src/common/strings.inc).
- `src/proxy/` contains the DXGI loader. `src/bot/` contains the command-line test host and client.
- `tests/` contains the CTest suites. `re/` contains analysis scripts.
- [Engine map](docs/engine-map.md) and [menus and assets](docs/menu-and-assets-map.md) record the supported executable's layouts and functions.
