# developer notes — Castle of Shikigami 3 PC shim

Everything needed to build and keep working on this project. Update this file whenever the layout or workflow changes.

## Current State

- **What this repo is:** a PC shim (`d3d8.dll`) that runs your own copy of Castle of Shikigami 3 (Shikigami no Shiro III, Taito Type X) on a normal Windows PC. Source is in `shim_src/`, the built DLL in `release/`. There is no Arrange Mode / game patch yet.
- **Tested by the user:** the game boots with the shim; rotation (software, see below) looks right in 3D (2026-12-20, "looks fixed").
- **Tested by Claude:** boots to the logo, JVS handshake completes and the game polls inputs, scanlines turn on, windowed `Rotation=90` draws upright with scanlines.
- **Not tested:** all four buttons in the game, saves being written, fullscreen (either kind) on other setups, rotation CPU cost at fullscreen sizes, the test menu, player 2.
- **Not ported from the GigaWing shim:** the English test menu patches, the test-menu EXIT patch (the menu's exit ends the game; on a PC it should restart or return), and the mode-select overlay. The first two need game-specific addresses that are not found for this game. The user said English menus are not a priority.

## The game

- `game.exe`: 32-bit PE, image base `0x400000`, entry `0x5BA753`, sections `.text .rdata .data .data1`, SHA-256 `e7404f84f015942adb0fa76cf55c902993cec98a7ff91883cc06e1924b4384a3`. Built with the SMPL library (`D:\work\SMPL\...` paths in strings; "JVS Libraly Version 1.3 2004/11/26").
- **Imports:** KERNEL32 (including the `*Comm*` functions), USER32, GDI32, ADVAPI32, ole32, DSOUND (ordinals), `d3d8.dll!Direct3DCreate8`, WINMM. It does **not** import `dinput8.dll`, which is why the shim is a `d3d8.dll` proxy and not a `dinput8.dll` as in GigaWing. `DSOUND.dll` and `WINMM.dll` would also have worked; none of the three is a KnownDLL.
- **JVS:** `COM2`, the standard Type X handshake (reset, address 1, ID, command/JVS/comm revisions, features, then switch polls `20 02 02` + coins `21 02` repeated). The GigaWing board emulation answers it unchanged.
- **Save files:** `D:\SHI3.dat`, `D:\s3stg.dat`, `D:\s3rnk.dat` (also written as lower case `d:\s3rnk.dat`). Redirected to `<game dir>\save\`. The first-run opens fail because the files do not exist yet; that is expected.
- **Other files in the game folder:** `OGG.dll`, `VORBIS.dll`, `vorbisfile.dll` (and `_D` debug twins), and `Data\Root\...` (about 540 MB).
- The game never imports `FindFirstFileA` or `GetDriveTypeA`, so those two hooks report "not found" in the log; harmless.

## PC shim (`shim_src/`)

- **How it works:** `d3d8.dll` next to `game.exe` is loaded in place of the system one. It loads the system `d3d8.dll` from `SysWOW64`, exports `Direct3DCreate8` (wrapped, so the Direct3D 8 and device vtables can be hooked) and a no-op `DebugSetMute` (the game looks it up in `d3d8d.dll`). On load it patches `game.exe`'s import table so that:
  - `COM2` becomes the emulated JVS I/O board (switches `20`, coins `21`/`30`/`31`, node-0 Type X commands `04`/`05`; CTS goes high once addressed). Input from XInput pads, WinMM pads and the keyboard.
  - `d:\*.dat` files in the root of `d:\` go to `<game dir>\save\`.
  - D3D8: every display mode is also listed as 16-bit and the device uses the desktop's 32-bit format (Windows 10+ hides 16-bit modes); optional windowed / borderless mode, monitor choice, back buffer clamp, `SyncFrames`.
- **Build:** `wsl -d Ubuntu-24.04 -- sh /mnt/d/GitHub/Shikigami3_Arrange/shim_src/build.sh` from PowerShell (from Git Bash the path gets rewritten, use PowerShell). Needs `i686-w64-mingw32-gcc`. Output `release/d3d8.dll`. `shim_src/d3d8.def` maps the exports. The game must not be running when copying the DLL into the game folder (it is locked).
- **Origin:** a trimmed copy of the GigaWing Generations shim (`D:\GitHub\GigaWing_Generations_Arrange\shim_src\shim.c`) with its game-specific parts removed (mode select overlay, English menu and test-menu patches, `.gwg` section checks). Homura (`D:\GitHub\Homura_Uncensored\src\shim.c`) was the reference for the rotation fix.
- **Buttons:** four buttons, `Button1` to `Button4`, sent as JVS push 1 to 4 (player byte 0: push 1 = `0x02`, push 2 = `0x01`; byte 1: push 3 = `0x80`, push 4 = `0x40`). There is no rapid fire (removed on the user's request; the GigaWing `RapidFire`/`AutofireRate` keys and the old `Shot`/`Bomb` names are gone). Keyboard Z X C V, pad A B X Y, USB pad 1 to 4 are the stock keys; the stock ini is the user's own layout (below).
- **Default ini** (`DEFAULT_INI` in `shim.c`, the user's own settings, 2026-12-20): `Windowed=0`, `KeepAspect=0`, `Monitor=2`, `Scanlines=1`, `ScanlineStrength=50`; pad `Button1=X`, `Button2=RB`, `Button3=Y`, `Button4=A`, `Coin=LT`, `Service=RS`, `Test=LS`; `[Joystick] Enabled=0`. Everything else as in GigaWing. The ini is only written when it does not exist, so an old ini keeps its own values.
- **Fullscreen:** `Windowed=0` + `KeepAspect=0` + `TateMode=1` is the original exclusive fullscreen (the monitor stretches 640x480). `KeepAspect=1` or any rotation uses a borderless window over the monitor and the software path below.

- **`Exclusive` (2026-12-21, like Homura):** `[Video] Exclusive=1` with `Windowed=0` forces exclusive fullscreen (`g_rot` and `g_keep` are cleared). An ini without the key behaves as before (`KeepAspect=0` without rotation is also exclusive). `ChangeDisplaySettingsA`, which the game calls itself, is blocked in windowed and borderless modes. Built, not yet tested.

- **`TateMode` (2026-12-26, replaces `Rotation`, on the user's request):** on/off. `0` = rotate 90 degrees, `1` (default, also when the key is missing) = no rotation. 180 and 270 can no longer be chosen; an old `Rotation` key is ignored. The `Rotation=N` mentions elsewhere in these notes are from before this change.

- **`TateMode=0` overrides `Exclusive=1`** (2026-12-26): the user found tate did nothing with `Windowed=0`, because the default `Exclusive=1` cleared the rotation. Now rotation clears `g_exclusive` and fullscreen is the borderless software path.

- **`Smoothing` (2026-12-26):** `0` makes `rot_blit` take the nearest pixel instead of bilinear. Only the software path; the GPU/monitor stretch of the other modes is not controlled by the shim. Default 0 (the user's choice).

### Rotation / KeepAspect: software path (2026-12-20)

- **What was wrong:** the GigaWing port gave the game an off-screen render-target texture (hooked `GetBackBuffer`, own depth surface) and drew it turned onto the real back buffer. In this game, as in Homura, the 3D polygons came out wrong with that.
- **What it does now** (`rot_blit`, ported from Homura): the game is left completely alone, it draws its 640x480 frame into its own back buffer. In `hPresent`, with `g_rotwnd` set, the back buffer is copied to a system-memory surface (`CopyRects`), turned and scaled with bilinear sampling into a bitmap of the picture's size (fitted into the window, centred, black bars), scanlines are applied there at the output's resolution, and the bitmap is drawn with `SetDIBitsToDevice`. The real `Present` is skipped while it works; if the copy fails once (`g_rbad`, e.g. a non 32-bit back buffer) the shim logs it and falls back to the normal `Present`.
- **Mapping** (output position X, Y in 0..1 to the game's frame): 0: (X, Y), 90: (1 - Y, X), 180: (1 - X, 1 - Y), 270: (Y, 1 - X). 90 is a quarter turn counter-clockwise (stands the sideways picture upright).
- **Window size:** `make_windowed` sizes the window to the turned picture times `WindowScale` (windowed) or to the whole monitor (borderless); the game's own back buffer parameters are no longer changed, and `g_pipe` only decides whether the software path is used.
- **Frame limiter:** `frame_limit()` paces every `Present` to `[Video] FrameRate` (default 60, 0 = no limit), in all modes. The game does one frame per Present, so it runs at arcade speed only on a 60 Hz screen: the user's monitor 2 is 240 Hz and the game ran 4x too fast in exclusive fullscreen (2026-12-20). Measured after the fix on monitor 2, exclusive fullscreen: `[Debug] Log=1` logs `fps:` every 5 s and reads 60.0. Windowed D3D8 has no vsync and the software path skips `Present`, which is the other reason for the limiter. An ini written before this change has no such key and uses the default.
- **Scanlines:** in the software path they are done in the blit (every `ScanlineSpacing`-th row or column, the last `ScanlineThickness` dark, strength as a fraction of the picture's brightness). Without rotation or KeepAspect they are still drawn by the GPU strip overlay in `hPresent`.
- **Not checked:** the CPU cost of the blit at 1920x1080 or 3440x1440, black bars being repainted after the window loses focus (they are redrawn every 30 frames), and `KeepAspect=1` fullscreen in the real game.

### Test menu RESET restarts the game (2026-12-21)

The game posts `WM_CLOSE` to its own window with `PostMessageA` (two call sites, `0x425DE9` and `0x460993`) and then exits. As in Homura, the shim hooks `PostMessageA` and `ExitProcess`: after such a close it starts `game.exe` again. Esc (`PostQuitMessage` in the window procedure) and the window's close button still quit. Which of the two call sites is the test menu's is not identified, so another game-initiated close would also restart. Built, waiting for the user's test. This replaces the "test-menu EXIT patch" listed above as not ported.

### Mode select and web patcher (2026-12-26)

- **Web patcher** (`index.html`): built from the user's Homura patcher page. Checks `game.exe` by SHA-256 (2.6 MB build `e7404f84...`), edits it and returns a zip with `game.exe` and `d3d8.dll`. After every shim rebuild run `python patcher/embed_dll.py`, or the page hands out the old DLL.
- **Patch:** the title draw at `0x472BF0` prints `PRESS START BUTTON` / `TO START` in two branches, `0x472C79` (with `add esp,0x20` at `0x472C8F`, changed to `0x10`) and `0x472CBE`. Both are replaced by `mov byte [0x727FF0],1`, a short jump and NOPs. `0x727FF0` and `0x727FF4` are unused padding at the end of `.data`.
- **Shim** (`menu_overlay`): if the bytes at `0x472CBE` are the patch, the flag is read every Present and the menu held 700 ms after the last one. GDI text in a 512x128 texture is drawn into the game's own frame (upright (X, Y) = frame (640 - Y, X)), so it turns with TateMode. Up/Down choose; the choice is written to `0x727FF4` (0 original, 1 dramatic change). Arrow and yellow text mark it.
- **Dramatic Change Mode does nothing yet:** both choices start the normal game.
- **Tested:** the patched exe with a keyboard coin shows the menu and Down moves the arrow. Not tested: Start from the menu, player 2, a pad, the free-play branch.

## Pending for the next patcher update

- Done 2026-12-26: the patcher's download includes `s3_shim.ini`, generated from `DEFAULT_INI` by `patcher/embed_dll.py`. Unzipping it overwrites the user's ini, and the page says so.

## Button 5 (2026-12-26)

`Button5` is the character change button for Dramatic Change Mode (keyboard B, pad LB, USB pad 5), sent as JVS push 5 (byte 1 `0x20`). Nothing acts on it yet. An ini written before this has no `Button5` lines, so it is unbound until they are added.

## How the game picks dialogue (static analysis, 2026-12-26, not run)

- **Table** at `0x62AA48`, 16 bytes a row: `{ mask, name "s_xxxx", code, first character id }`, ended by mask -1. Mask = one bit per character: ku=0, ba=1, em=2, fu=3, ry=4, hy=5, km=6, is=7, re=8, mu=9. Solo rows are `s_XXxx`; all 45 pairs have a row.
- **Selector** `0x48EE60`: starts `edi = 0`; if player 1 is active (`0x48F430`) and its state `[obj+0xF0]` is not 7 or 8, `edi = 1 << ([0x714EC0] / 2)`; then ORs `1 << ([0x714EC4] / 2)` for player 2 (`0x48F460`, shift at `0x48EEEF`). Looks `edi` up in the table and copies name and code. Called from `0x48EF90`, which adds the scene number.
- **For Dramatic Change Mode:** OR the partner's bit into `edi` (only when choice `0x727FF4` is 1) and the game loads the pair dialogue by itself. Order of the two characters does not matter. Not tried.
- **Other addresses:** `[0x714EC0]` / `[0x714EC4]` = player 1 / 2 selection (character * 2 + variant); player objects `0x6DC608` / `0x6DC60C`; player manager `0x714DF8`, with a 0x88-byte record per player at `+0x118`.

## Dramatic Change Mode: partner pick, dialogue, swap (2026-12-26)

All in `shim.c` (`dc_tick`), only when the patched exe is running and the choice at `0x727FF4` is 1.

- **Select screen detection:** a detour on create-player `0x49BF50`. Return address `0x421EDD` is the character select preview (gives player 1's cursor character); any other game caller means select is over.
- **Second pick (run 2026-12-26):** the game's own two-player select is the 360 layout. `dc_filter` holds back player 1's form confirm, adds a coin, presses 2P start, delivers the confirm, then maps player 1's pad to player 2. When select ends, `dc_tick` removes player 2 with `0x48F500(0x714DF8, 1)`. The partner is player 2's cursor character. The earlier hidden-confirm / cursor walk-back version is gone.
- **Unchecked:** whether the partner's chosen form is used after a swap (probably player 1's is); the credit count after the added coin; backing out during the second pick; the select timer running out.
- **Swap, 360 look (run 2026-12-26):**
  - Fly-in cut: keyframe end 120 -> 30, time set to 24 (ship is made visible at t=25; durations that skip 25 leave it invisible). The old position is written back 12 frames later.
  - Shield: `0x4BEF80(ship, 0, 108)` at that point, about 2 s in all (the user's choice).
  - White silhouette: the model is posed on the CPU and drawn with an identity world matrix, so ship draws are matched by vertex position (`fx_near_vb`) and drawn with a white texture factor for 36 frames.
  - Sparkles: drawn in `fx_sparkles`, rising along the game's "up".
- **Second cursor:** reads a pink 1P; the 2P region of `csel02new` is repainted during the second pick only, then restored.
- **Swap extras (run 2026-12-26):**
  - 5 s cooldown on button 5.
  - **Bullets to coins (run 2026-12-26, 24 shots):** for each live shot of `EShotMan` (`0x6FC058`, list at +0x84, position at shot+0x14) a coin is dropped with `0x4B01F0(0x702EF0, vec4 pos, 0, 3)`, the drop enemies use; then `0x48A990(0x6FC058, 1)` removes the shots. Coins were collected and the score rose.
  - **Auto-collect (run 2026-12-26):** for 90 frames after a swap, each coin in list `0x704AD8` whose pop-out has ended (float at +0x60 >= 0) is put in state 2 (+0x48) aimed at the ship (+0x68, index +0x6C). Coins grabbed during the pop-out never become collectable and pile up on the ship.
  - **No warp (run 2026-12-26):** the arrival update `0x4B86D0` (state 2; vtable slots 0x62D06C... 0x62DBF4) rewrites the position each frame before drawing, so the shim wraps those slots and writes the old position after it. Writing at Present is too late. Life (ship +0xF4) is carried to the new ship (it used to reset to 3). Swapping is only allowed in ship state (+0xF0) 3, normal play. Jumping straight to state 8 instead of letting the entry finish brings up CONTINUE. Bombs (ship +0xF8) are carried over too.
  - **Bomb on hit:** the game itself adds a bomb (cap 5) at `0x4B8685` when a hit costs a life. The user chose to keep this.
- **Dialogue:** a code cave at `0x48EEFA` ORs the partner's bit into the lookup when only one player is in. Seen: Reika + Batu play their pair conversation.
- **Swap:** button 5 in play calls `0x49BF50` with the other character, keeping the colour, then vtable `+0x34` `(1,0)` and `(2,0)`.
- **Crash after a swap (fixed in code, not yet run):** homing objects cache the ship pointer at `[obj+0x68]` (stored at `0x4AFA30`); the swap frees that ship and the vcall at `0x4AFC09` jumped to 0. `hook_homing` makes `0x4AF849` and `0x4AFBF4` use `[0x6DC608 + [obj+0x6C]*4]` instead. A search found no other direct store of a player pointer, but pointers passed on indirectly would not show in it.
- **Open:** ship vanishes briefly on a swap; position and power carry-over unchecked; no cooldown; bosses, later stages' dialogue, continue, player 2 joining and an Original Arcade run untested.
- The patcher page carries this DLL.

## Rules

- **ORIGINAL ARCADE stays unmodded** (the user's rule): every Dramatic Change Mode game change must be gated on the choice byte at `0x727FF4` being 1, so choice 0 runs the original game code.

- **No game data in the repo.** Never commit game files (`roms/` is git-ignored) or anything derived from `game.exe`.
- **Paths:** repo files are referred to as `[repo]\...`; do not hardcode `D:\GitHub\...` in code or notes.
- **Commits:** one logical change each. The subject says what changed; the body says why and notes any gotchas.
- **Line endings:** shell scripts keep LF (`.gitattributes`).
- **Temp files:** everything temporary goes in `work/` (git-ignored); `.claude/settings.json` points `TEMP`/`TMP`/`TMPDIR` at `work/tmp`.
- **Testing tip:** the shim writes `s3_shim.log` and `s3_crash.dmp` next to `game.exe` when `[Debug] Log=1` / on a crash. Do not overwrite the user's `s3_shim.ini` when testing; back it up and restore it.

## Keeping these notes updated

| Source | Holds |
|--------|-------|
| `README.md` | Short project description for people browsing the repo |
| `git log` | Engineering record: what changed, why, gotchas |
| This file | The project as it stands: build, options, findings |

Don't duplicate content between them.
