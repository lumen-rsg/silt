# Silt file utilities and editor

`/bin/fileutils` is a native Silt multicall, hardlinked as `mkdir`, `rm`, `rmdir`,
`touch`, `ls`, `cp`, and `sync`. This does not expand the GNU coreutils port.

```sh
cd /var/lib/shell
mkdir -p notes/archive
touch notes/draft
vi notes/draft
cp notes/draft notes/archive/copy
ls notes
sync notes/draft notes/archive/copy
rm notes/archive/copy
rmdir notes/archive
```

The writable tree supports 16 entries, up to eight regular files of 8 KiB each.
The 8 MiB packaged root remains immutable outside explicitly granted state paths.
The existing private `/tmp` implementation is unchanged. `touch` is create/no-op,
without timestamps; `rm` is non-recursive; `sync` takes file operands. Options:
`mkdir -p`, `rm -f`, `touch -c`, `ls -a`, `--`, and `--help`. Names are at most
31 printable ASCII bytes. Missing operands, unsupported flags, failed writes,
non-empty directory removal, and same-file copies return failure.

`vi` was adapted from Neva's local `apps/vi.c` at revision `1a9c3e7`. This is a
small vi-like editor, not a Vim port. It uses Silt descriptors/termios instead of
retired VFS and screen RPCs; its profile is printable ASCII, 8192-byte files,
80×24 ANSI, and no atomic replacement save. Ordinary exit restores terminal
attributes, and `:wq` stays open if saving fails. Output batching exercises the
fixed Neva tty/console chunk boundary. Unlimited paste, resizing, arbitrary
binary text, and full vi compatibility are outside this milestone.

New files use a journaled writable tree, selected by `writable_tree` in the rootfs
manifest. Building requires the matching Neva formatter and `fsd` changes; old
images are not expanded in place. See Neva's `docs/architecture/silt-writable-tree.md`
for the disk format and recovery contract. Deleted handles immediately become
stale rather than retaining POSIX unlinked-file access. New tree files support
file I/O, not mmap or executable mappings.

Run `tools/test_fileutils.py --kernel PATH/TO/neva.elf --output build/fileutils`
with a matching `silt-ram` kernel embedding the current rootfs. The shared cases
also run on the physical SD-backed Silt session. Existing coreutils and Dash
acceptance boundaries remain as documented in their own profiles.
