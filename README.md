# Star Wars: Dark Forces Remaster — LAN Co-op Mod

A fan-made LAN co-op mod for the Steam Windows x64 edition of *STAR WARS: Dark Forces Remaster*. Play through all 14 campaign missions with **2 to 8 players** over your local network, plus **two original co-op missions** built from scratch for squad play: **Escape from Hoth** and **The Last Clearance**.

**[Download the latest release](https://github.com/Ruler774rula/dark-forces-coop/releases/latest)** · [Manual install guide](INSTALL.txt) · [Troubleshooting](#troubleshooting)

---

[![Four teammates in different characters and colors advance down a corridor, with team chat on the left](docs/screenshots/25_secbase_coop_squad.png)](docs/screenshots/25_secbase_coop_squad.png)

*Four teammates pushing through Secret Base together — tinted player sprites, join notifications and in-game team chat.*

## Why this project exists

*Dark Forces* was always a solo campaign, and I wanted a simple, self-contained way to run through the missions on LAN with friends using the Remaster. Everything in this repository is built to stay out of the game's original files: the mod loads alongside the executable at runtime without modifying any `.gob` archives, requires every player to own a legitimate Steam copy, and ships zero copyrighted game assets or third-party community packs.

## What's included

- **Full 14-mission campaign in co-op (2–8 players).** Doors, elevators, switches, objectives and mission progression stay synced across the squad, and teammates can join a mission already in progress.
- **Flexible lobby rules.** Pick the difficulty, toggle shared keys, friendly fire or campaign cutscenes, and queue up to 32 missions in a playlist.
- **Direct map sharing on LAN.** Drop custom `.gob` missions into `df_maps/` and guests can download missing maps straight from the host in the lobby.
- **In-game menus that fit the Remaster.** A native **Multiplayer** entry appears right in the main menu, works with keyboard or controller, and follows the game's language (English, Spanish, French, German and Italian).
- **Custom local characters.** Pick from the game's standard character sprites with custom color tints, or drop your own compatible `.wax` files into `df_characters/`.

| Main menu integration | Multiplayer lobby | Co-op automap |
| :---: | :---: | :---: |
| [![Main menu with Multiplayer entry](docs/screenshots/19_multiplayer_main_menu.png)](docs/screenshots/19_multiplayer_main_menu.png) | [![Multiplayer lobby with squad list, character preview and chat](docs/screenshots/24_campaign_lobby.png)](docs/screenshots/24_campaign_lobby.png) | [![In-game automap showing teammates by color](docs/screenshots/21_coop_automap.png)](docs/screenshots/21_coop_automap.png) |

---

## Two original co-op missions

Both maps are complete missions with their own progression, objectives, keys, and original geometry, textures, 3D models and sprites packaged as standalone `.gob` missions. Choose them in the lobby under **Custom maps**.

### Escape from Hoth (`HOTHBASE`)

The Empire has cut off the evacuation corridor. Fight your way across the outer snow trenches under advancing AT-ATs, reroute fleet codes through Echo Base's command and server rooms, venture into the ice caves for the blue key, and hold the main hangar through three Imperial waves before the freighter lifts off.

| Echo Base Hangar | DF.9 Turret & Imperial Walkers |
| :---: | :---: |
| [![The freighter docked inside Echo Base hangar](docs/screenshots/33_map_escape_from_hoth.png)](docs/screenshots/33_map_escape_from_hoth.png) | [![DF.9 turret emplacement and advancing Imperial AT-AT walkers](docs/screenshots/39_hoth_walkers.png)](docs/screenshots/39_hoth_walkers.png) |
| **Echo Base Command & Servers** | **Outer Trench Defense** |
| [![Echo Base server and tactical display corridor](docs/screenshots/40_hoth_server_room.png)](docs/screenshots/40_hoth_server_room.png) | [![Engaging a Stormtrooper in the outer snow trenches](docs/screenshots/41_hoth_trench_defense.png)](docs/screenshots/41_hoth_trench_defense.png) |
| **Echo Base Medical Bay** | **North Hangar Gate Defense** |
| [![Echo Base medical bay with bacta tank](docs/screenshots/42_hoth_medbay.png)](docs/screenshots/42_hoth_medbay.png) | [![Imperial assault at the Echo Base north hangar gate](docs/screenshots/43_hoth_hangar_gate.png)](docs/screenshots/43_hoth_hangar_gate.png) |

### The Last Clearance (`DTHSTAR`)

A tractor beam has locked your freighter inside Dock 94. Work your way through the station's detention block, conference deck and command wing to collect three clearance keys, fight across the chasm bridge to shut down the tractor beam generator, and battle Imperial reinforcements on the run back to the bay.

| Dock 94 Hangar Bay | Tractor Beam Shaft |
| :---: | :---: |
| [![Freighter held inside Dock 94 next to the hangar shield](docs/screenshots/34_map_the_last_clearance.png)](docs/screenshots/34_map_the_last_clearance.png) | [![Catwalks surrounding the tractor beam power shaft](docs/screenshots/35_dthstar_tractor_beam.png)](docs/screenshots/35_dthstar_tractor_beam.png) |
| **Chasm Bridge** | **Imperial Conference Room** |
| [![Elevated bridge spanning the illuminated Death Star chasm](docs/screenshots/36_dthstar_chasm_bridge.png)](docs/screenshots/36_dthstar_chasm_bridge.png) | [![Circular Imperial conference table and bay windows](docs/screenshots/37_dthstar_conference_room.png)](docs/screenshots/37_dthstar_conference_room.png) |
| **Detention Control Room** | **Detention Cell Corridor** |
| [![Imperial detention block control consoles and guards](docs/screenshots/38_dthstar_control_room.png)](docs/screenshots/38_dthstar_control_room.png) | [![Stormtrooper guarding the Death Star detention block corridor](docs/screenshots/44_dthstar_detention_block.png)](docs/screenshots/44_dthstar_detention_block.png) |

---

## Install and play

1. **Close the game.** Download `DarkForcesCoop_Setup.exe` from the [latest release](https://github.com/Ruler774rula/dark-forces-coop/releases/latest) on each PC and pick your language. Everyone needs the same mod version.
2. **Confirm the game folder.** Setup detects your Steam installation automatically. If needed, click **Browse…** and select the folder Steam opens under **Manage → Browse local files**.
3. **Choose components and install.** Select the co-op mod and, if you want them, the two new co-op maps. No original game files or `.gob` archives are modified.
4. **Launch the game through Steam** and select **Multiplayer** from the main menu.

Prefer to install manually? Grab `DarkForcesCoop_Full_Pack.zip` from the release page and follow [INSTALL.txt](INSTALL.txt).

## Starting your first match

- **Host:** Select **Host game**, pick a campaign mission or choose `HOTHBASE` / `DTHSTAR` under **Custom maps**, adjust difficulty and rules (shared keys, friendly fire, cutscenes), and wait for your squad.
- **Teammates:** Select **Join game**, pick the host from the LAN list (or type their local IPv4 address), pick a character and color, and click **Ready**. If you don't have the selected custom map yet, click **Download map** right in the lobby.
- **Launch:** Once everyone is ready, the host clicks **Start game**. Players can also join mid-mission. Returning to the main menu as host closes the room.

## Controls

Opening the pause menu keeps the match running for the rest of the squad. Use the automap (`Tab`) whenever the team splits up to see everyone by color.

| Action | Keyboard | Controller |
| --- | --- | --- |
| Open the quick menu | **F9** or **Insert** | Click both sticks together |
| Select / go back in menus | **Enter** / **Esc** | **A** / **B** |
| Vote to continue after a mission | **Enter** | **A** |
| Open team chat | **T** or **Y** | Keyboard |

Use the D-pad or left stick to navigate menus and the right stick to scroll. Entering a player name, IP address or chat message uses the keyboard. When everyone votes to continue after a mission, the next map starts right away (once half the squad votes, a 30-second countdown begins). To skip a campaign cutscene, everyone watching presses **Enter**.

---

## Troubleshooting

<details>
<summary><strong>My friend's lobby doesn't show up</strong></summary>

Make sure everyone is on the same local network and running the same mod version. You can also connect directly using the host's local IPv4 address. If Windows Firewall prompts you, allow the game on your private network. Default ports are **UDP 27016** (LAN discovery), **UDP 27015** (gameplay) and **TCP 27015** (map transfers).

</details>

<details>
<summary><strong>How do custom maps and playlists work?</strong></summary>

Drop any custom `.gob` map into the game's `df_maps/` folder and pick it under **Custom maps**. Guests can download maps up to 64 MiB straight from the host. Open **Mission list** in the lobby to queue up to 32 missions across the campaign and custom maps.

</details>

<details>
<summary><strong>How do custom characters work?</strong></summary>

The mod ships with no third-party character packs and makes no external internet downloads. If you have your own compatible `.wax` soldier sprites, place them in `df_characters/` inside the game folder and they will appear in the character selector. Teammates see your custom sprite if they have the same `.wax` file locally; otherwise they see your fallback standard character and tint.

</details>

<details>
<summary><strong>How do I uninstall the mod?</strong></summary>

Close the game, open **Settings → Apps → Installed apps** in Windows and uninstall **Dark Forces Remaster Co-op** (or re-run Setup and choose **Remove the mod**). For a manual install, simply delete `dxgi.dll` and `df_coop.dll` from the game folder. Your custom maps, characters and `df_coop.ini` are left untouched.

</details>

---

## License & Legal Notice

- The source code and original map-generation assets/scripts in this repository are licensed under the [MIT License](LICENSE).
- Open-source C/C++ libraries bundled at build time (`MinHook`, `Dear ImGui`, `stb`) retain their respective licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **Disclaimer:** This is an unofficial, non-commercial fan project. It is not affiliated with, endorsed by, or associated with Lucasfilm Ltd., Disney, Nightdive Studios, or Valve. *STAR WARS* and *Dark Forces* are trademarks of their respective owners. A legitimate Steam copy of *STAR WARS: Dark Forces Remaster* is required to play; no original game executables, archives, or assets are distributed here.
