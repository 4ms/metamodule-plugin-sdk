# Errno Test

Test plugin for `errno` after file calls fail.

A plugin links its own libc, with its own `errno`. When a plugin calls `fopen()`, `read()`, `remove()` and so on,
its libc calls the firmware's reentrant syscalls (`_open_r`, `_read_r`, `_unlink_r`, ...), passing its own reent
struct. The SDK's `mkdir()` and `fsync()` call the firmware's `_mkdir_r` and `_fsync_r` the same way. The firmware
sets `errno` in the plugin by writing the error into that struct.

This plugin makes file calls fail on purpose and checks the `errno` it sees.

## Build

```
cmake -B build -G Ninja
cmake --build build
```

The plugin is at `build/plugin/ErrnoTest.mmplugin`.

## Use

Add an **Errno Test** module to a patch and connect the [developer console](../../docs/developer-console.md): every
result is printed there, starting with `[errno]`.

- **Switch**: the volume to test, SD Card (down) or USB (up).
- **Button**: runs the tests. The light is on while they run.

The display shows the volume, the test that's running, and the pass, fail and skip counts.

The tests use `errnotest/` on the volume and leave it there. Delete it when you're done.

## Tests

| Test | Call | Expected |
|------|------|----------|
| `setup` | creates `errnotest/exists.txt` and `errnotest/full/x.txt` | |
| `newlib_write_to_read_only_stream` | `fwrite()` to a file opened with `"r"` | `EBADF` |
| `fopen_missing_file` | `fopen(..., "r")` of a missing file | `ENOENT` |
| `fopen_in_missing_dir` | `fopen(..., "w")` in a missing directory | `ENOENT` |
| `fopen_norflash` | `fopen("nor:/...")` | `EACCES` |
| `open_missing_file` | `open()` of a missing file | `ENOENT` |
| `fopen_too_many` | `fopen()` the same file until it fails | `EMFILE` |
| `read_bad_fd` | `read()` from a file descriptor that isn't open | `EBADF` |
| `lseek_bad_fd` | `lseek()` | `EBADF` |
| `close_bad_fd` | `close()` | `EBADF` |
| `success_keeps_errno` | `fopen`, `fread`, `fclose` that succeed | `errno` unchanged |
| `remove_missing_file` | `remove()` of a missing file | `ENOENT` |
| `remove_non_empty_dir` | `remove()` of a directory with a file in it | `EACCES` |
| `remove_on_ramdisk` | `remove("ram:/...")` | `EACCES` |
| `remove_file` | `remove()` of a file | returns 0, file gone, `errno` unchanged |
| `mkdir_existing_dir` | `mkdir()` of a directory that exists | `EEXIST` |
| `mkdir_in_missing_dir` | `mkdir()` in a missing directory | `ENOENT` |
| `mkdir_on_ramdisk` | `mkdir("ram:/...")` | `EACCES` |
| `mkdir_new_dir` | `mkdir()` of a new directory, then `remove()` | returns 0, directory made, `errno` unchanged |
| `fs_create_directory_existing` | `std::filesystem::create_directory()` of a directory that exists | false, no exception |
| `fsync_bad_fd` | `fsync()` of a file descriptor that isn't open | `EBADF` |
| `fsync_stdout` | `fsync(STDOUT_FILENO)` | `EINVAL` |
| `fsync_file` | `fsync()` of a file open for writing | returns 0, `errno` unchanged |
| `stat_missing_file` | `stat()` of a missing file | `ENOENT` |
| `fs_exists_missing_file` | `std::filesystem::exists()` of a missing file, with and without an `error_code` | false, no exception, no error |
| `fs_exists_file` | `std::filesystem::exists()` and `is_regular_file()` of a file | true |
| `fs_is_directory` | `std::filesystem::is_directory()` of a directory and of a missing one | true, then false |

`newlib_write_to_read_only_stream` is a control. The plugin's own libc sets `errno` for that error, without the
firmware, so it passes on any firmware. If it fails, the plugin isn't reading its `errno` at all.

A plugin's `stat()` is the firmware's, not its own libc's, so on its own it sets the firmware's `errno`. Plugins are
linked with `-Wl,--wrap=stat`, which sends every call to `stat()`, including libstdc++'s, through `__wrap_stat()` in
the SDK's `stat_wrap.c`. That sets the plugin's `errno` when `stat()` fails. Without it, the `std::filesystem` tests
fail: libstdc++ reads `errno` to tell a missing file from an error, and the overloads without an `error_code` throw
`filesystem_error` for a missing file. `create_directory()` likewise reads `errno` after `mkdir()` fails, and throws
unless it's `EEXIST` (or 0), so `fs_create_directory_existing` sets `errno` to a stale value first.

On firmware with `FF_FS_LOCK` on, `fopen_too_many` can fail on the M4 before the A7 runs out of file descriptors.
That also reports `EMFILE`.
