#!/usr/bin/env python3
"""Verify M18: GNOME 51 typelibs + GJS GTK4/Adwaita + GJS Headless Mutter 51.2 on SMP4 QEMU."""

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


GTK_TEST_JS = [
    'import Pango from "gi://Pango";',
    'import PangoCairo from "gi://PangoCairo";',
    'import HarfBuzz from "gi://HarfBuzz";',
    'import GdkPixbuf from "gi://GdkPixbuf";',
    'import Graphene from "gi://Graphene";',
    'import GDesktopEnums from "gi://GDesktopEnums";',
    'import Atk from "gi://Atk";',
    'import Atspi from "gi://Atspi";',
    'import GnomeDesktop from "gi://GnomeDesktop";',
    'import Gdk from "gi://Gdk?version=4.0";',
    'import Gsk from "gi://Gsk?version=4.0";',
    'import Gtk from "gi://Gtk?version=4.0";',
    'import Adw from "gi://Adw?version=1";',
    'const fd = Pango.FontDescription.from_string("Cantarell 11");',
    'if (fd.get_family() !== "Cantarell") throw new Error("pango");',
    'const pb = GdkPixbuf.Pixbuf.new(',
    '  GdkPixbuf.Colorspace.RGB, true, 8, 16, 16',
    ');',
    'if (pb.get_width() !== 16 || pb.get_height() !== 16)',
    '  throw new Error("pixbuf");',
    'const r = new Graphene.Rect().init(1, 2, 30, 40);',
    'if (r.get_area() !== 1200) throw new Error("graphene");',
    'if (GDesktopEnums.ColorScheme.PREFER_DARK !== 1)',
    '  throw new Error("gdesktopenums");',
    'const sl = Gtk.StringList.new(["silt", "gnome48"]);',
    'if (sl.get_n_items() !== 2) throw new Error("gtk4");',
    'if (Adw.MAJOR_VERSION !== 1 || Adw.MINOR_VERSION !== 10)',
    '  throw new Error("adw");',
    'void [PangoCairo, HarfBuzz, Atk, Atspi, GnomeDesktop, Gdk, Gsk];',
    'print("M18_GJS_GTK4_ADW: OK");',
]

MUTTER_TEST_JS = [
    'import System from "system";',
    'import GLib from "gi://GLib";',
    'import GIRepository from "gi://GIRepository?version=3.0";',
    'const R = GIRepository.Repository.dup_default();',
    'R.prepend_search_path("/lib/mutter-51");',
    'const { default: Mtk } = await import("gi://Mtk?version=51");',
    'const { default: Cogl } = await import("gi://Cogl?version=51");',
    'const { default: Clutter } = await import("gi://Clutter?version=51");',
    'const { default: Meta } = await import("gi://Meta?version=51");',
    'void [Cogl, Clutter];',
    'const rect = new Mtk.Rectangle({x: 0, y: 0, width: 640, height: 480});',
    'if (rect.width !== 640) throw new Error("mtk");',
    'const ctx = Meta.create_context("m18-gjs-mutter");',
    'ctx.configure([',
    '  "gjs", "--wayland", "--headless", "--virtual-monitor", "320x240"',
    ']);',
    'ctx.set_plugin_name("libdefault");',
    'System.gc();',
    'ctx.setup();',
    'ctx.start();',
    '(() => {',
    '  if (!ctx.get_backend()) throw new Error("backend");',
    '  if (!ctx.get_wayland_compositor()) throw new Error("wayland");',
    '})();',
    'GLib.timeout_add(GLib.PRIORITY_DEFAULT, 250, () => {',
    '  ctx.terminate();',
    '  return GLib.SOURCE_REMOVE;',
    '});',
    'ctx.run_main_loop();',
    'System.gc();',
    'ctx.run_dispose();',
    'print("M18_GJS_MUTTER_HEADLESS: OK");',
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
    ap.add_argument("--save-disk", type=Path, default=None)
    ap.add_argument("--reuse-disk", type=Path, default=None)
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
            disk_img = td_path / "silt-m18.img"
            if args.reuse_disk:
                shutil.copy2(args.reuse_disk, disk_img)
            else:
                build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=256)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m18.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if args.reuse_disk:
                    run_cmd(q, "/bin/pkg repo remove main || true", "M18_RMR", timeout=60)
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M18_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M18_UPD", timeout=180)
                    uout = run_cmd(q, "/bin/pkg upgrade -y", "M18_UPG", timeout=2400)
                    assert "committed" in uout or "Nothing to do" in uout or "up to date" in uout, uout
                else:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M18_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M18_UPD", timeout=180)
                    for pkg_batch, tag in (
                        ("gjs", "M18_I1"),
                        ("gtk4 libadwaita", "M18_I2"),
                        ("mutter", "M18_I3"),
                    ):
                        inst_out = run_cmd(q, f"/bin/pkg install -y {pkg_batch}", tag, timeout=2400)
                        assert "committed" in inst_out, inst_out
                        run_cmd(q, "/bin/pkg clean", f"{tag}_CLN", timeout=120)

                if args.save_disk:
                    run_cmd(q, "/bin/sync", "M18_SYNC", timeout=30)
                    shutil.copy2(disk_img, args.save_disk)

                # Test 1: GJS GTK4 + Libadwaita + GNOME Stack Typelibs
                _write_js(q, "/tmp/m18_gtk.mjs", GTK_TEST_JS, "M18_G")
                out1 = run_cmd(q, "/bin/gjs -m /tmp/m18_gtk.mjs", "M18_GTK", timeout=180)
                assert "M18_GJS_GTK4_ADW: OK" in out1, out1

                # Test 2: GJS Headless Mutter 51.2
                _write_js(q, "/tmp/m18_mutter.mjs", MUTTER_TEST_JS, "M18_M")
                run_cmd(q, "/bin/glib-compile-schemas /usr/share/glib-2.0/schemas --targetdir=/var/lib/shell", "M18_SCH", timeout=60)
                run_cmd(q, "mkdir -p /var/lib/shell/m18r && chmod 700 /var/lib/shell/m18r", "M18_E0", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_RUNTIME_DIR=/var/lib/shell/m18r", "M18_E1", timeout=30)
                run_cmd(q, "export XDG_DATA_DIRS=/usr/share GSETTINGS_SCHEMA_DIR=/var/lib/shell", "M18_E1B", timeout=30)
                run_cmd(q, "export GSETTINGS_BACKEND=memory LIBGL_ALWAYS_SOFTWARE=1 GTK_A11Y=none", "M18_E2", timeout=30)
                run_cmd(q, "export MUTTER_DEBUG_DUMMY_MODE_SPECS=320x240 MESA_SHADER_CACHE_DISABLE=true", "M18_E4", timeout=30)
                out2 = run_cmd(
                    q,
                    "dbus-run-session -- /bin/gjs -m /tmp/m18_mutter.mjs",
                    "M18_MUTTER",
                    timeout=240,
                )
                assert "M18_GJS_MUTTER_HEADLESS: OK" in out2, out2

                # Test 3: Verify installed packages
                for idx, p in enumerate((
                    "mutter", "gtk4", "libadwaita", "gjs", "pango",
                    "gdk-pixbuf", "graphene", "gnome-desktop", "at-spi2-core",
                    "gsettings-desktop-schemas", "harfbuzz",
                )):
                    vout = run_cmd(q, f"/bin/pkg verify {p}", f"M18_V{idx}", timeout=180)
                    assert f"OK {p}-" in vout, vout
            except Exception:
                log_p = td_path / "m18.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m18.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    print("[m18] GNOME 51 Introspection Typelibs + GJS GTK4/Adwaita + GJS Headless Mutter 51.2 PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
