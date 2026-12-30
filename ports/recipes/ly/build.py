#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import urllib.request


SUBMODULES = [
    (
        "argoat",
        "ly-argoat.tar.gz",
        "https://github.com/nullgemm/argoat/archive/e1844c4c94b70bb351ec2bd2ac6bb320ee793d8f.tar.gz",
        "6d6a5291c80a70438fd35637c6b788921282e64a701286aec90555c735a4d411",
    ),
    (
        "configator",
        "ly-configator.tar.gz",
        "https://github.com/nullgemm/configator/archive/8cec1786196ae6f6a8b35e66181277457f2a2bb2.tar.gz",
        "2067100f9779eceb5abefa9402ed56546314ca5ad6b3d5156d3e1eb46c853679",
    ),
    (
        "dragonfail",
        "ly-dragonfail.tar.gz",
        "https://github.com/nullgemm/dragonfail/archive/15bd3299bf3e49bd6734bff385cb0392cd2fa502.tar.gz",
        "e01f2beddbe69c76dac08b9653259514db0a01fc72fa154f284f330cf1577501",
    ),
    (
        "termbox_next",
        "ly-termbox_next.tar.gz",
        "https://github.com/nullgemm/termbox_next/archive/d961a8122210010e7c2c8f201e61170c13d319b4.tar.gz",
        "9010ff0b90e65f01d900d6780a4f418a30ab14be2040f977bc5848c02161467f",
    ),
]

SILT_LOGIN_C = r"""#include "dragonfail.h"
#include "termbox.h"

#include "inputs.h"
#include "draw.h"
#include "utils.h"
#include "config.h"
#include "login.h"

#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern int silt_auth_verify_password(const char* username, const char* password,
                                     uint32_t* token_out);
extern int silt_credential_apply(uint32_t token);

static void secure_wipe(volatile void* ptr, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0;
}

void env_init(struct passwd* pwd) {
    extern char** environ;
    char* term = getenv("TERM");
    char* old_lang = getenv("LANG");
    char* term_dup = term ? strdup(term) : NULL;
    char* lang_dup = old_lang ? strdup(old_lang) : NULL;

    environ[0] = NULL;
    setenv("TERM", term_dup ? term_dup : "xterm-256color", 1);
    setenv("HOME", (pwd->pw_dir && pwd->pw_dir[0]) ? pwd->pw_dir : "/", 1);
    setenv("PWD", (pwd->pw_dir && pwd->pw_dir[0]) ? pwd->pw_dir : "/", 1);
    setenv("SHELL", (pwd->pw_shell && pwd->pw_shell[0]) ? pwd->pw_shell : "/bin/sh", 1);
    setenv("USER", pwd->pw_name, 1);
    setenv("LOGNAME", pwd->pw_name, 1);
    setenv("LANG", lang_dup ? lang_dup : "C.UTF-8", 1);
    setenv("LC_ALL", lang_dup ? lang_dup : "C.UTF-8", 1);
    free(term_dup);
    free(lang_dup);

    if (config.path && strlen(config.path)) {
        if (setenv("PATH", config.path, 1) != 0) {
            dgn_throw(DGN_PATH);
        }
    } else {
        setenv("PATH", "/bin", 1);
    }
}

void env_xdg_session(const enum display_server display_server) {
    switch (display_server) {
        case DS_WAYLAND:
            setenv("XDG_SESSION_TYPE", "wayland", 1);
            break;
        case DS_SHELL:
            setenv("XDG_SESSION_TYPE", "tty", 0);
            break;
        case DS_XINITRC:
        case DS_XORG:
            setenv("XDG_SESSION_TYPE", "x11", 0);
            break;
    }
}

static int ensure_user_runtime_dir(uid_t uid, gid_t gid) {
    (void)mkdir("/run", 0755);
    (void)mkdir("/run/user", 0755);
    char runtime_dir[64];
    snprintf(runtime_dir, sizeof(runtime_dir), "/run/user/%u", (unsigned)uid);
    if (mkdir(runtime_dir, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    struct stat st;
    if (lstat(runtime_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return -1;
    }
    if (geteuid() == 0) {
        if (chown(runtime_dir, uid, gid) != 0) return -1;
        if (chmod(runtime_dir, 0700) != 0) return -1;
    }
    if (lstat(runtime_dir, &st) != 0 || !S_ISDIR(st.st_mode)
        || st.st_uid != uid || (st.st_mode & 0777) != 0700) {
        return -1;
    }
    return 0;
}

void env_xdg(const char* tty_id, const char* desktop_name) {
    char runtime_dir[64];
    snprintf(runtime_dir, sizeof(runtime_dir), "/run/user/%u", (unsigned)getuid());
    setenv("XDG_RUNTIME_DIR", runtime_dir, 1);
    setenv("XDG_SESSION_CLASS", "user", 0);
    setenv("XDG_SESSION_ID", "1", 0);
    if (desktop_name) setenv("XDG_SESSION_DESKTOP", desktop_name, 0);
    setenv("XDG_SEAT", "seat0", 0);
    if (tty_id) setenv("XDG_VTNR", tty_id, 0);
}

void wayland(struct passwd* pwd, const char* desktop_cmd) {
    const char* shell_path = (pwd->pw_shell && pwd->pw_shell[0]) ? pwd->pw_shell : "/bin/sh";
    (void)shell_path;
    if (!desktop_cmd || desktop_cmd[0] == '\0') _exit(1);
    execl("/bin/sh", "sh", "-c", desktop_cmd, (char*)NULL);
    _exit(127);
}

void shell(struct passwd* pwd) {
    const char* shell_path = (pwd->pw_shell && pwd->pw_shell[0]) ? pwd->pw_shell : "/bin/sh";
    const char* pos = strrchr(shell_path, '/');
    const char* base = pos ? pos + 1 : shell_path;
    char argv0[256];
    snprintf(argv0, sizeof(argv0), "-%s", base);
    execl(shell_path, argv0, (char*)NULL);
    _exit(127);
}

void auth(struct desktop* desktop, struct text* login, struct text* password,
          struct term_buf* buf) {
    if (!login || !password || !login->text || !password->text
        || login->text[0] == '\0' || password->text[0] == '\0') {
        buf->info_line = lang.err_pam_auth;
        dgn_throw(DGN_PAM);
        return;
    }

    if (silt_auth_verify_password(login->text, password->text, NULL) != 0) {
        input_text_clear(password);
        buf->info_line = lang.err_pam_auth;
        dgn_throw(DGN_PAM);
        return;
    }

    struct passwd* pwd = getpwnam(login->text);
    endpwent();
    if (!pwd) {
        input_text_clear(password);
        dgn_throw(DGN_PWNAM);
        return;
    }

    char pw_name[64];
    char pw_dir[256];
    char pw_shell[256];
    snprintf(pw_name, sizeof(pw_name), "%s", pwd->pw_name ? pwd->pw_name : login->text);
    snprintf(pw_dir, sizeof(pw_dir), "%s",
             (pwd->pw_dir && pwd->pw_dir[0]) ? pwd->pw_dir : "/");
    snprintf(pw_shell, sizeof(pw_shell), "%s",
             (pwd->pw_shell && pwd->pw_shell[0]) ? pwd->pw_shell : "/bin/sh");

    struct passwd pw_copy = { 0 };
    pw_copy.pw_name = pw_name;
    pw_copy.pw_dir = pw_dir;
    pw_copy.pw_shell = pw_shell;
    pw_copy.pw_uid = pwd->pw_uid;
    pw_copy.pw_gid = pwd->pw_gid;

    enum display_server ds = desktop->display_server[desktop->cur];
    if (ds == DS_XORG || ds == DS_XINITRC) {
        input_text_clear(password);
        buf->info_line = "X11 sessions are not supported on Silt OS";
        dgn_throw(DGN_DOMAIN);
        return;
    }

    char cmd_copy[512] = { 0 };
    if (desktop->cmd[desktop->cur]) {
        snprintf(cmd_copy, sizeof(cmd_copy), "%s", desktop->cmd[desktop->cur]);
    }
    char desk_name[128] = { 0 };
    if (desktop->list_simple[desktop->cur]) {
        snprintf(desk_name, sizeof(desk_name), "%s", desktop->list_simple[desktop->cur]);
    }

    char pass_buf[260];
    snprintf(pass_buf, sizeof(pass_buf), "%s", password->text);
    input_text_clear(password);

    tb_clear();
    tb_present();
    tb_shutdown();
    fputs("\033[H\033[2J\033[?25h", stdout);
    fflush(stdout);

    pid_t pid = fork();
    if (pid < 0) {
        secure_wipe(pass_buf, sizeof(pass_buf));
        tb_init();
        tb_select_output_mode(TB_OUTPUT_NORMAL);
        buf->info_line = lang.err_alloc;
        dgn_throw(DGN_ALLOC);
        return;
    }

    if (pid == 0) {
        uint32_t token = 0;
        int ok = silt_auth_verify_password(pw_name, pass_buf, &token);
        secure_wipe(pass_buf, sizeof(pass_buf));
        if (ok != 0) {
            fprintf(stderr, "ly: authentication verify failed\n");
            _exit(EXIT_FAILURE);
        }
        if (ensure_user_runtime_dir(pw_copy.pw_uid, pw_copy.pw_gid) != 0) {
            fprintf(stderr, "ly: failed to prepare /run/user/%u\n",
                    (unsigned)pw_copy.pw_uid);
            _exit(EXIT_FAILURE);
        }
        if (silt_credential_apply(token) != 0) {
            fprintf(stderr, "ly: authentication apply failed\n");
            _exit(EXIT_FAILURE);
        }

        char tty_id[8];
        snprintf(tty_id, sizeof(tty_id), "%d", config.tty);
        env_init(&pw_copy);
        env_xdg_session(ds);
        env_xdg(tty_id, desk_name);
        if (dgn_catch()) _exit(EXIT_FAILURE);

        if (chdir(pw_copy.pw_dir) != 0) {
            if (chdir("/") != 0) _exit(EXIT_FAILURE);
        }

        if (ds == DS_WAYLAND) {
            wayland(&pw_copy, cmd_copy);
        } else {
            shell(&pw_copy);
        }
        _exit(EXIT_FAILURE);
    }

    secure_wipe(pass_buf, sizeof(pass_buf));
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    fputs("\033[0m\033[?25h", stdout);
    fflush(stdout);

    tb_init();
    tb_select_output_mode(TB_OUTPUT_NORMAL);

    input_desktop_free(desktop);
    input_desktop(desktop);
    desktop_load(desktop);
}
"""

LY_CONFIG_INI = """# Silt OS Ly configuration
animate = false
animation = 0
asterisk = *
bg = 0
bigclock = false
blank_box = true
blank_password = false
console_dev = /dev/tty
default_input = 1
fg = 9
hide_borders = false
hide_f1_commands = true
input_len = 34
lang = en
load = false
margin_box_h = 2
margin_box_v = 1
min_refresh_delta = 5
path = /bin
save = false
term_reset_cmd =
tty = 1
wayland_specifier = false
waylandsessions = /usr/share/wayland-sessions
xsessions = /etc/conf.d/ly/xsessions
"""

GNOME_DESKTOP = """[Desktop Entry]
Name=GNOME
Comment=GNOME Shell on Silt OS
Exec=/bin/start-gnome
Type=Application
"""

ZSH_DESKTOP = """[Desktop Entry]
Name=Zsh
Comment=Z Shell interactive session
Exec=/bin/zsh -l
Type=Application
"""


def _verify_sha256(path: Path, expected: str) -> None:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    got = h.hexdigest()
    if got != expected:
        raise ValueError(f"{path.name}: sha256 mismatch: {got} != {expected}")


def _ensure_submodules(src_dir: Path, downloads_dir: Path) -> None:
    sub_root = src_dir / "sub"
    for name, fname, url, sha in SUBMODULES:
        dst = sub_root / name
        if any(dst.iterdir()) if dst.exists() else False:
            continue
        dst.mkdir(parents=True, exist_ok=True)
        archive = downloads_dir / fname
        if not archive.is_file():
            print(f"[ly] Downloading submodule {name}...")
            req = urllib.request.Request(url, headers={"User-Agent": "silt-port/1.0"})
            with urllib.request.urlopen(req, timeout=60) as resp, archive.open("wb") as out:
                shutil.copyfileobj(resp, out)
        _verify_sha256(archive, sha)
        with tarfile.open(archive, "r:gz") as tf:
            members = tf.getmembers()
            prefix = members[0].name.split("/")[0] + "/"
            for m in members:
                if not m.name.startswith(prefix):
                    continue
                rel = m.name[len(prefix):]
                if not rel or ".." in Path(rel).parts:
                    continue
                target = dst / rel
                if m.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                elif m.isfile():
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with tf.extractfile(m) as src_f, target.open("wb") as out_f:
                        assert src_f is not None
                        shutil.copyfileobj(src_f, out_f)


def _patch_text(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    if old in text:
        path.write_text(text.replace(old, new), encoding="utf-8")


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    silt_root = Path(__file__).resolve().parents[3]
    downloads_dir = silt_root / "ports" / "downloads"

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    _ensure_submodules(src_dir, downloads_dir)

    # Patch Ly sources for Silt OS
    (src_dir / "src" / "login.c").write_text(SILT_LOGIN_C, encoding="utf-8")

    # utils.c: remove <linux/vt.h>, neutralise switch_tty(), filter .desktop files safely
    _patch_text(src_dir / "src" / "utils.c", "#include <linux/vt.h>", "// no linux/vt.h on Silt")
    _patch_text(src_dir / "src" / "utils.c", "#include <sys/ioctl.h>", "// no ioctl VT on Silt")
    utils_text = (src_dir / "src" / "utils.c").read_text(encoding="utf-8")
    idx_switch = utils_text.find("void switch_tty(struct term_buf* buf)")
    idx_save = utils_text.find("void save(struct desktop* desktop, struct text* login)")
    if idx_switch >= 0 and idx_save > idx_switch:
        utils_text = (
            utils_text[:idx_switch]
            + "void switch_tty(struct term_buf* buf) { (void)buf; }\n\n"
            + utils_text[idx_save:]
        )
        (src_dir / "src" / "utils.c").write_text(utils_text, encoding="utf-8")
    _patch_text(
        src_dir / "src" / "utils.c",
        "if (server == DS_WAYLAND && config.wayland_specifier)",
        "if (name != NULL && server == DS_WAYLAND && config.wayland_specifier)",
    )
    _patch_text(
        src_dir / "src" / "utils.c",
        "if ((dir_info->d_name)[0] == '.')",
        "size_t dlen = strlen(dir_info->d_name);\n"
        "\t\tif (dir_info->d_name[0] == '.' || dlen < 9 "
        "|| strcmp(dir_info->d_name + dlen - 8, \".desktop\") != 0)",
    )

    # draw.c: remove <linux/kd.h> and neutralise draw_lock_state()
    _patch_text(src_dir / "src" / "draw.c", "#include <linux/kd.h>", "// no linux/kd.h on Silt")
    draw_text = (src_dir / "src" / "draw.c").read_text(encoding="utf-8")
    idx_lock = draw_text.find("void draw_lock_state(struct term_buf* buf)")
    if idx_lock >= 0:
        idx_next = draw_text.find("\nvoid ", idx_lock + 10)
        if idx_next > idx_lock:
            draw_text = (
                draw_text[:idx_lock]
                + "void draw_lock_state(struct term_buf* buf) { (void)buf; }\n"
                + draw_text[idx_next:]
            )
            (src_dir / "src" / "draw.c").write_text(draw_text, encoding="utf-8")

    # config.c: point INI_CONFIG to /etc/conf.d/ly/config.ini + Silt defaults
    _patch_text(src_dir / "src" / "config.c", '"/etc/ly/config.ini"', '"/etc/conf.d/ly/config.ini"')
    _patch_text(src_dir / "src" / "config.c", 'strdup("/dev/console")', 'strdup("/dev/tty")')
    _patch_text(src_dir / "src" / "config.c", 'strdup("/etc/ly/save")', 'strdup("/etc/conf.d/ly/save")')
    _patch_text(src_dir / "src" / "config.c", 'strdup("/usr/bin/tput reset")', 'strdup("")')
    _patch_text(
        src_dir / "src" / "config.c",
        'strdup("/sbin:/bin:/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin")',
        'strdup("/bin")',
    )

    # main.c: avoid system("tput cnorm"), no shutdown/reboot exec, clean help text
    _patch_text(src_dir / "src" / "main.c", 'system("tput cnorm");', 'fputs("\\033[?25h", stdout); fflush(stdout);')
    _patch_text(src_dir / "src" / "main.c", "/etc/ly/config.ini", "/etc/conf.d/ly/config.ini")

    # termbox_next: fallback TERM to xterm-compatible when TERM is unset; fallback 80x24 if TIOCGWINSZ yields 0
    _patch_text(
        src_dir / "sub" / "termbox_next" / "src" / "term.c",
        "\treturn EUNSUPPORTED_TERM;\n}",
        "\tkeys = xterm_keys;\n\tfuncs = xterm_funcs;\n\treturn 0;\n}",
    )
    _patch_text(
        src_dir / "sub" / "termbox_next" / "src" / "termbox.c",
        "ioctl(out_fileno, TIOCGWINSZ, &sz);\n\n\tif (w)",
        "if (ioctl(out_fileno, TIOCGWINSZ, &sz) < 0 || sz.ws_col == 0 || sz.ws_row == 0) {\n"
        "\t\tsz.ws_col = 80; sz.ws_row = 24;\n\t}\n\n\tif (w)",
    )
    _patch_text(
        src_dir / "sub" / "termbox_next" / "src" / "termbox.c",
        "ioctl(out_fileno, TIOCGWINSZ, &sz);\n\n\ttermw = sz.ws_col;",
        "if (ioctl(out_fileno, TIOCGWINSZ, &sz) < 0 || sz.ws_col == 0 || sz.ws_row == 0) {\n"
        "\t\tsz.ws_col = 80; sz.ws_row = 24;\n\t}\n\n\ttermw = sz.ws_col;",
    )
    _patch_text(
        src_dir / "sub" / "termbox_next" / "src" / "termbox.c",
        "\tif (out == -1 || !in)\n\t{",
        "\tif (out == -1 || !in)\n\t{\n"
        "\t\tif (out != -1) close(out);\n"
        "\t\tif (in) fclose(in);\n"
        "\t\tif (isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {\n"
        "\t\t\tout = dup(STDOUT_FILENO);\n"
        "\t\t\tin = fdopen(dup(STDIN_FILENO), \"r\");\n"
        "\t\t} else { out = -1; in = NULL; }\n"
        "\t}\n"
        "\tif (out == -1 || !in)\n\t{",
    )

    cc = str(sdk / "bin" / "silt-cc")
    cflags = [
        "-O2",
        "-std=gnu99",
        "-D_DEFAULT_SOURCE",
        "-D_GNU_SOURCE",
        '-DLY_VERSION="0.6.0-silt"',
        '-DDATADIR="/etc/conf.d/ly"',
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        f"-I{src_dir / 'src'}",
        f"-I{src_dir / 'sub' / 'argoat' / 'src'}",
        f"-I{src_dir / 'sub' / 'configator' / 'src'}",
        f"-I{src_dir / 'sub' / 'dragonfail' / 'src'}",
        f"-I{src_dir / 'sub' / 'termbox_next' / 'src'}",
    ]

    sources = [
        src_dir / "src" / "main.c",
        src_dir / "src" / "config.c",
        src_dir / "src" / "draw.c",
        src_dir / "src" / "inputs.c",
        src_dir / "src" / "login.c",
        src_dir / "src" / "utils.c",
        src_dir / "sub" / "argoat" / "src" / "argoat.c",
        src_dir / "sub" / "configator" / "src" / "configator.c",
        src_dir / "sub" / "dragonfail" / "src" / "dragonfail.c",
        src_dir / "sub" / "termbox_next" / "src" / "termbox.c",
        src_dir / "sub" / "termbox_next" / "src" / "term.c",
        src_dir / "sub" / "termbox_next" / "src" / "input.c",
        src_dir / "sub" / "termbox_next" / "src" / "memstream.c",
        src_dir / "sub" / "termbox_next" / "src" / "ringbuffer.c",
        src_dir / "sub" / "termbox_next" / "src" / "utf8.c",
    ]

    objs = []
    for src in sources:
        obj = bld_dir / (src.stem + ".o")
        subprocess.run([cc, *cflags, "-c", str(src), "-o", str(obj)], check=True)
        objs.append(str(obj))

    bin_dst = stg_dir / "bin"
    conf_dst = stg_dir / "etc" / "conf.d" / "ly"
    lang_dst = conf_dst / "lang"
    sess_dst = stg_dir / "usr" / "share" / "wayland-sessions"
    xsess_dst = conf_dst / "xsessions"
    bin_dst.mkdir(parents=True, exist_ok=True)
    lang_dst.mkdir(parents=True, exist_ok=True)
    sess_dst.mkdir(parents=True, exist_ok=True)
    xsess_dst.mkdir(parents=True, exist_ok=True)

    ly_bin = bin_dst / "ly"
    subprocess.run([cc, *objs, "-o", str(ly_bin)], check=True)
    os.chmod(ly_bin, 0o755)

    (conf_dst / "config.ini").write_text(LY_CONFIG_INI, encoding="utf-8")
    os.chmod(conf_dst / "config.ini", 0o644)

    shutil.copy2(src_dir / "res" / "lang" / "en.ini", lang_dst / "en.ini")
    os.chmod(lang_dst / "en.ini", 0o644)

    (sess_dst / "gnome.desktop").write_text(GNOME_DESKTOP, encoding="utf-8")
    os.chmod(sess_dst / "gnome.desktop", 0o644)
    (sess_dst / "zsh.desktop").write_text(ZSH_DESKTOP, encoding="utf-8")
    os.chmod(sess_dst / "zsh.desktop", 0o644)

    symlinks = [p for p in stg_dir.rglob("*") if p.is_symlink()]
    if symlinks:
        raise RuntimeError(f"symlinks forbidden in Silt .spkg: {symlinks}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
