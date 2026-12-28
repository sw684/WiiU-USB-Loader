# libfat (patched copy)

From [wiiu-env/libfat](https://github.com/wiiu-env/libfat) (commit `6517ae0`, "Add initial Wii U support"),
built automatically by the top-level Makefile. Changes for WiiU USB Loader:

- `source/cache.c`, `source/cache.h`: reads of whole sectors skip the 32 KiB cache pages and go to the drive in
  one request (USB requests cost ~3 ms each, so this is 3-4x faster for game data). Reads into a buffer that isn't
  64-byte aligned go through a 1 MiB aligned bounce buffer instead of libmocha's per-read allocation.
  Writes of whole sectors at least a cache page long go straight to the drive too.
- `source/partition.c`, `source/file_allocation_table.c`: the search for free clusters starts at the drive's own hint
  (FSInfo) instead of the first cluster, and skips ahead by the drive's free count if the hint is no good.
- `source/directory.c` (and `directory.h`, `partition.c`, `partition.h`, `fatfile.c`): a name index per directory.
  FAT directories have no index, so every lookup read the directory from its start; game folders with thousands
  of files (Breath of the Wild) were re-read from the drive for each file (50-250 ms per lookup). The first lookup
  in a directory now reads it once into a hash table (up to 12 MiB in all), and later lookups, including names that
  aren't there, need no disc access. Anything that changes a directory entry drops the indexes.
- `source/extents.c` (and `include/fat.h`): `fatFileExtents` lists the sectors an open file occupies and
  `fatFileSetPosition` seeks with that list, for fast jumps in multi-GB `.wua` chunks.
- `source/libfat.c`, `source/partition.c`: `fatUnmount` works with a name without a colon (it did nothing before) and writes
  the free space record only if it changed. `fatForget` drops a mount left over from a process that has ended.
- `source/mem_allocate.h`: `_FAT_mem_align` returns 64-byte aligned memory on Wii U (IOS needs it for USB reads).
- `include/iosuhax_disc_interface.h`: maps the libiosuhax disc interface names to libmocha's.

libfat is by Michael "Chishm" Chisholm and contributors, under the BSD-style license in each source file's header.
