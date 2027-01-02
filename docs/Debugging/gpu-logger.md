---
description: "How to read the PCSX-Redux GPU logger: the PlayStation GPU commands of a frame, how to outline their primitives in VRAM, and the frame replay."
---

# GPU Logger

The GPU logger is a tool that allows you to see the GPU commands being executed by the emulator, and the resulting VRAM changes. It can be used to debug the GPU, and to understand how the executed software is rendering the scene. The logger will have the primitives sent since the last vsync, and will automatically clear the log when the first command after a new vsync is received. Note that if the PlayStation software isn't running at full FPS, the rendering of one of its frames may span over multiple vsyncs, and the logger will then only have the part sent since the last vsync.

Note that it can be fairly resource intensive, and may significantly slow down the emulation, depending on the context.

The top of the GPU Logger window will have the following checkboxes:

- GPU logging - Enable or disable the GPU logging.
- Breakpoint on vsync - Pause the emulation when a vsync occurs, allowing to inspect the current frame.
- Replay frame - Enables the replay of the current frame. See below for details.
- Show origins - Show the data path of the primitives. This will show the origin of the data, and the path it took to reach the GPU. For example, a sequence of primitives may be sent to the GPU via chained DMA.

## Understanding the logs

The top of the logger can be expanded to display rough frame statistics. These values aren't necessarily too accurate, and are only meant to give a rough idea of the frame complexity.

The `Overdraw statistics` checkbox in the same section counts how many times each VRAM pixel was written and read during the previous frame, from the same buffers as the overdraw heatmap of the VRAM viewer. Below the totals, a table splits the counts by kind of command: polygons, rectangles, lines, and fills and transfers, which covers the GP0(02h) fills, the VRAM copies, uploads and downloads. Each row gives the pixels that kind touched, its touch count, its share of all the touches, and its mean and maximum count per pixel.

While the statistics are on, the `Overdraw per frame` node keeps the statistics of the last 600 frames, one row per frame. Picking a frame in the `A` column and another in the `B` column shows both side by side under the table, with the difference of each value, which helps telling which kind of command a costly frame spends its fill rate on. The list starts over when the frames go backwards, such as when a GPU dump is rewound.

Each row of the logger displays one command sent to the GPU. The first button and checkbox will be used for the replay system. The next three buttons and checkboxes will be used for the highlighting system. The next column will display the command name, and opening the tree node will expand the command parameters.

The expanded node may have buttons which will affect the [main VRAM viewer](vram-viewer.md), either by selecting CLUTs, or zooming in on the corresponding region. The VRAM viewer will also be updated when the replay system is used.

## Highlighting Primitives

The GPU logger can highlight primitives in the VRAM viewer. One or more primitives may be selected, and the corresponding VRAM regions will be outlined. The highlighting will be cleared when a new frame is started. The default outlined colors will be red for written pixels, and green for read pixels. The colors can be changed in the main VRAM viewer settings.

Checking the `Highlight on hover` checkbox will temporarily outline a primitive when hovering it in the logger. This can be useful to quickly identify the corresponding primitive in the VRAM viewer by flicking the mouse over the logger.

Checking the second checkbox in a logger node will permanently highlight the corresponding primitive in the VRAM viewer. The `[B]` and `[E]` buttons will select the beginning and the end of a span of primitives, and highlight them in the VRAM viewer.

## Finding the Commands Behind a Pixel

`Filter by pixel` reduces the list to the commands that read or write one VRAM pixel. Its position can be typed in `Pixel location`, or picked with `Probe VRAM`: after pressing the button, the location follows the mouse over the VRAM viewer and the Output window, and a click keeps it. A cross marks the pixel on the Output window.

Primitives are only listed for the pixels inside of the drawing area they were sent with, since the GPU clips the rest.

A double buffered game displays one buffer while it draws in the other one, so the picture on screen was usually drawn by the commands of an earlier frame. The logger keeps those too, as well as the earlier commands of a picture which takes more than one frame to draw. The filter lists them first, under the number of their frame, and then the ones of the logged frame under `Logged frame`. The commands of earlier frames can be highlighted, but not replayed or edited.

### Outlines on the Output Window

With `Outlines on the Output window`, the edges of the logged primitives are drawn over the picture of the game:

- `Off` - No outlines.
- `Listed` - Outlines each command of the list, or only the ones left by the filter. When the picture on screen is the one of an earlier frame, its commands are outlined instead.
- `Highlighted` - Only outlines the commands selected for highlighting, and the one under the mouse when `Highlight on hover` is checked.

The outlines are green, and yellow for highlighted commands.

`Output maps to` tells which part of VRAM the Output window stands for, both for the outlines and for the probe:

- `Display area` - The buffer on screen.
- `Drawing area` - The same spot in the buffer the game draws in. This is for looking at the logged frame before it is displayed: the outlines are then the ones of the next picture, over the current one.
- `Auto` - The display area, as long as the logger has all the commands of the picture on screen, and the game hasn't drawn over it. Otherwise, the drawing area, unless it overlaps the displayed buffer. This is the default.

If the logging was just turned on, the commands of the picture on screen are missing until the game has displayed a new one.

## Replay System

Once a frame has been logged properly, and the emulator is paused, the replay system can be used to replay the frame. The replay system will constantly replay the frame as long as it is activated, and it will update the VRAM viewer accordingly. By default, all nodes in the logger will be selected for replaying. Unselecting the first checkbox in a node will prevent it from being replayed, and the VRAM viewer will show what happens when this primitive isn't executed, and potentially see what is underneath it. Clicking the `[T]` button of a node will select all nodes for replaying until this node, allowing to easily see the frame being built up to this point.

### Editing a command

Polygons, lines and rectangles have an `Edit` button. The replay then draws the edited command instead of the one the game sent, which stays in the log as it was. An edited command has a `*` before its name, and `Revert` in the same popup drops its edits. The edits are gone when the next frame is logged.

Depending on the command, the popup offers:

- the color and the position of each vertex. For a polyline, only the first four can be changed.
- `Semi-transparent`, and for textured polygons the blending equation.
- `Gouraud shading`, for polygons and lines. Turning it on gives each vertex a color of its own.
- `Raw texture`, for textured polygons: draws the texture as it is in VRAM, ignoring the vertex colors.
- `Texture`, for textured polygons and rectangles: unchecking it draws the shape without the texture. A color of 0x80 is full brightness on a textured primitive, but half brightness on an untextured one, so `Double the colours` makes up for the difference.

### Saving a frame

`Save frame...` writes the logged frame as a GPU dump of one frame: the VRAM and the GPU settings the frame started with, then its commands. The ones unselected for replaying are left out, and the edited ones are saved with their edits. The button is only available while the GPU is stopped, and not for a frame that uses the second megabyte of VRAM. The [Lua dump player](../Lua/playbook-localizing-bugs.md) can load the file.
