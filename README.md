# Visuals engine module for MHGU Recomp

Moving grass on the hunting maps and in villages, depth on ground and rocks, contact shadows, cel shading and other picture filters for *Monster Hunter Generations Ultimate* on
[MHGURecomp](https://github.com/morerokk/MHGURecomp) (Windows; Linux as a test build). It is an *engine module*: a native library the port loads from
its `engine_modules/` folder. It is not a mod and not a Forge plugin, and it does not work on Switch or in an emulator. It is
maintained here, not by the port's maintainers: please report problems with it here.

![Grass, and grass with cel shading](docs/grass-and-cel.jpg)
![The same stones without and with depth](docs/depth.jpg)

## Install
1. Download `visuals-module-<version>.zip` from the Releases page. It has the module for Windows and Linux.
2. Close the game and copy the `engine_modules` folder from the zip into the folder where `mhgurecomp.exe` is.
3. Add a line `visuals` to `engine_modules\enabled.txt` (create the file if it doesn't exist).
   Windows hides file endings: make sure it is not called `enabled.txt.txt` (Explorer: View > File name extensions).
4. Start the game. `log.txt` should say `[engine modules] visuals: loaded`.

**Linux (experimental):** the same zip and steps; the port loads `visuals.so` instead of `visuals.dll`. It has not been played with
yet: reports are welcome, please with your `log.txt`.

To uninstall, remove the line from `enabled.txt` and delete `engine_modules\visuals`.

Engine modules are native code that runs with the game's rights. Only enable ones you trust; this one is open source here and
downloads nothing.

## Settings
In the game: Forge menu (Insert) > Plugin UI > Visuals. Changes show at once and are saved. The same settings, with
explanations, are in `engine_modules\visuals\visuals.ini`, which is read again whenever you save it.

- **Grass** is on from the start: height, width, density, distance, colour, wind. Hunters and monsters press it down.
  "No grass in this area" takes it away where you are; a list below it brings it back.
- **Ground and rocks: Depth** is off at first; 1 is as meant. Stones in the ground stand up, and cliffs and boulders get relief.
  On dirt paths people have trodden the stones in: "Flatten rocks on paths" says how much (0 = not at all), "Distance from the
  path" how far beside it they stand free again.
- **Contact shadows** are off at first: a soft shade in corners and where things touch. Grassy ground gets clearly darker with
  them; lower "Strength" if it is too much.
- **Filters** are off at first. **F6** takes the next one: cel shading, painting, ink, vivid, film, old photograph, night.
- **Cel shading** is for hunters and monsters only, unless you choose "Everything". Textures keep their detail;
  "Detail far away" at 0 paints distant ones over.
  "Lines get thinner with distance" is off at first: outlines then have the same width at any distance.
- Saturation, contrast, warmth, vignette and sharpness work with any filter or none.


### Looks: share your settings as one line
Under "Share and reset" in the menu, "Copy my look" puts your settings on the clipboard as one line of text, and "Paste a look" applies one
that you have copied. "Undo the last paste" brings yours back. A line can also be put into `visuals.ini`; save the file and it
is applied. Your filter key and your areas without grass are never part of a look.

A look has a part for the picture (`Filter=..`, also depth and contact shadows), one for the grass (`Grass=..`), or both. A part it doesn't have stays as you
have it; in a part it has, what the line doesn't name goes back to the default. Some to try:

| Look | Line to copy |
|---|---|
| Clear day | `[Visuals] Filter=0, Saturation=1.25, Contrast=1.08, Warmth=0.1, Sharpen=0.4` |
| Comic heroes | `[Visuals] Filter=1, Outline=2.4, Saturation=1.2, Contrast=1.1` |
| Cartoon world | `[Visuals] Filter=1, Outline=1.8, OutlineScales=1, CelTarget=0, TextureDetail=0.6, Saturation=1.3, Contrast=1.08` |
| Golden evening | `[Visuals] Filter=0, Saturation=1.15, Contrast=1.05, Warmth=1, Vignette=0.25` |
| Grim hunt | `[Visuals] Filter=0, Saturation=0.6, Contrast=1.1, Warmth=-0.3, Vignette=0.3, Sharpen=0.3` |
| Tall meadow (grass only) | `[Visuals] Grass=1, GrassHeight=62, GrassWidth=4, Wind=1.6, GrassTip=1.25` |
| Dry autumn (grass only) | `[Visuals] Grass=1, GrassHeight=42, GrassRed=1.6, GrassGreen=1.05, GrassBlue=0.6` |

![Cel shading only on hunters and monsters](docs/characters.jpg)
![The settings in the Forge menu](docs/menu.jpg)

Measured on a Radeon RX 9070 XT at 3440x1440: grass costs about 5 to 8 percent of the FPS, cel shading about 12 percent. Depth costs about
6 percent and contact shadows about 12 percent, all three with grass about 17 percent (measured in one stony area, Jurassic
Frontier 5, with the graphics card as the limit). If
that is too much, lower "Blades in a tuft", "Density" or "View distance" under Grass.

## Known limits
- Made with MHGURecomp 0.24.1 and played on 0.25.6. On 0.25 grass needs 1.1.1 or newer. The module depends on the port's internals, so a new release of the port may break it.
- Grass grows only where the ground is green: none in Pokke, Yukumo, the Soaratorium and the Hunters' Pub, and hardly any in the Jungle.
- No filters and contact shadows with MSAA. Depth has not been tried with it.
- Depth only shapes the surface: the outline of a rock stays as it is. It has been looked at closely in a few areas, so some ground may stay flat or look odd. Please report where (map and area).
- When depth is on, the module saves what it works out in `engine_modules\visuals\heights` (about 0.3 MB for each texture). The folder can be deleted at any time.
- **Not tested:** online play. Reports are welcome.

## Build
Needs MSYS2 with the UCRT64 `gcc`, and the Vulkan SDK. In PowerShell:

    .\build.ps1 -release                                      # makes visuals.dll
    .\build.ps1 -dst "C:\path\to\MHGURecomp\engine_modules"   # builds and installs

On Linux, with clang and the Vulkan headers:

    ./build.sh                                    # makes visuals.so
    ./build.sh ~/MHGURecomp/engine_modules        # builds and installs

## How it works
No file of the port is changed. The module redirects the program's Vulkan calls (its imports; on Linux its GOT) to its own functions, and replaces
`vk_glsl_to_spirv` to learn which GLSL a shader came from.

1. **Planting:** when a map area is loaded, a background thread reads its ground, materials and textures from the game's memory and
   plants tufts where the ground is green and no path lies on it (well under a second). So the grass should also fit maps
   and textures that mods have changed (not tested yet).
2. **Grass:** right after a ground mesh is drawn, its tufts are drawn with a copy of that pipeline: the ground's own shaders
   plus blades, so light, shadow, fog and colour are the map's. Blades get simpler with distance.
3. **Screen stage:** between the 3D scene and the game's own effects, so the HUD is untouched. The scene's picture is copied,
   then one full-screen shader writes the result.
4. **Depth:** a copy of the game's pipeline looks along the camera's line into the surface and takes the texture from where the line
   meets it. How high stones stand is worked out once from the texture, in the background, and saved. Where the paths are comes
   from the loaded map.
5. **Only hunters and monsters:** copies of the game's pipelines write a mark into the picture's fourth channel. The screen
   stage reads it and puts back what the game expects.
6. **Menu:** drawn after the plugins' sections with the port's own ImGui, found by name in the exe's symbol table. If that
   fails, the log says so and `visuals.ini` still works.

| File | What |
|---|---|
| `visuals.c` | the hooks, finding the map area, settings, drawing the grass |
| `plant.c.inc`, `bc7.c.inc` | planting: reading the ground and its textures from the game's memory |
| `post.c.inc`, `post.h` | the screen stage and its shaders |
| `relief.c.inc` | depth: its shader and pipelines |
| `heights.c.inc`, `stones.c.inc` | how high a texture's stones stand, and the folder it is saved in |
| `paths.c.inc` | where the map's paths and layers of earth are |
| `menu.c.inc` | the section in the Forge menu |
| `windows.c.inc`, `linux.c.inc` | what differs between the two: hooks, files, threads, keys |
| `engine_module_api.h` | the port's `runtime/engine_module_api.h` |

A new setting needs one line each in `keys` (`visuals.c`), `menu_items` (`menu.c.inc`) and `visuals.ini`.

## License
Copyright (c) 2026 Huss3A. [CC BY-NC 4.0](LICENSE): use, change and share it, give credit to Huss3A, don't sell it.
`engine_module_api.h` comes from MHGURecomp and keeps its MIT licence ([LICENSE-MHGURecomp-MIT.txt](LICENSE-MHGURecomp-MIT.txt)).
No game data is included. Not affiliated with Capcom or the MHGURecomp maintainers.
