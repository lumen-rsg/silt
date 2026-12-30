#!/usr/bin/env python3
"""Verify M10i hardened filesystem confinement (/etc RO), pkgd SO_PEERCRED boundary, and writable-tree hygiene."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys
import tempfile

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd, run_cmd_nonzero
from test_m10a_nevfs_rw import DiskQemuSession, build_48mib_disk


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    ap.add_argument("--smp", type=int, default=4)
    args = ap.parse_args()

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        disk_img = td_path / "silt-m10i.img"
        build_48mib_disk(args.silt_source, args.neva_source, args.silt_build, disk_img)

        q = DiskQemuSession(args.neva_source / "tools", args.kernel, disk_img, args.smp,
                            pick_free_port(), td_path / "m10i.log")
        q.start()
        try:
            if not q.read_until(SESSION_PROMPT, timeout=90):
                raise TimeoutError("boot did not reach shell prompt")

            # 1. Hardened /etc confinement (SC-SEC-06): unprivileged shell cannot
            #    modify /etc/conf.d/demo.conf or /etc/passwd, nor read secrets.
            run_cmd_nonzero(q, "echo 'mode=user_edited' > /etc/conf.d/demo.conf", "M10I_ETC_RO", timeout=15)
            run_cmd_nonzero(q, "echo 'rogue:x:0:0::/:/bin/sh' >> /etc/passwd", "M10I_PASSWD_RO", timeout=15)
            run_cmd_nonzero(q, "cat /etc/shadow", "M10I_SHADOW_DENY", timeout=15)
            run_cmd_nonzero(q, "cat /etc/ssh/sshd_config", "M10I_SSH_DENY", timeout=15)
            print("[m10i] 1/4 /etc read-only & secret confinement: PASS")

            # 2. Hardened pkgd confinement (SN-PKG-01): /var/lib/pkg is 0700 root:root
            #    and pkgd.sock is 0600 root:root + SO_PEERCRED uid==0, so unprivileged
            #    uid=1000 shell is denied access to /var/lib/pkg and all pkgd commands.
            run_cmd_nonzero(q, "test -r /var/lib/pkg", "M10I_PKG_DIR_DENY", timeout=15)
            out_clean = run_cmd_nonzero(q, "/bin/pkg clean 2>&1", "M10I_PKG_CLEAN_DENY", timeout=20)
            assert "permission denied" in out_clean.lower() or "root required" in out_clean.lower(), out_clean
            out_repo = run_cmd_nonzero(
                q, "/bin/pkg repo add main http://10.0.2.2:8080/v1 2>&1",
                "M10I_PKG_REPO_DENY", timeout=20,
            )
            assert "permission denied" in out_repo.lower() or "root required" in out_repo.lower(), out_repo
            out_list = run_cmd_nonzero(q, "/bin/pkg list 2>&1", "M10I_PKG_LIST_DENY", timeout=20)
            assert "permission denied" in out_list.lower() or "root required" in out_list.lower(), out_list
            print("[m10i] 2/4 pkgd 0700/0600 + SO_PEERCRED unprivileged denial: PASS")

            # 3. Writable-tree hygiene on legitimately writable user storage (/var/lib/shell):
            #    create, edit, atomic rename (.pkgnew/.pkgsave pattern), sync, and clean up.
            #    Keep each command <80 bytes to fit cleanly in the PL011 UART RX FIFO.
            run_cmd(q, "mkdir -p /var/lib/shell/hygiene_test", "M10I_MKDIR", timeout=15)
            run_cmd(q, "cd /var/lib/shell/hygiene_test", "M10I_CD", timeout=15)
            run_cmd(q, "printf 'mode=v1\\n' > demo.conf", "M10I_WRITE_V1", timeout=15)
            run_cmd(q, "printf 'mode=user_edited\\n' > demo.conf", "M10I_EDIT_USER", timeout=15)
            run_cmd(q, "printf 'mode=v2\\n' > demo.tmp && mv demo.tmp demo.pkgnew", "M10I_PKGNEW", timeout=15)
            out_live = run_cmd(q, "cat demo.conf", "M10I_CAT_LIVE", timeout=15)
            assert "mode=user_edited" in out_live, out_live
            out_new = run_cmd(q, "cat demo.pkgnew", "M10I_CAT_NEW", timeout=15)
            assert "mode=v2" in out_new, out_new
            run_cmd(q, "mv demo.conf demo.pkgsave", "M10I_PKGSAVE", timeout=15)
            out_save = run_cmd(q, "cat demo.pkgsave", "M10I_CAT_SAVE", timeout=15)
            assert "mode=user_edited" in out_save, out_save
            run_cmd(q, "cd /var/lib/shell && sync", "M10I_SYNC", timeout=20)
            run_cmd(q, "rm -rf hygiene_test && test ! -e hygiene_test", "M10I_CLEANUP_VAR", timeout=20)
            print("[m10i] 3/4 /var/lib/shell writable-tree hygiene & atomic rename: PASS")

            # 4. Private /tmp flat-file hygiene & per-UID XDG_RUNTIME_DIR (GAP-06).
            run_cmd(q, "printf 'tmp_ok\\n' > /tmp/m10i_probe", "M10I_TMP_WR", timeout=15)
            out_tmp = run_cmd(q, "cat /tmp/m10i_probe", "M10I_TMP_RD", timeout=15)
            assert "tmp_ok" in out_tmp, out_tmp
            run_cmd(q, "rm -f /tmp/m10i_probe && test ! -e /tmp/m10i_probe", "M10I_TMP_RM", timeout=15)
            out_xdg = run_cmd(q, "echo XDG=$XDG_RUNTIME_DIR && test -d \"$XDG_RUNTIME_DIR\"", "M10I_XDG", timeout=15)
            assert "XDG=/var/lib/shell/.run-1000" in out_xdg, out_xdg
            print("[m10i] 4/4 PrivateTmp & per-UID XDG_RUNTIME_DIR: PASS")

            print("[m10i] All Hardened Confinement & Writable-Tree Hygiene checks PASSED")
        except Exception:
            log_p = td_path / "m10i.log"
            if log_p.exists():
                lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                print("=== m10i.log (last 80 lines) ===", file=sys.stderr)
                print("\n".join(lines[-80:]), file=sys.stderr)
            raise
        finally:
            q.kill()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
