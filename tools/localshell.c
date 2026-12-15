/*
 * Host replacement for Cedar's SPARC LocalShell helper.
 *
 * Cedar's Plumber passes the SunOS pseudo-terminal names on the command line.
 * The runtime keeps a small registry mapping each legacy slave name to the
 * devpts slave it allocated; this helper resolves that mapping, makes the
 * slave the controlling terminal, and execs the user's interactive shell.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

static const char *resolve_tty(const char *name, char *out, size_t outsz)
{
    const char *prefix = "/dev/tty";
    if (strncmp(name, prefix, 8) || !name[8] || !name[9] || name[10]) return name;
    const char *groups = "pqrs", *lines = "0123456789abcdef";
    const char *gp = strchr(groups, name[8]), *lp = strchr(lines, name[9]);
    if (!gp || !lp) return name;
    int unit = (int)(gp - groups) * 16 + (int)(lp - lines);
    char state[128], buf[256], path[128];
    snprintf(state, sizeof state, "/tmp/.cedar-pty-%u/%02x", (unsigned)getuid(), unit);
    FILE *f = fopen(state, "r");
    if (!f) return name;
    if (!fgets(buf, sizeof buf, f)) { fclose(f); return name; }
    fclose(f);
    int pid;
    if (sscanf(buf, "%d %127s", &pid, path) != 2) return name;
    snprintf(out, outsz, "%s", path);
    return out;
}

int main(int argc, char **argv)
{
    const char *tty = NULL, *pty = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) tty = argv[++i];
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) pty = argv[++i];
        else if (!strcmp(argv[i], "-f") && i + 1 < argc) {
            const char *assignment = argv[++i];
            if (strchr(assignment, '=')) putenv((char *)assignment);
        } else if (!strcmp(argv[i], "-C")) {
            /* The original uses this for console/utmp bookkeeping, which is
               neither meaningful nor desirable in the portable terminal. */
        }
    }
    (void)pty;
    if (!tty || !pty) {
        fprintf(stderr, "usage is: LocalShell -p ptyName -t ttyName [-C]\n");
        return 1;
    }

    char resolved[128];
    tty = resolve_tty(tty, resolved, sizeof resolved);

    setsid();
    int fd = open(tty, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "LocalShell: can't open %s: %s\n", tty, strerror(errno));
        return 1;
    }
    ioctl(fd, TIOCSCTTY, 0);
    dup2(fd, 0);
    dup2(fd, 1);
    dup2(fd, 2);
    if (fd > 2) close(fd);

    const char *shell = getenv("SHELL");
    if (!shell || !*shell) shell = "/bin/sh";
    const char *base = strrchr(shell, '/');
    base = base ? base + 1 : shell;
    execl(shell, base, (char *)NULL);
    execl("/bin/sh", "sh", (char *)NULL);
    fprintf(stderr, "LocalShell: can't exec shell: %s\n", strerror(errno));
    return 1;
}
