#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess


def ensure_tsc(silt_build: Path) -> Path:
    host_tsc = shutil.which("tsc")
    if host_tsc:
        return Path(host_tsc)
    ts_dir = silt_build / "host-tools" / "ts"
    tsc_bin = ts_dir / "node_modules" / ".bin" / "tsc"
    if not tsc_bin.is_file():
        ts_dir.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            ["npm", "install", "--no-save", "--prefix", str(ts_dir), "typescript@^5.7.3"],
            check=True,
        )
    if not tsc_bin.is_file():
        raise FileNotFoundError(f"tsc not installed at {tsc_bin}")
    return tsc_bin


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    silt_build = Path(os.environ["SILT_BUILD"])

    tsc_bin = ensure_tsc(silt_build)
    tsc_out = bld_dir / "tsc-out"
    if tsc_out.exists():
        shutil.rmtree(tsc_out)
    tsc_out.mkdir(parents=True, exist_ok=True)

    subprocess.run(
        [str(tsc_bin), "--project", str(src_dir / "tsconfig.json"), "--outDir", str(tsc_out)],
        cwd=src_dir,
        check=True,
    )

    js_root = tsc_out / "src" if (tsc_out / "src" / "app").is_dir() else tsc_out
    if not (js_root / "app" / "main.js").is_file():
        raise FileNotFoundError(f"Expected compiled JS under {js_root}/app/main.js")

    app_id = "org.gnome.Weather"
    pkgdatadir = stg_dir / "usr" / "share" / app_id
    pkgdatadir.mkdir(parents=True, exist_ok=True)

    glib_compile_resources = "/usr/bin/glib-compile-resources"

    # Compile source gresources
    gen_xml_dir = bld_dir / "gresource-xml"
    gen_xml_dir.mkdir(parents=True, exist_ok=True)

    for tmpl_name, out_name in [
        ("org.gnome.Weather.src.gresource.xml.in", "org.gnome.Weather.src.gresource"),
        ("org.gnome.Weather.BackgroundService.src.gresource.xml.in", "org.gnome.Weather.BackgroundService.src.gresource"),
    ]:
        xml_text = (src_dir / "src" / tmpl_name).read_text(encoding="utf-8")
        xml_path = gen_xml_dir / tmpl_name[:-3]
        xml_path.write_text(xml_text.replace("@PROFILE@", ""), encoding="utf-8")
        subprocess.run(
            [
                glib_compile_resources,
                "--sourcedir",
                str(js_root),
                "--sourcedir",
                str(src_dir / "src"),
                "--target",
                str(pkgdatadir / out_name),
                str(xml_path),
            ],
            check=True,
        )

    # Compile data gresources
    for xml_name, out_name in [
        ("org.gnome.Weather.data.gresource.xml", "org.gnome.Weather.data.gresource"),
        ("org.gnome.Weather.BackgroundService.data.gresource.xml", "org.gnome.Weather.BackgroundService.data.gresource"),
    ]:
        subprocess.run(
            [
                glib_compile_resources,
                "--sourcedir",
                str(src_dir / "data"),
                "--target",
                str(pkgdatadir / out_name),
                str(src_dir / "data" / xml_name),
            ],
            check=True,
        )

    # Install launch scripts (copy /bin/gnome-weather directly so packaging never follows a host symlink)
    main_script = (
        (src_dir / "src" / "org.gnome.Weather.in")
        .read_text(encoding="utf-8")
        .replace("@GJS@", "/bin/gjs-console")
        .replace("@APP_ID@", app_id)
        .replace("@VERSION@", "50.0")
        .replace("@prefix@", "/usr")
        .replace("@libdir@", "/lib")
    )
    app_exec = pkgdatadir / app_id
    app_exec.write_text(main_script, encoding="utf-8")
    app_exec.chmod(0o755)

    bin_dir = stg_dir / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    bin_exec = bin_dir / "gnome-weather"
    bin_exec.write_text(main_script, encoding="utf-8")
    bin_exec.chmod(0o755)

    bg_script = (
        (src_dir / "src" / "org.gnome.Weather.BackgroundService.in")
        .read_text(encoding="utf-8")
        .replace("@GJS@", "/bin/gjs-console")
        .replace("@APP_ID@", app_id)
        .replace("@VERSION@", "50.0")
        .replace("@prefix@", "/usr")
        .replace("@libdir@", "/lib")
    )
    bg_exec = pkgdatadir / f"{app_id}.BackgroundService"
    bg_exec.write_text(bg_script, encoding="utf-8")
    bg_exec.chmod(0o755)
    bg_bin = bin_dir / "gnome-weather-background"
    bg_bin.write_text(bg_script, encoding="utf-8")
    bg_bin.chmod(0o755)

    # Desktop, D-Bus services, GSchema, Search Provider
    data_dir = src_dir / "data"

    apps_dir = stg_dir / "usr" / "share" / "applications"
    apps_dir.mkdir(parents=True, exist_ok=True)
    desktop = (
        (data_dir / f"{app_id}.desktop.in.in")
        .read_text(encoding="utf-8")
        .replace("@APP_ID@", app_id)
        .replace("Exec=gapplication launch org.gnome.Weather", "Exec=/bin/gnome-weather")
    )
    (apps_dir / f"{app_id}.desktop").write_text(desktop, encoding="utf-8")

    dbus_dir = stg_dir / "usr" / "share" / "dbus-1" / "services"
    dbus_dir.mkdir(parents=True, exist_ok=True)
    for svc in (f"{app_id}.service.in", f"{app_id}.BackgroundService.service.in"):
        txt = (
            (data_dir / svc)
            .read_text(encoding="utf-8")
            .replace("@DATA_DIR@/@APP_ID@.BackgroundService", "/bin/gnome-weather-background")
            .replace("@DATA_DIR@/@APP_ID@", "/bin/gnome-weather")
            .replace("@APP_ID@", app_id)
            .replace("@DATA_DIR@", f"/usr/share/{app_id}")
            .replace("@PROFILE@", "")
        )
        (dbus_dir / svc[:-3]).write_text(txt, encoding="utf-8")

    schema_dir = stg_dir / "usr" / "share" / "glib-2.0" / "schemas"
    schema_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(data_dir / f"{app_id}.gschema.xml", schema_dir / f"{app_id}.gschema.xml")

    sp_dir = stg_dir / "usr" / "share" / "gnome-shell" / "search-providers"
    sp_dir.mkdir(parents=True, exist_ok=True)
    sp = (
        (data_dir / f"{app_id}.search-provider.ini.in")
        .read_text(encoding="utf-8")
        .replace("@APP_ID@", app_id)
    )
    (sp_dir / f"{app_id}.search-provider.ini").write_text(sp, encoding="utf-8")

    # Icons (excluding Devel)
    icons_src = data_dir / "icons" / "hicolor"
    icons_dst = stg_dir / "usr" / "share" / "icons" / "hicolor"
    for p in icons_src.rglob("*.svg"):
        if "Devel" in p.name:
            continue
        rel = p.relative_to(icons_src)
        out_p = icons_dst / rel
        out_p.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(p, out_p)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
