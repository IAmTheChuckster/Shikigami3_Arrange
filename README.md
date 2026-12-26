# Castle of Shikigami 3 AC
**TeknoParrot are a bunch of scammers so don't support them!**<br>
A small `d3d8.dll` that lets **Castle of Shikigami 3** (Shikigami no Shiro III, the Taito Type X version) run on a normal Windows PC with a gamepad or keyboard. No TeknoParrot and no JVS hardware are needed.<br>
This repository holds only source and notes. **No game data is included**; you use your own legally owned copy.

## About

Why did I make this? Because it's fun and for my own personal research to see the capabilities of Claude.<br>
While Claude was used I put effort in making sure there are balanced gameplay.<br>
I did all the testing and planning.

This is the PC shim only. There is no Arrange Mode yet.

## Dramatic Change Mode

Modelled on the Xbox 360 version: one player takes two characters and swaps between them during play. It needs the patched `game.exe` from the web patcher. Original Arcade is left as it was.

**Picking the pair**

- Choose your first character and form, then your partner and form. The second pick opens a partner panel beside the first, with a pink **1P** cursor.
- The pair gets its own dialogue.

**Swapping (button 5)**

- Your partner takes over right where you are, shown as a white silhouette with rising sparkles.
- A shield protects you for about 2 seconds.
- Every enemy bullet turns into a coin, and all coins fly to you and are collected.
- There is a 5 second cooldown before you can swap again.

## Patching the game (web patcher)

Patch your own copy with the **[Web Patcher](https://iamthechuckster.github.io/Castle_Shikigami3_AC/)** . Everything runs in your browser; nothing is uploaded, and the page holds no game data.

## Using the shim

1. Copy `release/d3d8.dll` into your game folder, next to `game.exe`. `game.exe` is not modified.
2. Run `game.exe`.
3. On the first run `s3_shim.ini` is created next to it; edit that file to change the options below.

The shim is a `d3d8.dll` and not a `dinput8.dll`, because this game does not import `dinput8`. It loads the system `d3d8.dll` and forwards to it.

## PC shim options

`d3d8.dll` emulates the game's arcade I/O board and tweaks how the game is shown. Most of it can be changed in `s3_shim.ini`:

- **Controls:** the game has four buttons; a fifth is for character change in Dramatic Change Mode. XInput pads (player 1 and 2), generic USB pads and the keyboard are supported. Buttons are remapped in the ini.
  - Keyboard: arrows, Z X C V B = buttons 1 to 5, 1 start, 5 coin, F1 service, F2 test.
  - Pad (default): X = button 1, RB = button 2, Y = button 3, A = button 4, LB = button 5, Start, LT = coin, RS = service, LS = test, d-pad or left stick to move.
  - Generic USB pads are off by default (`[Joystick] Enabled=0`); turn them on if your pad is not an Xbox pad.
- **Saves:** the game's `d:\SHI3.dat`, `d:\s3stg.dat` and `d:\s3rnk.dat` files are kept in a `save` folder next to `game.exe`.
- **Display:** windowed mode (`Windowed`, `WindowScale`), a choice of monitor (`Monitor`), and a fix so Windows 10 and 11 no longer hide the 16-bit mode the game may ask for.
- **Fullscreen:** with `Windowed=0` and `KeepAspect=1` the game fills the monitor as a borderless window and keeps its aspect ratio, with black bars. `KeepAspect=0` is the original exclusive fullscreen, which stretches the picture.
- **Exclusive fullscreen:** with `Windowed=0`, `Exclusive=1` uses the game's own exclusive fullscreen (the display switches to 640x480); `KeepAspect` is ignored. `TateMode=0` overrides it, because exclusive fullscreen cannot turn the picture.
- **Frame limit:** `FrameRate=60` holds the game at arcade speed on high refresh rate monitors.
- **Smoothing:** `Smoothing=0` (default) keeps hard pixels; `1` filters the enlarged picture. It applies with `TateMode=0`, or with `Windowed=0` and `KeepAspect=1`.
- **Tate mode:** `TateMode=1` (default) leaves the picture on its side, for a monitor that is physically turned. `TateMode=0` turns it 90 degrees so it stands upright on a normal landscape screen.
- **Scanlines:** `Scanlines=1`, with `ScanlineStrength`, `ScanlineSpacing`, `ScanlineThickness` and `ScanlineDirection`.
- **Input lag:** `BackBuffers` and `SyncFrames` (both on by default) limit how far the video path can queue frames; set `SyncFrames=0` if it stutters.
- **Log file:** `[Debug] Log=0` (the default) creates no `s3_shim.log`; set it to 1 to write one. `LogJVS=1` also logs every JVS packet.
- **Crash log:** `[Debug] CrashLog=1` (on by default) writes the fault address, registers and call addresses of a crash to `s3_shim.log` and a `s3_crash.dmp` beside `game.exe`.

The defaults in a new ini are the author's own settings: fullscreen on monitor 2 with `KeepAspect=0`, scanlines on at strength 50. Edit the ini for a single window on your main monitor.

### Status

Tested so far: the game boots, finds the emulated I/O board and polls it, and scanlines turn on. Not tested yet: playing with the four buttons, fullscreen on other setups, rotation, saves being written, and the test menu. The English test menu patches of the GigaWing shim are not ported.

### Building

On Windows with WSL (or any Linux) with `i686-w64-mingw32-gcc` installed:

```
sh shim_src/build.sh
```

The output is `release/d3d8.dll`. Notes for developers are in `dev_notes/dev_notes.md`.

## Credits

- [IAmTheChuckster](https://github.com/IAmTheChuckster) — project, testing
- [Claude](https://claude.ai) (Anthropic) — reverse engineering and shim code
- The shim is adapted from the GigaWing Generations Arrange shim by the same author.

## AI Usage
Get a tissue

## Disclaimer

This repository contains a fan-made tool for research and technical analysis. The repository does not intentionally distribute the original game, its executable or its assets. Users must obtain their own copy of the original game. This project is unofficial and is not affiliated with, endorsed by, or authorized by the game's developer or publisher. All rights to the original game and its associated intellectual property remain with their respective rights holders. No license to third-party copyrighted material is granted by this repository.
