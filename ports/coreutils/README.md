# GNU coreutils for Silt

C2b-2b builds **GNU coreutils 9.11** `echo`, `basename`, `dirname`, `cat`, `head`,
`tail`, `wc`, `pwd`, `printenv`, `yes`, `env`, `sleep`, `cut`, `tr`, `uniq`,
`tee`, `base64`, `sha256sum`, `mktemp`, `comm`, `paste`, `fold`, `expand`,
`unexpand`, `join`, `sha512sum`, `printf`, `seq`, `date`, `sort`, `mkdir`,
`rmdir`, `touch`, `sync`, `rm`, `ls`, `cp`, `mv`, `chmod`, and `stat` as a
static ARM64 `/bin/coreutils` image. Each command name is a hard link to that
inode (41 links total).
Explicit `/bin/echo` selects GNU echo; Dash's `echo` builtin retains its own
semantics. `/bin/coreutils dirname a/b` also dispatches a selected command.

[upstream.lock](upstream.lock) records the release commit, gnulib revision,
archive URL, published SHA-256 and license. The digest was checked against the
[GNU release announcement](https://lists.gnu.org/archive/html/coreutils-announce/2026-04/msg00000.html).
`tools/prepare_coreutils.py` verifies the archive on every invocation and applies
the ordered patches with zero fuzz. Prepared sources under `vendor/` are ignored;
change the checked-in patch/configuration, never a prepared source tree. A stale
or incomplete prepared tree is refused rather than overwritten.

The ordered patches replace broad platform includes in the selected commands,
exclude tail's follow/monitoring implementation and wc's multibyte/file-list
paths, and give those two commands profile-specific help. The finite tail
file/pipe algorithms and wc's single-byte counting algorithms are retained.
Cat, head, pwd, printenv and yes change only their includes. Yes uses the
upstream ordinary-write path with Linux splice disabled. All eighteen selected gnulib source
files compile unchanged, including checked count conversion and safe/full I/O.
Per-command `main` and `usage` names are renamed for the Silt dispatcher.

| Command | Supported profile | Deliberate boundary |
|---|---|---|
| `cat` | File/stdin/multiple operands; numbering, squeezing and byte display options | Ordinary descriptor copy; no Linux splice/copy acceleration |
| `head` | Lines/bytes, signed counts, GNU suffixes, headers, NUL delimiters | Subject to Silt memory and descriptor quotas |
| `tail` | Finite lines/bytes on files and pipes, +NUM, headers, NUL delimiters | Follow, retry, PID monitoring and sleep options fail with status 1 |
| `wc` | Lines/words/bytes/characters/display width, operands and totals | Single-byte C locale; -m counts bytes; --files0-from fails with status 1 |
| `pwd` | Physical/logical paths, PWD validation, last-option precedence | Existing namespace, bounded paths; no filesystem symlinks or retained cwd under rename |
| `printenv` | All/selected variables, duplicate entries, empty values, NUL output | Existing environment/exec budgets; output errors return status 2 |
| `yes` | Repeated default or joined operands, GNU option parsing, SIGPIPE/error exit | Ordinary descriptor writes; existing 127-byte total argv budget |
| `env` | `-i`, `-u`, `K=V`, `-0`, `-C`, `-a`, `-S`, signal handling, `execvp` | Existing 16-arg/127-byte argv and 64-env budgets |
| `sleep` | Integer/fractional/scientific durations, `s`/`m`/`h`/`d` suffixes, multiple args | Signal-sliced 25 ms `sys_sleep` polling `sys_signal_epoch` |
| `cut` | `-b`, `-c`, `-f`, `-d`, `-s`, `--complement`, `--output-delimiter`, `-z` | Single-byte C locale |
| `tr` | Character ranges, `-d`, `-s`, `-c`/`-C`, `[:class:]`, octal escapes, `[c*n]` | Single-byte C locale |
| `uniq` | `-c`, `-d`, `-D`, `-u`, `-i`, `-f`, `-s`, `-w`, `-z`, file/stdin/stdout | Single-byte C locale |
| `tee` | Multiple output files, `-a`, `-i`, `-p`/`--output-error` | Synchronous write-error/EPIPE handling; proactive `iopoll` awaits `poll`/`select` |
| `base64` | Encode/decode, `-w`, `-d`, `-i`, files and stdin | Single-command `-DBASE_TYPE=64`; `basenc` GMP modes excluded |
| `sha256sum` | Digest files/stdin, `--tag`, `-z`, `-c`/`--status`/`--quiet` | Pure C SHA-256 (`AF_ALG` and OpenSSL disabled) |
| `mktemp` | `-d`, `-u`, `-q`, `--suffix`, `-p`/`--tmpdir`, `-t`, custom X templates | Uses `getrandom` interim entropy + `O_CREAT \| O_EXCL`; `/tmp` is single-file |
| `comm` | 3-column diff, `-1`/`-2`/`-3`, `--total`, `--output-delimiter`, `--check-order`, `-z` | Single-byte C locale (`hard_locale` false) |
| `paste` | Parallel and `-s` serial merge, `-d` delimiter list/escapes, `-z`, stdin `-` | Single-byte C locale |
| `fold` | `-b`, `-s`, `-w`, files and stdin | Single-byte C locale |
| `expand` | `-i`, `-t` single/list tab stops, files and stdin | Single-byte C locale |
| `unexpand` | `-a`, `--first-only`, `-t` single/list tab stops, files and stdin | Single-byte C locale |
| `join` | `-1`/`-2`/`-j`, `-t`, `-a`/`-v`, `-e`, `-o`, `-i`, `--header`, `--check-order`, `-z` | Single-byte C locale |
| `sha512sum` | Digest files/stdin, `--tag`, `-z`, `-c`/`--status`/`--quiet` | Pure C SHA-512 (`AF_ALG` and OpenSSL disabled) |
| `printf` | Format strings, width/precision, `%f`/`%e`/`%g`/`%a`, `%b`, `%q`, `\u`/`\U` | C locale (`\u`/`\U` >= 0x80 prints `\uXXXX`/`\UXXXXXXXX`) |
| `seq` | Integer/fractional sequences, `-w`, `-s`, `-f`, fast integer path | IEEE binary128 `long double` via `libgcc.a` |
| `date` | `-u`, `-d` (`parse_datetime2`), `-I`, `-R`, `TZ=` POSIX offsets, `strftime` | `date -s` returns `EPERM`; UTC + POSIX `TZ` offsets (no tzdata) |
| `sort` | `-r`, `-n`, `-g`, `-V`, `-M`, `-h`, `-u`, `-f`, `-k`, `-t`, `-c`, `-o`, `-R` | Single-threaded (`pthread` stub); `--compress-program` returns `ENOSYS` |
| `mkdir` | `-p`, `-v`, `-m` | Walks capability ancestors via `silt-mkdir-p.c`; SELinux/SMACK disabled |
| `rmdir` | `-p`, `--ignore-fail-on-non-empty`, `-v` | Empty directory removal via `DIRECTORY_RPC_REMOVE` |
| `touch` | Create empty file, preserve contents, `-c`, multiple operands | Explicit `-d`/`-t`/`-r` timestamps return `ENOSYS` until `fsd` `SET_METADATA` |
| `sync` | No-arg `sync`, file operands, `-d` (`fdatasync`) | File operands `fsync`; no-arg `sync` is a no-op (no ambient global sync) |
| `rm` | `-f`, `-r`/`-R`, `-d`, `-v`, `--preserve-root`, `fts` traversal | Uses real `openat`/`fstatat`/`unlinkat`/`fdopendir`/`fchdir` |
| `ls` | `-1`, `-a`, `-A`, `-d`, `-F`, `-r`, `-S`, `-h`, `-i`, `-R`, `-l`, `-I`, `-m` | `root` names from `/etc/passwd`/`/etc/group`; 80x24 `TIOCGWINSZ`; no SELinux/ACL |
| `cp` | Regular copy, overwrite/`ftruncate`, `-n`, `-f`, `-v`, `-r`/`-R`, `-t`, `-T` | `chmod` works on writable files/dirs; `chown`/`link`/`symlink` return `ENOSYS` |
| `mv` | Same-dir/cross-dir rename, overwrite, `-t`, `-v`, `-n`, `-f`, `EXDEV` fallback | Uses `FsdTree` `DIRECTORY_RPC_RENAME` (`EXDEV` copy+unlink across volumes) |
| `chmod` | Octal & symbolic modes, `-R`, `--reference`, `-v`, `-c` | Persists 0777 bits via `SET_METADATA`; setuid/setgid/sticky return `EPERM` |
| `stat` | `-c`, `--printf`, `-t`, default format | `stat -f` (`statvfs`) returns `ENOSYS`; `read_file_system_list` disabled |

GNU wc's C-locale NBSP separator is retained; POSIXLY_CORRECT disables it.
Other locale settings do not enable multibyte processing. Diagnostic prose and
help/version scaffolding are adapted, rather than a byte-equivalence claim.

The C1 adapter adds allocation/alignment, integer formatting for counters and
EINTR-safe reads. Advisory access hints, binary-mode selection and purging
unbuffered standard streams require no transport action. Unsupported copy
acceleration returns ENOSYS, letting GNU cat use its normal copy loop.
Silt libc now reports pipe descriptors as FIFO and preserves the full 64-bit
volume/object identity pair in `st_dev`/`st_ino`. Distinct providers can reuse an
object ID, and private temporary IDs exceed 32 bits.
Integer parsing has signed-limit and unsigned-overflow checks; Dash uses libc's
stpcpy and its required-symbol contract records that dependency.

`config.h` is a manually audited configuration for these translation units.
It is **not** an Autoconf result for all of coreutils or gnulib. `support.c`
provides C-locale diagnostics, allocation failure, version/help scaffolding,
and output-close checking. Diagnostic quoting and help/version boilerplate
are Silt adaptations; they are not byte-identical to GNU/Linux. Option parsing,
pathname operations, data output and exit statuses are differential-tested.

The GNU GPL is installed at `/usr/share/licenses/coreutils/COPYING`. Command
sources retain their GPL-3.0-or-later notices; imported gnulib files retain their
individual GPL/LGPL notices in the verified source archive.

C2a adds unchanged gnulib long-option parsing, exit status policy, xgetcwd and
root identity helpers. GNU pwd can use its chdir/stat fallback when dirfd is
unavailable; Silt's directory streams retain a capability rather than a POSIX
fd. The fallback remains compiled, but target acceptance exercises the normal
getcwd path. It does not qualify recovery after directory rename/deletion.

The libc fixes reject undersized allocating getcwd requests before allocation,
remove the extra slash left by parent-component normalization, and distinguish
the virtual root from synthetic character-device metadata. GNU printenv's
status-2 failure policy now reaches the output-close handler. Existing commands
retain the default status-1 policy.

## Build and test

From the Silt checkout with the sibling Neva SDK already built:

```sh
python3 tools/setup_meson.py build
meson compile -C build
meson test -C build --print-errorlogs
python3 tools/prepare_coreutils_reference.py --output build/coreutils-reference
meson compile -C build coreutils-qemu-test
meson compile -C build coreutils-streams-qemu-test
meson compile -C build coreutils-inspection-qemu-test
```

The Linux reference is built from an **unpatched** extraction of the same
archive. The preparation helper first generates all `BUILT_SOURCES`, then
builds only the ten command targets. Configure and the gnulib library still
require the normal Linux native build dependencies. Reference preparation is
explicit and is not part of the freestanding target setup.

The QEMU gate requires the reference directory and records UART output,
per-case results and artifact hashes. It checks actual installed hardlinks,
starts at the normal Dash prompt after initd readiness, and boots private
copies of all writable disks. `--smp` and `--output` support independent runs:

```sh
python3 tools/test_coreutils.py \
  --reference build/coreutils-reference/build/src \
  --smp 8 --output build/coreutils-c0-smp8
```

These are original differential cases, not the complete upstream test suite.
Binary output is checked through `/tmp/cu` or a pipe using `check-pipes hex`;
raw console output is unsuitable because the console filters NUL bytes.
C1 compares byte length plus FNV-1a of command output using `check-pipes digest`,
alongside the producer and consumer statuses. Fixtures span every byte value,
multiple buffers, long lines, unterminated lines and empty input. Run C1 with:

```sh
python3 tools/test_coreutils_streams.py --smp 8 --output build/coreutils-c1-smp8
```

The commands remain subject to Silt's bounded filesystem and process profile;
full upstream coreutils, complete stdio and physical hardware acceptance remain
outside this milestone.

See [the port plan](../../docs/plans/coreutils-port.md) and
[the C0 evidence](../../docs/architecture/coreutils-c0-acceptance.md) and
[the C1 evidence](../../docs/architecture/coreutils-c1-acceptance.md) and
[the C2a evidence](../../docs/architecture/coreutils-c2a-acceptance.md).
