# OpenSSH on Neva and Silt — Milestone Roadmap

## Objective

Bring up pinned upstream **OpenSSH** (`ssh`, `sshd`, `ssh-keygen`) on Silt OS atop the
Neva microkernel without adding ambient authority to EL1 or bypassing capability
boundaries.

## Milestones

### M1: GNU Coreutils C3a & POSIX Libc Foundations (Current)

- **Commands**: Port GNU coreutils 9.11 `env`, `sleep`, `cut`, `tr`, `uniq`, `tee`,
  `base64`, and `sha256sum` into `/bin/coreutils` (18 commands, 19 hardlinks).
- **Libc foundations**:
  - Full descriptor-backed `FILE*` stdio (`fopen`, `fdopen`, `freopen`, `fread`,
    `fgetc`/`getc`/`getchar`, `ungetc`, `fgets`, `getdelim`, `getline`,
    `fseek`/`fseeko`/`ftell`/`ftello`/`rewind`, `feof`, `setvbuf`, `silt_fseterr`).
  - Full `vsnprintf` flags (`-`, `+`, `' '`, `#`, `0`), width (`*` and decimal),
    precision (`.*` and decimal), and length modifiers (`hh`, `h`, `l`, `ll`, `j`, `z`, `t`).
  - Live `environ` mutation (`getenv`, `putenv`, `setenv`, `unsetenv`) and `execvp`.
  - Monotonic/wall clock and signal-aware sleeping (`clock_gettime`, `nanosleep`, `sleep`).
  - Full C-locale `strtod` (fractions, scientific exponents, `inf`/`nan`, `ERANGE`).

### M2: GNU Filesystem Utilities & Writable Storage (C2b / C3b)

- **C2b-1, C2b-2a, C2b-2b, C3b, C3c (Implemented)**: Ported GNU coreutils 9.11
  `mktemp`, `comm`, `paste`, `fold`, `expand`, `unexpand`, `join`, `sha512sum`,
  `printf`, `seq`, `date`, `sort`, `mkdir`, `rmdir`, `touch`, `sync`, `rm`, `ls`,
  `cp`, `mv`, `chmod`, and `stat` (40 commands, 41 hardlinks in `/bin/coreutils`),
  completing replacement of all `fileutils` aliases, plus persistent mode bits
  (`SET_METADATA` for `0600` private keys / `0700` `~/.ssh`), `FsdTree` atomic
  rename, `getrandom`/`getentropy`/`mkstemp`/`mkdtemp`, float `vsnprintf`,
  `asprintf`, civil calendar time, and POSIX `*at()`/`fdopendir`/`utimensat`/
  `fnmatch`/`getpwuid`/`getgrgid`.
- **Storage & permissions**:
  - Expand Neva `fsd`/`vfsd` writable-tree limits beyond the initial 16-entry / 8 KiB
    bound so host keys, authorized keys, and user config fit cleanly.
  - Support real mode bits (`0600` private keys, `0700` `~/.ssh`), atomic rename, and
    persistent `/etc/ssh` + `~/.ssh` directories.

### M3: POSIX Networking, Multiplexing, Identity & CSPRNG

- **M3a (Implemented)**:
  - Cryptographic entropy: `SYSTEM_RPC_ENTROPY` / `SYSTEM_RPC_ENTROPY_STATUS` backed
    by an SMP-safe RFC 8439 ChaCha20 fast-key-erasure CSPRNG and VirtIO-RNG
    (device ID 4) hardware entropy driver, plus fail-closed `getrandom`, `getentropy`,
    `/dev/urandom`, `/dev/random`, and `/dev/zero`.
  - Unified I/O multiplexing: `poll`, `select`, and `pselect` across pipes
    (`ByteStream` non-destructive `BYTE_STREAM_RPC_QUERY` + event wait), PTY
    masters/slaves (`ttyd` `NEVA_TTY_QUERY_READINESS` + state event), and regular
    files/devices.
  - Identity & auth helper: `getpass` with termios `ECHO`-off and `/dev/tty`
    handling (`pwd.h`/`grp.h` already implemented in M2).
- **M3b (Next — Capability-scoped BSD sockets & `authd` bridge)**:
  - Implement `socket`, `connect`, `bind`, `listen`, `accept`, `send`, `recv`,
    `shutdown`, `getsockname`, `getpeername`, `setsockopt`, and `getaddrinfo`/DNS
    over Neva's EL0 `tcpipd` via explicit `initd` capability grants (no ambient authority),
    integrate sockets into `poll`/`select`, and add an `authd` password-verification
    bridge for `sshd`.

### M4: Crypto & Compression Libraries

- Cross-compile pinned upstream `zlib` and `OpenSSL` (`libcrypto`) as static freestanding
  ARM64 libraries under `ports/`, verified by checksum and host/QEMU smoke tests.

### M5: OpenSSH Client & Server (`ssh`, `sshd`, `ssh-keygen`)

- Cross-compile pinned upstream OpenSSH (`ssh`, `sshd`, `ssh-keygen`) against Silt libc,
  `zlib`, and `libcrypto`.
- Define a capability-scoped `sshd.service` unit in `initd` with explicit `tcpip`,
  `tty.control`, `auth`, `factory`, and `/etc/ssh` capability grants.
- Qualify end-to-end host↔guest `ssh` and `sshd` sessions over QEMU user/tap
  networking, including key generation, password/pubkey auth, interactive PTY, and
  clean teardown.
