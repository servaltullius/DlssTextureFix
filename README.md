# DlssTextureFix

An SKSE plugin for Skyrim Special Edition that stops one cause of GPU freezes with DLSS in DirectX 11 on NVIDIA cards.

[한국어 설명](README_KO.md)

## Symptoms

- The game hangs on a loading screen, often when you load a save while already playing, and does not come back.
- The Windows system log has an `nvlddmkm` error (event 153) at that time, and the D3D11 device is lost with `0x887A0006`.

Other problems can look the same. The log described below shows whether this one occurred.

## Cause

1. DLSS runs CUDA programs inside the game's D3D11 device (`NvAPI_D3D11_LaunchCubinShader`). It passes textures as numbers. It asks NVAPI once for the number of a view and keeps it.
2. If a texture was the target of `CopyResource` before its number was asked for, the number changes once in the next frame. If it was not, the number stays. An upscaler that copies the depth buffer before it starts DLSS meets this condition.
3. The driver gives the old number to a texture that the game creates later. From then on DLSS reads that texture instead of the depth buffer.
4. When the game destroys that texture, the GPU faults in the next frame.

The change of the number happens without the game too: `fix_test real` shows it on the installed driver, and that the plugin passes the right number on. It does not show the freeze. The public documentation does not say whether the driver may change the number or DLSS has to ask again, so it is open which of the two is at fault.

## What the plugin does

Just before a CUDA program starts, it compares every texture number DLSS passes with the number the view has now, and replaces the ones that are out of date. DLSS and the upscaler keep all their features.

Where the driver keeps the number inside a view is not documented. The plugin finds the place again in every session from at least six numbers that NVAPI reports, and checks it against every further one. It changes nothing when it finds no place, when several possible places disagree, when the view leads to another driver object than before, or when a number may belong to more than one view. Numbers of different D3D11 devices are kept apart.

Numbers that are passed without a sampler cannot be told apart from sizes. They are only written to the log. In the versions examined so far, DLSS passes all its textures with a sampler.

It uses no code, address or structure of the game, needs no Address Library and does not connect to the internet.

## Limits

- It does not help with FSR or XeSS, with AMD or Intel cards, or with DLSS in DirectX 12.
- It has been run on one PC only: RTX 4090, driver 621.40, DLSS 310.8.0.
- It has been run with Skyrim 1.5.97, 1.6.1170 and 1.7.104. On each of them it found the outdated number and corrected it, and three loads of a save in a row went through without a driver error.
- The freeze itself was measured on 1.6.1170. Each run loaded a save and, a few seconds later, asked for it again; the second load then waited at the game's message about missing plugins. The freeze comes only if the game deletes the texture that got the old number, and it does not do so in every run.

  | | Runs | Freezes | Runs that went on after the texture was deleted |
  |---|---|---|---|
  | Without the correction | 10 | 9 | 0 |
  | Builds before the release, same correction | 12 | 0 | 6 |
  | Released build | 10 | 0 | 1 |

  In the one run without the correction that did not freeze, the texture was not deleted. The other 15 corrected runs say little about the correction: the texture was not deleted in 10 of them, and 5 were not recorded. Four more runs without the correction are not counted, because the recording tool changed what happened. It kept the texture alive in two of them. In the other two it ran the commands one at a time, and one of those froze.
- In only one run of the released build was the texture seen to be deleted, so I also made that happen on purpose. A separate test plugin, which is not part of this mod, gave the old number to a texture of its own and deleted that texture when the second load began. The rest of the test was the same.

  | Forced test | Runs | Freezes | Runs that went on after the texture was deleted |
  |---|---|---|---|
  | Without the correction | 4 | 4 | 0 |
  | Released build | 9 | 0 | 9 |

  Without the correction the GPU stopped 0.4 to 4.2 seconds after the deletion, each time while reading the deleted texture. With the released build, DLSS kept passing the old number for another 50 to 79 seconds in 8 runs, and the game went on. In the ninth run another texture took the old number after 4.1 seconds, so that run says little. The forced test shows what the correction does in this situation. It does not show how often the game freezes by itself.
- Only one upscaler mod has been tried. The upscaling in Community Shaders has not been tested.
- It has not been tried together with another plugin that hooks the same three NVAPI functions.
- Other 1.6 versions, the GOG version and VR have not been run. Nothing in the plugin depends on the game version, so it should work there too.

## Log

`Documents\My Games\Skyrim Special Edition\SKSE\DlssTextureFix.log` (`Skyrim Special Edition GOG` for GOG, `Skyrim VR` for VR)

| Text | Meaning |
|---|---|
| `corrected from here on` | A number was out of date and is being corrected. |
| `textures: checked` | The plugin knows where this driver keeps the numbers and compares them. Without the line above, no number has been out of date so far. |
| `textures: not checked yet` | DLSS has asked for too few textures until then. Look again later: `textures: checked` is written as soon as there are enough. |
| `nothing will be changed` | The plugin cannot help with this driver or this DLSS version. |
| `NOT corrected` | A number may be out of date, but it is not certain which one is right. It is left alone. |
| `no NVIDIA driver here` | The plugin is not needed. |

## Building

Visual Studio 2022 with the C++ tools and CMake 3.24 or later:

```powershell
cmake -S src -B build -A x64
cmake --build build --config Release
```

`build.sh` builds and runs all tests. The tests `renumber`, `unknown` and `real` need an NVIDIA card. `python -I pack.py` then makes the ZIP in `dist/`.

## Licence

[GPL-3.0](LICENSE). `src/minhook` is [MinHook](https://github.com/TsudaKageyu/minhook) 1.3.4 under its own licence, see [src/minhook/LICENSE.txt](src/minhook/LICENSE.txt).
