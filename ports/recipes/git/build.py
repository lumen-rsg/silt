#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


GITCONFIG_CONTENT = """[init]
\tdefaultBranch = main
[core]
\tpager = cat
\tsymlinks = false
[http]
\tsslCAInfo = /etc/ssl/certs/ca-certificates.crt
"""

EXEC_SHIM_C = r'''#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

int main(int argc, char **argv) {
    const char **out = (const char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!out) return 1;
    out[0] = (argc > 0 && argv[0]) ? base_name(argv[0]) : SHIM_DEFAULT;
    for (int i = 1; i < argc; i++) out[i] = argv[i];
    out[argc] = NULL;
    execv(SHIM_TARGET, (char *const *)out);
    perror("execv " SHIM_TARGET);
    return 127;
}
'''


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    stg_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["PKG_CONFIG"] = "true"
    config_mak = f"""CC = {sdk / 'bin' / 'silt-cc'}
AR = {sdk / 'bin' / 'silt-ar'}
STRIP = {sdk / 'bin' / 'silt-strip'}
uname_S = Linux
uname_M = aarch64
uname_R = 6.0.0
uname_V = Silt
HOST_CPU = aarch64
prefix = /usr
bindir = /bin
gitexecdir = /usr/libexec/git-core
template_dir = /usr/share/git-core/templates
sysconfdir = /etc/conf.d
ETC_GITCONFIG = /etc/conf.d/gitconfig
SHELL_PATH = /bin/sh
PERL_PATH = /usr/bin/perl
PYTHON_PATH = /usr/bin/python3
NO_TCLTK = YesPlease
NO_GETTEXT = YesPlease
NO_PYTHON = YesPlease
NO_PERL = YesPlease
NO_EXPAT = YesPlease
NO_ICONV = YesPlease
NO_RUST = YesPlease
NO_REGEX = NeedsStartEnd
NO_LIBPCRE2 = YesPlease
FSMONITOR_DAEMON_BACKEND =
FSMONITOR_OS_SETTINGS =
NO_MMAP =
DC_SHA1 = YesPlease
BLK_SHA256 = YesPlease
NO_INSTALL_HARDLINKS = YesPlease
FREAD_READS_DIRECTORIES = UnfortunatelyYes
HAVE_DEV_TTY = YesPlease
CURL_CONFIG = true
CURLDIR = {sdk}
ZLIB_PATH = {sdk}
CFLAGS = -O2 -I{sdk / 'usr' / 'include'}
LDFLAGS = -L{sdk / 'lib'}
CURL_LDFLAGS = -lcurl -lssl -lcrypto -lz
CURL_CFLAGS = -I{sdk / 'usr' / 'include'}
"""
    (src_dir / "config.mak").write_text(config_mak, encoding="utf-8")

    # Git builds cleanly in-tree; restrict targets to skip unused docs/man/gitk/git-gui.
    make_overrides = ["FSMONITOR_DAEMON_BACKEND=", "FSMONITOR_OS_SETTINGS="]
    subprocess.run(
        ["/usr/bin/make", f"-j{jobs}", *make_overrides, "all"],
        cwd=src_dir,
        env=env,
        check=True,
    )
    subprocess.run(
        ["/usr/bin/make", *make_overrides, "install", f"DESTDIR={stg_dir}"],
        cwd=src_dir,
        env=env,
        check=True,
    )

    git_bin = stg_dir / "bin" / "git"
    if not git_bin.is_file():
        raise FileNotFoundError(f"missing {git_bin}")
    git_hash = sha256_file(git_bin)

    remote_http = stg_dir / "usr" / "libexec" / "git-core" / "git-remote-http"
    remote_http_hash = sha256_file(remote_http) if remote_http.is_file() else None

    # Replace duplicate copies/symlinks of `git` / `git-remote-http` with tiny C execv shims (Silt has no symlink()).
    removed_git = 0
    removed_http = 0
    for search_dir in (stg_dir / "bin", stg_dir / "usr" / "libexec" / "git-core"):
        if not search_dir.is_dir():
            continue
        for entry in sorted(search_dir.iterdir()):
            if entry == git_bin or entry == remote_http:
                continue
            if entry.is_symlink():
                entry.unlink()
                continue
            if not entry.is_file():
                continue
            digest = sha256_file(entry)
            if digest == git_hash:
                entry.unlink()
                removed_git += 1
            elif remote_http_hash and digest == remote_http_hash:
                entry.unlink()
                removed_http += 1

    shim_c = src_dir / "silt_git_shim.c"
    shim_c.write_text(EXEC_SHIM_C, encoding="utf-8")
    git_shim = src_dir / "silt_git_exec_shim"
    http_shim = src_dir / "silt_http_exec_shim"
    cc_bin = str(sdk / "bin" / "silt-cc")
    subprocess.run(
        [
            cc_bin, "-Os", "-Wall", "-Wextra",
            '-DSHIM_TARGET="/bin/git"',
            '-DSHIM_DEFAULT="git"',
            str(shim_c), "-o", str(git_shim),
        ],
        env=env,
        check=True,
    )
    subprocess.run(
        [
            cc_bin, "-Os", "-Wall", "-Wextra",
            '-DSHIM_TARGET="/usr/libexec/git-core/git-remote-http"',
            '-DSHIM_DEFAULT="git-remote-http"',
            str(shim_c), "-o", str(http_shim),
        ],
        env=env,
        check=True,
    )

    for alias in ("git-receive-pack", "git-upload-pack", "git-upload-archive"):
        for target_dir in (stg_dir / "bin", stg_dir / "usr" / "libexec" / "git-core"):
            dst = target_dir / alias
            shutil.copy2(git_shim, dst)
            dst.chmod(0o755)
    for alias in ("git-remote-https", "git-remote-ftp", "git-remote-ftps"):
        dst = stg_dir / "usr" / "libexec" / "git-core" / alias
        shutil.copy2(http_shim, dst)
        dst.chmod(0o755)

    # Remove gitk/git-gui/git-cvsserver extras if any were installed.
    for extra in ("gitk", "git-gui", "git-cvsserver"):
        p = stg_dir / "bin" / extra
        if p.exists() or p.is_symlink():
            p.unlink()
    for unused_dir in (
        stg_dir / "usr" / "share" / "git-gui",
        stg_dir / "usr" / "share" / "gitk",
        stg_dir / "usr" / "share" / "gitweb",
        stg_dir / "usr" / "share" / "locale",
    ):
        if unused_dir.exists():
            shutil.rmtree(unused_dir)

    etc_dir = stg_dir / "etc" / "conf.d"
    etc_dir.mkdir(parents=True, exist_ok=True)
    (etc_dir / "gitconfig").write_text(GITCONFIG_CONTENT, encoding="utf-8")

    symlinks_left = [p for p in stg_dir.rglob("*") if p.is_symlink()]
    if symlinks_left:
        raise RuntimeError(f"unexpected symlinks in git staging: {symlinks_left}")

    print(f"[git] Removed {removed_git} git copies and {removed_http} git-remote-http copies; installed C execv shims")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
