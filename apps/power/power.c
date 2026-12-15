#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef POWER_DEFAULT_CMD
#define POWER_DEFAULT_CMD 0
#endif

#define LINUX_REBOOT_MAGIC1 0xfee1deadU
#define LINUX_REBOOT_MAGIC2 672274793U
#define RB_AUTOBOOT         0x01234567U
#define RB_HALT_SYSTEM      0xcdef0123U
#define RB_POWER_OFF        0x4321fedcU

static const char* prog_basename(const char* argv0) {
    if (!argv0 || !argv0[0]) {
        switch (POWER_DEFAULT_CMD) {
            case 1: return "reboot";
            case 2: return "poweroff";
            case 3: return "halt";
            default: return "shutdown";
        }
    }
    const char* slash = strrchr(argv0, '/');
    return slash ? slash + 1 : argv0;
}

static void print_usage(const char* prog) {
    if (strcmp(prog, "shutdown") == 0) {
        fprintf(stderr,
                "Usage: %s [-h|-P|-r|-H|-f|--force|--help] [now|+MINUTES] [message]\n"
                "  -h, -P     Power off the system (default)\n"
                "  -r         Reboot the system\n"
                "  -H         Halt the system\n"
                "  -f, --force Force immediate power action after sync\n"
                "  now, +M    Execute immediately or after M minutes\n",
                prog);
    } else {
        fprintf(stderr,
                "Usage: %s [-f|--force] [-p|--poweroff] [-r|--reboot] [-h|--help]\n",
                prog);
    }
}

static int parse_delay_minutes(const char* arg, unsigned int* minutes_out) {
    if (strcmp(arg, "now") == 0) {
        *minutes_out = 0;
        return 0;
    }
    if (arg[0] == '+' && arg[1] != '\0') {
        char* end = NULL;
        unsigned long v = strtoul(arg + 1, &end, 10);
        if (end && *end == '\0' && v <= 1440UL) {
            *minutes_out = (unsigned int)v;
            return 0;
        }
    }
    return -1;
}

int main(int argc, char* argv[]) {
    const char* prog = prog_basename(argc > 0 ? argv[0] : NULL);
    unsigned int cmd = RB_POWER_OFF;
    if (strcmp(prog, "reboot") == 0 || POWER_DEFAULT_CMD == 1) {
        cmd = RB_AUTOBOOT;
    } else if (strcmp(prog, "halt") == 0 || POWER_DEFAULT_CMD == 3) {
        cmd = RB_HALT_SYSTEM;
    }

    int force = 0;
    unsigned int delay_minutes = 0;
    int seen_time = 0;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0) {
            print_usage(prog);
            return 0;
        }
        if (strcmp(prog, "shutdown") != 0 && strcmp(a, "-h") == 0) {
            print_usage(prog);
            return 0;
        }
        if (strcmp(a, "-f") == 0 || strcmp(a, "--force") == 0) {
            force = 1;
            continue;
        }
        if (strcmp(a, "-r") == 0 || strcmp(a, "--reboot") == 0) {
            cmd = RB_AUTOBOOT;
            continue;
        }
        if (strcmp(a, "-H") == 0) {
            cmd = RB_HALT_SYSTEM;
            continue;
        }
        if (strcmp(a, "-P") == 0 || strcmp(a, "-p") == 0
            || strcmp(a, "--poweroff") == 0 || strcmp(a, "-h") == 0) {
            cmd = RB_POWER_OFF;
            continue;
        }
        if (a[0] == '-') {
            fprintf(stderr, "%s: unknown option '%s'\n", prog, a);
            print_usage(prog);
            return 1;
        }
        if (strcmp(prog, "shutdown") == 0 && !seen_time) {
            if (parse_delay_minutes(a, &delay_minutes) < 0) {
                fprintf(stderr, "%s: invalid time specification '%s'\n", prog, a);
                print_usage(prog);
                return 1;
            }
            seen_time = 1;
            continue;
        }
        if (strcmp(prog, "shutdown") == 0 && seen_time) {
            // Remaining positional tokens form the broadcast message.
            printf("Broadcast message: %s", a);
            for (int j = i + 1; j < argc; j++) {
                printf(" %s", argv[j]);
            }
            printf("\n");
            fflush(stdout);
            break;
        }
        fprintf(stderr, "%s: unexpected argument '%s'\n", prog, a);
        print_usage(prog);
        return 1;
    }

    if (delay_minutes > 0) {
        const char* action = cmd == RB_AUTOBOOT ? "reboot"
            : (cmd == RB_HALT_SYSTEM ? "halt" : "power off");
        printf("%s: system will %s in %u minute(s)...\n", prog, action, delay_minutes);
        fflush(stdout);
        for (unsigned int m = 0; m < delay_minutes; m++) {
            sleep(60U);
        }
    }

    sync();
    if (cmd == RB_AUTOBOOT) {
        printf("System is rebooting...\n");
    } else if (cmd == RB_HALT_SYSTEM) {
        printf("System is halting...\n");
    } else {
        printf("System is powering off...\n");
    }
    fflush(stdout);

    long rc = syscall(SYS_reboot, (long)LINUX_REBOOT_MAGIC1,
                      (long)LINUX_REBOOT_MAGIC2, (long)cmd,
                      force ? (void*)"force" : NULL);
    if (rc < 0) {
        fprintf(stderr, "%s: %s\n", prog, strerror(errno));
        return 1;
    }

    for (int i = 0; i < 30; i++) {
        sleep(1U);
    }
    return 0;
}
