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
- **M3b (Implemented — Capability-scoped BSD sockets & `authd` bridge)**:
  - Enabled capability-scoped `netd` + `tcpipd` in `units-silt-ram` (`initd` +
    `sessiond`), hardened `tcpipd` with static buffer pools, loopback (`127.0.0.1`),
    ARP packet queueing, DHCP option parsing, `TCPIP_POLL`/`TCPIP_DUP_EVENT`/
    `TCPIP_SHUTDOWN`/`TCPIP_GETSOCKNAME`/`TCPIP_GETPEERNAME`/`TCPIP_GETSTATE`/
    `TCPIP_GETDNS`/`TCPIP_SETOPT`/`TCPIP_ADDREF`, and implemented `socket`, `bind`,
    `listen`, `accept`, `connect`, `send`, `recv`, `sendto`, `recvfrom`, `sendmsg`,
    `recvmsg`, `shutdown`, `getsockname`, `getpeername`, `setsockopt`, `getsockopt`,
    `inet_*`, `getaddrinfo`/`freeaddrinfo`/`getnameinfo`/`getservbyname`, unified
    socket `poll`/`select` + `fork()` refcounting, and `silt_auth_verify_password()`.

### M4: Crypto & Compression Libraries

- **M4a (`zlib 1.3.1` — Implemented)**:
  - Pinned upstream `zlib 1.3.1` (`ports/zlib/upstream.lock`, SHA-256 verified by
    `tools/prepare_zlib.py`) compiled as static freestanding `libsilt-z.a`
    (`ports/zlib/meson.build`, 11 core non-gz sources).
  - Verified by `audit_dash_link.py` (`zlib-linked-symbol-closure`), native RFC
    1950/1951/1952 vector test (`m4a-zlib-vectors`), and QEMU guest/host cross-check
    (`/bin/check-m4a` + `tools/test_m4a.py`).
- **M4b (`LibreSSL 4.4.1 libcrypto` — Implemented)**:
  - Pinned upstream `LibreSSL 4.4.1` (`ports/libressl/upstream.lock`, SHA-256 verified by
    `tools/prepare_libressl.py`) compiled as static freestanding `libsilt-crypto.a`
    (`ports/libressl/meson.build`, pure C `-DOPENSSL_NO_ASM`, `arc4random` wired to
    Silt `getentropy()` / Neva ChaCha20 CSPRNG).
  - Verified by `audit_dash_link.py` (`libcrypto-linked-symbol-closure`) and QEMU
    crypto suite (`/bin/check-m4b` + `tools/test_m4b.py`: `RAND_bytes`, SHA-1/256/512,
    HMAC-SHA256, AES-256-CTR/GCM, ChaCha20-Poly1305, Ed25519/X25519, ECDSA/ECDH P-256,
    RSA-2048 keygen + PEM BIO).

### M5: OpenSSH Client & Server (`ssh`, `sshd`, `ssh-keygen`)

- **M5a (`libopenbsd-compat`, `libssh`, `/bin/ssh-keygen` — Implemented)**:
  - Pinned upstream OpenSSH `10.6p2` (`ports/openssh/upstream.lock`, SHA-256 verified by
    `tools/prepare_openssh.py`) compiled as static freestanding `libsilt-openbsd-compat.a`,
    `libsilt-ssh.a`, and `/bin/ssh-keygen` (`ports/openssh/meson.build`,
    `ports/openssh/config.h`) against Silt libc, `zlib 1.3.1`, and `LibreSSL 4.4.1`.
  - Verified by `audit_dash_link.py` (`ssh-keygen-linked-symbol-closure`) and QEMU
    interop suite (`tools/test_m5a.py`: Ed25519/ECDSA/RSA-2048 keygen, passphrase-protected
    `bcrypt_pbkdf` + AES-256-CTR key round-trip, `0600`/`0644` permissions, and host
    `/usr/bin/ssh-keygen` fingerprint + `-Y sign`/`-Y verify` cross-verification).
- **M5b (`ssh` client — Implemented)**:
  - Cross-compiled `/bin/ssh` (`silt-ssh-client` + `libssh` + `libopenbsd-compat` +
    `LibreSSL 4.4.1` + `zlib 1.3.1`), verified by `ssh-linked-symbol-closure` and
    `tools/test_m5b.py` (guest `/bin/ssh` → host `/usr/sbin/sshd` E2E over QEMU
    user networking with Ed25519 pubkey auth, `StrictHostKeyChecking yes`, `-C` zlib
    compression, stdin/stdout piping, exit-code propagation, and `-tt` interactive PTY).
- **M5c-1 (`sshd`, `sshd-session`, `sshd-auth` — Implemented)**:
  - Implemented full-duplex `socketpair(AF_UNIX, SOCK_STREAM)` in Silt `libc`,
    cross-compiled `/bin/sshd`, `/bin/sshd-session`, and `/bin/sshd-auth` with
    the `authd` password verification bridge (`sys_auth_passwd`), and verified
    end-to-end host↔guest and loopback SSH sessions (`tools/test_m5c.py`).
- **M5c-2 (`sshd.service` in `initd` — Implemented)**:
  - Added the capability-scoped `sshd.service` unit in `initd` (`tcpip`,
    `tty.control`, `auth`, `factory`, `job.control`, `/etc/ssh`,
    `ReadOnlyNoExec=/var/lib/shell`, `PrivateTmp` ephemeral Ed25519 host key
    on port 22), verified end-to-end by `tools/test_m5c_service.py`.
