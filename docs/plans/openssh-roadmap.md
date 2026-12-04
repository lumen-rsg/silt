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

- **Capability-scoped BSD sockets**:
  - Implement `socket`, `connect`, `bind`, `listen`, `accept`, `send`, `recv`,
    `shutdown`, `getsockname`, `getpeername`, `setsockopt`, and `getaddrinfo`/DNS
    over Neva's EL0 `tcpipd` via explicit `initd` capability grants (no ambient authority).
- **Unified I/O multiplexing**:
  - Implement `poll` and `select` across pipes (`ByteStream`), PTYs (`ttyd`), and
    sockets (`tcpipd`) using Neva event/wait primitives.
- **Identity & authentication**:
  - Implement `pwd.h`/`grp.h` (`getpwnam`, `getpwuid`, `getgrnam`, `getgrgid`),
    `getpass`/termios echo-off, and an `authd` password-verification bridge for `sshd`.
- **Cryptographic entropy**:
  - Implement `getentropy` / `/dev/urandom` backed by hardware/VirtIO-RNG and a
    ChaCha20/HMAC-DRBG CSPRNG (explicitly replacing non-cryptographic
    `SYSTEM_RPC_RANDOM` xorshift64 for all cryptographic uses).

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
