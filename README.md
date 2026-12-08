# Star Wars: Dark Forces Remaster — LAN Co-op Mod (hasta 8 jugadores)

Mod cooperativo LAN nativo en C++20 totalmente integrado en **STAR WARS: Dark Forces Remaster** (Nightdive KEX Engine 4 + Jedi Engine, Steam Windows x64). Permite jugar las **14 misiones de campaña** en cooperativo local de **2 a 8 jugadores**, con **botón nativo `Multijugador` en el menú principal**, sala de **Lobby con previsualización HD animada del personaje y selector de color**, **explorador LAN (`EN SALA` / `EN PARTIDA` + IP manual)**, **arranque directo de misión desde el Lobby**, **chat discreto en esquina con tecla `T`/`Y`** y **compañeros visibles en 3D** como `SecObject` reales del motor Jedi Engine.

---

## Capturas reales dentro del juego

### Menú Principal nativo con botón `Multijugador` inyectado en memoria (sin modificar archivos de Steam)
![Menú principal nativo con botón Multijugador](docs/screenshots/10_main_menu_multijugador.png)

### Submenú `Multijugador` y Explorador de Servidores LAN (`EN SALA` / `EN PARTIDA` + IP manual)
![Submenú Multijugador](docs/screenshots/11_multiplayer_hub.png)
![Explorador de servidores LAN y conexión directa por IP](docs/screenshots/12_server_browser_lan.png)

### Sala Lobby (8 jugadores, previsualización HD del personaje, color, misiones, ajustes y chat)
![Sala Lobby con 8 jugadores, preview HD del personaje y chat](docs/screenshots/13_lobby_8p_preview.png)
![Ajustes de sala dentro del Lobby](docs/screenshots/14_lobby_room_settings.png)

### En partida: compañeros 3D reales, HUD cooperativo, cambio de mapa en la misma sesión y chat en esquina (`T`/`Y`)
![Misión 1 con 7 compañeros 3D, HUD cooperativo y chat en esquina](docs/screenshots/15_ingame_corner_chat_8p.png)
![Misión 2 Talay tras cambio de mapa en caliente dentro de la misma sesión](docs/screenshots/05_ingame_talay_8p.png)

---

## Características principales

- **Integración nativa en el Menú Principal:** Inyecta el botón **`Multijugador`** justo debajo de *Seleccionar misión* usando la propia fábrica de ítems de KEX (compatible con ratón, teclado y mando, **sin tocar ningún archivo del juego en disco**).
- **Flujo completo de Multijugador (2–8 jugadores en LAN):**
  - **Hospedar partida:** Abre la Sala Lobby en estado `EN SALA`, permite elegir cualquiera de las **14 misiones de campaña**, el nivel extra **El Vengador (Prototipo)** de la Cámara acorazada o cualquier **mapa personalizado (`.gob`)**, dificultad (*Fácil/Medio/Difícil*) y **Ajustes de Sala** (máx. jugadores `2–8`, Fuego amigo, Respawn estilo Doom, Retraso respawn, Conservar armas, Llaves compartidas, Puerto).
  - **Unirse a partida:** Explorador LAN con descubrimiento automático (UDP `27016`), estado en vivo (**`EN SALA`** / **`EN PARTIDA`**), ping, conexión directa por **IPv4 manual** (`27015` por defecto) y **unión en caliente (drop-in)** si la partida ya ha empezado.
  - **Sala Lobby con Previsualización HD en vivo:** Reaprovecha las fuentes nativas de `DarkEX.kpf`, los iconos nativos de dificultad y los **sprites HD `.wxx` reales de `enhanced.gob`** (con fallback `.WAX`) para previsualizar, rotar 360°, animar (*Quieto / Caminar / Disparar*) y tintar en tiempo real los 8 personajes (`Comando`, `Crix Madine`, `Boba Fett`, `Soldado de asalto`, `Oficial imperial`, `Ree-Yees`, `Bossk`, `Guardia gamorreano`).
  - **Arranque sincronizado desde el Lobby:** Cuando los invitados pulsan **`¡ESTOY LISTO!`** y el Host pulsa **`EMPEZAR PARTIDA`**, todos entran directamente en la misión seleccionada desde el menú principal (sin pasar manualmente por single-player).
- **Mapas personalizados (`.gob`) desde la sala:** el anfitrión los elige en el mismo desplegable que las misiones; quien no lo tenga ve **`Descargar mapa`** y lo recibe del anfitrión. No hace falta el parámetro `-u` de Steam (ver [Mapas personalizados](#mapas-personalizados)).
- **Chat en Sala y Chat In-Game discreto (`T` / `Y`):**
  - En partida, aparece en la esquina inferior izquierda (justo encima del indicador de salud/escudos) y se atenúa automáticamente tras unos segundos.
  - Pulsa **`T`** o **`Y`** para escribir (el teclado queda aislado del juego mientras escribes), **`Enter`** para enviar y **`Esc`** para cancelar.
- **Menú rápido in-game (`F9` / `Insert`):** Cambio de mapa en caliente (`Change Map` / `Next Mission >>`), regreso al Lobby, expulsión de jugadores y pestaña de diagnóstico/hooks, con aislamiento total de ratón/teclado (`SDL2`) y cursor visible.
- **Fin de misión con votación `Enter`:** Al completar una misión, todos los jugadores pulsan **`Enter`** para marcarse listos (sin pausar la partida): si todos están listos avanza al instante al siguiente nivel; si al menos la mitad están listos arranca una cuenta atrás de **30 segundos**; al terminar *Arc Hammer*, *El Vengador* o un mapa personalizado, todos vuelven automáticamente al Lobby.
- **Pausa cooperativa en vivo y automapa:** Abrir el menú `Esc` en cooperativo no pausa el audio ni la simulación del mundo ni los eventos del anfitrión. Los compañeros aparecen dibujados de forma nativa en el automapa (`TAB` y `PDA`).
- **Mundo y combate cooperativo sincronizado:** Puertas/ascensores/triggers INF, llaves y objetivos compartidos, enemigos (incluidos Mouse Droids y torretas) e IA multi-objetivo, proyectiles, explosiones, *Weapon Stay* y *Doom Respawn*.
- **Soporte automático Vulkan + DirectX 11:** Overlay nativo con transiciones CRT de KEX y fondo limpio en todos los menús (conservando el logo original en "Pulsa para continuar") en D3D11 y overlay transparente automático en Vulkan.

---

## Instalación rápida (Steam)

1. Copia **`dxgi.dll`** y **`df_coop.dll`** (desde `dist/dark-forces-coop-v0.2.0-win64.zip` o `build/`) en la carpeta del juego:
   ```text
   ...\SteamLibrary\steamapps\common\STAR WARS Dark Forces Remaster\
   ```
2. Abre **STAR WARS: Dark Forces Remaster** desde Steam.
3. En el menú principal selecciona **`Multijugador`** (o pulsa **`F9`** en cualquier momento).
4. **Desinstalar:** borra `dxgi.dll`, `df_coop.dll`, `df_coop.ini` y `df_coop.log`. Ningún archivo de Steam se modifica.

---

## Mapas personalizados

1. Copia el `.gob` en la carpeta `df_maps\` dentro de la carpeta del juego (créala si no existe; también se detectan los `.gob` sueltos junto al ejecutable).
2. Crea una sala y elige el mapa en el desplegable de misión, bajo **MAPAS PERSONALIZADOS**.
3. Los invitados sin ese mapa pulsan **`Descargar mapa`**. Se guarda en su `df_maps\` y no pueden marcarse listos hasta tenerlo.

Notas:

- Solo se juega el **primer nivel** de cada `.gob`; al completarlo todos vuelven a la sala.
- Los mapas se comparan por contenido (SHA-256), no por nombre. Una descarga nunca sobrescribe otro archivo. Máximo 64 MiB.
- La descarga usa **TCP** en el mismo número de puerto que la partida (`27015` por defecto). Permítelo en el cortafuegos; para jugar por Internet sin VPN hay que abrir ese puerto en TCP además de UDP.
- Descarga mapas solo de anfitriones en quienes confíes.
- Solo funciona con la versión del juego analizada.

---

## Probar en solitario con bots (`coop_bot.exe`)

```powershell
# Conecta 7 compañeros simulados que se marcan LISTO en el Lobby y te acompañan en partida:
.\build\coop_bot.exe --mode client --host 127.0.0.1 --port 27015 --count 7 --pattern follow --name Rebel
# Anfitrión de pruebas que ofrece un mapa personalizado:
.\build\coop_bot.exe --mode host --port 27015 --lobby --start-when-ready 2 --map C:\ruta\mapa.gob
```

---

## Compilación y Tests Automatizados

Requiere **Windows x64** con **WinLibs MinGW-w64 UCRT** (GCC 16+, CMake, Ninja) o MSVC 2022+:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 6
ctest --test-dir build --output-on-failure
```

---

## Arquitectura del repositorio

- `docs/engine-map.md` y `docs/menu-and-assets-map.md` — Mapas de ingeniería inversa (Ghidra 12.1.4 + REA).
- `re/` — Scripts reproducibles de Ghidra y verificador de patrones AoB.
- `src/sdk/` — Estructuras, offsets del Jedi Engine (`df_types.h`, `df_offsets.h`), menú nativo (`df_menu_offsets.h`) y decodificador HD `.wxx` (`wxx_decoder.h`).
- `src/proxy/` — Proxy `dxgi.dll` con los 20 exports de sistema.
- `src/net/` — Protocolo binario v3 (incompatible con compilaciones anteriores), transporte UDP fiable/no-fiable, descarga de mapas por TCP, descubrimiento LAN y sesión de 8 jugadores (Lobby + In-Match + Drop-In).
- `src/game/` — `EngineBridge` (16 hooks Jedi + menú nativo + arranque desde menú), `CoopManager` e interpolación.
- `src/ui/` — Cargador de assets nativos de `DarkEX.kpf`/`.gob` (`game_assets.cpp`), pantallas de Multijugador/Explorador/Lobby, chat en esquina (`T`/`Y`) y menú `F9` (`overlay.cpp`).
- `src/bot/` — Cliente/host de pruebas `coop_bot.exe`.
- `tests/` — Suite CTest automatizada.
