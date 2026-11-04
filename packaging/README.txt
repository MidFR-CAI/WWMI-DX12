WWMI12
======

Runs WWMI (XXMI) mods for Wuthering Waves on DirectX 12, so you do not have to force the
game to DirectX 11. Experimental: see "Not yet" below.


Requirements
------------
- Windows 10 or 11, 64-bit.
- Wuthering Waves, installed.
- Your WWMI mods, in XXMI Launcher's WWMI\Mods folder (install them as usual with XXMI).
  XXMI itself does not need to run.


How to use
----------
1. Unzip this folder anywhere and keep its files together.
2. Close the game. Run WWMI12.exe and accept the admin prompt.
3. The first time, it asks for two folders, and remembers them in config.ini:
     - your WWMI Mods folder (XXMI Launcher\WWMI\Mods)
     - the Wuthering Waves game folder (the one with "Wuthering Waves.exe")
4. It starts the game on DirectX 12 and loads WWMI12 into it. Wait for its window to close
   by itself, about a minute after the game starts.

Texture tier: mods are made for the HD textures. WWMI12 starts the game on HD, or on UHD
when that is the only set installed (texture swaps by hash then do not match).
  WWMI12.exe --hd     force HD
  WWMI12.exe --uhd    force UHD
  WWMI12.exe --wait   start the game yourself; WWMI12 waits for it

It also sets the game settings WWMI-DX12 uses (Engine.ini: full texture streaming and a mip
bias, so the HD textures mods are made from load; UserEngine.ini: modded models keep full
detail further away). The first run keeps the original Engine.ini as Engine.ini.wwmi12.bak.


Keys (in game)
--------------
F9            mods on or off (also resets the fail-safe)
F6            reload the Mods folder, like XXMI's F10
F10           capture one frame to the logs (for bug reports)
F8            RabbitFX textures on or off
Mod keys      every mod's own toggle keys work as in XXMI, and are remembered


Logs and problems
-----------------
Logs are in %USERPROFILE%\wwmi12 (wwmi12.log, frame.log, crossref.log).

If a mod does not look right, open an issue on the GitHub page with wwmi12.log, and if you
can, a capture: press F10 once with the character on screen, then attach frame.log and
crossref.log too. Please also say whether the mod works on DirectX 11 with XXMI.

Not yet: CustomShader sections, WWMI's own hotkeys and menus, two copies of one character
with separate skeletons, RabbitFX's glow, FX map and colour shift.

To remove WWMI12, delete this folder. Changing folders: edit config.ini, or delete it to be
asked again.

dxcompiler.dll and dxil.dll are Microsoft's DirectX Shader Compiler, redistributed with it.
