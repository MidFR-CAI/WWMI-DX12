# WWMI DX12

Run [WWMI](https://github.com/SpectrumQT/XXMI-Launcher) (XXMI) mods for **Wuthering Waves** on
**DirectX 12**, without forcing the game to DirectX 11.

XXMI runs WWMI through 3DMigoto, which only works on DX11. WWMI DX12 loads into the game on
DX12 and does WWMI's work there: it reads the same mod `.ini` files, so mods work unchanged.

> Experimental. See [Not yet](#not-yet), and please report what does not work.

## Download and use

1. Download the latest zip from [Releases](../../releases) and unzip it anywhere.
2. Close the game. Run `WWMI12.exe` and accept the admin prompt.
3. The first time, pick your WWMI Mods folder (`XXMI Launcher\WWMI\Mods`) and the Wuthering
   Waves game folder (with `Wuthering Waves.exe`). They are saved in `config.ini`.
4. It starts the game on DX12 and loads into it. Its window closes by itself about a minute
   after the game starts.

Mods are made for the HD texture set. WWMI DX12 starts the game on HD, or on UHD when that is
the only set installed (texture swaps by hash then do not match). `--hd` and `--uhd` force a
set; `--wait` waits for a game you start yourself.

It also applies the game settings WWMI-DX12's launcher uses: in `Engine.ini`, full texture
streaming and `r.MipMapLODBias=-1` (so the HD top mips mods are made from load); in
`UserEngine.ini`, `r.Kuro.SkeletalMesh.DistanceLODBaseFOV=165` (modded models keep full detail
further away). The first run keeps the original as `Engine.ini.wwmi12.bak`.

| Key | Action |
|---|---|
| Alt+F9 | Mods on or off, with a beep (also resets the fail-safe) |
| F10 or Alt+F8 | [Update hashes](#hash-auto-update) of the mod of the character on screen, after a game update |
| Alt+F10 | Reload the Mods folder (inis, buffers, textures), like XXMI's F10 |
| Mod keys | Each mod's own toggles, as in XXMI (remembered between runs) |

Logs: `%USERPROFILE%\wwmi12`.

## Hash auto-update

Game updates change the hashes mods match on, which breaks mods on DX11 too. Put the broken
character on screen, as the active character or alone, close enough that the textures are sharp,
and press F10. Mods go off for a few frames while several frames of the game's own draws is
recorded, then come back on with the fixes:

- **Mesh**: a mod whose mesh hash is no longer drawn gets the hash of the drawn mesh that has
  all of its components (same first index and index count), if exactly one does. The mod's
  textures are then checked in a second pass by itself.
- **Textures**: each of the mod's texture hashes the game never showed is paired with a texture
  bound in that character's draws that no mod knows and few other meshes use, by how alike they
  look. Small thumbnails of both are compared, as mod textures are edits of the game's. A weak or
  ambiguous best match is reported and left alone; so is a texture never seen whole (still
  streaming in: get closer and press again).

Each changed ini is backed up next to itself (`<ini> <date> <time>.BAK`, which no loader reads),
its `hash =` lines are rewritten and mods are reloaded. A beep when something changed, a
different one when nothing did. The report is in `hashfix.log`.

## Reporting a problem

Open an [issue](../../issues) with `wwmi12.log`. Please say whether the mod works
on DX11 with XXMI.

## What works

- Mod meshes and draw lists, with every mod that targets a mesh drawing its own components.
- The ini logic mods use for toggles: conditions, `$var = expr`, `[Present]`, `[Key*]` sections.
- Merged skeletons and blend remaps, on the CPU once a frame. Which of b3 and b4 hold bones is
  read from each vertex shader.
- Shape keys: the game's weights applied to the mod's own shape key data.
- Textures: `ps-tN =` slots, `this =` by hash, and RabbitFX's `SetTextures`.
- A fail-safe: after 16 faults in its own code it stops drawing mods; Alt+F9 tries again.
- A VRAM budget: near the game's video memory budget, textures of mods off screen for about
  10 seconds drop to small copies, restored when they are drawn again.

## Not yet

CustomShader sections, WWMI's own hotkeys and menus, two copies of one character with separate
skeletons, and RabbitFX's glow, FX map and colour shift (`CommandList\RabbitFX\Run`).

## How mod hashes work on DX12

Taken from the XXMI-Libs source and checked against installed mods (`tests/test_hash.cpp`).

- **Buffer hash:** `crc32c(crc32c(0, data), D3D11_BUFFER_DESC)`, seed 0, computed once at
  creation. DX12 has no such description, so the DX11 descriptions a UE4 build would use are
  tried (`src/report.cpp`).
- **`hash =` in a component override is the vb0 hash**, not the IB hash: WWMI runs
  `CheckTextureOverride = vb0` and picks the component by `match_first_index` and
  `match_index_count`.
- **Shape key buffers and the bone constant buffer** hash the description alone.
- **Shaders:** FNV-1 64 over the bytecode. Only DXBC compares with DX11 hashes; DXIL does not.
- **RabbitFX** regex-patches DX11 shader assembly, which cannot match DXIL. Its texture slot
  replacement is rebuilt instead: each pixel shader a RabbitFX mod draws with is disassembled
  once (with `dxcompiler.dll`), its texture samples listed, and RabbitFX's rules applied.

## Build

Needs Visual Studio 2022 (C++), CMake, git and the Windows 10 SDK (for `dxc.exe`,
`dxcompiler.dll` and `dxil.dll`; set `WWMI12_DXC_DIR` if yours is not 10.0.22000.0).

```bash
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```bash
cmake --build build --config Release
```

```bash
powershell -ExecutionPolicy Bypass -File packaging\package.ps1 -Version 0.1.0
```

The last one makes the release package in `dist\`. Tests, without the game:
`build\Release\test_hash.exe`, `build\Release\test_hashfix.exe` and
`build\Release\smoketest.exe "%CD%\build\Release\wwmi12.dll" "%TEMP%\wwmi12_smoke"`.

| File | Purpose |
|---|---|
| `src/hooks.cpp` | All D3D12 hooks |
| `src/tracker.cpp` | Buffers and upload hashes by GPU address range |
| `src/capture.cpp` | Per-command-list recording, ordered at `ExecuteCommandLists` |
| `src/report.cpp` | Hash candidates, `frame.log`, `crossref.log` |
| `src/modindex.cpp`, `src/modobject.cpp` | Mod inis: hashes, buffers, draw lists |
| `src/replace.cpp` | Loads mod buffers, swaps matched draws, restores bindings |
| `src/hashfix.cpp`, `src/thumbs.cpp` | Hash auto-update: the matching, and GPU thumbnails of textures |
| `src/skeleton.cpp`, `src/shapekeys.cpp` | Merged skeleton, shape keys |
| `src/rabbitfx.cpp`, `src/dxil.cpp` | RabbitFX texture slots, from DXIL disassembly |
| `inject/inject.cpp` | `WWMI12.exe` |

## License

[MIT](LICENSE). Not affiliated with XXMI, WWMI or Kuro Games. `dxcompiler.dll` and `dxil.dll`
in the release package are Microsoft's DirectX Shader Compiler, redistributed with it.
