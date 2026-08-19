// libriscv sandbox guest: a tiny multiuser shell (busybox-style argv[0] dispatch)
// Freestanding RISC-V 64-bit, no libc. Compiled with: zig cc -target riscv64-linux-musl
//
// The same ELF is both the shell and every "external command":
//   - started as "shell"        -> interactive/scripted shell loop
//   - after fork+execve("ls")   -> acts as `ls`   (argv[0] dispatch)
//   - after fork+execve("cat")  -> acts as `cat`
//   - ... (mkdir, echo, rm, hello, pwd, cd)
// This is exactly how busybox works. The host ProcessManager provides
// fork/execve/pipe/wait4 as custom high syscalls (500+).

#include "common.h"

#define LINE_MAX  256
#define ARGV_MAX  16

// ---- Globals used by the host to set up execve ----
// The host writes these guest-memory globals before jumping to
// __sb_exec_entry, simulating "loading a new program image".
char   __sb_exec_path[128];                 // executable path (argv[0])
char*  __sb_exec_argv[ARGV_MAX];            // argv pointers
char   __sb_exec_argv_storage[ARGV_MAX][64];// argv string storage

#define PROMPT "sandbox $ "

// The stack and entry trampoline live in assembly below:
//   _start  -> set sp -> call sb_shell_main
// (Setting sp from C is not reliable: the compiler assumes it owns sp.)
#define STACK_SIZE (512 * 1024)

// ================= helpers =================

static void print(const char* s) {
    unsigned long n = str_len(s);
    if (n) sb_write(1, s, n);
}
static void print_int(long v) {
    char buf[32]; int i = 31; buf[i] = 0;
    if (v == 0) { buf[--i] = '0'; }
    else { unsigned long u = (v < 0) ? (unsigned long)(-v) : (unsigned long)v;
           while (u) { buf[--i] = (char)('0' + (u % 10)); u /= 10; }
           if (v < 0) buf[--i] = '-'; }
    print(&buf[i]);
}
static void println(const char* s) { print(s); print("\n"); }

// Read a line from fd 0. Returns length, or -1 on EOF/error.
// EAGAIN is NOT an error: the host blocks the process until input is
// available, so retry until a real result arrives.
static long read_line(char* buf, unsigned long cap) {
    for (unsigned long i = 0; i < cap - 1; i++) {
        char c;
        long r;
        do { r = sb_read(0, &c, 1); } while (r == -EAGAIN);
        if (r < 0) { if (i == 0) return -1; buf[i] = 0; return (long)i; }   // error
        if (r == 0) { if (i == 0) return -1; buf[i] = 0; return (long)i; }  // EOF
        if (c == '\n') { buf[i] = 0; return (long)i; }
        buf[i] = c;
    }
    buf[cap - 1] = 0;
    return (long)(cap - 1);
}

// Split a command segment on whitespace into argv (in place).
// Returns argc.
static int split_args(char* s, char* argv[], int max) {
    int argc = 0;
    char* p = s;
    while (*p && argc < max - 1) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (*p) { *p = 0; p++; }
    }
    argv[argc] = 0;
    return argc;
}

// Split command line on '|' into up to 2 segments. Returns pipe count.
static char* split_pipe(char* line, char** left, char** right) {
    char* bar = str_chr(line, '|');
    if (bar == 0) { *left = line; *right = 0; return 0; }
    *bar = 0;
    *left = line;
    *right = str_trim(bar + 1);
    return bar;
}

// ================= builtins / external commands =================

static int cmd_pwd(void) {
    char buf[256];
    if (vfs_getcwd(buf, sizeof(buf)) == 0) { println(buf); return 0; }
    println("pwd: error");
    return 1;
}

static int cmd_cd(char* path) {
    if (!path || !*path) path = (char*)"/";
    if (vfs_chdir(path) == 0) return 0;
    print("cd: no such directory: "); println(path);
    return 1;
}

static int cmd_ls(char* path) {
    if (!path || !*path) path = (char*)".";
    long kind = vfs_exists(path);
    if (kind == 0) { print("ls: no such file: "); println(path); return 1; }
    if (kind == 1) {  // it's a file: just print its name
        println(path);
        return 0;
    }
    char buf[512];
    long n = vfs_readdir(path, buf, sizeof(buf));
    if (n < 0) { print("ls: cannot open: "); println(path); return 1; }
    // names are NUL-terminated, concatenated
    unsigned long i = 0;
    print("total: ");
    print_int(n / 64 + 1);   // fake "total" line, count of 64B blocks
    println("");
    while (i < (unsigned long)n) {
        print(buf + i);
        i += str_len(buf + i) + 1;
        if (i < (unsigned long)n) print("  ");
    }
    if (n > 0) println("");
    return 0;
}

// cat one file (or stdin if no arg): read in 64-byte chunks
static int cmd_cat(char* path) {
    int fd = -1;
    if (path == 0 || !*path) fd = 0;
    char buf[64];
    long r;
    if (fd == 0) {
        for (;;) {
            r = sb_read(0, buf, sizeof(buf));
            if (r == -EAGAIN) continue;   // empty pipe: blocked, retry on wake
            if (r <= 0) break;            // EOF or error
            if (sb_write(1, buf, (unsigned long)r) != r) return 1;
        }
        return 0;
    }
    if (vfs_exists(path) != 1) { print("cat: no such file: "); println(path); return 1; }
    // vfs_read_file is stateless (like pread): pass the offset each call.
    unsigned long off = 0;
    for (;;) {
        r = vfs_read_file(path, buf, sizeof(buf), off);
        if (r < 0) { print("cat: read error: "); println(path); return 1; }
        if (r == 0) break;                                   // EOF
        if (sb_write(1, buf, (unsigned long)r) != r) return 1;
        off += (unsigned long)r;
    }
    return 0;
}

static int cmd_mkdir(char* path) {
    if (!path || !*path) { println("mkdir: missing operand"); return 1; }
    if (vfs_mkdir(path) == 0) return 0;
    print("mkdir: cannot create: "); println(path);
    return 1;
}

static int cmd_rm(char* path) {
    if (!path || !*path) { println("rm: missing operand"); return 1; }
    if (vfs_unlink(path) == 0) return 0;
    print("rm: cannot remove: "); println(path);
    return 1;
}

static int cmd_echo(char* arg) {
    if (arg) println(arg);
    else println("");
    return 0;
}

static int cmd_hello(void) {
    println("Hello from the RISC-V sandbox!");
    print("  this guest pid is ");
    print_int(sb_getpid());
    println("");
    println("  the virtual filesystem host says hi.");
    return 0;
}

static int cmd_help(void) {
    println("sandbox shell commands:");
    println("  ls [path]        list directory");
    println("  cat [file]       print file (or stdin)");
    println("  mkdir <path>     create directory");
    println("  rm <path>        remove file");
    println("  echo <text>      print text");
    println("  pwd              print working directory");
    println("  cd <path>        change directory");
    println("  hello            a demo guest program");
    println("  help             this help");
    println("  exit             leave the shell");
    println("  cmd1 | cmd2      pipe two commands together");
    return 0;
}

// ================= command dispatch (argv[0]) =================
// Called both from the shell (after parsing) and from __sb_exec_entry
// after a fork+execve (host resets PC here). argv[0] decides the role.
static int run_argv(char* argv0, char** argv) {
    if (str_eq(argv0, "ls"))    return cmd_ls(argv[1]);
    if (str_eq(argv0, "cat"))   return cmd_cat(argv[1]);
    if (str_eq(argv0, "mkdir")) return cmd_mkdir(argv[1]);
    if (str_eq(argv0, "rm"))    return cmd_rm(argv[1]);
    if (str_eq(argv0, "echo"))  return cmd_echo(argv[1]);
    if (str_eq(argv0, "pwd"))   return cmd_pwd();
    if (str_eq(argv0, "cd"))    return cmd_cd(argv[1]);
    if (str_eq(argv0, "hello")) return cmd_hello();
    if (str_eq(argv0, "help"))  return cmd_help();
    print("sandbox: command not found: "); println(argv0);
    return 127;
}

// Run one command (not a builtin handled by the shell) as a child process.
static long run_external(char** argv) {
    long pid = sb_fork();
    if (pid < 0) { println("shell: fork failed"); return -1; }
    if (pid == 0) {
        // child: hand over to the "new program" via host execve
        long r = sb_execve(argv[0], argv);
        print("shell: execve failed (code ");
        print_int(r);
        println(")");
        sb_exit(127);
    }
    // parent: wait for the child (spin: yield while the scheduler runs it)
    int status = 0;
    long w;
    while ((w = sb_wait4(pid, &status)) < 0) {
        if (w == -EAGAIN) { sb_yield(); continue; }
        print("shell: wait4 failed, code ");
        print_int(w);
        println("");
        return -1;
    }
    return status;
}

// ================= exec entry (host target for execve) =================
__attribute__((noreturn)) void __sb_exec_entry(void) {
    // The host has filled __sb_exec_path / __sb_exec_argv / storage globals.
    // Rebuild real argv pointers from storage, then dispatch by argv[0].
    char* argv[ARGV_MAX];
    int argc = 0;
    for (int i = 0; i < ARGV_MAX; i++) {
        if (__sb_exec_argv_storage[i][0] == 0 && i > 0) break;
        argv[i] = __sb_exec_argv_storage[i];
        argc = i + 1;
    }
    argv[argc] = 0;
    if (argc == 0) { argv[0] = __sb_exec_path; argc = 1; argv[1] = 0; }
    int rc = run_argv(argv[0], argv);
    sb_exit(rc);
}

// ================= shell =================

// The ELF entry point. libriscv's setup_linux() has already set up
// the stack, so we can just run the shell loop.
__attribute__((noreturn)) void _start(void) {
    // Identify ourselves to the host: we are the shell.
    // (The host knows because it launched us; nothing to do here.)

    char line[LINE_MAX];
    char *seg_a, *seg_b;
    char *argv_a[ARGV_MAX], *argv_b[ARGV_MAX];

    for (;;) {
        print(PROMPT);
        long n = read_line(line, sizeof(line));
        if (n < 0) break;                 // EOF
        char* cmd = str_trim(line);
        if (*cmd == 0) continue;

        // Builtins that must run IN the shell (no fork)
        if (str_eq(cmd, "exit") || str_eq(cmd, "quit")) {
            println("bye");
            sb_exit(0);
        }
        if (str_eq(cmd, "help")) { cmd_help(); continue; }
        if (str_eq(cmd, "pwd"))  { cmd_pwd(); continue; }
        if (str_eq(cmd, "echo")) { // echo with no pipe runs inline
            char* rest = cmd + 4;
            cmd_echo(str_trim(rest));
            continue;
        }
        if (str_eq(cmd, "cd") || str_find(cmd, "cd ") == cmd) {
            char* rest = str_trim(cmd + 2);
            cmd_cd(rest);
            continue;
        }

        // Pipeline split: cmd_a | cmd_b
        split_pipe(cmd, &seg_a, &seg_b);

        int argc_a = split_args(seg_a, argv_a, ARGV_MAX);
        if (argc_a == 0) continue;

        if (seg_b == 0) {
            // single command: fork + execve
            long rc = run_external(argv_a);
            (void)rc;
            continue;
        }

        // ---- pipeline: cmd_a | cmd_b ----
        // Build another argv for the right side
        int argc_b = split_args(seg_b, argv_b, ARGV_MAX);
        if (argc_b == 0) { println("shell: empty pipe segment"); continue; }

        int fds[2];
        if (sb_pipe2(fds) != 0) { println("shell: pipe failed"); continue; }

        long pid_a = sb_fork();
        if (pid_a < 0) { println("shell: fork failed"); continue; }

        if (pid_a == 0) {
            // child A: stdout -> pipe write end
            sb_dup3(fds[1], 1, 0);
            sb_close(fds[0]);
            sb_close(fds[1]);
            long r = sb_execve(argv_a[0], argv_a);
            print("shell: execve A failed (code ");
            print_int(r);  println(")");
            sb_exit(126);
        }

        long pid_b = sb_fork();
        if (pid_b < 0) { println("shell: fork failed"); continue; }

        if (pid_b == 0) {
            // child B: stdin <- pipe read end
            sb_dup3(fds[0], 0, 0);
            sb_close(fds[0]);
            sb_close(fds[1]);
            long r = sb_execve(argv_b[0], argv_b);
            print("shell: execve B failed (code ");
            print_int(r);  println(")");
            sb_exit(126);
        }

        // parent: close both ends (so EOF propagates when writers exit)
        sb_close(fds[0]);
        sb_close(fds[1]);

        // wait for both children
        int st1 = 0, st2 = 0;
        long w1, w2;
        while ((w1 = sb_wait4(pid_a, &st1)) < 0 && w1 == -EAGAIN) sb_yield();
        while ((w2 = sb_wait4(pid_b, &st2)) < 0 && w2 == -EAGAIN) sb_yield();
    }

    sb_exit(0);
}