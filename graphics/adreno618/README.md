# iOS 18.7.8 drawn by the Adreno 618

What makes `/darwin/lib/libdarwin-gl.dylib` and `/darwin/lib/libOSMesa.8.dylib` for miatoll (kernel: `a618=8`).

| File | What it is |
| --- | --- |
| `merge.py` | Mesa 25.0.7 with the Bergamota project's patch (MIT) and this project's own for the kernel's DarwinGPU |
| `darwin_hw_drm.c` | their entries for IOSurfaces, over DarwinGPU |
| `mesa.sh` | configures and builds that Mesa for arm64e |
| `darwin_gl_setup.c` | first in the library: its output to the console, the shader cache |
| `shim18.sh` | the library itself, of `userland/userland/src/{eagl,gl_bergamota,ca18_hook}.c` and `ca18_context.m` |

The paths in the scripts are those of the machine they were written on (`$HOME/hakios`).

CoreAnimation's OpenGL ES renderer in 18.7.8 has no shader for `ds8` (the first step of the blur behind a panel), `vcm`
(vibrant layers), `vrd`/`vrb` (a blur whose radius varies), `c4p` and some more, and draws those with no program.
`src/eagl.c` draws them; its numbers for the functions were 16.5's, and `src/ca18_hook.c` matches them by name.
Seen on a Redmi Note 9 Pro: the dock, folders and Control Center as they should be, where a library that passes those
draws on leaves black squares.
