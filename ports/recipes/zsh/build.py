#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess

STATIC_MODULES = {
    "zsh/main",
    "zsh/rlimits",
    "zsh/sched",
    "zsh/parameter",
    "zsh/termcap",
    "zsh/terminfo",
    "zsh/zutil",
    "zsh/compctl",
    "zsh/complete",
    "zsh/complist",
    "zsh/computil",
    "zsh/zle",
    "zsh/zleparameter",
    "zsh/pcre",
    "zsh/stat",
    "zsh/datetime",
    "zsh/mathfunc",
    "zsh/langinfo",
    "zsh/regex",
    "zsh/files",
    "zsh/system",
    "zsh/deltochar",
}

PRUNE_COMPLETION_DIRS = {
    "AIX",
    "BSD",
    "Cygwin",
    "Darwin",
    "Debian",
    "Mandriva",
    "openSUSE",
    "Redhat",
    "Solaris",
}

ZSHENV_CONTENT = """# Silt OS system-wide Zsh environment
if [[ -z "${PATH:-}" ]]; then
  export PATH="/bin:/usr/bin:/sbin:/usr/sbin"
fi
export SHELL="/bin/zsh"
export LANG="${LANG:-C.UTF-8}"
if [[ -z "${LC_ALL:-}" || "$LC_ALL" == C || "$LC_ALL" == POSIX ]]; then
  export LC_ALL="C.UTF-8"
fi
export TERM="${TERM:-xterm-256color}"
export TERMINFO="${TERMINFO:-/usr/share/terminfo}"
"""

ZSHRC_CONTENT = r"""# Silt OS system-wide interactive Zsh configuration
[[ -o interactive ]] || return

# Ensure locale and terminal defaults even in login-less subshells.
export LANG="${LANG:-C.UTF-8}"
if [[ -z "${LC_ALL:-}" || "$LC_ALL" == C || "$LC_ALL" == POSIX ]]; then
  export LC_ALL="C.UTF-8"
fi
export TERM="${TERM:-xterm-256color}"
export TERMINFO="${TERMINFO:-/usr/share/terminfo}"

# Emacs line editing (Ctrl+A/E/K/U/W/Y/R/S, Alt+B/F/Backspace) and safe CSI timeout over UART/PTY.
bindkey -e
KEYTIMEOUT=10
WORDCHARS='*?_-.[]~=&;!#$%^(){}<>'

zmodload zsh/terminfo 2>/dev/null || true
zmodload zsh/complist 2>/dev/null || true

# History configuration.
HISTFILE="${HOME:-/var/lib/shell}/.zsh_history"
HISTSIZE=5000
SAVEHIST=5000
setopt APPEND_HISTORY
setopt INC_APPEND_HISTORY
setopt EXTENDED_HISTORY
setopt HIST_IGNORE_DUPS
setopt HIST_IGNORE_ALL_DUPS
setopt HIST_IGNORE_SPACE
setopt HIST_REDUCE_BLANKS
setopt HIST_FIND_NO_DUPS
setopt HIST_FCNTL_LOCK

# Navigation & QoL shell options.
setopt AUTO_CD
setopt INTERACTIVE_COMMENTS
setopt COMPLETE_IN_WORD
setopt ALWAYS_TO_END
setopt AUTO_MENU
setopt EXTENDED_GLOB
setopt NO_BEEP
setopt PROMPT_SUBST

# Toggle application keypad mode while ZLE is active so terminfo keys work reliably.
if (( ${+terminfo[smkx]} )) && (( ${+terminfo[rmkx]} )); then
  function _silt_zle_line_init() {
    echoti smkx
  }
  function _silt_zle_line_finish() {
    echoti rmkx
  }
  zle -N zle-line-init _silt_zle_line_init
  zle -N zle-line-finish _silt_zle_line_finish
fi

# Prefix history search widgets for Up/Down arrows.
autoload -Uz up-line-or-beginning-search down-line-or-beginning-search
zle -N up-line-or-beginning-search
zle -N down-line-or-beginning-search

# Terminfo-backed bindings when available.
[[ -n "${terminfo[kcuu1]:-}" ]] && bindkey -- "${terminfo[kcuu1]}" up-line-or-beginning-search
[[ -n "${terminfo[kcud1]:-}" ]] && bindkey -- "${terminfo[kcud1]}" down-line-or-beginning-search
[[ -n "${terminfo[kcuf1]:-}" ]] && bindkey -- "${terminfo[kcuf1]}" forward-char
[[ -n "${terminfo[kcub1]:-}" ]] && bindkey -- "${terminfo[kcub1]}" backward-char
[[ -n "${terminfo[khome]:-}" ]] && bindkey -- "${terminfo[khome]}" beginning-of-line
[[ -n "${terminfo[kend]:-}" ]] && bindkey -- "${terminfo[kend]}" end-of-line
[[ -n "${terminfo[kdch1]:-}" ]] && bindkey -- "${terminfo[kdch1]}" delete-char
[[ -n "${terminfo[kpp]:-}" ]] && bindkey -- "${terminfo[kpp]}" up-line-or-history
[[ -n "${terminfo[knp]:-}" ]] && bindkey -- "${terminfo[knp]}" down-line-or-history
[[ -n "${terminfo[kcbt]:-}" ]] && bindkey -- "${terminfo[kcbt]}" reverse-menu-complete
[[ -n "${terminfo[kbs]:-}" ]] && bindkey -- "${terminfo[kbs]}" backward-delete-char

# Standard ANSI / XTerm / VTE CSI & SS3 cursor fallback sequences.
bindkey '^[[A' up-line-or-beginning-search
bindkey '^[OA' up-line-or-beginning-search
bindkey '^[[B' down-line-or-beginning-search
bindkey '^[OB' down-line-or-beginning-search
bindkey '^[[C' forward-char
bindkey '^[OC' forward-char
bindkey '^[[D' backward-char
bindkey '^[OD' backward-char
bindkey '^[[H' beginning-of-line
bindkey '^[OH' beginning-of-line
bindkey '^[[1~' beginning-of-line
bindkey '^[[7~' beginning-of-line
bindkey '^[[F' end-of-line
bindkey '^[OF' end-of-line
bindkey '^[[4~' end-of-line
bindkey '^[[8~' end-of-line
bindkey '^[[3~' delete-char
bindkey '^[[5~' up-line-or-history
bindkey '^[[6~' down-line-or-history
bindkey '^[[Z' reverse-menu-complete
bindkey '^[[1;5C' forward-word
bindkey '^[[1;5D' backward-word
bindkey '^[[5C' forward-word
bindkey '^[[5D' backward-word
bindkey '^[[1;3C' forward-word
bindkey '^[[1;3D' backward-word
bindkey '^?' backward-delete-char
bindkey '^H' backward-delete-char
bindkey '^R' history-incremental-search-backward

# Completion system with cached dump and interactive menu selection.
_silt_cache_dir="${XDG_CACHE_HOME:-${HOME:-/var/lib/shell}/.cache}"
[[ -d "$_silt_cache_dir" ]] || mkdir -p "$_silt_cache_dir" 2>/dev/null || _silt_cache_dir="/tmp"
_silt_zcompdump="$_silt_cache_dir/zcompdump"
autoload -Uz compinit
if [[ -s "$_silt_zcompdump" && "$_silt_zcompdump" -nt /bin/zsh ]]; then
  compinit -u -C -d "$_silt_zcompdump"
else
  compinit -u -d "$_silt_zcompdump"
fi
unset _silt_cache_dir _silt_zcompdump

zstyle ':completion:*' menu select
zstyle ':completion:*' matcher-list 'm:{a-zA-Z}={A-Za-z}' 'r:|[._-]=* r:|=*'
zstyle ':completion:*' list-colors ''
zstyle ':completion:*' group-name ''
zstyle ':completion:*:descriptions' format '%F{yellow}-- %d --%f'
zstyle ':completion:*:warnings' format '%F{red}-- no matches --%f'

if [[ -n "${keymaps[(r)menuselect]:-}" ]] || bindkey -l menuselect >/dev/null 2>&1; then
  bindkey -M menuselect '^[[Z' reverse-menu-complete
  bindkey -M menuselect '^G' send-break
fi

# Prompt and terminal title integration.
PROMPT='%F{green}%n@silt%f %F{blue}%~%f%(?.. %F{red}[%?]%f) %F{cyan}%#%f '

case "$TERM" in
  xterm*|vte*|gnome*|screen*|tmux*)
    function _silt_precmd_title() {
      print -Pn "\e]0;%n@silt: %~\a"
    }
    function _silt_preexec_title() {
      print -rn -- $'\e]0;'${1%%$'\n'*}' — silt'$'\a'
    }
    autoload -Uz add-zsh-hook
    add-zsh-hook precmd _silt_precmd_title
    add-zsh-hook preexec _silt_preexec_title
    ;;
esac

# Convenient aliases.
alias ll='ls -la'
alias la='ls -A'
alias ..='cd ..'
alias cls='clear'
"""

GSCHEMA_OVERRIDE = """[org.gnome.Console]
shell=['/bin/zsh']
"""


def _configure_modules(config_modules: Path) -> None:
    lines = config_modules.read_text(encoding="utf-8").splitlines()
    out_lines: list[str] = []
    for line in lines:
        if not line.startswith("name="):
            out_lines.append(line)
            continue
        m = re.match(r"^name=(\S+)\s+", line)
        if not m:
            out_lines.append(line)
            continue
        mod_name = m.group(1)
        if mod_name in STATIC_MODULES:
            updated = re.sub(r"\blink=\S+", "link=static", line)
            updated = re.sub(r"\bauto=\S+", "auto=yes", updated)
            out_lines.append(updated)
        else:
            out_lines.append(line)
    config_modules.write_text("\n".join(out_lines) + "\n", encoding="utf-8")


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    pcre_config = sdk / "usr" / "bin" / "pcre2-config"
    if not pcre_config.is_file():
        raise FileNotFoundError(f"missing pcre2-config in SDK: {pcre_config}")

    env = os.environ.copy()
    env["CC"] = str(sdk / "bin" / "silt-cc")
    env["AR"] = str(sdk / "bin" / "silt-ar")
    env["RANLIB"] = str(sdk / "bin" / "silt-ranlib")
    env["NM"] = str(sdk / "bin" / "silt-nm")
    env["STRIP"] = str(sdk / "bin" / "silt-strip")
    env["PCRE_CONFIG"] = str(pcre_config)
    env["CFLAGS"] = "-O2 -std=gnu17 -Wno-implicit-function-declaration"
    env["CPPFLAGS"] = f"-I{sdk / 'usr' / 'include'} -I{sdk / 'usr' / 'include' / 'ncursesw'}"
    env["LDFLAGS"] = f"-L{sdk / 'lib'}"
    env["LIBS"] = "-lncursesw"

    subprocess.run(
        [
            str(src_dir / "configure"),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--bindir=/bin",
            "--libdir=/lib",
            "--datadir=/usr/share",
            "--mandir=/usr/share/man",
            "--enable-etcdir=/etc/conf.d/zsh",
            "--enable-fndir=/usr/share/zsh/functions",
            "--enable-function-subdirs",
            "--enable-multibyte",
            "--enable-pcre",
            "--disable-dynamic",
            "--disable-gdbm",
            "--with-tcsetpgrp",
            "--with-term-lib=ncursesw",
            "zsh_cv_sys_elf=yes",
            "zsh_cv_shared_environ=yes",
            "zsh_cv_func_dlsym_needs_underscore=no",
            "ac_cv_func_getpgrp_void=yes",
            "ac_cv_func_setpgrp_void=yes",
            "ac_cv_func_symlink=no",
            "zsh_cv_path_utmpx=no",
            "zsh_cv_path_wutmpx=no",
            "zsh_cv_sys_killesrch=yes",
            "zsh_cv_sys_posix_termios=yes",
            "zsh_cv_sys_tiocgwinsz_in_termios_h=no",
        ],
        cwd=bld_dir,
        env=env,
        check=True,
    )

    config_modules = bld_dir / "config.modules"
    if not config_modules.is_file():
        raise FileNotFoundError(f"missing {config_modules} after configure")
    _configure_modules(config_modules)

    subprocess.run(["make", "prep"], cwd=bld_dir, env=env, check=True)
    subprocess.run(["make", f"-j{jobs}"], cwd=bld_dir, env=env, check=True)
    subprocess.run(
        ["make", "install.bin", "install.fns", f"DESTDIR={stg_dir}"],
        cwd=bld_dir,
        env=env,
        check=True,
    )

    # Keep only /bin/zsh instead of duplicate zsh-<version>.
    versioned_bin = stg_dir / "bin" / f"zsh-{os.environ['SILT_PORT_VERSION']}"
    if versioned_bin.exists():
        versioned_bin.unlink()

    # Prune non-Linux OS completion subdirs to save disk space and speed compinit.
    comp_dir = stg_dir / "usr" / "share" / "zsh" / "functions" / "Completion"
    if comp_dir.is_dir():
        for name in PRUNE_COMPLETION_DIRS:
            sub = comp_dir / name
            if sub.is_dir():
                shutil.rmtree(sub)

    etc_zsh = stg_dir / "etc" / "conf.d" / "zsh"
    etc_zsh.mkdir(parents=True, exist_ok=True)
    (etc_zsh / "zshenv").write_text(ZSHENV_CONTENT, encoding="utf-8")
    (etc_zsh / "zshrc").write_text(ZSHRC_CONTENT, encoding="utf-8")

    schema_dir = stg_dir / "usr" / "share" / "glib-2.0" / "schemas"
    schema_dir.mkdir(parents=True, exist_ok=True)
    (schema_dir / "20_silt-zsh.gschema.override").write_text(GSCHEMA_OVERRIDE, encoding="utf-8")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
