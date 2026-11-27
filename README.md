# World Clock (3D Wallpaper) for Omarchy

An animated 3D Wayland wallpaper with a rotating 8K Earth, physically-based
atmosphere, real-time daylight and city lights, an offline Starlink satellite
constellation, and live world clocks. The native OpenGL ES 2.0 renderer pauses
automatically when the desktop is covered and resumes instantly from the exact
frozen position when revealed.

Inspired by the **Cities of Earth** screensaver from
[Screenomania](https://www.screenomania.com/).

![World Clock (3D Wallpaper) running on Omarchy](https://raw.githubusercontent.com/spaceXrace/omarchy-world-clock/main/preview.png?v=1.1.0)

Plugin ID: `spacexrace.worldclock`

## Highlights & What's New in 1.1.0

- **Physically-based atmosphere:** Rayleigh, Mie, and ozone single-scattering
  driven by a precomputed 256×64 solar-transmittance LUT, soft Earth shadow
  penumbra, warm sunset terminator, ocean solar glint, and seamless analytical
  limb anti-aliasing while preserving deep navy oceans and rich forest greens.
- **Full offline Starlink constellation:** Real-time orbital simulation of
  7,082 satellites across operational shells rendered on GPU with
  angle-dependent solar glints, strict Earth shadow culling, night-city clutter
  suppression, cyan globe acquisition pings, and a smooth scrolling telemetry
  list on the left edge. Zero network requests.
- **3D celestial sphere & Sun:** Stereographic starfield and Sun driven by
  Greenwich Mean Sidereal Time (GMST) with pixel-accurate Earth occlusion and
  atmospheric limb dimming.
- **Native fractional-scale rendering:** Automatically matches your display's
  exact Wayland fractional scale (`wp_fractional_scale_v1`) for 1:1 native
  panel sharpness without compositor upscaling or wasteful supersampling.
- **Instant resume & smart coverage pause:** Pauses completely behind maximized
  or tiled windows (including transparent/special workspaces) and resumes
  immediately from the exact frozen animation timestamp with zero jump.

## Install

```sh
omarchy plugin add https://github.com/spaceXrace/omarchy-world-clock.git --enable
```

## Requirements

World Clock builds its native renderer locally on first enable. It uses the
standard Omarchy development stack: a C compiler, Make, pkg-config, Wayland and
Wayland protocols (`wayland-protocols`), EGL/OpenGL ES, libpng, GLib, and
Python 3. It does not download code or data at runtime and does not request
elevated privileges.

## Toggle and startup

Open the Omarchy menu and choose:

`Trigger` → `Toggle` → `World Clock Wallpaper`

The entry is added to the user extension file, so Omarchy updates do not
overwrite it. The check mark means the wallpaper is enabled. That enabled state
is stored by Omarchy itself: enabled starts automatically with the desktop;
disabled stays off across restarts.

Enabling the plugin explicitly authorizes it to add or refresh its clearly
marked `spacexrace.worldclock` block in
`~/.config/omarchy/extensions/omarchy-menu.jsonc`. It preserves the rest of the
file. Run the documented `uninstall-menu` command under **Remove** to delete
that block before removing the plugin.

The terminal equivalents are:

```sh
omarchy plugin disable spacexrace.worldclock
omarchy plugin enable spacexrace.worldclock
```

## Update

```sh
omarchy plugin update spacexrace.worldclock
```

The renderer rebuilds in the cache automatically when its source or `Makefile`
changes.

## Remove

Remove the optional menu row first, then remove the plugin:

```sh
~/.config/omarchy/plugins/spacexrace.worldclock/bin/world-clock uninstall-menu
omarchy plugin remove spacexrace.worldclock
rm -rf -- "$HOME/.cache/spacexrace.worldclock"
```

The cache deletion is optional. Omarchy's plugin remover stops the service;
the existing static wallpaper is revealed immediately.

## Behavior

- Earth rotation period: 7.5 minutes
- Celestial sphere: real-time GMST + Earth rotation
- Starlink constellation: 7,082 satellites, real-time orbital velocity, 100% offline
- Display scaling: automatic native panel scale via `wp_fractional_scale_v1`
- Default cap: 30 fps
- Coverage pause threshold: 95% of the target output
- Default output: the focused display at launch

The wallpaper never changes the current Omarchy theme, does not inhibit idle
or locking, and does not use the network at runtime. It currently targets one
display.

## Power usage

Version 1.1.0 (8K maps, LUT-accelerated physical atmosphere, 3D starfield, and
full 7,082-satellite Starlink constellation at native 2560×1600 / 30 fps) was
measured on a battery-powered Lenovo laptop (AMD Ryzen 7 7735U with integrated
Radeon Graphics, 2560×1600 display at 1.25× scale). Three alternating
one-minute stopped/running pairs were recorded on an empty workspace; the first
10 seconds of each block were discarded for settling.

| Condition | Mean battery discharge | AMD APU PPT | Renderer GPU (`drm-engine-gfx`) | GPU busy | Renderer CPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| Wallpaper stopped | 6.94 W | 2.72 W | 0.00% | 0.00% | 0.00% |
| v1.1.0 visible, 30 fps | 8.46 W | 4.24 W | 8.89% | 13.41% | 4.20% of one core |
| Difference | **+1.52 W** | **+1.52 W** | +8.89 pts | +13.41 pts | +4.20% of one core |

The +1.52 W figure is a whole-laptop increase (including Hyprland compositing
at 30 fps) while the desktop is continuously visible. The renderer pauses
completely when windows cover at least 95% of its display, so normal windowed
work incurs the cost only while the desktop is actually exposed (for example,
~0.15 W session average if the desktop is visible 10% of the time).

The three paired battery deltas were +1.554 W, +1.484 W, and +1.531 W. The
retained measurement summary is available in
[`measurements/8k-power-summary.json`](measurements/8k-power-summary.json).

## Development

```sh
make
./build/cities-earth --assets assets --preview
omarchy plugin validate .
```

## License

Code is MIT licensed. Third-party data and artwork retain their own terms; see
[ATTRIBUTION.md](ATTRIBUTION.md). In particular, the extracted bitmap fonts do
not have a confirmed redistribution license.
