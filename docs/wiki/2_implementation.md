# Implementation

A gap in a cloud bank seen from orbit should still be there when you fly through it. ASVC uses the same global cloud maps for both views.

![The annual replay packs ERA5 cloud cover from 1440 × 721 to 360 × 180. The GPU builds orbital atlases up to 8192 × 4096 and filters their masks over 12 km to guide local cloud formation.](weather-pipeline.svg)

## From ERA5 to the orbital atlas

1. **Sample the weather.** ASVC’s offline tools take low, middle and high cloud cover from ERA5, a reconstruction of Earth’s past weather. They combine six-hourly snapshots from 1962–63 with winds, temperature and moisture.
2. **Loop one year.** The packer blends a 30-day overlap into a 365-day loop. Each of the 1,460 frames stores cloud cover and type at 360 × 180. Supporting maps use 180 × 90 or 90 × 45.
3. **Build the atlas.** The GPU moves clouds between snapshots using wind and estimated motion. It adds procedural detail as it upsamples the maps. Each atlas has four channels, one for each layer’s opacity and one for cloud-top relief.

The older single-snapshot renderer can turn a 720 × 360 snapshot into one 16384 × 8192 atlas. The annual replay blends two 8192 × 4096 atlases and can reduce their resolution during time warp.

## How orbit guides local clouds

**Orbit.** ASVC projects the three opacity masks onto curved layers around the planet. Cloud-top relief shapes the lighting, and the layers cast shadows below.

**Flight.** ASVC samples the same masks over a 12 km footprint. A clear patch suppresses the corresponding cloud layer. Within cloudy patches, local humidity, cloud heights and 3D noise shape individual billows. Deep convection can grow independently where weather conditions allow.

## Ray marching and performance

- In flight, each camera ray samples density and light along its path with a default budget of 32 steps.
- Rays skip empty space and stop when dense clouds block nearly all light. Nearby samples share cached lighting.
- ASVC reuses previous frames and reconstructs the full image from a half-width, half-height cloud buffer by default.

[Contents](0_introduction.md) · [Installation](1_installation.md)
