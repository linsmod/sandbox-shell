#pragma once
// Host-side ProcessManager for the libriscv sandbox.
//
// Core insight from docs/SANDBOX_SHELL_DESIGN.md:
//   "Machine<W> 天然是一个进程"
//
//   - one Machine per process               (registers + memory + fd table)
//   - Machine(const Machine&, opts) CoW     (the "fork" primitive)
//   - machine.simulate(MAX)                 (one time slice)
//   - machine.stop()                        (block / yield / exit)
//
// Processes are scheduled cooperatively with explicit states:
//   RUNNABLE -> simulate() -> WAITING_ON_INPUT / WAITING_ON_CHILD / ZOMBIE
//   blocked processes are skipped by the scheduler, and woken by events
//   (pipe write, EOF, child exit, host stdin).
// All sandbox syscalls use custom numbers 500+ registered only here.
// Zero intrusion into libriscv core.
#include <libriscv/machine.hpp>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include "vfs.hpp"

namespace sandbox {

using Machine = riscv::Machine<8>;
using GAddr   = riscv::address_type<8>;

// ---- Sandbox syscall numbers (must match guest/common.h) ----
enum : long {
    SYS_SB_EXIT     = 500,
    SYS_SB_FORK     = 501,
    SYS_SB_EXECVE   = 502,
    SYS_SB_WAIT4    = 503,
    SYS_SB_PIPE2    = 504,
    SYS_SB_DUP3     = 505,
    SYS_SB_CLOSE    = 506,
    SYS_SB_READ     = 507,
    SYS_SB_WRITE    = 508,
    SYS_SB_YIELD    = 509,
    SYS_SB_GETPID   = 510,

    // NOTE: must stay < 512 (RISCV_SYSCALLS_MAX). 0-399 are the libriscv
    // built-in Linux ABI slots; we use 400+ for VFS and 500+ for process.
    SYS_VFS_EXISTS     = 400,
    SYS_VFS_READDIR    = 401,
    SYS_VFS_MKDIR      = 402,
    SYS_VFS_READ_FILE  = 403,
    SYS_VFS_WRITE_FILE = 404,
    SYS_VFS_UNLINK     = 405,
    SYS_VFS_GETCWD     = 406,
    SYS_VFS_CHDIR      = 407,
};

// NOTE: do not name these EAGAIN/EBADF/ENOMEM — libriscv's headers pull in
// <cerrno>, whose macros would expand our identifiers.
static constexpr long SB_EAGAIN  = 11;
static constexpr long SB_EBADF   = 9;
static constexpr long SB_ENOMEM  = 12;

struct Process;

// ---- A pipe lives in the ProcessManager, referenced by both ends. ----
struct Pipe {
    std::deque<uint8_t> buffer;
    int readers = 0;
    int writers = 0;
};

// ---- What a file descriptor refers to. ----
struct FdTarget {
    enum Kind { Stdio, PipeRead, PipeWrite } kind = Stdio;
    int pipe_slot = -1;
};

// ---- One guest process = one Machine + fd table + cwd + state. ----
enum class PState {
    RUNNABLE,
    WAITING_ON_INPUT,   // read blocked: retry when data/EOF arrives
    WAITING_ON_CHILD,   // wait4 blocked: retry when a child exits
    ZOMBIE,             // exited, waiting to be reaped by parent
    REAPED,             // status collected by wait4
};

struct Process {
    int pid = 0;
    int parent_pid = 0;
    PState state = PState::RUNNABLE;
    bool is_shell = false;
    int exit_code = 0;
    std::unique_ptr<Machine> machine;
    std::deque<char> stdin_queue;          // host-fed stdin for the shell
    std::map<int, FdTarget> fds;           // 0,1,2 default to Stdio
    std::string cwd = "/";

    Process(int p, int pp, std::unique_ptr<Machine> m, bool shell)
        : pid(p), parent_pid(pp), is_shell(shell), machine(std::move(m)) {}
};

class ProcessManager {
public:
    explicit ProcessManager() = default;

    // ---- lifecycle ----
    void install_syscall_handlers();
    Machine& create_shell(const std::vector<uint8_t>& binary);
    void run(uint64_t quantum, unsigned max_rounds_without_progress = 200);

    // ---- accessors used by syscall handlers ----
    static ProcessManager& instance() { return *g_instance; }
    Process& process(Machine& m) { return *m.template get_userdata<Process>(); }
    VFS& vfs() { return m_vfs; }
    std::deque<std::unique_ptr<Process>>& processes() { return m_procs; }
    std::vector<std::unique_ptr<Pipe>>& pipes() { return m_pipes; }

    // ---- virtual fd / pipe manipulation (used by handlers) ----
    int alloc_vfd(Process& p, FdTarget target);
    FdTarget* fd_target(Process& p, int vfd);
    // 关闭 fd：递减 pipe 引用计数；pipe 写端归零时唤醒阻塞读者（EOF）。
    // 只修改 fd 表与 refcount，绝不删除 Process —— 删除只由 run loop 完成。
    void close_vfd(Process& p, int vfd);

    // ---- process operations (called by syscall handlers) ----
    // 返回 child 引用；parent 机器的 handler 负责 set_result(child.pid)。
    // 注意：do_fork 会让 child 跳过 ecall（pc+4）并以 a0=0 继续，
    // 因此 handler 绝不会在 child 上重入（否则会无限 fork）。
    Process& do_fork(Process& parent);
    void do_exec(Process& child, const std::string& path, GAddr argv_addr);
    void do_exit(Process& p, int code);

    // ---- scheduling helpers ----
    bool execute_slice(Process& p, uint64_t quantum);
    void push_shell_input(const std::string& line) {
        for (char c : line) m_shell_stdin.push_back(c);
        m_shell_stdin.push_back('\n');
    }
    void feed_shell_input(Process& p) {
        if (!p.is_shell) return;
        bool had = !m_shell_stdin.empty();
        while (!m_shell_stdin.empty()) {
            p.stdin_queue.push_back(m_shell_stdin.front());
            m_shell_stdin.pop_front();
        }
        if (had && p.state == PState::WAITING_ON_INPUT)
            p.state = PState::RUNNABLE;
    }
    // Wake all processes blocked reading a pipe slot (data or EOF available).
    void wake_readers(int slot) {
        for (auto& pp : m_procs) {
            if (pp->state != PState::WAITING_ON_INPUT) continue;
            for (auto& [vfd, t] : pp->fds) {
                (void)vfd;
                if (t.kind == FdTarget::PipeRead && t.pipe_slot == slot) {
                    pp->state = PState::RUNNABLE;
                    break;
                }
            }
        }
    }

private:
	static ProcessManager* g_instance;

    std::deque<std::unique_ptr<Process>> m_procs;
    std::vector<std::unique_ptr<Pipe>> m_pipes;
    std::deque<char> m_shell_stdin;
    VFS m_vfs;
    int m_next_pid = 2;               // shell is pid 1
    int m_next_fd  = 0x1000;
    GAddr m_exec_entry = 0;
    GAddr m_exec_path_addr = 0;
    GAddr m_exec_argv_addr = 0;
    GAddr m_exec_argv_storage_addr = 0;
    bool m_handlers_installed = false;

    friend class ProcessManagerAccess;
};

} // namespace sandbox