// FILE: user/apps/vsh.c
// Minimal first-party shell (/bin/vsh; Bash is the system shell) linked against musl libc
// Supports pipelines (|), redirection (<, >, >>), PATH lookup, export/env, and POSIX FS built-ins.

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#define SYS_wait4        260
#define SYS_vos_spawn_ex 401

#define MAX_ENVS   16
#define MAX_STAGES 8
#define MAX_ARGS   32

static char env_store[MAX_ENVS][128];
static int env_count = 0;

static inline long vos_spawn_ex(const char *path, const char *const *argv,
                                const char *const *envp)
{
    return syscall(SYS_vos_spawn_ex, path, argv, envp);
}

static inline long vos_wait4(int pid, int *wstatus)
{
    return syscall(SYS_wait4, pid, wstatus, 0, 0);
}

// ===== Environment Variable Management =====

static const char *sh_getenv(const char *key)
{
    size_t klen = strlen(key);
    for (int i = 0; i < env_count; i++) {
        if (strncmp(env_store[i], key, klen) == 0 && env_store[i][klen] == '=') {
            return env_store[i] + klen + 1;
        }
    }
    return NULL;
}

static void sh_setenv_kv(const char *kv)
{
    const char *eq = strchr(kv, '=');
    if (!eq || eq == kv) {
        return;
    }
    size_t klen = (size_t)(eq - kv);
    for (int i = 0; i < env_count; i++) {
        if (strncmp(env_store[i], kv, klen) == 0 && env_store[i][klen] == '=') {
            snprintf(env_store[i], sizeof(env_store[i]), "%s", kv);
            return;
        }
    }
    if (env_count < MAX_ENVS) {
        snprintf(env_store[env_count], sizeof(env_store[env_count]), "%s", kv);
        env_count++;
    }
}

static void sh_build_envp(const char *envp[MAX_ENVS + 1])
{
    for (int i = 0; i < env_count; i++) {
        envp[i] = env_store[i];
    }
    envp[env_count] = NULL;
}

// ===== Built-in Commands =====

static void cmd_help(void)
{
    printf("vOS Shell built-ins:\n");
    printf("  help                 Show this help message\n");
    printf("  pwd                  Print current working directory\n");
    printf("  cd [path]            Change current working directory (default: /)\n");
    printf("  ls [path]            List directory entries (default: .)\n");
    printf("  mkdir <path>         Create a directory\n");
    printf("  rm <path>            Remove a file\n");
    printf("  rmdir <path>         Remove an empty directory\n");
    printf("  mv <old> <new>       Rename or move a file/directory\n");
    printf("  stat <path>          Show file/directory metadata\n");
    printf("  cat [path...]        Print file(s) or stdin\n");
    printf("  echo [text...]       Print text\n");
    printf("  export KEY=VAL       Set an environment variable\n");
    printf("  env                  Print environment variables\n");
    printf("  uname                Print system information\n");
    printf("  pid                  Print shell PID\n");
    printf("  clear                Clear terminal screen\n");
    printf("  <prog> | <prog>      Run commands with pipelines and <, >, >> redirection\n");
    printf("  exit                 Exit shell\n");
}

static void cmd_pwd(void)
{
    char buf[256];
    if (getcwd(buf, sizeof(buf))) {
        printf("%s\n", buf);
    } else {
        printf("pwd: error (%d)\n", errno);
    }
}

static void cmd_cd(int argc, char **argv)
{
    const char *target = (argc >= 2 && argv[1][0]) ? argv[1] : "/";
    if (chdir(target) != 0) {
        printf("cd: cannot enter '%s' (errno=%d)\n", target, errno);
    }
}

static void cmd_mkdir(int argc, char **argv)
{
    if (argc < 2) {
        printf("mkdir: missing operand\n");
        return;
    }
    if (mkdir(argv[1], 0755) != 0) {
        printf("mkdir: cannot create '%s' (errno=%d)\n", argv[1], errno);
    }
}

static void cmd_rm(int argc, char **argv)
{
    if (argc < 2) {
        printf("rm: missing operand\n");
        return;
    }
    if (unlink(argv[1]) != 0) {
        printf("rm: cannot remove '%s' (errno=%d)\n", argv[1], errno);
    }
}

static void cmd_rmdir(int argc, char **argv)
{
    if (argc < 2) {
        printf("rmdir: missing operand\n");
        return;
    }
    if (rmdir(argv[1]) != 0) {
        printf("rmdir: cannot remove '%s' (errno=%d)\n", argv[1], errno);
    }
}

static void cmd_mv(int argc, char **argv)
{
    if (argc < 3) {
        printf("mv: usage: mv <old> <new>\n");
        return;
    }
    if (rename(argv[1], argv[2]) != 0) {
        printf("mv: cannot move '%s' to '%s' (errno=%d)\n", argv[1], argv[2], errno);
    }
}

static void cmd_stat(int argc, char **argv)
{
    if (argc < 2) {
        printf("stat: missing operand\n");
        return;
    }
    struct stat st;
    if (stat(argv[1], &st) != 0) {
        printf("stat: cannot stat '%s' (errno=%d)\n", argv[1], errno);
        return;
    }
    const char *kind = S_ISDIR(st.st_mode) ? "dir" :
                       S_ISCHR(st.st_mode) ? "chardev" : "file";
    printf("%s: type=%s ino=%lu size=%ld\n",
           argv[1], kind, (unsigned long)st.st_ino, (long)st.st_size);
}

static void cmd_ls(int argc, char **argv)
{
    const char *target = (argc >= 2 && argv[1][0]) ? argv[1] : ".";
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

static void cmd_cat(int argc, char **argv)
{
    char buf[256];
    if (argc < 2) {
        ssize_t n;
        while ((n = read(STDIN_FILENO, buf, sizeof(buf))) > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
        }
        return;
    }
    for (int i = 1; i < argc; i++) {
        FILE *fp = fopen(argv[i], "r");
        if (!fp) {
            printf("cat: cannot open '%s'\n", argv[i]);
            continue;
        }
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
            fwrite(buf, 1, n, stdout);
        }
        fclose(fp);
    }
}

static void cmd_echo(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (i > 1) {
            putchar(' ');
        }
        fputs(argv[i], stdout);
    }
    putchar('\n');
}

static void cmd_export(int argc, char **argv)
{
    if (argc < 2) {
        for (int i = 0; i < env_count; i++) {
            printf("%s\n", env_store[i]);
        }
        return;
    }
    for (int i = 1; i < argc; i++) {
        if (!strchr(argv[i], '=')) {
            printf("export: expected KEY=VAL, got '%s'\n", argv[i]);
            continue;
        }
        sh_setenv_kv(argv[i]);
    }
}

static void cmd_env(void)
{
    for (int i = 0; i < env_count; i++) {
        printf("%s\n", env_store[i]);
    }
}

static void cmd_uname(void)
{
    struct utsname uts;
    if (uname(&uts) == 0) {
        printf("%s %s %s %s\n", uts.sysname, uts.nodename, uts.release, uts.machine);
    }
}

static bool is_builtin(const char *cmd)
{
    return strcmp(cmd, "help") == 0 ||
           strcmp(cmd, "pwd") == 0 ||
           strcmp(cmd, "cd") == 0 ||
           strcmp(cmd, "ls") == 0 ||
           strcmp(cmd, "mkdir") == 0 ||
           strcmp(cmd, "rm") == 0 ||
           strcmp(cmd, "rmdir") == 0 ||
           strcmp(cmd, "mv") == 0 ||
           strcmp(cmd, "stat") == 0 ||
           strcmp(cmd, "cat") == 0 ||
           strcmp(cmd, "echo") == 0 ||
           strcmp(cmd, "export") == 0 ||
           strcmp(cmd, "env") == 0 ||
           strcmp(cmd, "uname") == 0 ||
           strcmp(cmd, "pid") == 0 ||
           strcmp(cmd, "clear") == 0;
}

static void run_builtin(int argc, char **argv)
{
    const char *cmd = argv[0];
    if (strcmp(cmd, "help") == 0) {
        cmd_help();
    } else if (strcmp(cmd, "pwd") == 0) {
        cmd_pwd();
    } else if (strcmp(cmd, "cd") == 0) {
        cmd_cd(argc, argv);
    } else if (strcmp(cmd, "ls") == 0) {
        cmd_ls(argc, argv);
    } else if (strcmp(cmd, "mkdir") == 0) {
        cmd_mkdir(argc, argv);
    } else if (strcmp(cmd, "rm") == 0) {
        cmd_rm(argc, argv);
    } else if (strcmp(cmd, "rmdir") == 0) {
        cmd_rmdir(argc, argv);
    } else if (strcmp(cmd, "mv") == 0) {
        cmd_mv(argc, argv);
    } else if (strcmp(cmd, "stat") == 0) {
        cmd_stat(argc, argv);
    } else if (strcmp(cmd, "cat") == 0) {
        cmd_cat(argc, argv);
    } else if (strcmp(cmd, "echo") == 0) {
        cmd_echo(argc, argv);
    } else if (strcmp(cmd, "export") == 0) {
        cmd_export(argc, argv);
    } else if (strcmp(cmd, "env") == 0) {
        cmd_env();
    } else if (strcmp(cmd, "uname") == 0) {
        cmd_uname();
    } else if (strcmp(cmd, "pid") == 0) {
        printf("%d\n", getpid());
    } else if (strcmp(cmd, "clear") == 0) {
        printf("\x1b[2J\x1b[H");
    }
}

// ===== Command Resolution & Pipeline Execution =====

static bool resolve_command(const char *cmd, char *out_path, size_t out_size)
{
    if (strchr(cmd, '/')) {
        snprintf(out_path, out_size, "%s", cmd);
        struct stat st;
        return stat(out_path, &st) == 0 && !S_ISDIR(st.st_mode);
    }

    const char *path_env = sh_getenv("PATH");
    if (!path_env || !path_env[0]) {
        path_env = "/bin";
    }

    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0 && dlen + 1 + strlen(cmd) + 1 <= out_size) {
            memcpy(out_path, p, dlen);
            out_path[dlen] = '/';
            strcpy(out_path + dlen + 1, cmd);
            struct stat st;
            if (stat(out_path, &st) == 0 && !S_ISDIR(st.st_mode)) {
                return true;
            }
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    return false;
}

struct stage {
    char *argv[MAX_ARGS];
    int argc;
    const char *in_file;
    const char *out_file;
    bool out_append;
};

static bool parse_stage(char *seg, struct stage *st)
{
    memset(st, 0, sizeof(*st));
    char *p = seg;

    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }

        if (*p == '<' || *p == '>') {
            bool is_in = (*p == '<');
            bool is_append = false;
            p++;
            if (!is_in && *p == '>') {
                is_append = true;
                p++;
            }
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (*p == '\0') {
                printf("sh: missing redirection target\n");
                return false;
            }
            char *target = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '<' && *p != '>') {
                p++;
            }
            if (*p) {
                *p++ = '\0';
            }
            if (is_in) {
                st->in_file = target;
            } else {
                st->out_file = target;
                st->out_append = is_append;
            }
            continue;
        }

        if (st->argc >= MAX_ARGS - 1) {
            break;
        }
        char *tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '<' && *p != '>') {
            p++;
        }
        char saved = *p;
        *p = '\0';
        st->argv[st->argc++] = tok;
        if (saved == '<' || saved == '>') {
            bool is_in = (saved == '<');
            bool is_append = false;
            p++;
            if (!is_in && *p == '>') {
                is_append = true;
                p++;
            }
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (!*p) {
                return false;
            }
            char *target = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '<' && *p != '>') {
                p++;
            }
            char rsaved = *p;
            *p = '\0';
            if (is_in) {
                st->in_file = target;
            } else {
                st->out_file = target;
                st->out_append = is_append;
            }
            if (rsaved != '\0') {
                p++;
            }
        } else if (saved != '\0') {
            p++;
        }
    }

    st->argv[st->argc] = NULL;
    return st->argc > 0;
}

static bool execute_line(char *line)
{
    struct stage stages[MAX_STAGES];
    int nstages = 0;

    char *seg = line;
    while (seg && nstages < MAX_STAGES) {
        char *bar = strchr(seg, '|');
        if (bar) {
            *bar = '\0';
        }
        if (!parse_stage(seg, &stages[nstages])) {
            if (nstages > 0) {
                printf("sh: invalid empty pipeline stage\n");
            }
            return false;
        }
        nstages++;
        seg = bar ? (bar + 1) : NULL;
    }

    if (nstages == 0) {
        return false;
    }

    if (nstages == 1 &&
        (strcmp(stages[0].argv[0], "exit") == 0 || strcmp(stages[0].argv[0], "quit") == 0)) {
        return true;
    }

    int saved_in = dup(STDIN_FILENO);
    int saved_out = dup(STDOUT_FILENO);
    int prev_read_fd = -1;
    int child_pids[MAX_STAGES];
    int nchildren = 0;

    const char *envp[MAX_ENVS + 1];
    sh_build_envp(envp);

    for (int i = 0; i < nstages; i++) {
        struct stage *st = &stages[i];
        int pipe_fds[2] = {-1, -1};
        if (i + 1 < nstages) {
            if (pipe(pipe_fds) != 0) {
                printf("sh: pipe failed (errno=%d)\n", errno);
                break;
            }
        }

        int in_fd = prev_read_fd;
        int out_fd = (i + 1 < nstages) ? pipe_fds[1] : -1;
        bool own_in = false;
        bool own_out = false;

        if (st->in_file) {
            int fd = open(st->in_file, O_RDONLY);
            if (fd < 0) {
                printf("sh: cannot open '%s' for reading (errno=%d)\n", st->in_file, errno);
                if (pipe_fds[0] >= 0) close(pipe_fds[0]);
                if (pipe_fds[1] >= 0) close(pipe_fds[1]);
                break;
            }
            if (in_fd >= 0) {
                close(in_fd);
            }
            in_fd = fd;
            own_in = true;
        }

        if (st->out_file) {
            int oflags = O_WRONLY | O_CREAT | (st->out_append ? O_APPEND : O_TRUNC);
            int fd = open(st->out_file, oflags, 0644);
            if (fd < 0) {
                printf("sh: cannot open '%s' for writing (errno=%d)\n", st->out_file, errno);
                if (own_in) close(in_fd);
                if (pipe_fds[0] >= 0) close(pipe_fds[0]);
                if (pipe_fds[1] >= 0) close(pipe_fds[1]);
                break;
            }
            if (out_fd >= 0) {
                close(out_fd);
            }
            out_fd = fd;
            own_out = true;
        }

        fflush(stdout);
        if (in_fd >= 0) {
            dup2(in_fd, STDIN_FILENO);
        }
        if (out_fd >= 0) {
            dup2(out_fd, STDOUT_FILENO);
        }

        if (is_builtin(st->argv[0])) {
            if (nstages > 1) {
                pid_t bpid = fork();
                if (bpid == 0) {
                    if (pipe_fds[0] >= 0) close(pipe_fds[0]);
                    close(saved_in);
                    close(saved_out);
                    run_builtin(st->argc, st->argv);
                    fflush(stdout);
                    _exit(0);
                } else if (bpid > 0) {
                    child_pids[nchildren++] = (int)bpid;
                } else {
                    dup2(saved_out, STDOUT_FILENO);
                    printf("sh: fork failed (errno=%d)\n", errno);
                }
            } else {
                run_builtin(st->argc, st->argv);
                fflush(stdout);
            }
        } else {
            char exec_path[128];
            if (!resolve_command(st->argv[0], exec_path, sizeof(exec_path))) {
                dup2(saved_out, STDOUT_FILENO);
                printf("sh: command not found: %s\n", st->argv[0]);
            } else {
                const char *spawn_argv[MAX_ARGS];
                spawn_argv[0] = exec_path;
                for (int a = 1; a < st->argc; a++) {
                    spawn_argv[a] = st->argv[a];
                }
                spawn_argv[st->argc] = NULL;
                long pid = vos_spawn_ex(exec_path, spawn_argv, envp);
                if (pid <= 0) {
                    dup2(saved_out, STDOUT_FILENO);
                    printf("sh: failed to spawn '%s' (err=%ld)\n", exec_path, pid);
                } else {
                    child_pids[nchildren++] = (int)pid;
                }
            }
        }

        // Restore Shell stdin/stdout and close consumed pipe/redirection ends
        dup2(saved_in, STDIN_FILENO);
        dup2(saved_out, STDOUT_FILENO);

        if (in_fd >= 0) {
            close(in_fd);
        }
        if (out_fd >= 0) {
            close(out_fd);
        }
        (void)own_in;
        (void)own_out;

        prev_read_fd = pipe_fds[0];
    }

    if (prev_read_fd >= 0) {
        close(prev_read_fd);
    }
    close(saved_in);
    close(saved_out);

    for (int i = 0; i < nchildren; i++) {
        int wstatus = 0;
        vos_wait4(child_pids[i], &wstatus);
        tcsetpgrp(STDIN_FILENO, getpgrp()); // Reclaim the terminal from a job-control shell
        int code = (wstatus >> 8) & 0xff;
        if (code != 0 && nstages == 1) {
            printf("[exit %d]\n", code);
        }
    }

    return false;
}

int main(void)
{
    // This shell shares its process group with init, so it must survive terminal signals.
    // Spawned programs start with default dispositions.
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);

    sh_setenv_kv("PATH=/usr/vos/bin:/bin"); // First-party tools before BusyBox
    sh_setenv_kv("HOME=/home");
    sh_setenv_kv("TERM=xterm"); // One of the terminfo fallbacks built into ncurses

    printf("\n=== vOS Interactive Shell (vsh) ===\n");
    printf("Type 'help' for built-in commands or 'vlang_hello' to run the vLang app.\n");

    char line[512];
    for (;;) {
        printf("vOS> ");
        fflush(stdout);

        if (!fgets(line, sizeof(line), stdin)) {
            printf("\n");
            break;
        }

        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }

        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            continue;
        }

        if (execute_line(p)) {
            break;
        }
    }

    printf("[SH] bye\n");
    return 0;
}
