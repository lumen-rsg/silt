# GNU coreutils port

## Objective and ownership

Grow Silt's usable command-line userland after the committed Dash D5 release.
Silt owns third-party sources, libc/POSIX adaptation, commands, tests and image
assembly. Neva owns capability mechanisms and the ABI. Add a kernel primitive
only when an audited libc/service requirement cannot be expressed through the
existing capability interfaces; executable names must not gain ambient authority.

Target GNU coreutils 9.11, pinned by archive digest and upstream revision in
`ports/coreutils/upstream.lock`. Port real upstream command sources with narrow
reviewable adapters. A small initial command set does not establish full GNU
coreutils support or general OS POSIX conformance.

## C0: source/build/runtime foundation

Implemented: GNU `echo`, `basename`, and `dirname`; upstream pathname helpers
and GNU getopt; one executable with command hardlinks; verified source
preparation; unpatched pinned Linux reference; image/ELF checks and original
QEMU differential cases. See [C0 acceptance](../architecture/coreutils-c0-acceptance.md).

The slice adds descriptor-backed unbuffered standard output/error streams,
short-write/EINTR handling, sticky stream errors, `getenv`, and 32 `atexit`
registrations. Returning from `main` calls `exit`; `_exit` continues to bypass
callbacks. Silt retains the toolchain's opaque FILE declaration for wchar header
compatibility, while owning stream state separately. No newlib implementation
or reentrancy globals are linked. This is an output-only standard-stream
baseline, not a complete stdio implementation. Existing `vsnprintf` supports
only the documented integer/string subset needed here; C0 does not claim full
printf format support, stream buffering, fopen/fread, or async-signal safety.

`/bin/true` remains the existing dedicated two-page pager/FP-state fixture.
`/bin/false`, `id`, `uname`, and other Silt diagnostics retain their existing
implementations. They are not represented as GNU ports. A future GNU `true`
replacement requires moving and requalifying Neva's current executable fixture.

## C1: byte streams and basic file inspection

Implemented GNU `cat`, `head`, finite `tail` and single-byte C-locale `wc`.
The port retains file/pipe algorithms, GNU count suffixes and transformations;
follow/monitoring and filename-list modes fail explicitly. `wc -m` counts
single-byte C-locale characters, not multibyte Unicode characters. See the
[profile and adapter details](../../ports/coreutils/README.md) and
[C1 acceptance](../architecture/coreutils-c1-acceptance.md).

The source audit exposed two libc prerequisites: pipe fstat must report FIFO
without sending file RPCs to a ByteStream, and inode/device types must preserve
the full 64-bit volume/object identity pair. Both are implemented in Silt. Conversion
boundary fixes and EINTR-safe reads are tested separately. No Neva primitive,
quota increase or ambient authority was added.

Acceptance covers regular files/stdin/multiple operands, all byte values,
lines larger than the buffers, partial pipe transfers, count limits, GNU word
classification, closed-output and directory errors, same-file refusal, early
consumer exit and descriptor recovery. The pinned Linux release remains the
oracle; the target runs boot fresh media through the normal Dash session.

## C2a: directory/environment inspection and pipeline producer

Implemented GNU `pwd`, `printenv` and `yes`, retaining all three upstream
command algorithms. This combines the first directory-inspection utility with
small environment and stream commands usable through the existing interfaces.
See [C2a acceptance](../architecture/coreutils-c2a-acceptance.md).

PWD validation exposed a synthetic-root identity collision with character
devices. Physical cwd checks exposed an extra separator after `..` normalization;
allocating getcwd had an undersized-buffer leak. These are fixed in libc and
covered by native and target tests. Printenv preserves status 2 on output
failure. Yes exercises actual SIGPIPE and repeated early-consumer cleanup.
No service or kernel mutation interface, authority or quota was enlarged.

## C2b: directory listing and mutation commands

### C2b-1: directory/file lifecycle (`mkdir`, `rmdir`, `touch`, `sync`, `rm`)

Implemented: GNU `mkdir`, `rmdir`, `touch`, `sync`, and `rm` (35 commands,
36 hardlinks in `/bin/coreutils`), replacing the native `fileutils` aliases for
those five commands (`ls` and `cp` remain on `fileutils` for C2b-2).

Added POSIX `*at()` and directory-FD primitives in `libc/descriptors.c`:
`fstatat`, `mkdirat`, `unlinkat`, `faccessat`, `access`, `fchdir`, `fdopendir`,
`dirfd`, `fdatasync`, `sync`, `utimensat`, `futimens`, `chmod`/`fchmod`/`fchmodat`
(explicit `ENOSYS` until Neva `fsd` implements `SET_METADATA`), and
`reallocarray` in `libc/memory.c`. Added `-S` (`--strip-debug`) to `coreutils.elf`
keeping the stripped binary at ~421 KiB (~476 free blocks in the 8 MiB rootfs).

### C2b-2a: listing and copy (`ls`, `cp`)

Implemented: GNU `ls` and `cp` (37 commands, 38 hardlinks in `/bin/coreutils`),
completing replacement of all native `fileutils` aliases (`ls`, `cp`, `mkdir`,
`rmdir`, `touch`, `sync`, `rm`) in `rootfs/manifest.json`.

Added POSIX `pwd.h`/`grp.h` (`/etc/passwd` & `/etc/group` lookup in `libc/passwd.c`),
`fnmatch.h`/`libc/fnmatch.c`, `gethostname`, `mbsinit`, `qsort_r`, `strtoul`,
`ioctl(TIOCGWINSZ)`, `truncate`, `readlink`/`readlinkat`, accurate directory
`st_mode` (`0755` for writable directories, `0555` for read-only directories),
and explicit `ENOSYS` stubs for `link`/`symlink`/`rename`/`chown`/`mkfifo`/`mknod`.

### C2b-2b: move and metadata commands (`mv`, `chmod`, `stat`)

Implemented: GNU `mv`, `chmod`, and `stat` (40 commands, 41 hardlinks in
`/bin/coreutils`), completing the M2 filesystem utility milestone.

Neva `fsd` now implements `REMOTE_FILE_RPC_SET_METADATA` and
`DIRECTORY_RPC_SET_METADATA` (`NevaFileMetadataV1` mode persistence in `FsdTree`),
returns persisted directory modes via `NevaDirectoryInfoV1`, and supports
same-directory and cross-directory `FsdTree` `DIRECTORY_RPC_RENAME` with cycle
and overwrite checks. Silt `libc/descriptors.c` implements real `chmod`/`fchmod`/
`fchmodat` and `rename`/`renameat` (with `EXDEV` cross-volume fallback for `mv`),
plus `statvfs`/`fstatvfs` (`ENOSYS`).

## C3: text, numeric, process and environment families

### C3a: text, environment, time, encoding, and hashing slice

Implemented: GNU `env`, `sleep`, `cut`, `tr`, `uniq`, `tee`, `base64`, and
`sha256sum` (18 commands, 19 hardlinks in `/bin/coreutils`).

This slice upgrades Silt libc toward the OpenSSH roadmap:
- `libc/format.c`: full `vsnprintf` flags (`-`, `+`, `' '`, `#`, `0`), width,
  precision, and length modifiers (`hh`, `h`, `l`, `ll`, `j`, `z`, `t`).
- `libc/stdio.c` & `include/posix/stdio.h`: descriptor-backed `FILE*` streams with
  4 KiB input buffering, `fopen`, `fdopen`, `freopen`, `fread`, `fgetc`/`getc`,
  `ungetc`, `fgets`, `getdelim`, `getline`, `fseek`/`fseeko`/`ftell`/`ftello`/`rewind`,
  `feof`, `setvbuf`, and `silt_fseterr` (keeping output unbuffered).
- `libc/runtime.c` & `libc/process.c`: live `environ` mutation (`getenv`, `putenv`,
  `setenv`, `unsetenv`) and `execvp`.
- `libc/time.c` & `include/posix/time.h`: `clock_gettime`, signal-aware `nanosleep`
  (25 ms bounded `sys_sleep` slices polling `sys_signal_epoch`), and `sleep`.
- `libc/memory.c`: full C-locale `strtod` with fractions, scientific exponents,
  `inf`/`nan`, and `ERANGE`.

### C3b: text-processing, temp-file, and SHA-512 slice

Implemented: GNU `mktemp`, `comm`, `paste`, `fold`, `expand`, `unexpand`, `join`,
and `sha512sum` (26 commands, 27 hardlinks in `/bin/coreutils`).

This slice adds POSIX/Linux entropy and temporary-path primitives to Silt libc:
- `include/posix/sys/random.h` & `libc/random.c`: `getrandom` and `getentropy`
  (interim non-cryptographic splitmix64 whitener over `SYSTEM_RPC_RANDOM`,
  monotonic counter ticks, and PID; M3 replaces this with VirtIO-RNG +
  ChaCha20/HMAC-DRBG before OpenSSH).
- `include/posix/stdlib.h` & `libc/random.c`: `mkstemp` and `mkdtemp` with
  `O_CREAT | O_EXCL` collision retry.

### C3c: formatting, numeric sequences, date, and sorting

Implemented: GNU `printf`, `seq`, `date`, and `sort` (30 commands, 31 hardlinks
in `/bin/coreutils`).

This slice adds floating-point formatting, `asprintf`/`vasprintf`, and civil
calendar time to Silt libc:
- `libc/format.c`: `%f`, `%F`, `%e`, `%E`, `%g`, `%G`, `%a`, `%A`, and `L`
  modifier (pure-integer IEEE-754 binary128->binary64 conversion in `libsilt-libc.a`
  so `dash.elf` and other apps emit zero `libgcc` soft-float dependencies).
- `libc/stdio.c`: `vasprintf`, `asprintf`, and `vprintf`.
- `libc/time.c` & `include/posix/sys/time.h`: `time`, `gettimeofday`, `tzset`,
  `gmtime[_r]`, `localtime[_r]`, `mktime`, `timegm`, `strftime`, `tm_gmtoff`,
  and `tm_zone` (UTC and POSIX `TZ` offsets).
- Explicit C3c boundaries: `date -s` returns `EPERM`; `sort` runs single-threaded
  and `--compress-program` returns `ENOSYS`; C-locale collation applies.

## C4: release profile

Publish the command/option support matrix, source/patch provenance and installed
licenses. Run attributable upstream tests where their dependencies are available,
plus shared Linux/Silt cases, focused failure injection, shell integration and
resource recovery. Freeze the exact image before release matrices. Retain
separate evidence for host builds, QEMU and physical hardware; neither a static
link nor QEMU establishes physical qualification.

The existing eight-process session quota, 32 descriptors and 16 FSD executable
bindings remain relevant. Hardlinked command dispatch conserves executable
bindings without changing those kernel/service contracts. General pager binding
reclamation, complete stdio and full upstream utility coverage remain open.
