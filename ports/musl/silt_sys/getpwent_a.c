#include <errno.h>
#include <pthread.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned atou(char** s) {
    unsigned x;
    for (x = 0; (unsigned)(**s - '0') < 10U; ++*s) x = 10 * x + (**s - '0');
    return x;
}

int __getpwent_a(FILE* f, struct passwd* pw, char** line, size_t* size,
                 struct passwd** res) {
    ssize_t l;
    char* s;
    int rv = 0;
    int cs;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);
    for (;;) {
        if ((l = getline(line, size, f)) < 0) {
            rv = ferror(f) ? errno : 0;
            free(*line);
            *line = 0;
            pw = 0;
            break;
        }
        line[0][l - 1] = 0;

        s = line[0];
        pw->pw_name = s++;
        if (!(s = strchr(s, ':'))) continue;

        *s++ = 0; pw->pw_passwd = s;
        if (!(s = strchr(s, ':'))) continue;

        *s++ = 0; pw->pw_uid = atou(&s);
        if (*s != ':') continue;

        *s++ = 0; pw->pw_gid = atou(&s);
        if (*s != ':') continue;

        *s++ = 0; pw->pw_gecos = s;
        if (!(s = strchr(s, ':'))) continue;

        *s++ = 0; pw->pw_dir = s;
        if (!(s = strchr(s, ':'))) continue;

        *s++ = 0; pw->pw_shell = s;
        if (strcmp(pw->pw_shell, "/bin/shell") == 0) {
            static int g_bin_shell_ok; // 0=unknown, 1=exec, -1=missing
            int ok = __atomic_load_n(&g_bin_shell_ok, __ATOMIC_RELAXED);
            if (ok == 0) {
                int saved_errno = errno;
                ok = (access("/bin/shell", X_OK) == 0) ? 1 : -1;
                errno = saved_errno;
                __atomic_store_n(&g_bin_shell_ok, ok, __ATOMIC_RELAXED);
            }
            if (ok < 0) {
                static char sh_fallback[] = "/bin/sh";
                pw->pw_shell = sh_fallback;
            }
        }
        break;
    }
    pthread_setcancelstate(cs, 0);
    *res = pw;
    if (rv) errno = rv;
    return rv;
}
