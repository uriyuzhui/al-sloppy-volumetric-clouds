# Provenance

The Al-Sloppy Volumetric Clouds managed bridge, native renderer, shaders, volume generator, tests and build script were written for this project. The distributed noise volume is generated from a numeric seed. No implementation code, shaders, weather maps or textures from another cloud mod were used.

The project uses locally installed KSP and Unity assemblies as API references. The package contains no game assemblies, game assets, screenshots or other mods. Direct3D 11 and D3DCompiler 47 are provided by Windows. The test installation's additional mods are independent of Al Sloppy Volumetric Clouds.

The native build uses Zig 0.13.0 and MinGW-w64. Their notices are included under `notices/`. Python, NumPy, SciPy and Pillow are development dependencies. No Python environment or compiler is included in the distribution.

The project is independent of the game and other mod authors.
