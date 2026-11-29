/* pimid-run -- runs one program inside the guest, as a run request describes it.
 *
 * Usage: pimid-run <request file>
 *
 * The request (written by guest/run/pimid-guest, read from the QEMU firmware
 * configuration by /init) is a text file of "key value" lines:
 *   PIMID_RUN 1        first line
 *   prog <path>        the program (a path inside the guest)
 *   arg <value>        one argument, in order (the value is the rest of the line)
 *   env <NAME=VALUE>   one environment entry, in order; the program gets these
 *                      and nothing else
 *   roi wrap|program   wrap: this tool brackets the program with PIMID's ROI
 *                      markers (for a program that has none); program: the
 *                      program marks its own region, and if it exits inside it
 *                      (it failed before roi_end), this tool closes the region
 *                      at its exit (the simulator ignores the close otherwise)
 *   cwd <dir>          working directory (default /)
 *   end                last line
 * The program's standard output and error go to /tmp/pimid.stdout and
 * /tmp/pimid.stderr (files, never a terminal), standard input is /dev/null.
 * Exit status: the program's, 128 + signal if it was killed, 126 if it could
 * not start, 2 for a malformed request. Prints nothing while the program runs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define ZSIM_MAGIC_OP_ROI_BEGIN 1025
#define ZSIM_MAGIC_OP_ROI_END   1026
#define ZSIM_MAGIC_OP_SYS_ROI_CLOSE 3097   /* closes a region the program left open (OS mode) */
#define MAXV 4096

static inline void magic_op(unsigned long op) {
    __asm__ __volatile__("" ::: "memory");
    __asm__ __volatile__("xchg %%rcx, %%rcx;" : : "c"(op));
    __asm__ __volatile__("" ::: "memory");
}

static char* dupstr(const char* s) {
    char* d = strdup(s);
    if (!d) { perror("pimid-run"); exit(2); }
    return d;
}

int main(int argc, char** argv) {
    if (argc != 2) { fprintf(stderr, "usage: pimid-run <request file>\n"); return 2; }
    FILE* f = fopen(argv[1], "r");
    if (!f) { fprintf(stderr, "pimid-run: %s: %s\n", argv[1], strerror(errno)); return 2; }
    static char* av[MAXV];
    static char* ev[MAXV];
    int na = 1, ne = 0, wrap = -1, header = 0, end = 0;
    char* prog = NULL;
    const char* cwd = "/";
    static char line[65536];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        if (n && line[n - 1] == '\n') line[--n] = '\0';
        char* sp = strchr(line, ' ');
        const char* val = sp ? sp + 1 : "";
        if (sp) *sp = '\0';
        if (!header) {
            if (strcmp(line, "PIMID_RUN") != 0 || strcmp(val, "1") != 0) {
                fprintf(stderr, "pimid-run: not a run request (first line)\n");
                return 2;
            }
            header = 1;
        } else if (!strcmp(line, "prog")) prog = dupstr(val);
        else if (!strcmp(line, "arg")) { if (na >= MAXV - 1) return 2; av[na++] = dupstr(val); }
        else if (!strcmp(line, "env")) { if (ne >= MAXV - 1) return 2; ev[ne++] = dupstr(val); }
        else if (!strcmp(line, "roi")) wrap = !strcmp(val, "wrap") ? 1 : !strcmp(val, "program") ? 0 : -2;
        else if (!strcmp(line, "cwd")) cwd = dupstr(val);
        else if (!strcmp(line, "prog_file")) { /* /init copied it to /pimid-guest */ }
        else if (!strcmp(line, "end")) { end = 1; break; }
        else { fprintf(stderr, "pimid-run: unknown request line '%s'\n", line); return 2; }
    }
    fclose(f);
    if (!header || !end || !prog || wrap < 0) {
        fprintf(stderr, "pimid-run: incomplete request (header %d, end %d, prog %s, roi %d)\n",
                header, end, prog ? prog : "-", wrap);
        return 2;
    }
    av[0] = prog;
    av[na] = NULL;
    ev[ne] = NULL;

    if (wrap) magic_op(ZSIM_MAGIC_OP_ROI_BEGIN);
    pid_t pid = fork();
    if (pid == 0) {
        int in = open("/dev/null", O_RDONLY);
        int out = open("/tmp/pimid.stdout", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int err = open("/tmp/pimid.stderr", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (in < 0 || out < 0 || err < 0) _exit(126);
        dup2(in, 0); dup2(out, 1); dup2(err, 2);
        if (in > 2) close(in);
        if (out > 2) close(out);
        if (err > 2) close(err);
        if (chdir(cwd) != 0) _exit(126);
        execve(prog, av, ev);
        dprintf(2, "pimid-run: cannot start %s: %s\n", prog, strerror(errno));
        _exit(126);
    }
    int st = 0;
    if (pid > 0) while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    if (wrap) magic_op(ZSIM_MAGIC_OP_ROI_END);
    else magic_op(ZSIM_MAGIC_OP_SYS_ROI_CLOSE);   /* the program's exit: its region, if still open, ends here */
    if (pid < 0) { perror("pimid-run: fork"); return 126; }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return 126;
}
