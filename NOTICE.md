# Provenance

The Al-Sloppy Volumetric Clouds managed bridge, native renderer, shaders, volume generator, tests and build script were written for this project. The distributed noise volume is generated from a numeric seed. No implementation code, shaders, weather maps or textures from another cloud mod were used.

The project uses locally installed KSP and Unity assemblies as API references. The package contains no game assemblies, game assets, screenshots or other mods. Direct3D 11 and D3DCompiler 47 are provided by Windows. The test installation's additional mods are independent of Al Sloppy Volumetric Clouds.

The native build uses Zig 0.13.0 and MinGW-w64. Their notices are included under `notices/`. Python, NumPy, SciPy, Pillow, OpenCV and Numcodecs are development dependencies. No Python environment or compiler is included in the distribution.

The project is independent of the game and other mod authors.

## ERA5 weather

Contains modified Copernicus Climate Change Service information (2026). The bundled weather archive uses 1962–1963 ERA5 reanalysis produced by ECMWF for C3S, accessed through WeatherBench 2 and ARCO-ERA5. ASVC resamples the fields, derives cloud properties and motion, blends the annual seam and compresses the results.

Hersbach et al., ERA5 hourly data on [single levels](https://doi.org/10.24381/cds.adbb2d47) and [pressure levels](https://doi.org/10.24381/cds.bd0915c6), Copernicus Climate Data Store. The source data is provided under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). Neither the European Commission nor ECMWF is responsible for any use made of the information.
