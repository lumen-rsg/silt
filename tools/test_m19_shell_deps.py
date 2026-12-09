#!/usr/bin/env python3
"""Verify M19: GNOME Shell 48 Pre-Deps (GCR4, Polkit, PulseAudio client + GI typelibs) on SMP4 QEMU."""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession
from test_m11ab_ports import build_disk_image, start_http_server


SHELL_DEPS_JS = [
    'import Gck from "gi://Gck?version=2";',
    'import Gcr from "gi://Gcr?version=4";',
    'import Polkit from "gi://Polkit?version=1.0";',
    'import PolkitAgent from "gi://PolkitAgent?version=1.0";',
    'const chain = Gcr.CertificateChain.new();',
    'if (chain.get_length() !== 0) throw new Error("gcr-chain");',
    'const exch = Gcr.SecretExchange.new(null);',
    'const beg = exch.begin();',
    'if (!beg || exch.get_protocol() !== "sx-aes-1")',
    '  throw new Error("gcr-exch");',
    'const proc = Polkit.UnixProcess.new_for_owner(1, 0, 0);',
    'if (proc.get_pid() !== 1 || proc.get_uid() !== 0)',
    '  throw new Error("polkit-proc");',
    'if (!Gck.Attributes || !Polkit.Authority || !PolkitAgent.Session)',
    '  throw new Error("m19-types");',
    'print("M19_GI_GCR_POLKIT: OK");',
]


def _write_js(q: DiskQemuSession, path: str, lines: list[str], tag: str) -> None:
    run_cmd(q, f"rm -f {path}", f"{tag}_RM", timeout=30)
    for idx, line in enumerate(lines):
        cmd_str = f"printf '%s\\n' '{line}' >> {path}"
        assert len(cmd_str) < 115, f"line too long ({len(cmd_str)}): {cmd_str}"
        run_cmd(q, cmd_str, f"{tag}_W{idx}", timeout=30)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    ap.add_argument("--smp", type=int, default=4)
    args = ap.parse_args()

    ports_repo = args.silt_build / "ports-repo"
    key_path = args.silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    mkpkg = args.silt_source / "tools" / "mkpkg.py"

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m19.img"
            build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=256)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m19.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M19_REPO", timeout=45)
                run_cmd(q, "/bin/pkg update", "M19_UPD", timeout=180)
                inst_out = run_cmd(q, "/bin/pkg install -y gjs gcr4 polkit pulseaudio", "M19_INST", timeout=2400)
                assert "committed" in inst_out, inst_out
                run_cmd(q, "/bin/pkg clean", "M19_CLN", timeout=120)

                # Test 1: GJS Gck-2, Gcr-4, Polkit-1.0, PolkitAgent-1.0 typelibs
                _write_js(q, "/tmp/m19_shell_deps.mjs", SHELL_DEPS_JS, "M19_JS")
                out1 = run_cmd(q, "/bin/gjs -m /tmp/m19_shell_deps.mjs", "M19_GJS", timeout=180)
                assert "M19_GI_GCR_POLKIT: OK" in out1, out1

                # Test 2: PulseAudio client runtime (libpulse, libpulsecommon via RUNPATH, libsndfile, libdbus)
                pa_out = run_cmd(q, "/bin/pactl --version", "M19_PA", timeout=60)
                assert "pactl 17.0" in pa_out and "libpulse 17.0" in pa_out, pa_out
                gl_out = run_cmd(q, "ls /lib/libpulse-mainloop-glib.so.0", "M19_PAG", timeout=30)
                assert "/lib/libpulse-mainloop-glib.so.0" in gl_out, gl_out

                # Test 3: Verify all 7 installed M19 packages
                for idx, p in enumerate((
                    "libgpg-error", "libgcrypt", "p11-kit", "gcr4",
                    "polkit", "libsndfile", "pulseaudio",
                )):
                    vout = run_cmd(q, f"/bin/pkg verify {p}", f"M19_V{idx}", timeout=180)
                    assert f"OK {p}-" in vout, vout
            except Exception:
                log_p = td_path / "m19.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m19.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    print("[m19] GNOME Shell 48 Pre-Deps (GCR4, Polkit, PulseAudio client + GI typelibs) PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
