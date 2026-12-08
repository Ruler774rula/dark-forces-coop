# Star Wars: Dark Forces Remaster — LAN Co-op Mod (hasta 8 jugadores)

Mod cooperativo LAN nativo en C++20 para **STAR WARS: Dark Forces Remaster** (Nightdive KEX Engine 4 + Jedi Engine, Steam Windows x64). Permite jugar las **14 misiones de campaña** en cooperativo local de **2 a 8 jugadores**, viendo a todos tus compañeros en tiempo real renderizados como objetos `SecObject` reales del motor Jedi Engine (con oclusión por paredes/puertas, iluminación del sector y soporte Clásico/Remaster HD `F2`).

![Misión 1 Secret Base con 7 compañeros renderizados en 3D y HUD cooperativo](docs/screenshots/03_ingame_secbase_8p.png)

![Misión 2 Talay tras cambio de mapa en la misma sesión con 8 jugadores](docs/screenshots/05_ingame_talay_8p.png)

![Sala Co-op F9 en Misión 3 Anoat City con selector de mapa, roster 8/8 y chat](docs/screenshots/06_ingame_sewers_8p.png)

---

## Características principales

- **Hasta 8 jugadores por sala/partida** (`Host + 7 Clientes`) sobre LAN UDP con descubrimiento automático (broadcast puerto `27016`) o conexión directa por IPv4 (`27015` por defecto).
- **Compañeros visibles reales en el motor Jedi Engine:** Cada compañero se instancia como un `SecObject` real con sprite animado `.WAX`/`.wxx` de 8 ángulos (`COMMANDO.WAX`, `CRIX.WAX`, `BOBAFETT.WAX`, `STORMFIN.WAX`, `OFFCFIN.WAX`, `REEYEES.WAX`, `BOSSK.WAX`, `GAMGUARD.WAX`), interpolación suave y oclusión/iluminación nativa.
- **Control de Misiones y cambio de mapa en la misma sesión:** Selector de las **14 misiones de campaña**, botón **`Change Map`** y botón **`Next Mission >>`** (resaltado automáticamente al completar los objetivos de misión `g_missionCompleted`), con salto automático de briefing (`g_skipBriefing`) sin desconectar a nadie.
- **Mundo compartido:** Puertas, ascensores, interruptores/triggers INF, llaves compartidas (`Shared keys`) y objetivos de misión sincronizados entre todos los jugadores.
- **Combate cooperativo:** Sincronización de enemigos desde el Host, IA multi-objetivo (los enemigos atacan al jugador vivo más cercano), replicación de proyectiles y explosiones, y daño autoritativo cliente -> host.
- **Reglas Co-op configurables (estilo Doom):**
  - `Doom respawn` (reapareces junto a un compañero vivo o en el inicio sin fallar la misión)
  - `Weapon stay` (las armas del nivel permanecen para cada compañero)
  - `Shared keys` (llaves y tarjetas compartidas automáticamente)
  - `Friendly fire` (opcional)
- **Soporte automático Vulkan + DirectX 11:** Funciona sin cambiar ninguna configuración del juego — usa overlay nativo en el swapchain en **D3D11** y un overlay transparente per-pixel-alpha automático en **Vulkan** (backend por defecto en GPUs modernas).
- **Sin modificar el ejecutable original:** Se carga limpiamente mediante proxy `dxgi.dll` + `df_coop.dll` usando patrones AoB (156 firmas verificadas).

---

## Instalación rápida (Steam)

1. Copia **`dxgi.dll`** y **`df_coop.dll`** (desde `dist/dark-forces-coop-v0.1.0-win64.zip` o `build/`) en la carpeta del juego:
   ```text
   ...\SteamLibrary\steamapps\common\STAR WARS Dark Forces Remaster\
   ```
2. Inicia **STAR WARS: Dark Forces Remaster** normalmente desde Steam.
3. Pulsa **`F9`** (o **`Insert`**) en cualquier momento para abrir el menú **Dark Forces Co-op**.
4. **Host:** Ve a la pestaña **Host**, elige tu nombre, sprite, número máximo de jugadores (`2–8`) y reglas, y pulsa **`Host LAN`**. Entra en la misión que quieras jugar.
5. **Compañeros en LAN:** Pulsa **`F9`** -> **Join LAN** -> elige la partida detectada automáticamente (o escribe la IP del Host) y pulsa **`Join`**.
6. **Al terminar una misión o cambiar de mapa:** El Host abre **`F9` -> `Session & Chat`** y pulsa **`Next Mission >>`** o elige cualquier misión en el desplegable + **`Change Map`**. Todos los jugadores pasan al siguiente mapa en la misma sesión.
7. Pulsa **`F11`** para guardar capturas de pantalla directamente desde el juego (en modo D3D11).

> **Desinstalar:** Borra `dxgi.dll`, `df_coop.dll`, `df_coop.ini` y `df_coop.log` de la carpeta del juego. Ningún archivo original de Steam es modificado.

---

## Probar en solitario con bots simulados (`coop_bot.exe`)

Puedes probar una partida completa de **8/8 jugadores en un solo PC** con el bot incluido:

```powershell
# Conecta 7 compañeros simulados que se forman delante de ti, se mueven, disparan y chatean:
.\build\coop_bot.exe --mode client --host 127.0.0.1 --port 27015 --count 7 --pattern follow --name Rebel
```

---

## Compilación y Tests Automatizados

Requiere **Windows x64** con **WinLibs MinGW-w64 UCRT** (GCC 16+, CMake, Ninja) o MSVC 2022+:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 6
ctest --test-dir build --output-on-failure
```

Suite de tests automatizados (**69 tests / 7,267 checks / 0 fallos**):
- `test_protocol`: serialización binaria de los 22 mensajes + fuzzing (1,480 casos) + truncamiento de todos los prefijos.
- `test_session_8p`: lobby real UDP de 8 jugadores, rechazo del 9.º jugador, kick/rejoin, descubrimiento LAN, pérdida/reordenamiento de paquetes y timeouts.
- `test_interpolation`: interpolación de posición, ángulos Jedi 14-bit (`0..16384`) y clamping de extrapolación.
- `test_coop_manager`: sincronización de 7 `SecObject` remotos, cambio de nivel, INF/ascensores, llaves/objetivos, enemigos e IA multi-objetivo, proyectiles, respawn estilo Doom y friendly fire.
- `test_sdk_and_scanner`: validación de layouts `df_types.h`, `PatternScanner` y escaneo AoB en vivo contra `khonsu_Shipping_Steam_x64.exe`.

---

## Arquitectura del repositorio

- `docs/engine-map.md` — Mapa de ingeniería inversa del binario (Ghidra 12.1.4 + REA).
- `re/` — Scripts reproducibles de Ghidra (`DumpDecomp.java`, `DumpAsm.java`) y verificador de los 156 patrones (`verify_patterns.py`).
- `src/sdk/` — Estructuras y offsets verificados del Jedi Engine (`df_types.h`, `df_offsets.h`).
- `src/proxy/` — Proxy `dxgi.dll` con reenvío completo de los 20 exports de sistema.
- `src/net/` — Protocolo binario, transporte UDP fiable/no-fiable, descubrimiento LAN y sesión de 8 jugadores.
- `src/game/` — `EngineBridge` (16 hooks MinHook + 41 globales), `CoopManager` e interpolación.
- `src/ui/` — Overlay Dear ImGui (D3D11 nativo + fallback transparente para Vulkan) y HUD cooperativo.
- `src/bot/` — Cliente/host de pruebas `coop_bot.exe`.
- `tests/` — Suite CTest completa.
