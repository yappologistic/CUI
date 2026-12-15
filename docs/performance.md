# Performance and memory

CUI is meant to stay small and quiet in long running apps. An idle window should cost nothing, a busy one should spend its time on what changed, and memory should stay flat over hours of use. This page describes how that is checked and what the numbers are.

## How it is measured

`tests/soak.c` drives an app the way a person would. It includes the app's source with `cui_app_run` intercepted, so the app runs unmodified with its own data. The simulated person:

- moves the pointer to a control the app drew in the last frame and clicks it, sometimes twice;
- types into whatever field has focus, including accents, emoji and Arabic, and uses Backspace, select all and Enter;
- scrolls what scrolls and drags sliders, splitters and cards;
- presses Escape, Tab, arrows, Page Down and Home;
- resizes the window between phone, tablet and desktop sizes and switches the theme;
- leaves the app alone for a few seconds now and then.

It runs in two ways:

- **Headless** (`cui_soak_<app> --minutes 60`): software rendering, a counting allocator on the context, and frames advanced 1/60 s each as fast as they run, so an hour of use takes a few minutes. It reports library memory over time, allocations per frame, frame build times, the slowest frames and what came before them, and memory left after `cui_destroy` (which fails the run). Every 1,500 frames it also checks the incremental software frame against a full repaint (a difference fails the run).
- **Windowed** (`--window`, add `--sw` for the software renderer): a real X11 window, OpenGL or software, driven by real input events through XTest from another thread. It reports frames per second, CPU time, resident memory and heap. `--idle` leaves the window alone to show what waiting costs.

Other options: `--storm` (a new window size and display scale every 10 frames), `--csv` (a sample every 10 s), and `--sites` / `--deep` (where live memory and steady-state allocations come from; build with `-fno-omit-frame-pointer`).

A 30 second headless run of the Notes example is part of `ctest`.

`cui_gpu_bench` (`tests/gpu_bench.c`) compares renderers in a real window. On each page of the gallery the pointer hovers over a control, clicks two others and scrolls the content, with one idle frame after each action. Every other page the window jumps to a new size, and four pages drag it over a second as if the corner were held. A pass is about 12 seconds, held to 60 frames a second (`--fps N`, `--fps 0` for the display's rate). `--renderer gpu|opengl|software` picks the renderer and `--uncapped` stops it waiting for the display. It reports frame times, the resize calls, CPU time, peak memory, and how many moves and clicks landed on controls. It cannot see the GPU's or the compositor's load; the [GPU comparison](#direct3d-12-vulkan-and-metal-against-opengl) samples them from outside. ctest does not run it.

On Windows the bench counts CPU cycles (`QueryProcessCycleTime`), as the 15.6 ms process clock read one build as 2.6% to 6.9% of a core.

## Results

All numbers come from Linux on a shared cloud machine (x86-64, `-O2`). Times vary with the machine; memory and allocation counts do not.

### An hour of use, headless

Each app ran 60 simulated minutes with the software renderer at 1280×800 and the window changing size along the way. "Library memory" is everything CUI allocated through the context allocator: state, buffers, fonts and the glyph atlas, not the app's own data or textures.

| App | Frames built | Library memory after the first minute | Peak | Allocations per frame | Incremental checks | Bytes left after `cui_destroy` |
|---|---|---|---|---|---|---|---|
| Notes | 62,649 | 1.59 to 1.97 MB | 1.97 MB | 0.036 | 41, 0 differ | 0 |
| Mail | 61,408 | 1.66 to 5.03 MB | 6.05 MB | 0.025 | 40, 0 differ | 0 |
| Settings | 54,129 | 1.66 to 4.86 MB | 5.87 MB | 0.026 | 36, 0 differ | 0 |
| Tracker | 52,841 | 2.32 to 2.34 MB | 2.34 MB | 0.012 | 35, 0 differ | 0 |
| Music | 172,497 | 1.90 to 2.34 MB | 2.34 MB | 0.007 | 114, 0 differ | 0 |
| Finance | 68,928 | 2.18 to 5.32 MB | 6.33 MB | 0.009 | 45, 0 differ | 0 |
| Dashboard | 62,239 | 2.21 to 5.26 MB | 6.27 MB | 0.010 | 41, 0 differ | 0 |
| Assistant | 82,313 | 2.18 to 2.26 MB | 2.26 MB | 0.018 | 54, 0 differ | 0 |
| Gallery (every component page) | 98,827 | 1.94 to 8.04 MB | 9.12 MB | 0.122 | 65, 0 differ | 0 |
| Studio: IDE with file browser, editor and terminal | 56,476 | 1.96 to 5.14 MB | 6.15 MB | 0.021 | 37, 0 differ | 0 |
| Chat: 20,000 messages per channel, emoji | 65,913 | 1.92 to 2.43 MB | 2.63 MB | 0.127 | 43, 0 differ | 0 |
| Pulse: live market screen, always animating | 216,000 | 2.24 to 2.43 MB | 2.43 MB | 0.017 | 144, 0 differ | 0 |
| Mixer: meters and knobs, always animating | 127,398 | 1.77 to 2.72 MB | 2.72 MB | 0.006 | 84, 0 differ | 0 |

The ranges are what memory moves between, not growth: the top end comes with large windows, zoom and a full glyph atlas, and memory falls back when the window gets smaller and the atlas compacts. Tracker, Assistant and Pulse moved by less than 200 KB over the hour. Every run was repeated with a different seed and gave the same picture.

### A real window

The same person driving a real X11 window through XTest for 5 minutes at 1280×800 with the software renderer, then 90 seconds of nobody touching it. CPU is the share of one core over the whole run, idle spells included.

| App | CPU in use | CPU left alone | Resident memory |
|---|---|---|---|
| Notes | 2.6% | 0.1% | 10.7 to 11.0 MB |
| Mail | 3.3% | 0.1% | 11.6 to 11.7 MB |
| Studio | 1.8% | 0.1% | 13.0 to 13.2 MB |
| Chat | 2.9% | 0.1% | 36 to 38 MB, of which about 26 MB is the app's 120,000 messages |
| Mixer, always animating | 4.6% | 7.3% | 12.4 to 12.6 MB |
| Pulse, always animating | 23% | 21% | 12.4 to 13.2 MB |

Mixer and Pulse animate all the time, so leaving them alone does not make them cheaper; they run at a steady 60 frames a second (99th percentile frame interval 17.0 ms). Pulse redraws over 40% of its window every frame. Left alone, the other apps draw only when the caret blinks or a timer is due.

The machine has no GPU. Through OpenGL on Mesa's llvmpipe, which draws on the CPU, the same Notes, Mail and Studio runs took 27 to 35% of a core and about 105 MB (most of it the driver), ten times the software renderer. The default renderer therefore picks software when the OpenGL driver reports a software rasterizer (llvmpipe, softpipe, SwiftShader, Microsoft Basic Render and others); `CUI_RENDERER=opengl` overrides it. With a real GPU OpenGL is the better choice and stays the default.

### Speed

Ten simulated minutes of each app, run one at a time on an otherwise idle machine. Build is the app's code plus layout and drawing into the draw list; paint is the software renderer on one thread at 2× scale (2560×1600 pixels at desktop size), drawing only what changed.

| App | Build ms, mean / 99th percentile | Paint ms, mean / 99th percentile | Pixels drawn per frame |
|---|---|---|---|
| Notes | 0.063 / 0.154 | 0.87 / 8.96 | 8.6% |
| Mail | 0.078 / 0.239 | 4.30 / 42.62 | 12.7% |
| Settings | 0.079 / 0.220 | 0.74 / 17.78 | 4.0% |
| Tracker | 0.265 / 0.495 | 1.36 / 27.95 | 4.3% |
| Music | 0.142 / 0.299 | 1.23 / 14.18 | 9.0% |
| Finance | 0.208 / 0.403 | 1.66 / 18.48 | 4.8% |
| Dashboard | 0.188 / 0.348 | 1.92 / 15.33 | 7.7% |
| Assistant | 0.289 / 0.576 | 6.32 / 53.06 | 10.5% |
| Gallery | 0.240 / 0.818 | 1.63 / 15.63 | 15.5% |
| Studio | 0.089 / 0.196 | 0.55 / 6.07 | 10.3% |
| Chat | 0.152 / 0.451 | 1.08 / 29.40 | 4.1% |
| Pulse | 0.191 / 0.314 | 2.79 / 8.85 | 43.4% |
| Mixer | 0.283 / 0.507 | 1.33 / 8.82 | 20.1% |

- The 99th percentile paints are dialogs and sheets sliding over a dimmed window, which redraw the whole window every frame: up to about 60 ms on one thread at 2560×1600, and a quarter of that with the four threads an app uses.
- A full software repaint of a gallery page at 2480×1640 takes 3.4 to 19 ms on four threads (`cui_bench`).
- `cui_create` takes about 2 ms and the first frame about 2.4 ms.
- The terminal parses 328 MB of output per second and keeps 0.2 ms frames while 2 MB arrives every frame.
- The emoji picker builds a frame in about 2 ms.

### Checks

- AddressSanitizer and UndefinedBehaviorSanitizer runs of Chat and Pulse, and Valgrind runs of Notes and Mixer, report no errors.
- The Gallery under `--storm` (window size and display scale changing every 10 frames) peaked at 22 MB and stayed stable.
- In the browser, ten rounds through all 45 component pages of the site (450 live previews created and destroyed, with the pointer moving over each) left one WebAssembly instance, no stray canvases, a JS heap of 3.4 MB, and no errors.

### What the soak found and fixed

- The Gallery's image compare page created two textures every time it was shown and never freed them. They now live in state and are freed with it.
- Paging through the data grid left an entry in the state table for every cell ever shown (15,000 after an hour). Entries that hold only a rectangle now go after 30 frames, hover fades take no state until hovered, and the table packs itself, so it stays near 1,700.
- Buttons and links took state on first draw. They now take it only when touched, which cut Chat's allocations per frame from 0.27 to 0.09.
- The glyph atlas and per-frame buffers only ever grew. Both now shrink back after a burst (a large window, a zoom, a long page).
- OpenGL through llvmpipe used ten times the CPU of the software renderer, so the default now picks software in that case.
- Always-animating windows drew as fast as they could when the swap did not wait for the display: 115 to 160 frames a second on two to three cores through software OpenGL, and up to 120 with the software renderer. They now run at the display's refresh rate. On Windows, a timed wait could also return at once or sleep a whole 15.6 ms tick; it now uses a high-resolution timer.
- A dialog fading in over a dimmed window took up to 320 ms a frame on one thread at 2560×1600, almost all of it in the dialog's soft shadow and the dim layer. Shadow insides, long translucent runs and the shadow falloff are now cheap, and the worst frame is about 60 ms.
- Every Windows app carried the emoji picker and the PNG decoder (70 KB) because the core called into the emoji code, and MinGW and MSVC drop unused code by whole files. The core now reaches it through a hook set when emoji are first used.

## What keeps it low

- **Nothing happens without a reason.** With no input and nothing animating, `cui_needs_redraw` is false and the loop sleeps. Components that wait (the caret, tooltips, toasts) set `cui_next_wakeup`, and `cui_request_wakeup` does the same for an app's own timers.
- **Animation runs at the display's rate.** An animating window draws one frame per refresh (the rate comes from the system, 60 when it cannot tell). With OpenGL the swap waits for the display; when it does not (software OpenGL, vsync forced off by a driver setting), and with the software renderer, frames are paced by the clock. Events that arrive in between are taken in without starting a frame early.
- **Only what changed is drawn** by the software renderer: 64 pixel tiles are hashed from the triangles over them, and only tiles whose hash changed, or whose triangles sample a part of a texture that was written, are drawn again. A frame with no change draws nothing.
- **State lives as long as it is useful.** Every node with an id keeps last frame's rectangle; such entries go after 30 frames unused, state with data after about five seconds. Hover fades and buttons take no state until they are touched, and the table packs itself after a burst.
- **Buffers come back down.** The glyph atlas moves the glyphs drawn lately into a smaller atlas when they fit; the emoji texture goes when no emoji has been drawn for 600 frames; and the per-frame buffers (vertices, indices, commands, instances, nodes, the frame arena) shrink when they have been four times bigger than needed for 600 frames.
- **Steady frames allocate almost nothing.** After warm-up the apps above make a few hundredths of an allocation per frame, mostly new state for things that came into view.

## Direct3D 12, Vulkan and Metal against OpenGL

The GPU renderers (`cui_gpu_*`) draw the same shapes with the same shader as OpenGL; they differ in how the picture reaches the compositor.

**How it was run.** `cui_gpu_bench`, the gallery at 60 frames a second, mean of 15 alternated runs per renderer on 2026-12-14, pinned to performance cores; macOS gives only the whole GPU's busy figure, and 12900KF-2080Ti-Win uses direct GPU timestamps in ms per scripted frame.

| Machine | Renderer | App CPU % | GPU busy % / ms | Peak RAM MB | GPU memory MB |
|---|---|---|---|---|---|
| HX370-890M-Arch | Vulkan | 6.0 | 2.9 | 114 | 48.3 |
|  | OpenGL | 6.8 | 3.9 | 172 | 68.3 |
| C7-350-Fedora | Vulkan | 2.8 | 2.5 | 60 | 84.2 |
|  | OpenGL | 3.7 | 3.8 | 67 | 299.2 |
| 5950X-6650XT-Win | Direct3D 12 | 5.3 | 2.4 | 70 | 23.6 |
|  | OpenGL | 6.4 | 2.6 | 107 | 62.8 |
| 12900KF-2080Ti-Win | Direct3D 12 | 4.6 | 0.076 ms | 103 | 54.3 |
|  | OpenGL | 5.5 | 0.060 ms | 90 | 60.1 |
| A18Pro-A18Pro-macOS | Metal | 29.0 | 35.9 | 110 | n/a |
|  | OpenGL | 27.2 | 44.4 | 112 | n/a |
| M5-M5-macOS | Metal | 20.4 | 16.9 | 111 | n/a |
|  | OpenGL | 21.9 | 25.2 | 114 | n/a |

The GPU renderer takes less CPU than OpenGL everywhere except A18Pro-A18Pro-macOS (7% more) and holds less GPU memory on every measured Linux and Windows machine.

**Summary**

- Every GPU renderer takes less CPU than OpenGL except Metal on A18Pro-A18Pro-macOS (29.0% against 27.2%), and uses less GPU busy time on five of six machines (macOS reports the whole GPU, including the compositor).
- The GPU renderers hold less GPU memory on every measured Linux and Windows machine (23.6 to 84.2 MB against 60.1 to 299.2 MB) and lower peak RAM on five of the six machines.

To add a machine, run each renderer as above (`cui_gpu_bench --renderer software|opengl|gpu --quiet`), sample the GPU, and add its rows. `CUI_GPU=<part of an adapter's name>` picks the adapter for Direct3D 12 and Vulkan; OpenGL uses the driver's choice.

What was tried alongside this is in [Performance experiments](performance-experiments.md).
