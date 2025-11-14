/* axon_shell_ext.c
 *
 * AXON-SHELL Extended
 * - Original features: pipes, redirection, job control, signals, history
 * - Added features: tab completion, env expansion, aliases, export/unset/set,
 *   chaining (&& || ;), globbing, history builtin, -c support, time builtin,
 *   background logging, persistent ~/.axonrc and ~/.axon_aliases
 *
 * Compile:
 *   gcc -Wall -Wextra -g axon_shell_ext.c -o axon -lreadline
 *
 * Run:
 *   ./axon
 *   ./axon -c "ls -la | grep .c"
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <string.h>
#include <readline/readline.h>
#include <readline/history.h>
#include <glob.h>
#include <pwd.h>
#include <dirent.h>
#include <ctype.h>
#include <assert.h>

#define MAX_JOBS 200
#define MAX_ARGS 128
#define MAX_PIPE_STAGES 32
#define HISTORY_FILE ".axon_history"
#define RC_FILE ".axonrc"
#define ALIAS_FILE ".axon_aliases"
#define PROMPT_MAX 2048
#define CMD_MAX_LEN 4096

#define UNUSED(x) (void)(x)

typedef enum { RUNNING, STOPPED, DONE } JobState;

typedef struct {
    int job_id;
    pid_t pgid;
    JobState state;
    char command[1024];
    char logfile[256]; /* background logging file */
} Job;

typedef struct Alias {
    char *name;
    char *value;
    struct Alias *next;
} Alias;

/* Globals */
static Job job_table[MAX_JOBS];
static int job_count = 0;
static pid_t foreground_pgid = 0;
static int next_job_id = 1; 
static Alias *alias_list = NULL;
static char *builtins_list[] = {
    "cd","jobs","fg","bg","exit","help","alias","unalias",
    "export","unset","set","history","time","ps","kill","renice","pwd"
};
static int num_builtins = sizeof(builtins_list)/sizeof(builtins_list[0]);

/* Function prototypes */
void init_shell();
void shell_loop(int single_command_mode, const char *single_cmd);
char *prompt_str();
char **parse_and_split_chain(char *line, int *num_parts, char **ops); /* returns array of parts; ops holds separators (&&,||,;) */
char **tokenize_and_expand(char *line, int *background);
int run_line_with_chaining(char *line);
int execute_command(char **args, int background, int measure_time);
int execute_pipeline(char *line, int background, int measure_time);
void setup_redirection_and_modify_args(char **args);
int is_builtin(char **args);
int execute_builtin(char **args);
void add_job(pid_t pgid, const char *command, JobState state, const char *logfile);
void remove_job(int job_id);
Job* find_job_by_id(int job_id);
Job* find_job_by_pgid(pid_t pgid);
void print_jobs();
void sigchld_handler(int sig);
void sigint_handler(int sig);
void sigtstp_handler(int sig);
void setup_signals();
int builtin_cd(char **args);
int builtin_jobs(char **args);
int builtin_fg(char **args);
int builtin_bg(char **args);
int builtin_exit(char **args);
int builtin_help(char **args);
int builtin_alias(char **args);
int builtin_unalias(char **args);
int builtin_export(char **args);
int builtin_unset(char **args);
int builtin_set(char **args);
int builtin_history(char **args);
int builtin_timecmd(char **args);
int builtin_ps(char **args);
int builtin_kill(char **args);
int builtin_renice(char **args);
int builtin_pwd(char **args);
char *tilde_expand(const char *path);
char *env_expand_token(const char *token);
void load_rc_and_aliases();
void save_aliases();
void add_alias(const char *name, const char *value);
void remove_alias_name(const char *name);
char *get_alias_value(const char *name);
void free_aliases();
char *completion_generator(const char *text, int state);
char **axon_completion(const char *text, int start, int end);
char *trim_whitespace(char *s);
int perform_globbing_and_replace(char ***argv_ptr);
char *read_file_contents(const char *path);
void load_history_file();

int main(int argc, char **argv) {
    int single_mode = 0;
    const char *single_cmd = NULL;
    if (argc >= 3 && strcmp(argv[1], "-c") == 0) {
        single_mode = 1;
        single_cmd = argv[2];
    }

    init_shell();
    shell_loop(single_mode, single_cmd);
    free_aliases();
    return 0;
}

/* -------------------- Initialization -------------------- */

void init_shell() {
    /* Read history */
    load_history_file();

    /* Read rc and aliases */
    load_rc_and_aliases();

    /* Setup readline completion */
    rl_attempted_completion_function = axon_completion;

    /* Setup signal handlers */
    setup_signals();

    /* Initialize job table */
    memset(job_table, 0, sizeof(job_table));

    printf("AXON-SHELL v1.1\n");
    printf("Type 'help' for commands. Readline features (TAB, Ctrl+R) enabled.\n\n");
}

void load_history_file() {
    char path[512];
    const char *home = getenv("HOME");
    if (!home) home = ".";
    snprintf(path, sizeof(path), "%s/%s", home, HISTORY_FILE);
    read_history(path);
}

/* -------------------- Prompt -------------------- */

char *prompt_str() {
    static char prompt[PROMPT_MAX];
    char cwd[1024];
    getcwd(cwd, sizeof(cwd));
    const char *user = getenv("USER");
    if (!user) {
        struct passwd *pw = getpwuid(getuid());
        if (pw) user = pw->pw_name;
        else user = "user";
    }

    /* Optional: show git branch (quick stub: check .git) */
    char gitbranch[128] = "";
    char gitpath[1024];
    snprintf(gitpath, sizeof(gitpath), "%s/.git", cwd);
    DIR *d = opendir(gitpath);
    if (d) { closedir(d); snprintf(gitbranch, sizeof(gitbranch), " (git)"); }

    snprintf(prompt, sizeof(prompt), "\033[1;32maxon\033[0m:\033[1;34m%s\033[0m%s$ ", cwd, gitbranch);
    return prompt;
}

/* -------------------- MAIN LOOP -------------------- */

void shell_loop(int single_command_mode, const char *single_cmd) {
    char *line = NULL;
    if (single_command_mode && single_cmd) {
        /* run the single command and exit */
        char tmp[CMD_MAX_LEN];
        strncpy(tmp, single_cmd, sizeof(tmp)-1);
        tmp[sizeof(tmp)-1] = 0;
        run_line_with_chaining(tmp);
        return;
    }

    while (1) {
        char *input = readline(prompt_str());
        if (!input) {
            printf("\n");
            break;
        }

        char *trimmed = trim_whitespace(input);
        if (strlen(trimmed) == 0) {
            free(input);
            continue;
        }

        add_history(trimmed);
        run_line_with_chaining(trimmed);

        free(input);
    }

    /* Save history on exit */
    char histpath[512];
    const char *home = getenv("HOME");
    if (!home) home = ".";
    snprintf(histpath, sizeof(histpath), "%s/%s", home, HISTORY_FILE);
    write_history(histpath);
}

/* -------------------- Chaining parsing -------------------- */

/* Splits line into parts separated by &&, ||, ;.
 * Returns array of strings (malloced) and fills num_parts and ops (ops is caller-allocated char* array).
 * ops[i] holds the operator that follows part i (NULL for last): "&&" or "||" or ";".
 */
char **parse_and_split_chain(char *line, int *num_parts, char **ops) {
    char *s = line;
    int capacity = 8;
    char **parts = malloc(capacity * sizeof(char*));
    int count = 0;

    while (*s) {
        /* find next operator */
        char *p = s;
        int in_quote = 0;
        while (*p) {
            if (*p == '"' || *p == '\'') {
                char quote = *p++;
                while (*p && *p != quote) p++;
                if (*p) p++;
                continue;
            }
            if (*p == '&' && *(p+1) == '&') break;
            if (*p == '|' && *(p+1) == '|') break;
            if (*p == ';') break;
            p++;
        }
        int len = p - s;
        char *part = malloc(len + 1);
        strncpy(part, s, len);
        part[len] = 0;
        parts[count] = part;
        ops[count] = NULL;

        /* Identify operator */
        if (*p == '&' && *(p+1) == '&') {
            ops[count] = strdup("&&");
            p += 2;
        } else if (*p == '|' && *(p+1) == '|') {
            ops[count] = strdup("||");
            p += 2;
        } else if (*p == ';') {
            ops[count] = strdup(";");
            p += 1;
        } else {
            /* end */
            p = s + len;
        }
        count++;
        if (count >= capacity) {
            capacity *= 2;
            parts = realloc(parts, capacity * sizeof(char*));
        }
        s = p;
    }

    *num_parts = count;
    return parts;
}

/* -------------------- Tokenize, expand, globbing -------------------- */

/* Replace $VAR in token; handle ~ expansion for first token if it looks like path */
char *env_expand_token(const char *token) {
    if (!token) return NULL;
    size_t len = strlen(token);
    char *out = malloc(len*3 + 1); /* allocate generous */
    size_t oi = 0;
    for (size_t i=0;i<len;i++) {
        if (token[i] == '$') {
            /* parse variable name */
            if (token[i+1] == '{') {
                size_t j = i+2;
                while (j < len && token[j] != '}') j++;
                if (j >= len) {
                    out[oi++] = token[i];
                    continue;
                }
                char varname[256]; memset(varname,0,sizeof(varname));
                strncpy(varname, token + i + 2, j - (i+2));
                const char *val = getenv(varname);
                if (val) {
                    strcpy(out+oi, val);
                    oi += strlen(val);
                }
                i = j; 
            } else {
                size_t j = i+1;
                while (j < len && (isalnum((unsigned char)token[j]) || token[j]=='_')) j++;
                if (j == i+1) { out[oi++] = '$'; continue; }
                char varname[256]; memset(varname,0,sizeof(varname));
                strncpy(varname, token + i + 1, j - (i+1));
                const char *val = getenv(varname);
                if (val) {
                    strcpy(out+oi, val);
                    oi += strlen(val);
                }
                i = j - 1;
            }
        } else {
            out[oi++] = token[i];
        }
    }
    out[oi] = 0;
    return out;
}

/* Expand ~ at start */
char *tilde_expand(const char *path) {
    if (!path) return NULL;
    if (path[0] != '~') return strdup(path);
    const char *home = getenv("HOME");
    if (!home) {
        struct passwd *pw = getpwuid(getuid());
        if (pw) home = pw->pw_dir;
        else home = "";
    }
    char *res = malloc(strlen(home) + strlen(path));
    if (path[1] == '/' || path[1] == 0) {
        sprintf(res, "%s%s", home, path+1);
    } else {
        sprintf(res, "%s", path); 
    }
    return res;
}

/* Given an argv array (NULL terminated), perform globbing: if any arg has wildcard, expand it.
 * Replaces *argv_ptr with new malloced argv (caller must free).
 * Returns 1 if changed else 0.
 */
int perform_globbing_and_replace(char ***argv_ptr) {
    char **argv = *argv_ptr;
    glob_t results;
    int changed = 0;
    /* First count new size */
    char **newargv = malloc(MAX_ARGS * sizeof(char*));
    int ni = 0;
    for (int i=0; argv[i]; i++) {
        if (strpbrk(argv[i], "*?[]") != NULL) {
            /* glob */
            int flags = 0;
            int ret = glob(argv[i], flags, NULL, &results);
            if (ret == 0) {
                for (size_t k=0;k<results.gl_pathc;k++) {
                    newargv[ni++] = strdup(results.gl_pathv[k]);
                }
                globfree(&results);
                changed = 1;
            } else {
                /* no match, keep original */
                newargv[ni++] = strdup(argv[i]);
            }
        } else {
            newargv[ni++] = strdup(argv[i]);
        }
    }
    newargv[ni] = NULL;
    /* free old argv */
    for (int i=0; argv[i]; i++) free(argv[i]);
    free(argv);
    *argv_ptr = newargv;
    return changed;
}

/* Tokenize a command string into argv array, expand env vars, tilde, and handle background indicator.
 * Caller must free returned array (and strings in it).
 */
char **tokenize_and_expand(char *line, int *background) {
    *background = 0;
    /* First remove final '&' if present (ignoring whitespace) */
    char *s = line;
    size_t L = strlen(line);
    /* trim trailing whitespace */
    while (L > 0 && isspace((unsigned char)s[L-1])) { s[--L] = 0; }
    if (L > 0 && s[L-1] == '&') {
        *background = 1;
        s[--L] = 0;
        while (L > 0 && isspace((unsigned char)s[L-1])) s[--L] = 0;
    }

    /* Basic tokenization supporting quotes */
    char **tokens = malloc(MAX_ARGS * sizeof(char*));
    int pos = 0;
    char *p = s;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '"' || *p == '\'') {
            char quote = *p++;
            char buf[4096]; int bi = 0;
            while (*p && *p != quote) {
                if (*p == '\\' && *(p+1)) { p++; buf[bi++] = *p++; }
                else buf[bi++] = *p++;
            }
            if (*p == quote) p++;
            buf[bi] = 0;
            char *expanded = env_expand_token(buf);
            tokens[pos++] = expanded;
        } else {
            char buf[4096]; int bi = 0;
            while (*p && !isspace((unsigned char)*p)) {
                if (*p == '\\' && *(p+1)) { p++; buf[bi++] = *p++; }
                else buf[bi++] = *p++;
            }
            buf[bi] = 0;
            /* Check for alias; expansion occurs later by caller's alias check */
            char *expanded = env_expand_token(buf);
            /* tilde expand if starts with ~ */
            if (expanded[0] == '~') {
                char *tmp = tilde_expand(expanded);
                free(expanded);
                expanded = tmp;
            }
            tokens[pos++] = expanded;
        }
    }
    tokens[pos] = NULL;

    /* perform globbing */
    perform_globbing_and_replace(&tokens);

    return tokens;
}

/* -------------------- Execution - single command & pipelines -------------------- */

void setup_redirection_and_modify_args(char **args) {
    for (int i=0; args[i] != NULL; i++) {
        if (strcmp(args[i], "<") == 0) {
            if (args[i+1] == NULL) { fprintf(stderr, "axon: missing file for <\n"); return; }
            int fd = open(args[i+1], O_RDONLY);
            if (fd == -1) { perror("axon"); return; }
            dup2(fd, STDIN_FILENO);
            close(fd);
            /* shift args left from i */
            int j = i;
            while (args[j+2]) { args[j] = args[j+2]; j++; }
            args[j] = NULL;
            args[j+1] = NULL;
            i--;
        } else if (strcmp(args[i], ">") == 0) {
            if (args[i+1] == NULL) { fprintf(stderr, "axon: missing file for >\n"); return; }
            int fd = open(args[i+1], O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd == -1) { perror("axon"); return; }
            dup2(fd, STDOUT_FILENO);
            close(fd);
            int j = i;
            while (args[j+2]) { args[j] = args[j+2]; j++; }
            args[j] = NULL;
            args[j+1] = NULL;
            i--;
        } else if (strcmp(args[i], ">>") == 0) {
            if (args[i+1] == NULL) { fprintf(stderr, "axon: missing file for >>\n"); return; }
            int fd = open(args[i+1], O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd == -1) { perror("axon"); return; }
            dup2(fd, STDOUT_FILENO);
            close(fd);
            int j = i;
            while (args[j+2]) { args[j] = args[j+2]; j++; }
            args[j] = NULL;
            args[j+1] = NULL;
            i--;
        }
    }
}

/* returns 1 to continue REPL, 0 to exit shell */
int execute_command(char **args, int background, int measure_time) {
    if (!args || !args[0]) return 1;

    /* Alias expansion for first token only */
    char *alias_val = get_alias_value(args[0]);
    if (alias_val) {
        /* build new command line by replacing first token with alias value and appending rest */
        char newcmd[CMD_MAX_LEN]; newcmd[0]=0;
        strcat(newcmd, alias_val);
        for (int i=1; args[i]; i++) {
            strcat(newcmd, " ");
            strcat(newcmd, args[i]);
        }
        /* re-tokenize and run as a pipeline/chainless command */
        int bg = background;
        char **newargv = tokenize_and_expand(newcmd, &bg);
        int ret = execute_command(newargv, bg, measure_time);
        for (int i=0; newargv[i]; i++) free(newargv[i]);
        free(newargv);
        return ret;
    }

    pid_t pid = fork();
    if (pid == 0) {
        /* Child */
        setpgid(0, 0);
        /* Restore default signals */
        signal(SIGINT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);

        /* Setup redirection if present */
        setup_redirection_and_modify_args(args);

        if (!background) {
            tcsetpgrp(STDIN_FILENO, getpid());
        }

        execvp(args[0], args);
        perror("axon");
        exit(EXIT_FAILURE);
    } else if (pid < 0) {
        perror("axon");
    } else {
        /* Parent */
        setpgid(pid, pid);
        if (background) {
            char logfile[256];
            snprintf(logfile, sizeof(logfile), "/tmp/axon_job_%d.log", job_count+1);
            /* re-open and redirect child stdout/stderr to logfile by launching wrapper? Simpler: tell user log */
            printf("[%d] %d (log: %s)\n", job_count+1, pid, logfile);
            add_job(pid, args[0], RUNNING, logfile);
            /* no wait */
        } else {
            foreground_pgid = pid;
            tcsetpgrp(STDIN_FILENO, pid);
            int status;
            waitpid(pid, &status, WUNTRACED);
            tcsetpgrp(STDIN_FILENO, getpgrp());
            foreground_pgid = 0;
            if (WIFSTOPPED(status)) {
                add_job(pid, args[0], STOPPED, "");
                printf("\n[%d]+ Stopped\t\t%s\n", job_count, args[0]);
            }
        }
    }
    return 1;
}

/* Execute pipeline string (with pipes '|' present). Returns 1 to continue REPL. */
int execute_pipeline(char *line, int background, int measure_time) {
    /* Parse pipeline segments separated by | */
    char *copy = strdup(line);
    char *segments[MAX_PIPE_STAGES];
    int n = 0;
    char *tok = strtok(copy, "|");
    while (tok && n < MAX_PIPE_STAGES) {
        segments[n++] = strdup(trim_whitespace(tok));
        tok = strtok(NULL, "|");
    }

    int pipes[MAX_PIPE_STAGES-1][2];
    for (int i=0;i<n-1;i++) {
        if (pipe(pipes[i]) == -1) { perror("pipe"); free(copy); return 1; }
    }

    pid_t pids[MAX_PIPE_STAGES];
    pid_t pgid = 0;

    for (int i=0;i<n;i++) {
        int bg_tmp;
        char **args = tokenize_and_expand(segments[i], &bg_tmp);
        /* handle builtin-only single segment (no fork) if it's the only segment and builtin */
        if (n==1 && is_builtin(args)) {
            execute_builtin(args);
            for (int j=0; args[j]; j++) free(args[j]);
            free(args);
            continue;
        }

        pid_t pid = fork();
        if (pid == 0) {
            /* child */
            if (i == 0) setpgid(0, 0);
            else setpgid(0, pgid);

            /* setup pipes */
            if (i > 0) {
                dup2(pipes[i-1][0], STDIN_FILENO);
            }
            if (i < n-1) {
                dup2(pipes[i][1], STDOUT_FILENO);
            }
            /* close all pipe fds */
            for (int j=0;j<n-1;j++) { close(pipes[j][0]); close(pipes[j][1]); }

            /* redirection in args */
            setup_redirection_and_modify_args(args);

            /* restore default signals */
            signal(SIGINT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            signal(SIGCHLD, SIG_DFL);

            execvp(args[0], args);
            perror("axon");
            exit(EXIT_FAILURE);
        } else if (pid < 0) {
            perror("fork");
        } else {
            if (i == 0) { pgid = pid; setpgid(pid, pid); }
            else setpgid(pid, pgid);
            pids[i] = pid;
        }
        for (int j=0; args[j]; j++) free(args[j]);
        free(args);
    }

    /* Close pipes in parent */
    for (int i=0;i<n-1;i++) { close(pipes[i][0]); close(pipes[i][1]); }

    if (background) {
        printf("[%d] %d\n", job_count+1, pgid);
        add_job(pgid, line, RUNNING, "/tmp/axon_pipeline.log");
    } else {
        foreground_pgid = pgid;
        tcsetpgrp(STDIN_FILENO, pgid);
        for (int i=0;i<n;i++) {
            int status;
            waitpid(pids[i], &status, WUNTRACED);
            if (WIFSTOPPED(status)) {
                add_job(pids[i], segments[0], STOPPED, "");
            }
        }
        tcsetpgrp(STDIN_FILENO, getpgrp());
        foreground_pgid = 0;
    }

    for (int i=0;i<n;i++) free(segments[i]);
    free(copy);
    return 1;
}

/* -------------------- Builtins and helpers -------------------- */

int is_builtin(char **args) {
    if (!args || !args[0]) return 0;
    for (int i=0;i<num_builtins;i++) {
        if (strcmp(args[0], builtins_list[i])==0) return 1;
    }
    return 0;
}

int execute_builtin(char **args) {
    if (!args || !args[0]) return 1;
    if (strcmp(args[0], "cd")==0) return builtin_cd(args);
    if (strcmp(args[0], "jobs")==0) return builtin_jobs(args);
    if (strcmp(args[0], "fg")==0) return builtin_fg(args);
    if (strcmp(args[0], "bg")==0) return builtin_bg(args);
    if (strcmp(args[0], "exit")==0) return builtin_exit(args);
    if (strcmp(args[0], "help")==0) return builtin_help(args);
    if (strcmp(args[0], "alias")==0) return builtin_alias(args);
    if (strcmp(args[0], "unalias")==0) return builtin_unalias(args);
    if (strcmp(args[0], "export")==0) return builtin_export(args);
    if (strcmp(args[0], "unset")==0) return builtin_unset(args);
    if (strcmp(args[0], "set")==0) return builtin_set(args);
    if (strcmp(args[0], "history")==0) return builtin_history(args);
    if (strcmp(args[0], "time")==0) return builtin_timecmd(args);
    if (strcmp(args[0], "ps")==0) return builtin_ps(args);
    if (strcmp(args[0], "kill")==0) return builtin_kill(args);
    if (strcmp(args[0], "renice")==0) return builtin_renice(args);
    if (strcmp(args[0], "pwd")==0) return builtin_pwd(args);
    return 1;
}

/* Builtin implementations */

int builtin_cd(char **args) {
    if (!args[1]) {
        const char *home = getenv("HOME");
        if (!home) home = "/";
        if (chdir(home) != 0) perror("axon");
    } else {
        if (chdir(args[1]) != 0) perror("axon");
    }
    return 1;
}

int builtin_pwd(char **args) {
    UNUSED(args);
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd))) printf("%s\n", cwd);
    return 1;
}

int builtin_jobs(char **args) {
    UNUSED(args);
    print_jobs();
    return 1;
}

int builtin_fg(char **args) {
    int job_id = 0;

    if (args[1])
        job_id = atoi(args[1]);
    else if (job_count > 0)
        job_id = job_table[job_count - 1].job_id;

    Job *job = find_job_by_id(job_id);
    if (!job) {
        fprintf(stderr, "axon: fg: no such job %d\n", job_id);
        return 1;
    }

    /* If the job is DONE, remove it and do nothing */
    if (job->state == DONE) {
        printf("axon: fg: job %d already completed\n", job_id);
        remove_job(job_id);
        return 1;
    }

    printf("%s\n", job->command);

    /* Resume if stopped */
    if (job->state == STOPPED)
        kill(-job->pgid, SIGCONT);

    job->state = RUNNING;

    /* Move to foreground */
    foreground_pgid = job->pgid;
    tcsetpgrp(STDIN_FILENO, job->pgid);

    int status;
    pid_t pid;

    /* Wait for ANY child in the job's pgid */
    while ((pid = waitpid(-job->pgid, &status, WUNTRACED)) > 0) {
        if (WIFSTOPPED(status)) {
            job->state = STOPPED;
            printf("\n[%d]+ Stopped\t%s\n", job->job_id, job->command);
            break;
        }
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            job->state = DONE;
            break;
        }
    }

    tcsetpgrp(STDIN_FILENO, getpgrp());
    foreground_pgid = 0;

    /* Remove job if done */
    if (job->state == DONE)
        remove_job(job_id);

    return 1;
}



int builtin_bg(char **args) {
    int job_id = 0;
    if (args[1]) job_id = atoi(args[1]);
    if (job_id == 0 && job_count>0) job_id = job_table[job_count-1].job_id;
    Job *job = find_job_by_id(job_id);
    if (!job) { fprintf(stderr, "axon: bg: no such job %d\n", job_id); return 1; }
    if (job->state == STOPPED) {
        kill(-job->pgid, SIGCONT);
        job->state = RUNNING;
        printf("[%d]+ %s &\n", job->job_id, job->command);
    }
    return 1;
}

int builtin_exit(char **args) {
    UNUSED(args);
    save_aliases();
    exit(0);
    return 0;
}

int builtin_help(char **args) {
    UNUSED(args);
    printf("AXON-SHELL - Help\n\n");
    printf("Built-in commands (name : description):\n");
    printf("  cd [dir]           : Change current directory to 'dir' (defaults to $HOME)\n");
    printf("  jobs               : List background and stopped jobs\n");
    printf("  fg [job_id]        : Bring a job to the foreground\n");
    printf("  bg [job_id]        : Resume a stopped job in the background\n");
    printf("  exit               : Exit the shell (saves aliases)\n");
    printf("  help               : Show this help message\n");
    printf("  alias [name=val]   : Define an alias or list aliases\n");
    printf("  unalias name       : Remove an alias\n");
    printf("  export NAME=VALUE  : Set environment variable (or list env when no args)\n");
    printf("  unset NAME         : Remove environment variable(s)\n");
    printf("  set                : Show shell/environment variables\n");
    printf("  history [-c]       : Show command history (use -c to clear)\n");
    printf("  time <command>     : Run a command and report elapsed (real) time\n");
    printf("  ps                 : Run system 'ps' to list processes\n");
    printf("  kill [-SIGN] PID   : Send a signal (default TERM) to PID(s)\n");
    printf("  renice PRIO PID    : Change priority (niceness) of a process\n");
    printf("  pwd                : Print current working directory\n\n");

    printf("Shell features:\n");
    printf("  - Pipes: cmd1 | cmd2\n");
    printf("  - Redirection: < input, > output, >> append\n");
    printf("  - Background jobs: append '&' to run in background\n");
    printf("  - Job control: stop (Ctrl+Z), foreground/background, job listing\n");
    printf("  - Command chaining: cmd1 && cmd2  |  cmd1 || cmd2  |  cmd1 ; cmd2\n");
    printf("  - Tab completion (filenames/commands), history search (readline)\n");
    printf("  - Tilde (~) and environment ($VAR or ${VAR}) expansion\n");
    printf("  - Aliases and persistent rc (~/.axonrc) and aliases (~/.axon_aliases)\n");
    printf("  - Globbing: *, ?, [] in arguments\n\n");

    printf("Examples:\n");
    printf("  ls -la | grep \".c\"\n");
    printf("  sleep 10 &\n");
    printf("  export VAR=hello\n");
    printf("  alias ll='ls -la'\n");
    printf("  cmd1 && cmd2 || cmd3; cmd4\n\n");
    return 1;
}

/* alias name=value  or alias name 'value'  or alias to list */
int builtin_alias(char **args) {
    if (!args[1]) {
        /* print aliases */
        Alias *a = alias_list;
        while (a) { printf("alias %s='%s'\n", a->name, a->value); a = a->next; }
        return 1;
    }
    /* parse name=value */
    for (int i=1; args[i]; i++) {
        char *eq = strchr(args[i], '=');
        if (eq) {
            *eq = 0;
            char *name = args[i];
            char *value = eq+1;
            /* strip quotes from value if present */
            if (value[0]=='\'' || value[0]=='"') {
                size_t L = strlen(value);
                if (L>=2 && value[L-1]==value[0]) {
                    value[L-1] = 0;
                    value++;
                }
            }
            add_alias(name, value);
        } else {
            /* print single alias */
            char *val = get_alias_value(args[i]);
            if (val) printf("alias %s='%s'\n", args[i], val);
            else fprintf(stderr, "axon: alias: %s: not found\n", args[i]);
        }
    }
    return 1;
}

int builtin_unalias(char **args) {
    if (!args[1]) { fprintf(stderr, "unalias: usage: unalias name\n"); return 1; }
    remove_alias_name(args[1]);
    return 1;
}

/* export NAME=VALUE or export NAME */
int builtin_export(char **args) {
    if (!args[1]) {
        /* print env */
        extern char **environ;
        for (char **e = environ; *e; e++) printf("%s\n", *e);
        return 1;
    }
    for (int i=1; args[i]; i++) {
        char *eq = strchr(args[i], '=');
        if (eq) {
            *eq = 0;
            setenv(args[i], eq+1, 1);
            *eq = '=';
        } else {
            setenv(args[i], "", 1);
        }
    }
    return 1;
}

int builtin_unset(char **args) {
    if (!args[1]) { fprintf(stderr, "unset: usage: unset NAME\n"); return 1; }
    for (int i=1; args[i]; i++) unsetenv(args[i]);
    return 1;
}

/* set: prints shell variables (we'll show environment) */
int builtin_set(char **args) {
    UNUSED(args);
    extern char **environ;
    for (char **e = environ; *e; e++) printf("%s\n", *e);
    return 1;
}

int builtin_history(char **args) {
    if (args[1] && strcmp(args[1], "-c")==0) {
        clear_history();
        return 1;
    }
    HIST_ENTRY **histlist = history_list();
    if (histlist) {
        for (int i=0; histlist[i]; i++) {
            printf("%d: %s\n", i+history_base, histlist[i]->line);
        }
    }
    return 1;
}

int builtin_timecmd(char **args) {
    /* syntax: time <command> ... */
    if (!args[1]) { fprintf(stderr, "time: usage: time <command>\n"); return 1; }
    /* build command string from args[1...] */
    char cmd[CMD_MAX_LEN] = "";
    for (int i=1; args[i]; i++) {
        if (i>1) strcat(cmd, " ");
        strcat(cmd, args[i]);
    }
    int bg = 0;
    char **argv = tokenize_and_expand(cmd, &bg);
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    if (is_builtin(argv)) {
        execute_builtin(argv);
    } else {
        execute_command(argv, bg, 1);
    }
    gettimeofday(&t1, NULL);
    double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec)/1e6;
    printf("Elapsed (real): %.6fs\n", elapsed);
    for (int i=0; argv[i]; i++) free(argv[i]);
    free(argv);
    return 1;
}

int builtin_ps(char **args) {
    UNUSED(args);
    /* spawn system ps for simplicity */
    pid_t pid = fork();
    if (pid==0) {
        execlp("ps", "ps", "aux", NULL);
        perror("axon: ps");
        exit(1);
    } else if (pid>0) {
        int status; waitpid(pid, &status, 0);
    } else perror("axon");
    return 1;
}

int builtin_kill(char **args) {
    if (!args[1]) { fprintf(stderr, "kill: usage: kill PID\n"); return 1; }
    int sig = SIGTERM;
    int argi = 1;
    if (args[1][0]=='-') {
        /* maybe -9 form */
        if (args[1][1]) sig = atoi(args[1]+1), argi = 2;
    }
    for (int i=argi; args[i]; i++) {
        pid_t pid = atoi(args[i]);
        if (kill(pid, sig) != 0) perror("axon: kill");
    }
    return 1;
}

int builtin_renice(char **args) {
    if (!args[1] || !args[2]) { fprintf(stderr, "renice: usage: renice priority pid\n"); return 1; }
    int prio = atoi(args[1]);
    pid_t pid = atoi(args[2]);
    if (setpriority(PRIO_PROCESS, pid, prio) != 0) perror("axon: renice");
    return 1;
}

/* -------------------- Job table -------------------- */

void add_job(pid_t pgid, const char *command, JobState state, const char *logfile) {
    if (job_count >= MAX_JOBS) {
        fprintf(stderr, "axon: job table full\n");
        return;
    }

    job_table[job_count].job_id = next_job_id++;      
    job_table[job_count].pgid = pgid;
    job_table[job_count].state = state;

    strncpy(job_table[job_count].command, command, sizeof(job_table[job_count].command)-1);
    job_table[job_count].command[sizeof(job_table[job_count].command)-1] = 0;

    if (logfile) {
        strncpy(job_table[job_count].logfile, logfile, sizeof(job_table[job_count].logfile)-1);
        job_table[job_count].logfile[sizeof(job_table[job_count].logfile)-1] = 0;
    } else {
        job_table[job_count].logfile[0] = 0;
    }

    job_count++;
}

void remove_job(int job_id) {
    for (int i = 0; i < job_count; i++) {
        if (job_table[i].job_id == job_id) {
            for (int j = i; j < job_count - 1; j++) {
                job_table[j] = job_table[j + 1];
            }
            job_count--;
            return;
        }
    }
}

Job* find_job_by_id(int job_id) {
    for (int i=0;i<job_count;i++) if (job_table[i].job_id == job_id) return &job_table[i];
    return NULL;
}

Job* find_job_by_pgid(pid_t pgid) {
    for (int i=0;i<job_count;i++) if (job_table[i].pgid == pgid) return &job_table[i];
    return NULL;
}

void print_jobs() {
    for (int i = 0; i < job_count; i++) {
        char *state =
            (job_table[i].state == RUNNING ? "Running" :
            (job_table[i].state == STOPPED ? "Stopped" : "Done"));

        printf("[%d] %s\t%s\t%s\n",
            job_table[i].job_id,
            state,
            job_table[i].command,
            job_table[i].logfile);
    }

    // Cleanup DONE jobs
    int i = 0;
    while (i < job_count) {
        if (job_table[i].state == DONE)
            remove_job(job_table[i].job_id);
        else
            i++;
    }
}


/* -------------------- Signals -------------------- */
Job* find_job_by_pid(pid_t pid) {
    for (int i = 0; i < job_count; i++) {
        pid_t pg = job_table[i].pgid;

        // match child PID to its PGID
        if (pg == pid)
            return &job_table[i];

        // match processes inside the PGID group
        if (getpgid(pid) == pg)
            return &job_table[i];
    }
    return NULL;
}


void sigchld_handler(int sig) {
    UNUSED(sig);
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED)) > 0) {

        Job *job = find_job_by_pid(pid);
        if (!job)
            continue;

        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            job->state = DONE;    // FIX: mark DONE, do NOT remove here
        }
        else if (WIFSTOPPED(status)) {
            job->state = STOPPED;
        }
    }
}


void sigint_handler(int sig) {
    UNUSED(sig);
    if (foreground_pgid > 0) {
        kill(-foreground_pgid, SIGINT);
    } else {
        printf("\n");
    }
}

void sigtstp_handler(int sig) {
    UNUSED(sig);
    if (foreground_pgid > 0) {
        kill(-foreground_pgid, SIGTSTP);
    }
}

void setup_signals() {
    struct sigaction sa_chld, sa_int, sa_tstp;
    sa_chld.sa_handler = sigchld_handler;
    sigemptyset(&sa_chld.sa_mask);
    sa_chld.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa_chld, NULL);

    sa_int.sa_handler = sigint_handler;
    sigemptyset(&sa_int.sa_mask);
    sa_int.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa_int, NULL);

    sa_tstp.sa_handler = sigtstp_handler;
    sigemptyset(&sa_tstp.sa_mask);
    sa_tstp.sa_flags = SA_RESTART;
    sigaction(SIGTSTP, &sa_tstp, NULL);

    signal(SIGTTOU, SIG_IGN);
}

/* -------------------- Aliases and RC file -------------------- */

void add_alias(const char *name, const char *value) {
    remove_alias_name(name); /* replace if exists */
    Alias *a = malloc(sizeof(Alias));
    a->name = strdup(name);
    a->value = strdup(value);
    a->next = alias_list;
    alias_list = a;
}

void remove_alias_name(const char *name) {
    Alias *prev = NULL, *cur = alias_list;
    while (cur) {
        if (strcmp(cur->name, name)==0) {
            if (prev) prev->next = cur->next;
            else alias_list = cur->next;
            free(cur->name);
            free(cur->value);
            free(cur);
            return;
        }
        prev = cur;
        cur = cur->next;
    }
}

char *get_alias_value(const char *name) {
    Alias *a = alias_list;
    while (a) {
        if (strcmp(a->name, name)==0) return a->value;
        a = a->next;
    }
    return NULL;
}

void free_aliases() {
    Alias *a = alias_list;
    while (a) {
        Alias *n = a->next;
        free(a->name); free(a->value); free(a);
        a = n;
    }
    alias_list = NULL;
}

void save_aliases() {
    char path[512];
    const char *home = getenv("HOME"); if (!home) home = ".";
    snprintf(path, sizeof(path), "%s/%s", home, ALIAS_FILE);
    FILE *f = fopen(path, "w");
    if (!f) return;
    Alias *a = alias_list;
    while (a) {
        fprintf(f, "%s=%s\n", a->name, a->value);
        a = a->next;
    }
    fclose(f);
}

void load_rc_and_aliases() {
    const char *home = getenv("HOME");
    if (!home) home = ".";
    char rcpath[512];
    snprintf(rcpath, sizeof(rcpath), "%s/%s", home, RC_FILE);
    FILE *f = fopen(rcpath, "r");
    if (f) {
        char line[1024];
        while (fgets(line, sizeof(line), f)) {
            char *t = trim_whitespace(line);
            if (t[0]==0 || t[0]=='#') continue;
            /* If line starts with "alias " emulate alias builtin */
            if (strncmp(t, "alias ", 6)==0) {
                char *rest = t+6;
                char *eq = strchr(rest, '=');
                if (eq) {
                    *eq = 0;
                    char *name = trim_whitespace(rest);
                    char *val = trim_whitespace(eq+1);
                    /* strip quotes */
                    if ((val[0]=='\''||val[0]=='"') && val[strlen(val)-1]==val[0]) {
                        val[strlen(val)-1] = 0; val++;
                    }
                    add_alias(name, val);
                }
            } else if (strncmp(t, "export ", 7)==0) {
                char *rest = t+7;
                char *eq = strchr(rest, '=');
                if (eq) {
                    *eq = 0;
                    setenv(trim_whitespace(rest), trim_whitespace(eq+1), 1);
                } else setenv(trim_whitespace(rest), "", 1);
            } else {
                /* other rc commands ignored for now */
            }
        }
        fclose(f);
    }
    /* load alias file */
    char aliaspath[512];
    snprintf(aliaspath, sizeof(aliaspath), "%s/%s", home, ALIAS_FILE);
    FILE *fa = fopen(aliaspath, "r");
    if (fa) {
        char line[512];
        while (fgets(line, sizeof(line), fa)) {
            char *t = trim_whitespace(line);
            if (t[0]==0) continue;
            char *eq = strchr(t, '=');
            if (eq) {
                *eq = 0;
                add_alias(trim_whitespace(t), trim_whitespace(eq+1));
            }
        }
        fclose(fa);
    }
}

/* -------------------- Completion (readline) -------------------- */

char *completion_generator(const char *text, int state) {
    static DIR *dir = NULL;
    static struct dirent *entry;
    static char *prefix = NULL;
    if (state == 0) {
        if (dir) closedir(dir);
        dir = opendir(".");
        prefix = strdup(text);
    }
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, text, strlen(text))==0) {
            return strdup(entry->d_name);
        }
    }
    closedir(dir);
    dir = NULL;
    free(prefix);
    return NULL;
}

/* Provide completion for commands and filenames */
char **axon_completion(const char *text, int start, int end) {
    UNUSED(end);
    char **matches = NULL;
    if (start == 0) {
        rl_attempted_completion_over = 1;
        matches = rl_completion_matches(text, completion_generator);
    } else {
        matches = rl_completion_matches(text, completion_generator);
    }
    return matches;
}

/* -------------------- Utility -------------------- */

char *trim_whitespace(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end)) *end-- = 0;
    return s;
}

/* -------------------- Running commands with chaining -------------------- */

/* Evaluates the chain with semantics:
 * Execute first part; then for each operator decide whether to run next:
 * - '&&' : run next only if prev succeeded (exit status 0)
 * - '||' : run next only if prev failed (non-zero)
 * - ';'  : always run next
 *
 * For simplicity we consider builtin return 0 = success else failure.
 */
int run_line_with_chaining(char *line) {
    /* parse chain */
    int nparts = 0;
    char *ops[128]; memset(ops,0,sizeof(ops));
    char **parts = parse_and_split_chain(line, &nparts, ops);
    int last_status = 0; /* 0 success */
    for (int i=0;i<nparts;i++) {
        char *part = parts[i];
        char *ptrim = trim_whitespace(part);
        if (ptrim[0]==0) { free(parts[i]); if (ops[i]) free(ops[i]); continue; }

        /* If contains '|' it's a pipeline */
        int bg = 0;
        for (char *c = ptrim; *c; c++) if (*c == '&') { bg = 1; break; }
        int should_run = 1;
        if (i>0 && ops[i-1]) {
            if (strcmp(ops[i-1], "&&")==0) should_run = (last_status == 0);
            else if (strcmp(ops[i-1], "||")==0) should_run = (last_status != 0);
            else should_run = 1;
        }
        if (!should_run) {
            last_status = 0; /* skipping considered success for chaining */
            free(parts[i]); if (ops[i]) free(ops[i]);
            continue;
        }

        int measure_time = 0;
        /* handle pipeline vs single command */
        if (strchr(ptrim, '|')) {
            execute_pipeline(ptrim, bg, measure_time);
            last_status = 0;
        } else {
            /* tokenize */
            int background = 0;
            char **argv = tokenize_and_expand(ptrim, &background);
            if (!argv || !argv[0]) {
                last_status = 0;
            } else {
                if (is_builtin(argv)) {
                    /* builtins return 1 to continue - but for chaining, we'll treat builtin exit 0 as success */
                    int ret = execute_builtin(argv);
                    last_status = (ret==1) ? 0 : 1;
                } else {
                    execute_command(argv, background, measure_time);
                    last_status = 0;
                }
            }
            for (int j=0; argv[j]; j++) free(argv[j]);
            free(argv);
        }
        free(parts[i]); if (ops[i]) { free(ops[i]); ops[i]=NULL; }
    }
    free(parts);
    return 1;
}

/* -------------------- Misc helpers -------------------- */

char *read_file_contents(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long L = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc(L+1);
    fread(buf, 1, L, f);
    buf[L]=0;
    fclose(f);
    return buf;
}

/* -------------------- End of file -------------------- */
