#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <signal.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <assert.h>

#include "tokenizer.h"

#define MAX_JOBS 32
#define MAX_LINES 1024
#define MAX_ARGS  128

typedef void handler_t(int);

enum JobState {
  UNDEFINED = 0,
  FOREGROUND, 
  BACKGROUND,
  STOPPED,
};

struct Job {
  enum JobState state;
  pid_t pid;
};

struct Job g_jobs[MAX_JOBS];



bool g_verbose = false;
volatile int g_foregroundPid = 0;

// ************************ job operation *************************
static void InitJobs() {
  for (int i = 0; i < MAX_JOBS; i++) {
    struct Job *job = &g_jobs[i];
    job->pid = -1;
    job->state = UNDEFINED;
  }
}

static bool AddJob(pid_t pid, enum JobState state) {
  if (pid <= 0) {
    printf("job pid:%d is invalid\n", pid);
    return false;
  }
  assert(state != UNDEFINED);

  for (int i = 0; i < MAX_JOBS; i++) {
    struct Job *job = &g_jobs[i];
    if (job->pid == -1) {
      job->pid = pid;
      job->state = state;
      return true;
    }
  }

  return false;
}

static struct Job *GetJob(pid_t pid) {
  for (int i = 0; i < MAX_JOBS; i++) {
    struct Job *job = &g_jobs[i];
    if (job->pid == pid) {
      return job;
    }
  }

  return NULL;
}

static void ClearJob(pid_t pid) {
  for (int i = 0; i < MAX_JOBS; i++) {
    struct Job *job = &g_jobs[i];
    if (job->pid == pid) {
      job->pid = -1;
      job->state = UNDEFINED;
      return;
    }
  }
}
// ************************ job operation done *************************

/* ********************* signal operation ************************ */
static void BlockAllSignal(sigset_t *prev) {
  assert(prev != NULL);

  sigset_t mask;
  int ret = sigfillset(&mask);
  assert(ret == 0);

  ret = sigprocmask(SIG_SETMASK, &mask, prev);
  assert(ret == 0);
}

static void RestorePrevSignal(sigset_t *prev) {
  assert(prev != NULL);
  int ret = sigprocmask(SIG_SETMASK, prev, NULL);
  assert(ret == 0);
}

/*
 * Signal - wrapper for the sigaction function
 */
static handler_t *Signal(int signum, handler_t *handler) 
{
  struct sigaction action, old_action;

  action.sa_handler = handler;  
  sigemptyset(&action.sa_mask); /* block sigs of type being handled */
  action.sa_flags = SA_RESTART; /* restart syscalls if possible */

  if (sigaction(signum, &action, &old_action) < 0) {
    perror("Signal error");
  }
  return (old_action.sa_handler);
}

static void SigchldHandler(int sig) {
  sigset_t prev;
  BlockAllSignal(&prev);

  int status;
  pid_t pid;
  int oldErrno = errno;

  while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED)) > 0) {
    struct Job *job = GetJob(pid);
    assert(job != NULL);
    if (job->state == FOREGROUND) {
      g_foregroundPid = pid;
    }
    ClearJob(pid);
  }

  if (pid < 0 && errno != ECHILD) {
    perror("waitpid in sig chld handler faield");
  }

  errno = oldErrno;
  RestorePrevSignal(&prev);
}
/* ********************* signal operation done ************************ */

static int ProcessRedirection(struct tokens *tokens, int start) {
  int i = start;
  bool haveRedirectionInput = false;
  bool haveRedirectionOutput = false;

  while (i < tokens_get_length(tokens)) {
    char *token = tokens_get_token(tokens, i);

    if (strcmp(token, "<") == 0) {
      if (haveRedirectionInput) {
        fprintf(stderr, "Parse args failed, multiple input file\n");
        return -1;
      }

      if ((i + 1) >= tokens_get_length(tokens)) {
        fprintf(stderr, "no input file\n");
        return -1;
      }
      int fd = open(tokens_get_token(tokens, i + 1), O_RDONLY);
      if (fd < 0) {
        printf("open file failed, file:%s err:%s\n", tokens_get_token(tokens, i + 1), strerror(errno));
        return -1;
      }

      dup2(fd, STDIN_FILENO);
      close(fd);
      i += 2;
      haveRedirectionInput = true;
    } else if (strcmp(token, ">") == 0) {
      if (haveRedirectionOutput) {
        fprintf(stderr, "Parse args failed, multiple output file\n");
        return -1;
      }

      if ((i + 1) >= tokens_get_length(tokens)) {
        fprintf(stderr, "no output file\n");
        return -1;
      }
      int fd = open(tokens_get_token(tokens, i + 1), O_WRONLY | O_CREAT);
      if (fd < 0) {
        printf("open file failed, file:%s err:%s\n", tokens_get_token(tokens, i + 1), strerror(errno));
        return -1;
      }

      dup2(fd, STDOUT_FILENO);
      close(fd);
      i += 2;
      haveRedirectionOutput = true;
    }

    if (haveRedirectionInput && haveRedirectionOutput && i < tokens_get_length(tokens)) {
      fprintf(stderr, "Extra args, failed\n");
      return -1;
    }
  }

  return 0;
}

static int CopyTokensToCmdline(struct tokens *tokens, char *cmdline, size_t size, char **execvpArgs, size_t argSize) {
  int j = 0;
  size_t currentSize = 0;
  int i = 0;

  for (i = 0; i < tokens_get_length(tokens); i++) {
    char *token = tokens_get_token(tokens, i);
    if (strcmp(token, "<") == 0 || strcmp(token, ">") == 0) {
      break;
    }

    size_t tokenSize = strlen(token);
    int ret = snprintf(cmdline + currentSize, size - currentSize, "%s", token);
    assert(ret >= 0);

    execvpArgs[j] = cmdline + currentSize;
    j++;
    currentSize += (tokenSize + 1);
  }

  execvpArgs[j] = NULL;
  return ProcessRedirection(tokens, i);
}

/* Convenience macro to silence compiler warnings about unused function parameters. */
#define unused __attribute__((unused))

/* Whether the shell is connected to an actual terminal or not. */
bool shell_is_interactive;

/* File descriptor for the shell input */
int shell_terminal;

/* Terminal mode settings for the shell */
struct termios shell_tmodes;

/* Process group id for the shell */
pid_t shell_pgid;

int cmd_exit(struct tokens* tokens);
int cmd_help(struct tokens* tokens);
int cmd_pwd(struct tokens* tokens);
int cmd_cd(struct tokens* tokens);

/* Built-in command functions take token array (see parse.h) and return int */
typedef int cmd_fun_t(struct tokens* tokens);

/* Built-in command struct and lookup table */
typedef struct fun_desc {
  cmd_fun_t* fun;
  char* cmd;
  char* doc;
} fun_desc_t;

fun_desc_t cmd_table[] = {
    {cmd_help, "?", "show this help menu"},
    {cmd_exit, "exit", "exit the command shell"},
    {cmd_pwd, "pwd", "print working directory"},
    {cmd_cd, "cd", "change directory"},
};

/* Prints a helpful description for the given command */
int cmd_help(unused struct tokens* tokens) {
  for (unsigned int i = 0; i < sizeof(cmd_table) / sizeof(fun_desc_t); i++)
    printf("%s - %s\n", cmd_table[i].cmd, cmd_table[i].doc);
  return 1;
}

/* Exits this shell */
int cmd_exit(unused struct tokens* tokens) { exit(0); }

int cmd_pwd(unused struct tokens* tokens) {
  char buff[1024];
  if (getcwd(buff, sizeof(buff)) == NULL) {
    perror("get cwd failed");
  } else {
    fprintf(stdout, "%s\n", buff);
  }

  return 0;
}

int cmd_cd(struct tokens* tokens) {
  assert(tokens_get_length(tokens) == 2);
  if (chdir(tokens_get_token(tokens, 1)) == -1) {
    perror("chdir failed");   
  }
  return 0;
}

/* Looks up the built-in command, if it exists. */
int lookup(char cmd[]) {
  for (unsigned int i = 0; i < sizeof(cmd_table) / sizeof(fun_desc_t); i++)
    if (cmd && (strcmp(cmd_table[i].cmd, cmd) == 0))
      return i;
  return -1;
}

/* Intialization procedures for this shell */
void init_shell() {
  /* Our shell is connected to standard input. */
  shell_terminal = STDIN_FILENO;

  /* Check if we are running interactively */
  shell_is_interactive = isatty(shell_terminal);

  if (shell_is_interactive) {
    /* If the shell is not currently in the foreground, we must pause the shell until it becomes a
     * foreground process. We use SIGTTIN to pause the shell. When the shell gets moved to the
     * foreground, we'll receive a SIGCONT. */
    while (tcgetpgrp(shell_terminal) != (shell_pgid = getpgrp()))
      kill(-shell_pgid, SIGTTIN);

    /* Saves the shell's process id */
    shell_pgid = getpid();

    /* Take control of the terminal */
    tcsetpgrp(shell_terminal, shell_pgid);

    /* Save the current termios to a variable, so it can be restored later. */
    tcgetattr(shell_terminal, &shell_tmodes);
  }
}

int main(unused int argc, unused char* argv[]) {
  char c = '\0';
  while ((c = getopt(argc, argv, "v")) != EOF) {
    switch (c) {
      case 'v':
        g_verbose = true;
        break;
      default:
        break;
    }
  }

  init_shell();
  InitJobs();
  Signal(SIGCHLD, SigchldHandler);

  if (g_verbose) {
    fprintf(stdout, "Start a shell, pid:%d\n", getpid());
  }

  static char line[4096];
  int line_num = 0;

  /* Please only print shell prompts when standard input is not a tty */
  if (shell_is_interactive)
    fprintf(stdout, "%d: ", line_num);

  while (fgets(line, 4096, stdin)) {
    /* Split our line into words. */
    struct tokens* tokens = tokenize(line);

    if (g_verbose) {
      printf("============\n");
      for (int i = 0; i < tokens_get_length(tokens); i++) {
        printf("token %d: %s\n", i, tokens_get_token(tokens, i));
      }
      printf("============\n");
    }

    /* Find which built-in function to run. */
    int fundex = lookup(tokens_get_token(tokens, 0));

    if (fundex >= 0) {
      cmd_table[fundex].fun(tokens);
    } else {
      /* REPLACE this to run commands as programs. */
      // fprintf(stdout, "This shell doesn't know how to run programs.\n");

      sigset_t mask;
      sigset_t prev;
      int ret = sigemptyset(&mask);
      assert(ret == 0);
      ret = sigaddset(&mask, SIGCHLD);
      assert(ret == 0);
      ret = sigprocmask(SIG_BLOCK, &mask, &prev);  /* block SIGCHLD */

      pid_t pid = fork();
      if (pid == 0) {  /* child process */
        RestorePrevSignal(&prev);
        setpgid(0, 0);

        char cmdline[MAX_LINES] = {0};
        char *execvpArgs[MAX_ARGS];
        int ret = CopyTokensToCmdline(tokens, cmdline, MAX_LINES, execvpArgs, MAX_ARGS);
        tokens_destroy(tokens);

        if (ret < 0) {
          exit(0);
        }

        if (execvp(execvpArgs[0], execvpArgs) == -1) {
          perror("execvp faield");
          exit(0);
        }
      }

      bool isAddSuccess = AddJob(pid, FOREGROUND);
      assert(isAddSuccess);
      g_foregroundPid = 0;
      while (g_foregroundPid != pid) {
        sigsuspend(&prev);
      }

      RestorePrevSignal(&prev);
    }

    if (shell_is_interactive)
      /* Please only print shell prompts when standard input is not a tty */
      fprintf(stdout, "%d: ", ++line_num);

    /* Clean up memory */
    tokens_destroy(tokens);
  }

  return 0;
}
