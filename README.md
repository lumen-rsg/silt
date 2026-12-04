# Silt OS

Silt is the capability-oriented operating system built on the Neva
microkernel. Neva owns the kernel mechanism and frozen capability ABI; Silt
owns the EL0 runtime, POSIX compatibility personality, services, shells,
utilities, system policy, and filesystem image.

Dash is released as `/bin/sh`; forty GNU coreutils commands are now available. The existing
Neva shell (`nsh`) remains the bounded recovery and diagnostics shell.

## Current milestone

The repository currently provides:

- a deterministic 8 MiB Silt root filesystem with release metadata, capability-native
  diagnostic utilities, `/bin/sh`, `/bin/dash`, and `/bin/nsh`;
- an end-to-end QEMU gate that boots that exact image into `/bin/sh` on Neva, retains `nsh`,
  exercises service-backed input and system information, and verifies teardown;
- GNU coreutils 9.11 `echo`, `basename`, `dirname`, `cat`, `head`, finite `tail`,
  C-locale `wc`, `pwd`, `printenv`, `yes`, `env`, `sleep`, `cut`, `tr`, `uniq`,
  `tee`, `base64`, `sha256sum`, `mktemp`, `comm`, `paste`, `fold`, `expand`,
  `unexpand`, `join`, `sha512sum`, `printf`, `seq`, `date`, `sort`, `mkdir`,
  `rmdir`, `touch`, `sync`, `rm`, `ls`, `cp`, `mv`, `chmod`, and `stat`, built from
  pinned upstream sources with command hardlinks and GNU/Linux comparison tests;
- a reproducible, hash-pinned dash 0.5.13.5 source preparation step;
- a freestanding ARM64 cross-build that compiles every dash translation unit,
  links a Silt-owned libc baseline, and rejects unresolved process symbols;
- interactive job control through capability-scoped process groups and ttyd,
  without an additional line-editing library;
- capability-backed pipes with forced-death EOF/SIGPIPE recovery, broadcast
  readiness, atomic 512-byte writes, and fork/exec/CLOEXEC lifetime tests;
- architecture and implementation contracts for growing Silt without adding
  ambient authority to Neva.

The image runs a curated dash suite in QEMU, including shell-language
built-ins, scripts, scoped filesystem lookup, external commands, subshells,
command substitution, redirection, environment/descriptor handoff across
`execve`, and multi-stage pipelines. Pipeline stages are attached to one
capability-backed ProcessGroup before they resume. Normal startup runs
`/boot/session.sh` and `/etc/profile`, then opens interactive `/bin/sh` with
`jobs`, `bg`, `fg`, Ctrl-C, and Ctrl-Z. Run `nsh` for diagnostics, or exit Dash
to return to the retained recovery shell. Silt's `execve` supports bounded
executable shebang scripts. The [D5 release profile](docs/architecture/d5-release-profile.md)
freezes supported behavior, reference provenance, and deliberate limits; it does
not claim full OS POSIX certification.

## Build Silt

Neva and Silt are expected to be sibling checkouts:

```text
CLionProjects/
  neva-microkernel/
  silt-os/
```

Configure and compile with the pinned Arm GNU toolchain already used by Neva:

```sh
python3 tools/setup_meson.py build
meson compile -C build
```

The root filesystem is written to `build/silt-rootfs.img`. Boot it through the
automated four-vCPU acceptance runner with GDB (AArch64 and Python support)
available on PATH. The wait/trap gate uses it to observe blocked waits before
sending terminal signals. The same gate runs 114 shared job, wait, pipeline and
[resource-recovery checks](docs/architecture/d4-resource-recovery.md). The Linux
resource reference injects fork failures; Silt exercises its real session quota:

```sh
meson compile -C build rootfs-qemu-test
```

For an interactive Silt session, use the launcher. It configures and compiles
both sibling projects, boots clean writable copies of every disk image, and
leaves the build artifacts untouched:

```sh
python3 tools/run_silt.py
```

Useful variants include `--smp 1`, `--gui`, `--debug`, and `--dry-run`. Once
both projects are built, `--skip-build` starts immediately. The equivalent
Meson shortcut is:

```sh
meson compile -C build run
```

`tools/setup_meson.py` downloads the pinned dash and GNU coreutils release archives, verifies
their SHA-256 digests, generates dash's derived sources with the host compiler,
and configures the freestanding ARM64 build. Network access is only needed
when the pinned tarball is absent from `subprojects/packagecache/`.

The [coreutils port](ports/coreutils/README.md) documents the supported command profiles,
the Linux reference build and the QEMU gate. Use `/bin/echo` to select GNU echo
explicitly; an unqualified `echo` remains Dash's builtin. The
[coreutils plan](docs/plans/coreutils-port.md) and
[OpenSSH roadmap](docs/plans/openssh-roadmap.md) track the next filesystem,
networking, crypto, and SSH milestones.

## Project layout

```text
docs/          Architecture contracts and executable port plans
apps/          Capability-native bootstrap utilities
include/       Public Silt userspace headers
libc/          Silt libc and POSIX personality implementation
ports/         Third-party port configuration and patches
services/      Supervised EL0 operating-system services
shells/        Native and ported shells
rootfs/        Root filesystem manifest and static staged files
system/        System policy and future service manifests
tests/         Host, ABI, and QEMU integration tests
tools/         Reproducible setup and source-preparation helpers
vendor/        Ignored, reproducibly prepared third-party source trees
```

## Upstream source policy

Prepared source trees in `vendor/` are ignored build artifacts and are never
the source of record. Silt-specific changes belong in `ports/<project>/` as
configuration, adapters, or narrowly scoped patches that are reapplied to a
verified upstream archive. Every imported release must record its version,
upstream commit, source URL, checksum, and license.

The rootfs includes native `mkdir`, `rm`, `rmdir`, `touch`, `ls`, `cp`, `sync`, and
an ANSI vi-like editor. See [file utilities and writable-tree limits](docs/architecture/fileutils.md)
and the [QEMU/Orange Pi acceptance evidence](docs/architecture/fileutils-evidence.json).
