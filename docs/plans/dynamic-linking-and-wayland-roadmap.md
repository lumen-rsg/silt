# Dynamic Linking & Wayland on Silt — Milestone Roadmap (M6–M8)

> Queued after the Neva & Silt codebase modularization refactor.

---

## M6: Dynamic Linking & Shared Libraries (First Feature Milestone After Refactor)

### Objective
Eliminate static binary duplication across `silt-rootfs.img` (where OpenSSH alone consumes 6.4 MB across 5 binaries due to duplicated `libcrypto.a`/`libssh.a`/`libz.a`/`libc.a`) and enable shared physical code pages over Neva's demand-paged `PagerFile` VMOs.

### M6a — Neva Kernel & VM Foundations (No EL1 Path Lookups)
- **`ET_DYN` / load-bias support** in `elf_load_vmo()`: load PIE and dynamic-linker `ET_DYN` images at a non-zero load bias while preserving W^X and rollback invariants.
- **VMA capacity**: raise `VM_MAX_AREAS_PER_PROCESS` (`64 -> 256`) and `VM_GLOBAL_AREA_NODES` (`1024 -> 4096`) in `ports/neva_abi.h`.
- **Private writable file mappings & RELRO**: support `SYS_MMAP` + `SYS_MPROTECT` for demand-paged `RX`/`R` segments from `PagerFile` VMOs, private `RW` `.data`/`.got`/`.bss` segments, and `PT_GNU_RELRO` protection downgrade (`RW -> R`).
- **Capability manifests**: grant read + `HANDLE_RIGHT_EXECUTE_MAP` on `/lib` to dynamically linked units (`shell.service`, `sshd.service`); keep `initd` and early core EL0 daemons static.

### M6b — Silt Dynamic Linker (`/lib/ld-silt.so.1`) & Exec Handoff
- **Userspace `PT_INTERP` handoff**: `execve()` (and dynamic-unit launchers) inspects `PT_INTERP` in userspace, opens `/lib/ld-silt.so.1` via its `NamespaceView`, and passes the main executable's `PagerFile` VMO handle + ELF auxv (`AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_ENTRY`, `AT_BASE`, `AT_PAGESZ`, `AT_RANDOM`) in `USER_EXEC_INFO_BASE` to `SYS_EXEC_IMAGE`. Static `ET_EXEC` binaries continue working unchanged.
- **Standalone AArch64 dynamic linker (`/lib/ld-silt.so.1`)**:
  - Compiled `-fPIC -shared -Wl,-Bsymbolic`, self-relocating `R_AARCH64_RELATIVE` at startup.
  - Recursive `DT_NEEDED` loading from `/lib` (`DT_RUNPATH` / `LD_LIBRARY_PATH` when unprivileged).
  - Eager binding (`-Wl,-z,relro,-z,now`) supporting `R_AARCH64_RELATIVE`, `R_AARCH64_GLOB_DAT`, `R_AARCH64_JUMP_SLOT`, `R_AARCH64_ABS64`, `R_AARCH64_COPY`, and `DT_GNU_HASH`/`DT_HASH`.
  - `PT_GNU_RELRO` protection, `DT_INIT_ARRAY`/`DT_FINI_ARRAY`, and `dlopen`/`dlsym`/`dlclose`/`dlerror`.
- **Verification**: host + QEMU tests covering hello-world, multi-`.so` DAG, symbol interposition, RELRO fault enforcement, `fork()`+`execve()`, `dlopen`/`dlsym`, SMP4/SMP8.

### M6c — Convert Core Silt Libraries & Apps to Shared Objects
- Build `/lib/libc.so.1`, `/lib/libz.so.1`, `/lib/libcrypto.so.1`, and `/lib/libssh.so.1`.
- Relink OpenSSH (`ssh`, `sshd`, `sshd-session`, `sshd-auth`, `ssh-keygen`), `coreutils`, `dash`, and Silt utilities dynamically.
- **Exit gate**: rootfs footprint reduction verified + full regression pass (`test_m5c_service.py` SMP4/SMP8, `test_m5c.py`, `test_m5b.py`, `test_m5a.py`, `session-linux-pty-reference`, Neva host tests).

---

## M7: Wayland on Silt (`wl_shm` + `xdg-shell`, After M6)

### M7a — POSIX IPC, Shared Memory & Event Multiplexing
- **Named `AF_UNIX` stream sockets + `SCM_RIGHTS`**: `bind`/`listen`/`accept`/`connect` and FD/capability passing via `sendmsg`/`recvmsg` backed by Neva handle transfer. *(Also unlocks `tmux` and SSH agent forwarding/`ControlMaster`.)*
- **Shared-memory FDs**: `SYS_MMAP(VM_MAP_SHARED)` on anonymous `VmObject`s (`SYS_VMO_CREATE_ANONYMOUS`) + `memfd_create`/`shm_open`/`ftruncate`/`mmap`/`munmap` in Silt libc.
- **Event shims**: minimal `epoll`/`eventfd`/`timerfd` layer over Neva `Event` + `poll`.

### M7b — Wayland Core Libraries
- Cross-compile `libffi.so`, `libwayland-client.so`, `libwayland-server.so` (with host `wayland-scanner`), and `libxkbcommon.so`.

### M7c — Native Silt Wayland Compositor (`waylandd`)
- Capability-isolated EL0 compositor on Neva's Virtio-GPU framebuffer and input devices implementing `wl_compositor`, `wl_shm`, `wl_seat`, `wl_output`, `wl_data_device`, and `xdg-shell` (software-rendered `wl_shm`, no DRM/EGL/Mesa).
- End-to-end verification with standalone `wl_shm` clients (`weston-simple-shm` client and a Wayland terminal).

---

## M8: Weston & Advanced Graphics (Deferred)
- Postponed until M7 proves Wayland end-to-end on Silt: evaluate porting Weston (and later GPU/DRM/Mesa if hardware-accelerated 3D is pursued).
