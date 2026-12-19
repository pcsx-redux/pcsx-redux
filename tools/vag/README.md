# VAG

Converts audio into a Sony `.VAG` file: mono SPU-ADPCM behind the 48-byte `VAGp` header, or the bare ADPCM data with `-raw`. Any format FFmpeg reads is accepted, mixed down to mono and resampled to the chosen rate. A build without FFmpeg reads WAV files only, at their own rate.

## Usage
```sh
vag input [-o output.vag] [-r rate] [-name name] [-loop-start n -loop-end n] [-no-loop] [-no-unroll] [-raw]
```

## Arguments
| Argument | Type | Description |
|-|-|-|
| input | mandatory | The audio file to convert. |
| -o output | optional | The output file. Defaults to the input's name with the `.vag` extension, or `.spu` with `-raw`. |
| -r rate | optional | Output sample rate in Hz. Defaults to the rate of a WAV input, or 44100. |
| -name name | optional | Name stored in the header, at most 16 bytes. Defaults to the input's file name. |
| -loop-start n | optional | First sample of the loop, at the output rate. Goes with `-loop-end`. |
| -loop-end n | optional | The sample right after the loop, at the output rate. |
| -no-loop | optional | Ignore the loop of a WAV input's `smpl` chunk. |
| -no-unroll | optional | Round the loop to whole SPU blocks instead of repeating it until it ends on one. |
| -raw | optional | Write the ADPCM data without the header. |
| -h | optional | Show help. |

The loop of a WAV file is read from its `smpl` chunk, which FFmpeg does not report, and moved to the output rate. The SPU loops on whole blocks of 28 samples: zeros are added in front of the sample so that the loop starts on a block, and the loop is repeated until it ends on one, which keeps its period exact. If the repeated loop would not fit in sound RAM, or with `-no-unroll`, a loop whose length isn't a multiple of 28 is rounded to whole blocks instead, and the tool says its period isn't exact.

The data starts with a silent block. A one-shot sample has the loop start flag on its first block and the end flag on its last, followed by a 16-byte trailer block (`00 07 77 ...`) that is never played. A looped sample has the repeat flag on every block, the loop start flag on the block the loop starts on and the end flag on its last block, and no trailer. This is the layout of the `.VAG` files of Sony's SDK.
