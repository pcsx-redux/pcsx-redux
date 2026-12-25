# ITCONV

Converts Impulse Tracker modules (.it) for the [itplayer library](https://github.com/pcsx-redux/nugget/tree/main/players/itplayer). It writes two files: the song (patterns, instruments and sample headers, in the format described in `itplayer.h`), and the samples as SPU ADPCM, which the player uploads to SPU RAM.

## Usage
```sh
itconv input.it [-a amp] [-f] [-u] [-r preset] -o output.psit -s output.smp
```

## Arguments
| Argument | Type | Description |
|-|-|-|
| input.it | mandatory | The input module. |
| -o output.psit | mandatory | The song file. |
| -s output.smp | mandatory | The sample file. |
| -a amp | optional | Sample amplification in 1/256ths. Default is 224, which leaves headroom for ADPCM overshoot on full-scale samples. |
| -f | optional | If the samples do not fit in SPU RAM, halve the sample rate of the largest ones until they do. |
| -u | optional | Leave out the samples the song never plays. Without it they are all kept, for `IT_PlaySoundEffect`. |
| -r preset | optional | Set up the SPU's reverb and keep its work area free: `room`, `studio`, `hall` or `space`. Channels go through it with the macros below. |
| -h | optional | Show help. |

## What is converted

Songs in instrument mode and in sample mode, with linear or Amiga slides. Samples can be 8 or 16 bits, compressed or not; stereo ones are mixed down to mono. Instruments saved by trackers older than 2.00 are refused: load the song in a newer one and save it again.

The SPU only loops on whole blocks of 28 samples. A sample whose loop doesn't fit is stretched, by 2% at most, until it does, and the player is told so its pitch stays right. Ping-pong loops are unfolded into forward ones. A sample with a sustain loop is stored up to the end of that loop, then from there on, and a key off sends the voice to the second part once it is done with the first: in a long sustain loop, that can take as long as the loop.

A sample that a song plays above the SPU's highest pitch, four times 44100 Hz, is resampled down by octaves, four at most. Only the notes count for that: a slide, an arpeggio or an envelope that goes higher stops at the SPU's limit.

The conversion ends with a list of what the song has and the player can't do:

- the resonant filter, set by an instrument or by a filter envelope;
- Zxx effects whose macro isn't one of the SPU commands below;
- S9x effects other than S91, surround.

## SPU commands in MIDI macros

Zxx effects run the song's MIDI macros. A macro that starts with `F07D`, which MIDI sets aside for private use, drives the SPU instead. Two-digit hexadecimal numbers follow, a command and its parameter each time, up to the end or to `F7`. A parameter can be `z`, for the one of the Zxx effect. A command changes its channel: the note that plays, and the ones after it.

| Command | Parameter | Effect |
|-|-|-|
| 01 | 00 to 3F, or 40 | Noise at that clock instead of the sample, or the sample again. The SPU has one noise clock for all voices. |
| 02 | 01 or 00 | Pitch modulation by the note of the channel on the left, on or off. That channel can have a volume of 0 and still modulate. |
| 03 | 01 or 00 | Send to the reverb unit, on or off. |
| 04 | 00 to 7F | Output volume of the reverb unit. |
| 05 | 01 or 00 | Hardware ADSR envelope for the notes that follow, on or off. The tracker's volume envelope still applies on top. |
| 06 | 00 to 7F | Attack rate, 00 is the fastest. |
| 07 | 00 to 0F | Decay rate. |
| 08 | 00 to 0F | Sustain level. |
| 09 | 00 to 7F | Sustain rate. |
| 0A | 00 to 1F | Release rate. |
| 0B | 00 to 0F | Add 1 for an exponential attack, 2 for a sustain that rises, 4 for an exponential sustain, 8 for an exponential release. |

For example, with `F07D013C0501060007080800F7` as macro Z80, a Z80 effect next to a note makes it a burst of noise that decays in hardware, and with `F07D07zF7` as SF1, Z00 to Z0F on a channel that had an SF1 effect set how long it decays.

A channel that is ever pitch modulated and the one on its left get a voice each for the whole song, side by side as the SPU needs them, and their New Note Actions are ignored.
