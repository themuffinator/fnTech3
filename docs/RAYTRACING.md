# Ray Tracing Guide

fnTech3's path-traced lighting is built directly into the **Vulkan** renderer
(`cl_renderer vk`) and controlled by `r_rt_mode`. Instead of the lighting each
map had painted onto its walls in advance, it works light out the way light
really travels -- from each map's own lamps, glowing surfaces, sky and sun --
with true shadows, light that bounces off walls, and reflections. It only
changes the picture: gameplay, online play and demos are exactly the same.

By default, `r_rt_mode` is `0`, so the Vulkan renderer draws normally with zero
ray-tracing overhead, extensions, or memory allocations. Turn on `r_rt_mode 1`
(followed by `vid_restart`) whenever you want path-traced lighting; if your
graphics card cannot trace, Vulkan falls back to normal drawing automatically.

## What you need

- **A graphics card with Vulkan** and up-to-date drivers. Path tracing runs in
  one of two ways, which produce the same picture:
  - with the card's **ray-tracing hardware** (`VK_KHR_ray_tracing_pipeline` /
    `VK_KHR_ray_query`), on cards and drivers that offer it to fnTech3;
  - with **compute shaders**, which work on any Vulkan card with descriptor
    indexing, though more slowly.

  fnTech3 picks the hardware path when it can and compute otherwise. The shared
  client is a 32-bit program, and some drivers only expose hardware ray tracing
  to 64-bit programs -- the NVIDIA Windows driver fnTech3 is developed on is
  one -- so even a ray-tracing card may trace with compute in the 32-bit client.
- **The Vulkan renderer file**, `fnql_vk_x86`, beside `fntech3.exe`. It comes
  in the download.

Every game with a client can use Vulkan ray tracing. It traces the model
formats of Quake III Arena and its relatives, and Medal of Honor's; models it
cannot trace -- those of Alice and F.A.K.K.2, for example -- are drawn the
normal way, without traced shadows or reflections. Return to Castle
Wolfenstein, Enemy Territory and both Elite Force modes have been drawn with it
in testing, but, like those games themselves, that is still experimental.

Medal of Honor's terrain and static map scenery are traced too
([terrain details](fntech3/2026-10-11-mohaa-rtx-world.md)), and so are its
characters, vehicles, weapons and props, which cast traced shadows and show in
reflections. A vehicle you ride inside, such as the truck at the start of
`m1l1`, is drawn the normal way in your view, so that you can see out of it,
and still casts its traced shadow
([model details](fntech3/2026-10-29-mohaa-rtx-tiki-models.md)). Its outdoor
maps are lit by the sun and sky each map names, casting the same shadows as the
game's own lighting ([sun details](fntech3/2026-10-16-mohaa-worldspawn-sun.md)),
and by every lamp the level holds, each lamp pointed the way the level points
it ([lamp details](fntech3/2026-10-28-mohaa-rtx-light-entities.md)). Alice's
and F.A.K.K.2's maps are lit by the sun each level names in the same way
([details](fntech3/2026-10-22-fnq-shadow-formats.md)). Return to Castle
Wolfenstein's sun shines as strongly as the maps' own lighting had it
([details](fntech3/2026-10-22-fnq-shadow-formats.md#sky-suns-in-the-path-tracer)).

## Turning Ray Tracing On

Open the console and type:

```cfg
seta cl_renderer "vk"
seta r_rt_mode "1"
vid_restart
```

To turn path tracing back off while staying on Vulkan, set `r_rt_mode 0` and
run `vid_restart`. To switch back to the default OpenGL renderer, use
`cl_renderer glx` and `vid_restart`. `r_rt_caps_report 1` shows what your
graphics card supports when ray tracing starts, and the console prints which
tracing backend (`hardware` or `compute`) is active.

> [!NOTE]
> The older `cl_renderer rtx` setting and `renderer_switch rtx` command are
> deprecated aliases: fnTech3 logs a warning, loads the Vulkan renderer (`vk`),
> and enables `r_rt_mode 1`. Update saved configs to `cl_renderer vk` and
> `r_rt_mode 1` (and rename any old `rtx_rt_*` settings to `r_rt_*`).

### Ray tracing or normal drawing

- `r_rt_mode 0` draws normally with Vulkan rasterization and allocates no
  ray-tracing resources or extensions. This is the default.
- `r_rt_mode 1` path traces the main view. (Any legacy `r_rt_mode 2` value is
  treated as `1`.)

Normal Vulkan drawing also keeps sun and dynamic-light shadows on Wolfenstein
levels with a distant sky view, such as `forest`; enable sun shadows with
`r_csmShadows 1`, then `vid_restart`
([details](fntech3/2026-10-22-rtx-portal-sky-shadows.md)). Optional
[global fog](DISPLAY.md#optional-global-fog) reaches the world behind those
distant sky views as well
([details](fntech3/2026-10-22-portal-fog-caster-parity.md)).

If ray tracing cannot start, or a frame fails, Vulkan tells you why in the
console and carries on drawing normally. Keep `r_rt_require 0` for play: `1`
makes such a failure stop the renderer instead, which is only for testing.

`r_rt_backend` chooses how rays are traced: `0` (the default) uses ray-tracing
hardware where available and compute otherwise, `1` requires hardware only, and
`2` forces compute shaders. Use `vid_restart` after changing it.

Vulkan uses fnTech3's HDR scene buffer (`r_hdr 1`) by default; `r_hdr 0` gives
the games' original colour handling when comparing pictures with the original.

## What You Will See

- **Each map lit by its own lights.** Nothing painted in advance is used at
  all. Rooms are lit by the lamps their designer placed and by surfaces that
  glow -- lamps, windows, flames, screens -- and outdoors by the sky and sun.
  Quake Live's and Enemy Territory's maps keep no placed lamps, so their rooms
  are lit only by their glowing fixtures, the sky and the sun. A map is exactly
  as bright or as dark as its own lights make it, so some places look different
  from what you remember.
- **Light that moves with its source.** A fire's light flickers and swells with
  its flames, and a pulsing lamp or a blinking screen lights the room as it
  pulses or blinks, following what the surface shows from moment to moment. The
  light lags its source by a fraction of a second, and a fast flicker is
  softened. `r_rt_animated_lights 0` keeps such light steady
  ([details](fntech3/2026-11-05-rtx-animated-surfaces.md)).
- **Real shadows** from every light, soft where a light is large, and through
  grates, fences and cages. Rockets, muzzle flashes and other moving lights
  cast shadows too.
- **Bounced light.** Light reflects off walls and floors, so a sunlit floor
  lights the room around it. One bounce is the default.
- **Reflections** on shiny surfaces, which show the lights around them, glowing
  doors and screens included, with reflections smoothly fading out on rougher
  surfaces rather than popping at a hard threshold.
- **Ray-traced liquids.** Water bends the view into the pool and reflects the
  room, including things behind you and outside the screen. Deeper water
  absorbs more colour; looking up from below can reflect the underwater room.
  Opaque slime and lava keep their colour and glow, with traced reflections.
- **A clean picture.** Ray tracing starts out grainy, and fnTech3 smooths it as
  you play with a multi-channel denoiser and motion tracking. When everything
  stands still -- a paused demo, say -- it keeps refining towards a perfectly
  clean image without darkening or softening over time
  ([details](fntech3/2026-11-05-rtx-round.md#a-still-view-no-longer-darkens)).

Some things are always drawn the normal way, on top of the traced picture:
see-through and glowing effects, smoke and sparks, sprites, the sky, the HUD
and menus. Mirrors, portals, small views, cube-map screenshot faces and the
distant sky that Return to Castle Wolfenstein and Enemy Territory draw are
drawn normally too. Fog is drawn over the traced picture as usual. Your own
body is not shown directly, but it casts a shadow and appears in reflections.

Liquid tracing is on by default when `r_rt_mode 1` is active.
`r_liquidWarpScale` controls the waves (`0` makes the surface calm; default
`1`), and `r_liquidRipples` controls interaction ripples (`0` disables them;
default `1`) in games that supply them. The screen-space settings `r_liquid`,
`r_liquidResolution`, `r_liquidReflection` and `r_liquidRefraction` apply to
normal drawing. `r_rt_liquids 0`, followed by `vid_restart`, restores that
liquid path for comparison. Unusual cutout or strongly deformed liquids use
it automatically. There are no traced caustics or reflections of effects that
are drawn only by raster. This path has been checked on Quake III's `q3dm12`;
other games still need their own comparisons
([evidence](fntech3/2026-10-11-rtx-liquids.md)).

**Seeing it through a camera.** `r_rt_camera 1` shows the light as a camera
would see it, with automatic exposure that adapts as your eyes do when you move
between dark rooms and sunlit places, much as the Quake II RTX remaster does.
`r_rt_lighting 3` lights a map only from its sky and glowing surfaces, as
Quake II RTX lights Quake II, and always uses the camera.

The technical detail of what the path tracer owns, how it lights each map, and
the latest performance and quality measurements are in the
[Vulkan Ray Tracing Contract](fnql/VULKAN_RAYTRACING.md#path-tracer-scope-and-light-model)
and the [merge and overhaul record](fntech3/2026-12-03-vulkan-rt-merge-and-overhaul.md).

## Texture Packs With Material Maps

No original game includes them, but a texture pack can add *material maps* to
give the path tracer bumps, depth, shine, metal and glow. fnTech3 reads them
the way the OpenJK engine's rend2 renderer does, so packs made for rend2 work
here too.

The simplest way is to put images beside a texture, named after it:

| Image | What it holds |
| --- | --- |
| `<texture>_nh`, or else `<texture>_n` | A normal map, for bumps: red leans the surface along the texture's width, green along its height. In `_nh` the alpha is the surface's height, which gives it depth (white is the surface, black the deepest). |
| `<texture>_specGloss` | Shine colour, with glossiness in the alpha. |
| `<texture>_rmo`, `_orm`, `_rmos`, `_orms`, `_moxr` or `_mosr` | Roughness, metalness and occlusion (and specular, where an `s` is named) packed into one image, each letter one channel in that order (`x` is unused). |
| `<texture>_emissive`, or else `<texture>_luma` | Glow: what the surface gives off, and lights the room with, on top of its own colours. |

`<texture>` is the surface's main texture, without its extension; its scrolling
and other animation apply to the maps too. A metal reflects in its texture's
colour. Occlusion darkens the light that bounces into the texture's own creases
(the path tracer already finds the shadows of real geometry).

A pack's shader script can name the maps instead, inside a stage, with rend2's
words: `normalMap`, `normalHeightMap`, `specularMap`, `rmoMap`, `ormMap` (and
the other packings), and tune them with `roughness`, `gloss`,
`specularReflectance`, `specularScale`, `normalScale` and `parallaxDepth`.
Normal raster rendering draws such a stage normally and skips these words.

Only Vulkan path tracing (`r_rt_mode 1`) uses material maps. If a pack looks
wrong, set `r_rt_material_maps 0` and `vid_restart` to see the game without
them, or `r_rt_parallax 0` to keep the bumps but drop the depth.

## Settings

| Setting | Default | What it does |
| --- | --- | --- |
| `r_rt_mode` | `0` | `0` draws normally with Vulkan rasterization (zero RT overhead); `1` path traces the view. Needs `vid_restart`. |
| `r_rt_require` | `0` | `1` stops the renderer instead of drawing normally when tracing fails; for testing. Needs `vid_restart`. |
| `r_rt_backend` | `0` | `0` hardware where available, else compute; `1` hardware only; `2` compute only. Needs `vid_restart`. |
| `r_rt_caps_report` | `1` | Startup ray-tracing capability summary (`0` off, `1` compact when `r_rt_mode 1`, `2` detailed including `vkinfo`). |
| `r_rt_material_maps` | `1` | Use a texture pack's material maps. Needs `vid_restart`. |
| `r_rt_parallax` | `1` | Gives a pack's height maps depth; `0` draws those surfaces flat. |
| `r_rt_liquids` | `1` | Traced liquid reflections and water refraction; `0` restores normal liquid drawing. Needs `vid_restart`. |
| `r_rt_lighting` | `0` | `0` lights each map with its own lamps, glowing surfaces, sky and sun, with nothing painted in advance; `3` with the sky and glowing surfaces only, as Quake II RTX does. `1` and `2` are for comparing with the original lighting: `1` uses the painted lighting and traces only moving lights over it, `2` traces the lights as the map's tools painted them. |
| `r_rt_camera` | `0` | `1` sees the light through a camera, with automatic brightness; `0` shows it exactly as traced. `r_rt_lighting 3` always uses the camera. |
| `r_rt_emissive_light` | `2.0` | How much light glowing surfaces give off, as a multiple of how bright they look; `0` none. |
| `r_rt_animated_lights` | `1` | Light from a fire, a pulsing lamp or a flickering screen rises and falls with it; `0` keeps that light steady at its average, as the original lighting was. |
| `r_rt_exposure` | `0` | With the camera on: its brightness. `0` adjusts automatically; any other value is fixed, with a film-like curve. |
| `r_rt_exposure_bias` | `0` | With the camera on: makes the automatic brightness brighter (positive) or darker (negative), in stops -- each stop doubles or halves it. |
| `r_rt_exposure_speed` | `1` | With the camera on: how quickly the automatic brightness adapts; `0` instantly. |
| `r_rt_tonemap_range` | `7` | With the camera on: how wide a range of brightness it fits onto the screen, in stops. |
| `r_rt_tonemap_curve` | `0.5` | With the camera on: how much of its adaptive curve to use; the rest is a simpler curve. |
| `r_rt_indirect_divisor` | `0` | Resolution of bounced light: `0` chooses half width and height on compute, full resolution on hardware; `1` full, `2` half, `3` one third, `4` one quarter. Direct shadows and model animation still update at full resolution every frame. |
| `r_rt_frame_budget_ms` | `0` | Optional GPU time target for tracing and its filters, in milliseconds; `0` disables it. Adjusts bounced-light resolution gradually. For example, `16.7` targets that portion of a 60 FPS frame; it cannot guarantee 60 FPS if other work or direct tracing is too expensive. |
| `r_rt_checkerboard` | `0` | Traces bounced light in half the tiles for speed: `0` only on compute with indirect divisor `1`, `1` always, `2` never. Combines with the indirect divisor, at the cost of more reconstruction. |
| `r_rt_low_latency` | `1` | Waits for GPU work before reading input: `1` allows one GPU frame in flight, `2` allows two for a possible throughput tradeoff, `0` restores the old wait placement. Does not change gameplay timing. |
| `r_rt_light_reuse` | `0` | Experimental: `1` shares a small, rotating set of light choices between nearby compatible surfaces and frames, with current shadow tests. It can increase correlated noise, so independent choices remain the default. |
| `r_rt_bounces` | `1` | How many times light bounces, `0` to `4`. More is brighter in enclosed rooms and slower. |
| `r_rt_indirect_strength` | `1.0` | How strong bounced light is; `0` keeps only direct light. |
| `r_rt_specular` | `1` | Shine and reflections. |
| `r_rt_mis` | `1` | Lets mirrors and shiny surfaces show the shape of lamps; `0` turns that off. |
| `r_rt_sun_intensity` | `1.0` | How strong the sun is. |
| `r_rt_patch_shadows` | `1` | Curved surfaces cast shadows, as id's maps were built for; `0` for maps built without that. |
| `r_rt_sky_intensity` | `1.0` | How much light the sky gives, and how bright it looks in reflections. |
| `r_rt_emissive_scale` | `1.0` | How bright glowing surfaces look. |
| `r_rt_dlight_scale` | `1.0` | How strong moving lights are; `1` matches normal drawing. |
| `r_rt_denoise` | `1` | Smooths the grain out of the picture. |
| `r_rt_denoise_iterations` | `4` | How strongly, `0` to `6`. |
| `r_rt_accumulate` | `1` | Keeps refining the picture while nothing moves. |
| `r_rt_iqm_skinning` | `1` | How IQM models are posed: `0` not at all, `1` smoothly animated, `2` without smoothing. |

## Troubleshooting

**Ray tracing will not start.**

1. Make sure `cl_renderer` is `vk` and `r_rt_mode` is `1`, then run
   `vid_restart`.
2. Type `vkinfo` and `r_rt_caps_report 2` in the console and note the first
   thing reported missing.
3. Update your graphics driver, and check `fnql_vk_x86` is beside
   `fntech3.exe`.
4. Keep `r_rt_require 0`, so a problem falls back to normal Vulkan drawing, or
   switch back to `cl_renderer glx` and `vid_restart`.

**Part of the picture is drawn normally.** The console says why, once per
session, in a line starting `Vulkan RT:`. Mirrors, portals, cube-map screenshot
faces and small views are always drawn normally.

**It is too slow.** Check the active tracing backend in the startup log; having
a ray-tracing card does not by itself mean the driver exposes hardware tracing
to the 32-bit client. Try `r_rt_indirect_divisor 2` or `4` first, or
`r_rt_bounces 0` to test the cost of bounced light. If direct tracing is still
too expensive, reduce `r_renderScale` (see the
[Graphics guide](DISPLAY.md#sharper-edges-and-render-resolution)).
`r_rt_frame_budget_ms` can adjust bounced-light quality automatically, but
cannot make an expensive direct pass meet the target.

**Input feels delayed.** Keep `r_rt_low_latency 1`. This moves GPU waits before
input polling; it cannot remove the delay caused by a very long frame or the
display's presentation queue. Try `2` if one frame in flight reduces throughput
on your system, and compare the display's VSync setting.

**Bright speckles on shaded ground.** Keep `r_rt_denoise 1`. The filter follows
the slope of floors and hills, uses variance-guided filtering around noisy
shadows, and tracks virtual reflection motion to keep shiny reflections clean
during camera motion without blurring textures.

**The player's shadow moves in steps.** Direct shadows have their own fast
filter response when entities move, separate from the slower filter for bounced
light. The renderer uses the current body pose every frame; lowering
bounced-light resolution does not throttle it
([shadow and performance evidence](fntech3/2026-10-11-rtx-entity-shadows.md)).
If stepping remains, note the active backend and whether disabling the filter
with `r_rt_denoise 0` changes it, then restore `1` for play.

**A large map fails to load.** The shared client is a 32-bit program with
limited address space. Path-tracing intermediate images use about 139 MiB at
1280 x 720 (packed into a single memory pool, down from 180 MiB), plus
geometry, textures and driver allocations. Reducing `r_renderScale` reduces
those images; the indirect divisor reduces tracing work while keeping
full-resolution storage. If the map still will not load, set `r_rt_mode 0` and
`vid_restart` (or switch to `cl_renderer glx`).

Developer tools -- views of the tracer's inner workings, timings, and pointing
at a surface or a light to see how it is traced -- are described in the
[Vulkan Ray Tracing Contract](fnql/VULKAN_RAYTRACING.md#developer-diagnostics).
Keep them off for normal play.

## Related Documentation

- [Graphics guide](DISPLAY.md) for the settings every renderer shares.
- [Vulkan Ray Tracing Contract](fnql/VULKAN_RAYTRACING.md) for how the path
  tracer works, its known limits, building it and testing it.
- [Build Guide](../BUILD.md) for building the renderers.
