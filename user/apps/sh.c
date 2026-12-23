// FILE: user/apps/sh.c
// Interactive vOS Shell (/bin/sh) linked against RV64 musl libc

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#define SYS_wait4     260
#define SYS_vos_spawn 400

static inline long vos_spawn(const char *path, const char *const *argv)
{
    register long a0 __asm__("a0") = (long)path;
    register long a1 __asm__("a1") = (long)argv;
    register long a7 __asm__("a7") = SYS_vos_spawn;
    __asm__ __volatile__("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    return a0;
}

static inline long vos_wait4(int pid, int *wstatus)
{
    register long a0 __asm__("a0") = pid;
    register long a1 __asm__("a1") = (long)wstatus;
    register long a2 __asm__("a2") = 0;
    register long a3 __asm__("a3") = 0;
    register long a7 __asm__("a7") = SYS_wait4;
    __asm__ __volatile__("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a3), "r"(a7) : "memory");
    return a0;
}

static void cmd_help(void)
{
    printf("vOS Shell built-ins:\n");
    printf("  help                 Show this help message\n");
    printf("  ls [path]            List directory entries (default: /)\n");
    printf("  cat <path>           Print file contents\n");
    printf("  echo <text>          Print text (supports '> <file>')\n");
    printf("  uname                Print system information\n");
    printf("  pid                  Print shell PID\n");
    printf("  clear                Clear terminal screen\n");
    printf("  <prog> or /bin/...   Spawn an ELF64 executable (e.g. l25_hello, musl_test)\n");
    printf("  exit                 Exit shell\n");
}

static void cmd_ls(const char *path)
{
    const char *target = (path && path[0]) ? path : "/";
    DIR *dir = opendir(target);
    if (!dir) {
        printf("ls: cannot open '%s'\n", target);
        return;
    }
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        const char *suffix = (de->d_type == DT_DIR) ? "/" : "";
        printf("%s%s\n", de->d_name, suffix);
    }
    closedir(dir);
}

static void cmd_cat(const char *path)
{
    if (!path || !path[0]) {
        printf("cat: missing file operand\n");
        return;
    }
    FILE *fp = fopen(path, "r");
    if (!fp) {
        printf("cat: cannot open '%s'\n", path);
        return;
    }
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        fwrite(buf, 1, n, stdout);
    }
    printf("\n");
    fclose(fp);
}

static void cmd_echo(char *args)
{
    if (!args) {
        printf("\n");
        return;
    }
    char *redir = strchr(args, '>');
    if (redir) {
        *redir = '\0';
        char *end = redir - 1;
        while (end >= args && (*end == ' ' || *end == '\t')) {
            *end-- = '\0';
        }
        char *path = redir + 1;
        while (*path == ' ' || *path == '\t') {
            path++;
        }
        FILE *fp = fopen(path, "w");
        if (!fp) {
            printf("echo: cannot open '%s' for writing\n", path);
            return;
        }
        fprintf(fp, "%s", args);
        fclose(fp);
        return;
    }
    printf("%s\n", args);
}

static void cmd_uname(void)
{
    struct utsname uts;
    if (uname(&uts) == 0) {
        printf("%s %s %s %s\n", uts.sysname, uts.nodename, uts.release, uts.machine);
    }
}

static void cmd_exec(const char *cmd, char *rest)
{
    char path[128];
    if (cmd[0] == '/') {
        snprintf(path, sizeof(path), "%s", cmd);
    } else {
        snprintf(path, sizeof(path), "/bin/%s", cmd);
    }

    const char *argv[16];
    int argc = 0;
    argv[argc++] = path;

    char *p = rest;
    while (p && *p && argc < 15) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p) {
            *p++ = '\0';
        }
    }
    argv[argc] = NULL;

    long child = vos_spawn(path, argv);
    if (child <= 0) {
        printf("sh: command not found: %s\n", cmd);
        return;
    }

    int wstatus = 0;
    vos_wait4((int)child, &wstatus);
    int code = (wstatus >> 8) & 0xff;
    if (code != 0) {
        printf("[exit %d]\n", code);
    }
}

int main(void)
{
    printf("\n=== vOS Interactive Shell (/bin/sh) ===\n");
    printf("Type 'help' for built-in commands or 'l25_hello' to run the L25 app.\n");

    char line[256];
    for (;;) {
        printf("vOS> ");
        fflush(stdout);

        if (!fgets(line, sizeof(line), stdin)) {
            printf("\n");
            break;
        }

        // Strip trailing newline/carriage return
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }

        // Skip leading whitespace
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            continue;
        }

        // Split first token and remainder
        char *arg = p;
        while (*arg && *arg != ' ' && *arg != '\t') {
            arg++;
        }
        if (*arg) {
            *arg++ = '\0';
            while (*arg == ' ' || *arg == '\t') {
                arg++;
            }
            if (*arg == '\0') {
                arg = NULL;
            }
        } else {
            arg = NULL;
        }

        if (strcmp(p, "exit") == 0 || strcmp(p, "quit") == 0) {
            break;
        } else if (strcmp(p, "help") == 0) {
            cmd_help();
        } else if (strcmp(p, "ls") == 0) {
            cmd_ls(arg);
        } else if (strcmp(p, "cat") == 0) {
            cmd_cat(arg);
        } else if (strcmp(p, "echo") == 0) {
            cmd_echo(arg);
        } else if (strcmp(p, "uname") == 0) {
            cmd_uname();
        } else if (strcmp(p, "pid") == 0) {
            printf("%d\n", getpid());
        } else if (strcmp(p, "clear") == 0) {
            printf("\x1b[2J\x1b[H");
        } else {
            cmd_exec(p, arg);
        }
    }

    printf("[SH] bye\n");
    return 0;
}
