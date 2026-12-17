# FS Lock Test

Test plugin for FatFS file locking (`FF_FS_LOCK` in the firmware's `src/fs/fatfs/ffconf.h`).

`FF_FS_LOCK` is not on/off: it's how many files and sub-directories can be open at once, on each core. Opening a
volume's root directory doesn't take a slot. Every file and directory a plugin opens on the SD Card or USB drive is
opened by the M4, so the M4 needs a slot for each one: the A7 allows 64 open files and 8 open directories
(`firmware/src/fs/syscall/filedesc_manager.cc`), plus whatever the M4 opens for itself. When locking is on, FatFS
also refuses:

- opening a file for writing while it's open,
- opening a file for reading while it's open for writing,
- removing or renaming an open file.

It can't refuse to remove or rename an open directory: `f_opendir()` locks a directory by its own first cluster,
but `f_unlink()` and `f_rename()` look for a lock on its entry in the parent directory, so they never find it.

## Build

```
cmake -B build -G Ninja
cmake --build build
```

The plugin is at `build/plugin/FsLockTest.mmplugin`.

## Use

Add an **FS Lock Test** module to an otherwise empty patch: files that other modules have open take slots too.
Connect the [developer console](../../docs/developer-console.md): every result is printed there, starting with
`[fslock]`.

- **Switch**: the volume to test, SD Card (down) or USB (up).
- **Button**: runs the tests. The light is on while they run. They take a few seconds, longer the first time on a
  volume, when they create the files they use.
- **Latch**: Hold, for testing card or drive removal by hand (see below).

The display shows the volume, the test that's running, and the pass, fail and skip counts.

The tests use `fslocktest/` on the volume, and leave its files there for the next run. Delete it when you're done.

## The tests

| Group | Test | Checks |
|---|---|---|
| Setup | `setup_dirs`, `setup_files`, `setup_capacity_files` | creates the directories and files. A failure stops the run |
| Capacity | `two_files_open` | two files open at once |
| | `file_in_open_dir` | each file in a directory opens while the directory is open, as a sample browser does |
| | `nested_dirs_open` | five nested directories open at once, as a recursive scan does |
| | `same_file_two_readers` | one file open twice for reading |
| | `max_open` | 8 directories and 64 files open at once: the A7's limits. Its result is the baseline for `final_capacity` |
| Locking | `reader_blocks_writer` | `"r+"` is refused while the file is open with `"r"` |
| | `reader_blocks_truncate` | `"w"` is refused while the file is open with `"r"`, and the file isn't truncated |
| | `writer_blocks_reader` | `"r"` is refused while the file is open with `"r+"` |
| | `writer_blocks_writer` | `"a"` is refused while the file is open with `"a"` |
| | `close_releases_lock` | after a reader closes the file, it opens for writing |
| | `stat_open_file` | `stat()` works on a file that's open for writing |
| Remove | `remove_open_file` | `rack::system::remove()` refuses an open file, and removes it once closed |
| | `remove_open_dir` | removing an open directory, then closing it, works and leaves no lock behind (FatFS removes it while it's open, see above) |
| | `remove_file_in_open_dir` | an open directory doesn't stop a closed file in it from being removed |
| Leaks | `open_close_cycles` | 200 opens, writes and closes, then the file opens for writing |
| | `dir_cycles` | 200 listings of one directory |
| | `distinct_dir_cycles` | 100 different directories (more than `FF_FS_LOCK`) opened, listed and closed in turn: fails if `closedir()` doesn't release each one's slot |
| | `refused_open_cycles` | 50 each of: a missing file, a file in a missing directory, a missing directory, and a refused write |
| | `final_capacity` | as many files and directories open at once as in `max_open`: no slot was lost |

The remove tests need firmware with `rack::system::remove()` (PR #653). On firmware without it, `setup_files` finds
that out and the remove tests are skipped.

Each refused or failed open also prints an error from the firmware on the console, so `refused_open_cycles` prints
about 200 of them. That's expected.

### Expected results

| `FF_FS_LOCK` | Result |
|---|---|
| 0 | Capacity and leak tests pass. Locking tests fail (`FatFS isn't locking files`). `remove_open_file` fails: the open file is removed (safely: it's only open for reading) |
| 1 | `two_files_open`, `file_in_open_dir`, `nested_dirs_open` and `max_open` fail. Locking tests pass, since a second open of the same file is still checked. `distinct_dir_cycles` passes only if `closedir()` releases slots |
| 72 or more | Everything passes |

The first time a volume is tested, `distinct_dir_cycles` also creates its 100 directories, so it's slow.

If `max_open` fails, the console says which limit it hit: `cannot open any more files` (or `dirs`) is the A7's
table; otherwise it's `FF_FS_LOCK`.

## Card or drive removal (Hold)

`f_close()` only releases a file's lock if it can write the file's last changes first, so closing a file after its
card was removed keeps the lock. Remounting the volume clears it. To test that:

1. Run the tests on the volume first, so Hold can check for lost slots afterwards.
2. Turn Hold on. The module opens `fslocktest/held.txt` for writing, writes a line and flushes it, and opens
   `fslocktest/a/`. The display shows `Hold: files open`.
3. Remove the card or drive. Put it back, and wait for it to mount.
4. Turn Hold off. The module writes another line, closes the file and the directory (these fail, as expected),
   then checks:
   - `held.txt` opens for writing again (`HOLD PASS`), so the remount cleared its lock,
   - `a/` opens again,
   - as many files and directories can be open at once as in the last run's `max_open`.

Also do it once without removing anything: every step should succeed.

The tests won't run while Hold is on.
