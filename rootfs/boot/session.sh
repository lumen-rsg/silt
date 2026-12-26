#!/bin/sh
# The supervisor owns service startup. This script initializes the user session.
. /etc/profile || exit 1
printf '[\033[1;32m  OK  \033[0m]  ::  SILT_SESSION_READY: sh startup complete\n'
if [ -r /etc/conf.d/display-manager ] && [ -x /bin/ly ]; then
    dm="$(sed -n '1s/^[[:space:]]*//;1s/[[:space:]]*$//p' /etc/conf.d/display-manager)"
    if [ "$dm" = "ly" ]; then
        exec /bin/ly
    fi
fi
if [ -x /bin/zsh ]; then
    exec /bin/zsh -i
fi
exec /bin/sh -i
