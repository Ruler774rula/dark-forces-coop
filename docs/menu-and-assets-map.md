# Main menu, mission launch and sprite formats

Companion to [`engine-map.md`](engine-map.md), same build (PE timestamp `0x663083B1`).
Addresses are RVAs. Symbols and patterns are in
[`src/sdk/df_menu_offsets.h`](../src/sdk/df_menu_offsets.h).

The addresses and layouts come from static analysis. The mod uses them for live menu
insertion and mission launches. The sprite formats were decoded from the installed
`.gob` files.

## 1. Main menu (`DarkMenuUI.cpp`)

| What | RVA |
|---|---|
| Menu construction (all panels), called once from engine init `11B820` | `174B10` |
| Main menu builder: start, manage pilots, options, vault, achievements, quit | `172D70` |
| Panel array: `kexSharedPtr<kexDarkMenuPanel>[]`, stride `0x10`; `[3]` = main menu | `700900` |
| Current panel / panel being transitioned to | `709B00` / `709B08` |
| Item template constructor / destructor | `158EF0` / `7F7E0` |
| Template vtable slot 0: build the real `kexDarkMenuSelectableItem` | `158480` |
| Append item to panel / rebuild sections and name map | `23CDD0` / `23CE70` |
| Item activation (`vtable +0x78`) | `239780` |
| Open panel / close every menu | `177920` / `178ED0` |

A builder fills a `0xD8` byte `kexDarkBuildSelectableItem` template on the stack (label,
hint, target panel, name, optional `std::function<void(kexDarkMenuPanel&, unsigned)>`),
calls its virtual slot 0 and hands the result to the panel. On activation the item calls
its function, then opens the target panel if it is non-zero. Strings starting with `$` are
localization keys; anything else is drawn as UTF-8.

Item positions and indices are recomputed every frame (`23B860`), so inserting an entry
needs only: append, move it to its place in the pointer array, rebuild.

**What the bridge does.** It does not hook the builder: the menus are built once during
engine init, and a DLL loaded from a proxy thread can be too late. Instead the
`KexGameTick` detour checks the live main menu panel and inserts the localized Multiplayer item after the
item named `start` if it is missing. The item is made with the native factory; its
`std::function` is a stateless object written into the item (`FuncImplVtable`). It calls
`IEngineBridge::setOpenMultiplayerCallback`'s callback on the main thread. The menu stays
open; the overlay draws over it.

A missing pattern or an unexpected panel layout disables only this entry.

The bridge reads the active KEX locale through the language code function at `11D1B0`.
The native factory copies the label and hint to item offsets `0x80` and `0xA8`. The bridge
updates both strings on the main thread when the locale changes. The overlay uses the
same language selection.

## 2. Starting a mission from the main menu

The game thread (`A2900`) alternates between a title loop and a mission sequence.

- Title loop `80870`: sets `g_inTitleScreen` (`54C8D7`), then spins one frame at a time
  until `g_menuStartLevel` (`55E6C8`) is non-zero, and returns it.
- Native menu actions only write that global and close the menus (`81510`, `17D01F`).
- The engine then saves the pilot file, finds the first entry for that mission in the
  sequence table at `489CD0` (`{mission, type, arg}`; per mission: cutscene, briefing,
  mission, cutscene), calls `LevelSelect` and walks the entries.
- Cutscene player `73010` returns at once when `g_cutscenesEnabled` (`4886C5`) is 0.
- Briefing `80B40` returns at once when `g_skipBriefing` (`54C8D3`) is set.
- `MissionTask` (`A09E0`) reads `g_skipBriefing` again **after** `LevelLoad` and, if set,
  completes the mission immediately. The flag must be restored inside the `LevelLoad` hook.

**`loadLevel(index, difficulty)`**

| State | Behaviour |
|---|---|
| Mission running (`g_gameMode == 1`) | `LevelSelect`, `g_endMission` (as before), plus cutscene skip and closing an open pause menu |
| Title screen, main menu or a submenu | set pilot difficulty (and the default name for an empty slot), arm both skips, set `g_menuStartLevel`, close menus |
| Intro, briefing, cutscene, loading | returns `false`; the caller retries |

The skips are restored when the level load returns (successful or not), when the title
screen is reached with nothing pending, and on `uninstallHooks`.

The native completion task at `A3820` checks the automatic mission-ending setting at
`A383C` and `A3876` after returning from the Boolean cvar getter at `1380B0`. During a
co-op session only those two reads are treated as manual. The HUD hook suppresses
messages 461 and 462 in co-op so the vote can use that space. The pause menu hides
its native next-mission action while the vote is active.

**Inventory.** The engine applies the pilot's saved inventory for that mission (`C3390`).
A mission the pilot never reached has an empty record, which would mean bare fists, so the
bridge then grants the pistol and 100 energy (not on Jabba's Ship, where the engine
disarms the player on purpose). Health, shields and lives are reset by the engine.

**Leaving.** The pause menu's abort (`1703D0`) closes the menus and sets `g_endMission`
(`7002E9`) and `g_abortToMenu` (`7002E8`). The sequence loop exits, `MissionCleanup` runs
(already hooked) and the title loop starts again. `returnToMainMenu()` does the same.

**Side effects on the single-player pilot.** As with a native start, the engine writes the
pilot file: selected mission, difficulty and, on completion, progress and inventory.

## 3. `inMainMenu`

`LocalPlayerSnapshot::inMainMenu` is `g_inTitleScreen && g_gameMode != 1`: the title
screen, the main menu and its submenus. It is false during the opening intro, briefings and
cutscenes between missions, and in a level.

## 4. GOB archives

`"GOB\n"`, `u32 directoryOffset`. At the directory: `u32 count`, then `count` entries of
`{ u32 offset; u32 size; char name[13]; }`.

## 5. WAX (`sprites.gob`)

All offsets are from the file start; 0 ends a table.

| Record | Fields |
|---|---|
| header | `+0x20 u32 anim[32]` |
| anim | `+0x00` world width, `+0x04` height, `+0x08` frame rate, `+0x1C u32 view[32]` |
| view | `+0x10 u32 frame[32]` |
| frame | `+0x00 i32 insertX`, `+0x04 i32 insertY`, `+0x08 flip`, `+0x0C u32 cell` |
| cell (`0x18`) | `+0x00 width`, `+0x04 height`, `+0x08 compressed` |

Cell data is stored by column, bottom to top, 8-bit, index 0 transparent. Uncompressed:
`width * height` bytes after the header. Compressed: `u32 column[width]` after the header
(relative to the cell), each column RLE: `0x80|n` = n transparent, `n` = n literal bytes.
The palette is `SECBASE.PAL` (`dark.gob`), 256 RGB triples with 6-bit channels.

### Remote player colors

The bridge loads a separate WAX instance for each character and color used by
teammates in the current level. The cell registrar at `F04F0` gets a texture-cache
key that includes the color and the current level palette at `55ED30`. Classic
cells are recolored after their indexed decode at `EFDA0`, preserving transparent
and fullbright indices. HD cell pixels are tinted after the read that returns at
`F03B3`, before the engine uploads them. The original sprite files are read
through the game's archive loader.

## 6. WXX (`enhanced.gob`)

Loader `F0CE0` / `F04F0` / `EFFF0`; the `Wax_ReadCelXFile` messages are its size checks.

```
i32 count
u32 sizeInDwords[count]
image data, back to back
```

- No animation tables: the `.WAX` is required. Image `i` belongs to the `i`-th **unique
  cell** met while walking anim, view, frame order (stored by the loader at `cell+0x16`).
- Image `i` is `(2 * width) x (2 * height)`, 4 bytes per pixel, R G B A, top-down.
- It is **mirrored horizontally** relative to the screen. The engine mirrors (and flips)
  its classic cells the same way before upload, so both kinds share one convention.
- Alpha is 0 or 255. Transparent texels carry stray colours.

For all eight co-op sprites the image count equals the unique cell count and every image
size matches its cell.

| Sprite | Animations present |
|---|---|
| COMMANDO, STORMFIN, OFFCFIN, REEYEES, BOSSK, GAMGUARD, BOBAFETT | 0..12 |
| CRIX | 0 only |

[`src/sdk/wxx_decoder.h`](../src/sdk/wxx_decoder.h) places the frames of one animation and
view on a common canvas using the insertion points.
