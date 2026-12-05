# musl 1.2.5 & Weston on Silt — Milestone Roadmap (M8–M9)

> Queued after Slice M7c (`waylandd`, `wl-simple-shm`, `wl-term`, and Virtio-GPU/Input EL0 drivers).

---

## M8: Adapting musl 1.2.5 as Silt's C Library

### Objective
Replace Silt's custom `libc.so.1` with upstream **musl 1.2.5** (`aarch64`) backed by a clean, capability-scoped `__silt_syscall` dispatch layer over Neva's EL0 services (`fsd`, `ttyd`, `netd`, `devd`, `authd`, `sysd`, `VMObject`, `ByteStream`, `Event`), while keeping `silt-no-app-asm` and `silt-no-hw-in-silt` green.

### M8a — Per-Thread TLS (`tpidr_el0`) & `ld-silt.so.1` Foundations
- **Neva kernel (`neva-microkernel`)**:
  - Hexagonal `ports/tls_context.h` + `adapters/arch/arm64/tls_context.c` (`mrs`/`msr tpidr_el0`).
  - `uint64_t tls_base` in `NevaThread`, saved/restored in `scheduler_switch()`, inherited on `fork()`, and reset to `0` on `exec()`.
- **Silt dynamic linker (`/lib/ld-silt.so.1`)**:
  - AArch64 Variant I `PT_TLS` parsing, initial static TLS block allocation (1024-byte musl headroom below `TP`, 16-byte TCB gap above `TP`, 16 KiB surplus for `dlopen()`), and `tpidr_el0` setup.
  - TLS relocations: `R_AARCH64_TLS_TPREL`, `R_AARCH64_TLS_DTPMOD`, `R_AARCH64_TLS_DTPREL`, and `R_AARCH64_TLSDESC` (`__ldso_tlsdesc_static`).
  - Exported `__tls_get_addr()` and `_dl_tls_info()`.
  - `dladdr()`, `RTLD_NOLOAD`, and transitive `RTLD_LOCAL` dependency resolution.
- **Verification**: `ldso-core` host tests + `check-dynlink` SMP4 QEMU tests (main/shared/dlopen `__thread`, `fork()` SMP TLS isolation, `RTLD_LOCAL`, `RTLD_NOLOAD`, `dladdr`).

### M8b — Upstream musl 1.2.5 Ingestion & `__silt_syscall` Dispatcher (Side-by-Side)
- Pin and verify `vendor/musl-1.2.5` (`ports/musl/upstream.lock` + `tools/prepare_musl.py`).
- Route musl's `syscall_arch.h` through `__silt_syscall(long n, ...)` implementing Linux AArch64 syscall numbers over Silt's capability-scoped FD table, `mmap`/`munmap`/`mprotect`, `fork`/`execve`/`wait4`, `socket`/`recvmsg`/`sendmsg`, `epoll`/`eventfd`/`timerfd`/`signalfd`, `clock_gettime`/`nanosleep`, and `set_tid_address`/`futex`.
- Verify standalone musl-linked test binaries in SMP4 QEMU alongside existing Silt apps.

### M8c — Full Silt OS Cutover to musl `libc.so.1`
- Switch `silt-os` apps, `dash`, `coreutils`, `libressl`, `openssh`, `zlib`, `libffi`, `wayland`, `libxkbcommon`, `waylandd`, and `wl-term` to musl headers (`-nostdinc`) and musl `libc.so.1`.
- Retire redundant hand-rolled Silt libc implementations and pass the full host + SMP4/SMP8 QEMU regression suite.

---

## M9: 2D Graphics Stack & Upstream Weston

### M9a — 2D Graphics Libraries
- Cross-compile `wayland-protocols` (full XML set), `libwayland-cursor.so.0`, `pixman` (`libpixman-1.so.0`), `libpng` (`libpng16.so.16`), and `cairo` (`libcairo.so.2`) against musl `libc.so.1`.

### M9b — Upstream Weston with Native Neva Capability Backend
- Cross-compile upstream **Weston** (`libweston` + `weston` + `desktop-shell` + sample clients) with `pixman-renderer` (software rendering; no DRM/EGL/Mesa).
- Implement `neva-backend.so` talking to `devmgr.disp0` (Virtio-GPU framebuffer VMO + flush) and `devmgr.input0..3` (Virtio-Input events), preserving `silt-no-hw-in-silt` and `silt-no-app-asm`.
- End-to-end SMP4 QEMU verification with Weston rendering to Virtio-GPU and accepting Virtio-Input.
