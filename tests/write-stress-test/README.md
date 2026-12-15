# Write Stress Test

Test plugin that keeps writing to the SD Card or USB drive, for testing the firmware's write path (for example the
asynchronous SD Card writes) and its speed. It can read each file back and check every byte of it.

## Build

```
cmake -B build -G Ninja
cmake --build build
```

The plugin is at `build/plugin/WriteStressTest.mmplugin`.

## Use

Add a **Write Stress Test** module to a patch. Connect the [developer console](../../docs/developer-console.md):
each file's results are printed there, starting with `[wstress]`.

| Control | Position | Does |
|---|---|---|
| Switch, top left | Volume | SD Card (down) or USB (up) |
| Knob, top middle | Chunk | bytes per `write()` call: 512 B, 1000 B, 4 KB, 32 KB, 33000 B, 64 KB, 128 KB, 256 KB |
| Knob, top right | File size | 256 KB, 1 MB, 4 MB, 16 MB |
| Switch, bottom left | Verify | read each file back and check it (on by default) |
| Latch, bottom middle | Run | writes while it's on |
| Green light | | running |
| Red light | | an error or bad data since Run was turned on |

The volume, chunk size, file size and Verify are taken at the start of each file, so a change applies from the
next one. Run must be turned on by hand: if a patch was saved with it on, turn it off and on again to start.

The module writes `writestress/ws0.bin` to `ws3.bin` in turn, overwriting each one, so it uses at most 4 times the
file size on the volume. Delete `writestress/` when you're done.

It writes with `open()`, `write()` and `read()` rather than stdio, so each `write()` reaches the firmware in one
piece.

### Chunk sizes

Each one takes a different path through the firmware (`firmware/src/fs/fatfs/sdcard_ops.hh`, and
`firmware/src/usb/msc_fatfs_ops.hh` for a USB drive):

| Chunk | Path |
|---|---|
| 512 B | one whole sector per `write()`: written straight from the buffer, but blocking. The SD Card only writes asynchronously when it gets 2 or more sectors |
| 1000 B | not a multiple of a sector: partial sectors go through FatFS's sector buffer, whole ones are written one at a time |
| 4 KB, 64 KB, 128 KB | whole sectors, written asynchronously by the SD Card. FatFS splits them at cluster boundaries |
| 32 KB | on a volume with 32 KB clusters, one whole cluster per `write()` (the files start on a cluster), so a single asynchronous write. Compare with 64 KB, which FatFS splits in two there |
| 33000 B | a mix: partial sectors at each end, an asynchronous write in between |
| 256 KB | more than the A7's 128 KB shared buffer, so each `write()` is two writes on the M4 |

## The display

```
Write Stress: SD Card       volume
Writing ws2.bin 37%         or Reading (Verify), Stopped, Error: retrying
64 KB, 4 MB files           chunk and file size settings
123.4 MB, 31 files          written since Run was turned on
Last file 1746 KB/s         from opening the file to closing it
Max write 85 ms, 3 slow     longest write() call; slow ones take 100 ms or more
Max close 240 ms            longest close(): it waits for the last write to finish
Errors 0, bad data 0
```

## The console

For each file:

```
[wstress] Wrote sdc:/writestress/ws2.bin: 4096 KB in 2345 ms (1746 KB/s), 64 writes of 65536 B: average 35.2 ms, max 85 ms, 0 slow; close 12 ms
[wstress] Read back sdc:/writestress/ws2.bin: OK (812 ms)
```

and a summary when Run is turned off.

**Errors** (`[wstress] ERROR ...`): an open, `write()`, `read()` or `close()` failed. The module waits 1 second, then
goes on with the next file, so removing the card or drive and putting it back is a useful test too. An error
reported by `close()` can be from the last write, which finishes on the card after `write()` returned. A `write()`
that fails after about 3000 ms means the A7 gave up waiting for the M4's response (`firmware/src/core_a7/fs_proxy.hh`).

**Bad data** (`[wstress] BAD DATA ...`): a word read back isn't what was written. Each word of each file is
different, so the module looks for where the wrong word came from:

- `It's 0`: nothing was written there.
- `It belongs at offset N of the file written 0 file(s) (this one)`: data was written to the wrong place in the file,
  or a buffer was reused before its data reached the card.
- `... of the file written 4 file(s) earlier`: stale data from the file that had this name before.

The search goes through this file and the four before it, so it can take a second.

## What to try

- Every chunk size with Verify on, on both volumes.
- The SD Card and the USB drive at the same time, with two modules. Not two on the same volume: they use the same
  files, so one can't open what the other has open.
- Removing the card or drive while it's writing, then putting it back: writing should start again on its own, and
  files after that should read back OK.
- Using the GUI or other USB devices while it runs. Anything else the M4 is doing makes writes slower, and shows
  up as slow writes.
