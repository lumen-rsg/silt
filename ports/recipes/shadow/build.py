#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess


SILT_SU_C = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

extern int silt_auth_verify_password(const char* username, const char* password,
                                     uint32_t* token_out);
extern int silt_auth_switch_user(const char* username, uint32_t* token_out);
extern int silt_credential_apply(uint32_t token);

static void secure_wipe(volatile void* ptr, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0;
}

static int is_valid_shell(const char* path) {
    if (!path || path[0] != '/') return 0;
    FILE* fp = fopen("/etc/shells", "r");
    if (fp) {
        char line[256];
        int found = 0;
        while (fgets(line, (int)sizeof(line), fp)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }
            if (len == 0 || line[0] == '#') continue;
            if (strcmp(line, path) == 0) {
                found = 1;
                break;
            }
        }
        fclose(fp);
        return found;
    }
    if (errno != ENOENT) return 0;
    static const char* const k_default_shells[] = {
        "/bin/sh", "/bin/dash", "/bin/zsh", "/bin/bash", "/bin/nsh",
        "/usr/bin/sh", "/usr/bin/dash", "/usr/bin/zsh", "/usr/bin/bash",
    };
    for (size_t i = 0; i < sizeof(k_default_shells) / sizeof(k_default_shells[0]); i++) {
        if (strcmp(path, k_default_shells[i]) == 0) return 1;
    }
    return 0;
}

static void copy_safe_env_var(const char* name, char* dst, size_t cap) {
    dst[0] = '\0';
    const char* val = getenv(name);
    if (!val || val[0] == '\0') return;
    size_t len = strlen(val);
    if (len >= cap) return;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)val[i];
        if (c < 0x20U || c == 0x7FU) return;
    }
    memcpy(dst, val, len + 1U);
}

static void sanitize_environment(const char* user, const char* home,
                                 const char* shell) {
    char saved_term[128];
    char saved_lang[128];
    char saved_lc_all[128];
    char saved_lc_ctype[128];
    char saved_colorterm[64];

    copy_safe_env_var("TERM", saved_term, sizeof(saved_term));
    copy_safe_env_var("LANG", saved_lang, sizeof(saved_lang));
    copy_safe_env_var("LC_ALL", saved_lc_all, sizeof(saved_lc_all));
    copy_safe_env_var("LC_CTYPE", saved_lc_ctype, sizeof(saved_lc_ctype));
    copy_safe_env_var("COLORTERM", saved_colorterm, sizeof(saved_colorterm));

    // Strip all inherited environment variables (LD_*, ENV, BASH_ENV, IFS,
    // CDPATH, TMPDIR, GCONV_PATH, untrusted PATH, etc.) across privilege change.
    (void)clearenv();

    setenv("HOME", home, 1);
    setenv("USER", user, 1);
    setenv("LOGNAME", user, 1);
    setenv("SHELL", shell, 1);
    setenv("PATH", "/usr/bin:/bin", 1);
    setenv("TERM", saved_term[0] ? saved_term : "xterm-256color", 1);
    if (saved_lang[0]) setenv("LANG", saved_lang, 1);
    if (saved_lc_all[0]) setenv("LC_ALL", saved_lc_all, 1);
    if (saved_lc_ctype[0]) setenv("LC_CTYPE", saved_lc_ctype, 1);
    if (saved_colorterm[0]) setenv("COLORTERM", saved_colorterm, 1);
}

static int read_password(const char* prompt, char* out, size_t cap) {
    struct termios oldt, newt;
    int is_tty = isatty(STDIN_FILENO);
    if (is_tty) {
        fputs(prompt, stderr);
        fflush(stderr);
        if (tcgetattr(STDIN_FILENO, &oldt) == 0) {
            newt = oldt;
            newt.c_lflag &= ~(tcflag_t)ECHO;
            tcsetattr(STDIN_FILENO, TCSANOW, &newt);
        } else {
            is_tty = 0;
        }
    }
    if (!fgets(out, (int)cap, stdin)) {
        if (is_tty) {
            tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
            fputc('\n', stderr);
        }
        return -1;
    }
    if (is_tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        fputc('\n', stderr);
    }
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
        out[--len] = '\0';
    }
    return 0;
}

int main(int argc, char* argv[]) {
    int login_shell = 0;
    const char* shell_override = NULL;
    const char* command = NULL;
    const char* target_user = "root";

    int i = 1;
    while (i < argc) {
        const char* a = argv[i];
        if (strcmp(a, "-") == 0 || strcmp(a, "-l") == 0
            || strcmp(a, "--login") == 0) {
            login_shell = 1;
            i++;
        } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--shell") == 0)
                   && i + 1 < argc) {
            shell_override = argv[i + 1];
            i += 2;
        } else if ((strcmp(a, "-c") == 0 || strcmp(a, "--command") == 0)
                   && i + 1 < argc) {
            command = argv[i + 1];
            i += 2;
        } else if (strcmp(a, "-m") == 0 || strcmp(a, "-p") == 0) {
            i++;
        } else if (strcmp(a, "--") == 0) {
            i++;
            if (i < argc) target_user = argv[i++];
            break;
        } else if (a[0] == '-') {
            fprintf(stderr, "su: unsupported option '%s'\n", a);
            return 1;
        } else {
            target_user = a;
            i++;
            while (i < argc) {
                if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
                    command = argv[i + 1];
                    i += 2;
                } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
                    shell_override = argv[i + 1];
                    i += 2;
                } else {
                    break;
                }
            }
            break;
        }
    }

    struct passwd* pw = getpwnam(target_user);
    if (!pw) {
        fprintf(stderr, "su: user %s does not exist\n", target_user);
        return 1;
    }

    uid_t caller_euid = geteuid();
    char pw_name[64], pw_dir[256], target_shell[256], pw_shell[256];
    snprintf(pw_name, sizeof(pw_name), "%s", pw->pw_name ? pw->pw_name : target_user);
    snprintf(pw_dir, sizeof(pw_dir), "%s",
             (pw->pw_dir && pw->pw_dir[0]) ? pw->pw_dir : "/");
    snprintf(target_shell, sizeof(target_shell), "%s",
             (pw->pw_shell && pw->pw_shell[0]) ? pw->pw_shell : "/bin/sh");

    if (shell_override) {
        if (shell_override[0] != '/') {
            fprintf(stderr, "su: invalid shell '%s'\n", shell_override);
            return 1;
        }
        if (caller_euid != 0) {
            if (!is_valid_shell(target_shell)) {
                fprintf(stderr, "su: cannot override restricted shell %s\n",
                        target_shell);
                return 1;
            }
            if (!is_valid_shell(shell_override)) {
                fprintf(stderr, "su: shell '%s' is not in /etc/shells\n",
                        shell_override);
                return 1;
            }
        }
        snprintf(pw_shell, sizeof(pw_shell), "%s", shell_override);
    } else {
        snprintf(pw_shell, sizeof(pw_shell), "%s", target_shell);
    }

    uint32_t token = 0;
    if (caller_euid == 0) {
        if (silt_auth_switch_user(pw_name, &token) != 0) {
            fprintf(stderr, "su: failed to switch to %s\n", pw_name);
            return 1;
        }
    } else {
        char pass[128];
        if (read_password("Password: ", pass, sizeof(pass)) < 0) {
            secure_wipe(pass, sizeof(pass));
            return 1;
        }
        int rc = silt_auth_verify_password(pw_name, pass, &token);
        secure_wipe(pass, sizeof(pass));
        if (rc != 0) {
            fprintf(stderr, "su: Authentication failure\n");
            return 1;
        }
    }

    if (silt_credential_apply(token) != 0) {
        fprintf(stderr, "su: failed to apply credentials\n");
        return 1;
    }

    sanitize_environment(pw_name, pw_dir, pw_shell);
    if (login_shell) {
        if (chdir(pw_dir) != 0) (void)chdir("/");
    }

    const char* slash = strrchr(pw_shell, '/');
    const char* base = slash ? slash + 1 : pw_shell;
    char argv0[128];
    if (login_shell) snprintf(argv0, sizeof(argv0), "-%s", base);
    else snprintf(argv0, sizeof(argv0), "%s", base);

    if (command) {
        char* exec_argv[] = { argv0, "-c", (char*)(uintptr_t)command, NULL };
        execv(pw_shell, exec_argv);
    } else {
        char* exec_argv[] = { argv0, NULL };
        execv(pw_shell, exec_argv);
    }
    fprintf(stderr, "su: failed to execute %s: %s\n", pw_shell, strerror(errno));
    return 127;
}
"""

SILT_LOGIN_C = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

extern int silt_auth_verify_password(const char* username, const char* password,
                                     uint32_t* token_out);
extern int silt_credential_apply(uint32_t token);

static void secure_wipe(volatile void* ptr, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0;
}

static void copy_safe_env_var(const char* name, char* dst, size_t cap) {
    dst[0] = '\0';
    const char* val = getenv(name);
    if (!val || val[0] == '\0') return;
    size_t len = strlen(val);
    if (len >= cap) return;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)val[i];
        if (c < 0x20U || c == 0x7FU) return;
    }
    memcpy(dst, val, len + 1U);
}

static void sanitize_login_environment(const char* user, const char* home,
                                       const char* shell) {
    char saved_term[128];
    char saved_lang[128];
    char saved_lc_all[128];
    char saved_lc_ctype[128];

    copy_safe_env_var("TERM", saved_term, sizeof(saved_term));
    copy_safe_env_var("LANG", saved_lang, sizeof(saved_lang));
    copy_safe_env_var("LC_ALL", saved_lc_all, sizeof(saved_lc_all));
    copy_safe_env_var("LC_CTYPE", saved_lc_ctype, sizeof(saved_lc_ctype));

    (void)clearenv();

    setenv("HOME", home, 1);
    setenv("USER", user, 1);
    setenv("LOGNAME", user, 1);
    setenv("SHELL", shell, 1);
    setenv("PATH", "/usr/bin:/bin", 1);
    setenv("TERM", saved_term[0] ? saved_term : "xterm-256color", 1);
    if (saved_lang[0]) setenv("LANG", saved_lang, 1);
    if (saved_lc_all[0]) setenv("LC_ALL", saved_lc_all, 1);
    if (saved_lc_ctype[0]) setenv("LC_CTYPE", saved_lc_ctype, 1);
}

static int read_line(const char* prompt, int mask, char* out, size_t cap) {
    struct termios oldt, newt;
    int is_tty = isatty(STDIN_FILENO);
    fputs(prompt, stdout);
    fflush(stdout);
    if (mask && is_tty && tcgetattr(STDIN_FILENO, &oldt) == 0) {
        newt = oldt;
        newt.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    } else {
        is_tty = 0;
    }
    if (!fgets(out, (int)cap, stdin)) {
        if (mask && is_tty) tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        return -1;
    }
    if (mask && is_tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        putchar('\n');
    }
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
        out[--len] = '\0';
    }
    return 0;
}

int main(int argc, char* argv[]) {
    char user[64] = { 0 };
    if (argc > 1 && argv[1] && argv[1][0] != '-') {
        snprintf(user, sizeof(user), "%s", argv[1]);
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        if (user[0] == '\0') {
            if (read_line("silt login: ", 0, user, sizeof(user)) < 0) return 1;
            if (user[0] == '\0') continue;
        }
        char pass[128];
        if (read_line("Password: ", 1, pass, sizeof(pass)) < 0) {
            secure_wipe(pass, sizeof(pass));
            return 1;
        }
        uint32_t token = 0;
        int rc = silt_auth_verify_password(user, pass, &token);
        secure_wipe(pass, sizeof(pass));
        if (rc == 0 && silt_credential_apply(token) == 0) {
            struct passwd* pw = getpwnam(user);
            char dir[256], sh[256];
            snprintf(dir, sizeof(dir), "%s",
                     (pw && pw->pw_dir && pw->pw_dir[0]) ? pw->pw_dir : "/");
            snprintf(sh, sizeof(sh), "%s",
                     (pw && pw->pw_shell && pw->pw_shell[0]) ? pw->pw_shell : "/bin/sh");
            sanitize_login_environment(user, dir, sh);
            if (chdir(dir) != 0) (void)chdir("/");
            const char* slash = strrchr(sh, '/');
            const char* base = slash ? slash + 1 : sh;
            char argv0[128];
            snprintf(argv0, sizeof(argv0), "-%s", base);
            char* exec_argv[] = { argv0, NULL };
            execv(sh, exec_argv);
            fprintf(stderr, "login: failed to execute %s: %s\n", sh, strerror(errno));
            return 127;
        }
        printf("Login incorrect\n");
        user[0] = '\0';
        sleep(1);
    }
    return 1;
}
"""

LOGIN_DEFS = """# Silt OS shadow-utils login.defs
ENCRYPT_METHOD SHA512
SHA_CRYPT_MIN_ROUNDS 5000
SHA_CRYPT_MAX_ROUNDS 10000

UID_MIN 1001
UID_MAX 60000
SYS_UID_MIN 100
SYS_UID_MAX 999

GID_MIN 1001
GID_MAX 60000
SYS_GID_MIN 100
SYS_GID_MAX 999

CREATE_HOME yes
HOME_MODE 0750
USERGROUPS_ENAB yes
UMASK 022

PASS_MAX_DAYS 99999
PASS_MIN_DAYS 0
PASS_WARN_AGE 7

ENV_PATH PATH=/bin
ENV_SUPATH PATH=/bin
"""

USERADD_DEFAULTS = """# Default values for useradd(8) on Silt OS
GROUP=1000
HOME=/home
INACTIVE=-1
EXPIRE=
SHELL=/bin/sh
SKEL=/etc/conf.d/skel
CREATE_MAIL_SPOOL=no
"""


def _patch_text(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    if old in text:
        path.write_text(text.replace(old, new), encoding="utf-8")


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    # Patch config file locations to /etc/conf.d/* (pkgd-permitted writable config tree).
    _patch_text(src_dir / "lib" / "getdef.c", '"/etc/login.defs"', '"/etc/conf.d/login.defs"')
    _patch_text(src_dir / "lib" / "prefix_flag.c", '"/etc/login.defs"', '"/etc/conf.d/login.defs"')
    _patch_text(src_dir / "src" / "useradd.c", '"/etc/skel"', '"/etc/conf.d/skel"')
    _patch_text(src_dir / "src" / "useradd.c", '"/usr/etc/skel"', '"/etc/conf.d/skel"')
    _patch_text(src_dir / "src" / "useradd.c", '"/etc/default/useradd"', '"/etc/conf.d/useradd"')
    _patch_text(src_dir / "src" / "useradd.c", '"/etc/default/nuaddXXXXXX"', '"/etc/conf.d/nuaddXXXXXX"')
    (src_dir / "lib" / "fs" / "open" / "open.c").write_text(
        '#include "config.h"\n'
        '#include "fs/open/open.h"\n'
        '#include <fcntl.h>\n'
        'int samedev_openat(int dirfd, const char *path, int flags) {\n'
        '    return openat(dirfd, path, flags | O_NOFOLLOW);\n'
        '}\n',
        encoding="utf-8",
    )

    env = os.environ.copy()
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["CFLAGS"] = "-O2 -std=gnu17 -D_GNU_SOURCE"
    env["CPPFLAGS"] = f"-I{sdk / 'usr' / 'include'}"
    env["LDFLAGS"] = f"-L{sdk / 'lib'}"

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--bindir=/bin",
            "--sbindir=/bin",
            "--sysconfdir=/etc/conf.d",
            "--disable-shared",
            "--enable-static",
            "--disable-nls",
            "--disable-man",
            "--disable-logind",
            "--disable-subordinate-ids",
            "--without-libpam",
            "--without-selinux",
            "--without-audit",
            "--without-libbsd",
            "--without-acl",
            "--without-tcb",
            "--without-btrfs",
            "--without-nscd",
            "--without-sssd",
            "--without-su",
            "--without-fcaps",
            "--without-bcrypt",
            "--without-yescrypt",
            "ac_cv_lib_crypt_crypt=yes",
        ],
        cwd=bld_dir,
        env=env,
        check=True,
    )

    subprocess.run(["make", f"-j{jobs}", "LIBCRYPT="], cwd=bld_dir, env=env, check=True)

    tmp_dest = bld_dir / "raw_destdir"
    if tmp_dest.exists():
        shutil.rmtree(tmp_dest)
    subprocess.run(
        ["make", "install", f"DESTDIR={tmp_dest}", "LIBCRYPT="],
        cwd=bld_dir,
        env=env,
        check=True,
    )

    bin_dst = stg_dir / "bin"
    conf_dst = stg_dir / "etc" / "conf.d"
    skel_dst = conf_dst / "skel"
    bin_dst.mkdir(parents=True, exist_ok=True)
    skel_dst.mkdir(parents=True, exist_ok=True)

    wanted_bins = [
        "useradd", "usermod", "userdel",
        "groupadd", "groupmod", "groupdel",
        "passwd", "chpasswd", "gpasswd",
        "pwck", "grpck", "newusers",
        "chage", "chsh", "chfn",
    ]
    for name in wanted_bins:
        candidates = [
            tmp_dest / "usr" / "bin" / name,
            tmp_dest / "usr" / "sbin" / name,
            tmp_dest / "bin" / name,
        ]
        src_bin = next((c for c in candidates if c.is_file() and not c.is_symlink()), None)
        if not src_bin:
            raise FileNotFoundError(f"missing compiled shadow binary: {name}")
        dst_bin = bin_dst / name
        shutil.copy2(src_bin, dst_bin)
        os.chmod(dst_bin, 0o755)

    # Compile Silt authd-backed su and login
    silt_src_dir = bld_dir / "silt-auth-tools"
    silt_src_dir.mkdir(parents=True, exist_ok=True)
    for prog, content in (("su", SILT_SU_C), ("login", SILT_LOGIN_C)):
        c_file = silt_src_dir / f"{prog}.c"
        c_file.write_text(content, encoding="utf-8")
        out_bin = bin_dst / prog
        subprocess.run(
            [str(sdk / "bin" / "silt-cc"), "-O2", "-std=gnu11", "-Wall", "-Wextra",
             "-Werror", str(c_file), "-o", str(out_bin)],
            env=env,
            check=True,
        )
        os.chmod(out_bin, 0o755)

    login_defs_path = conf_dst / "login.defs"
    login_defs_path.write_text(LOGIN_DEFS, encoding="utf-8")
    os.chmod(login_defs_path, 0o644)

    useradd_path = conf_dst / "useradd"
    useradd_path.write_text(USERADD_DEFAULTS, encoding="utf-8")
    os.chmod(useradd_path, 0o644)

    skel_profile = skel_dst / ".profile"
    skel_profile.write_text("# Default user profile\n", encoding="utf-8")
    os.chmod(skel_profile, 0o644)

    symlinks = [p for p in stg_dir.rglob("*") if p.is_symlink()]
    if symlinks:
        raise RuntimeError(f"symlinks forbidden in Silt .spkg: {symlinks}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
