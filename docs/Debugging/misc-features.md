---
description: "Smaller PCSX-Redux debugging tools for PlayStation programs: mapping breakpoints, protecting GPU linked lists, the ISO browser's file viewer and CPU trace dumps."
---

# Misc Features

## Mapping breakpoints

PCSX-Redux has a feature that allows mapping the memory of the console while the software is running, and to set breakpoints on the mapped memory. This can for instance help in finding codepath when performing certain activities when running code.

First, map the kind of action you want to discover, such as executing code, reading memory, or writing memory. Then, run the code for some time without performing the specific action you want to discover. Finally, activate the map breakpoint mode, and then perform the action you want to discover. The breakpoint should be triggered when the action is performed.

For example, say that in a game, you want to know what code is executed when you press the "X" button. First, check the `Map execution` checkbox. Then, run the game for a while without pressing the "X" button. This will map enough of the memory that's being run in a normal way. Finally, activate the `Break on execution map` checkbox, and press the "X" button. If the game takes a new codepath that hasn't been executed yet, the breakpoint should be triggered.

Breakpoints are always checked before mapping the memory, so it's safe to keep both checkboxes on at the same time.

Click the `Clear maps` button to zero out all of the maps, when starting anew.

## Protecting GPU linked lists

On a console, the GPU reads a linked list from memory while it draws it. A program that writes its next frame over a list that is still being read loses or garbles polygons. This happens with primitives on the stack, or with a single buffer where there should be two. PCSX-Redux reads the whole list when the DMA starts, and draws the same program correctly.

To find these bugs, tick `Protect GPU linked lists until the flip` in `Configuration > Emulation`. It needs the debugger and the interpreter. The emulation then pauses on a CPU or DMA write to a list sent through DMA channel 2, until the program flips the display with GP1(05h). The log says which address was written, the node it belongs to, and where the program started the DMA. Each node pauses once each time it is sent.

A pause isn't always a bug. A program may wait for the GPU to be done with the list and reuse it before the flip. The boot animation of a retail BIOS does that, so turn on `Fast boot` first. Block transfers to the GPU aren't covered.

## CD-ROM drive status

The CD-ROM viewer (`Debug > CD-Rom`) shows, next to the picture of the disc, what the drive is doing:

- the command in progress, the one waiting, and the last one started, with their parameters
- the interrupt the CPU hasn't acknowledged yet, with its response bytes
- the position of the head and of the last seek target, in minutes, seconds and frames, and as the LBA the filesystem uses
- the file under the head
- the mode register, bit by bit, the XA filter, and how much of the data FIFO has been read
- whether the drive got the secret unlock commands (50h to 56h)

`View > Show drive status` turns the panel off.

Some games ask the drive how often it saw the license string, to detect a modchip. To test or debug such a check, enable `Modchip in the CD-ROM drive` in `Configuration > Emulation`: the drive then answers like one with a modchip.

It can also break on the CPU registers, with the `Register Read` and `Register Write` types, optionally only when the value matches a condition. The context menu of each register in the Registers window has `Break on read` and `Break on write` for the same purpose. These need the interpreter, with the debugger enabled.

## ISO browser file viewer

In the ISO browser (`Debug > CD-Rom > Show Iso Browser`), right-clicking a file offers `View`, next to `Extract`, `Replace` and `Hex Edit`. It opens a `View - <file>` window with these tabs:

  * `TIM` : only present when the file parses as a TIM image. Shows its bpp, size and VRAM position, with a `palette` slider when the CLUT holds more than one palette.
  * `Raw image` : decodes the file as 1, 2, 4, 8, 16 or 24 bpp pixels, with `width`, `height (0 = fit)` and `header bytes` set by hand. 16 bpp is read as PlayStation 15-bit colour, 1 to 8 bpp as greyscale.
  * `Sound` : decodes the file as `SPU ADPCM`, `PCM 16 bits` or `PCM 8 bits`, from `data offset` for `length (0 = to the end)` bytes, at `sample rate`. It plots the waveform, and `Play` and `Stop` play it through the emulator's audio output. SPU ADPCM has a `stop at the end flag` checkbox, PCM has `mono` and `stereo`, and 8 bits PCM has `signed`. Only the first 16 MB of the file are decoded.

The `TIM` and `Raw image` tabs have a `zoom` slider. The viewers are written in Lua and loaded from `resources/fileviewers.lua`; if that file is missing or fails to load, the `View` item does not appear.

## CPU trace dump

### Setup

In PCSX-Redux, make sure `Debug > Show Logs` is enabled.

In the 'Logs' window, hide all logs : `Displayed > Hide all`

To avoid unnecessary noise, you can also skip ISR during CPU traces : `Special > Skip ISR during CPU traces`

![Hide all logs](images/pcsx_cpu_dump_hide.png)
![Skip ISR during CPU traces](images/pcsx_cpu_dump_isr.png)

### Begin dump

To dump the CPU traces, launch pcsx-redux with the following command :

```bash
pcsx-redux -stdout -logfile log.txt
# Alternatively, you can use -stdout on its own and pipe the output to a file.
pcsx-redux -stdout >> log.txt
```

You can use [additional flags](../cli_flags.md) to launch an executable/disk image in one go, e.g :

```bash
pcsx-redux -stdout -logfile tst.log -iso image.cue -run
```

### Source 

[https://discord.com/channels/642647820683444236/663664210525290507/882608398993063997](https://discord.com/channels/642647820683444236/663664210525290507/882608398993063997)
