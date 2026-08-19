#include "process.hpp"
#include <cstdio>
#include <cstring>

namespace sandbox {

ProcessManager* ProcessManager::g_instance = nullptr;

// ================== helpers ==================

static Process& cur_proc(Machine& machine) {
    return ProcessManager::instance().process(machine);
}
static GAddr gsys(Machine& m, int idx) {
    return m.template sysarg<GAddr>(idx);
}
static long gsysi(Machine& m, int idx) {
    return (long)m.template sysarg<long>(idx);
}

// Read a NUL-terminated guest string.
static std::string guest_string(Machine& m, GAddr addr) {
    if (addr == 0) return {};
    return m.memory.memstring(addr);
}

// 写任意字节到 guest 内存。
// 注意：此 sandbox 以 RISCV_FLAT_RW_ARENA + RISCV_VIRTUAL_PAGING 编译，
// CoW fork 出的子进程上 libriscv 的 copy_to_guest/memcpy 对某些地址写入不可靠
// （实测 `m.memory.write<uint8_t>` 可靠、`memcpy` 偶发不生效）。
// 因此统一用逐字节 write<uint8_t> 写入，确保跨进程一致。
static void write_guest_bytes(Machine& m, GAddr dst, const void* src, size_t len) {
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; i++)
        m.memory.write<uint8_t>(dst + i, s[i]);
}

// Read a vector of guest pointers (argv).
static std::vector<std::string> guest_argv(Machine& m, GAddr argv_addr) {
    std::vector<std::string> out;
    if (argv_addr == 0) return out;
    for (unsigned i = 0; i < 64; i++) {
        GAddr p = 0;
        m.memory.memcpy_out(&p, argv_addr + i * sizeof(GAddr), sizeof(GAddr));
        if (p == 0) break;
        out.push_back(guest_string(m, p));
    }
    return out;
}

// ================== fd / pipe helpers ==================

int ProcessManager::alloc_vfd(Process& p, FdTarget target) {
    int vfd = m_next_fd++;
    p.fds[vfd] = target;
    return vfd;
}

FdTarget* ProcessManager::fd_target(Process& p, int vfd) {
    auto it = p.fds.find(vfd);
    if (it == p.fds.end()) return nullptr;
    return &it->second;
}

void ProcessManager::close_vfd(Process& p, int vfd) {
    auto it = p.fds.find(vfd);
    if (it == p.fds.end()) return;
    FdTarget t = it->second;   // 拷贝：erase 后引用失效
    if (t.pipe_slot >= 0 && (size_t)t.pipe_slot < m_pipes.size() && m_pipes[t.pipe_slot]) {
        auto& pipe = m_pipes[t.pipe_slot];
        if (t.kind == FdTarget::PipeRead) {
            pipe->readers--;
        } else if (t.kind == FdTarget::PipeWrite) {
            pipe->writers--;
            // 最后一个写端关闭 -> EOF：唤醒所有阻塞的读者。
            if (pipe->writers == 0)
                wake_readers(t.pipe_slot);
        }
    }
    p.fds.erase(it);
}

// ================== syscall handlers ==================

static void h_exit(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    int code = (int)gsysi(m, 0);
    // 只标记 ZOMBIE + stop，绝不在 handler 里删除进程：
    // 调度器正持有对 m_procs 的引用，删除会悬垂。
    pm.do_exit(p, code);
}

static void h_fork(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& parent = cur_proc(m);
    auto& child = pm.do_fork(parent);
    // do_fork 已让 child 跳过 ecall（pc+4）并以 a0=0 继续，
    // 因此本 handler 只会在 parent 机器上执行一次。
    m.set_result(child.pid);
}

static void h_execve(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string path = guest_string(m, gsys(m, 0));
    const GAddr argv_addr = gsys(m, 1);
    pm.do_exec(p, path, argv_addr);
}

static void h_wait4(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& parent = cur_proc(m);
    int wanted = (int)gsysi(m, 0);
    GAddr status_addr = gsys(m, 1);

    // 找 zombie child；只标记 REAPED，绝不在此处 erase（调度器在遍历表）。
    for (auto& pp : pm.processes()) {
        Process& child = *pp;
        if (child.state != PState::ZOMBIE) continue;
        if (child.parent_pid != parent.pid) continue;
        if (wanted != -1 && child.pid != wanted) continue;
        int status = (child.exit_code & 0xFF) << 8;
        if (status_addr)
            write_guest_bytes(m, status_addr, &status, sizeof(status));
        child.state = PState::REAPED;   // 由 run loop 从表里删除
        m.set_result(child.pid);
        return;
    }
    // 没有 zombie：虚拟阻塞；child 退出时 do_exit 会唤醒我们。
    parent.state = PState::WAITING_ON_CHILD;
    m.set_result(-SB_EAGAIN);
    m.stop();
}

static void h_pipe2(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    GAddr fds_addr = gsys(m, 0);

    auto pipe = std::make_unique<Pipe>();
    int slot = (int)pm.pipes().size();
    int rfd = pm.alloc_vfd(p, FdTarget{FdTarget::PipeRead, slot});
    int wfd = pm.alloc_vfd(p, FdTarget{FdTarget::PipeWrite, slot});
    pipe->readers = 1;
    pipe->writers = 1;
    pm.pipes().push_back(std::move(pipe));

    int fds[2] = { rfd, wfd };
    write_guest_bytes(m, fds_addr, fds, sizeof(fds));
    m.set_result(0);
}

static void h_dup3(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    int oldfd = (int)gsysi(m, 0);
    int newfd = (int)gsysi(m, 1);

    if (oldfd == newfd) { m.set_result(0); return; }
    FdTarget* old = pm.fd_target(p, oldfd);
    if (!old) { m.set_result(-SB_EBADF); return; }
    FdTarget target = *old;          // 先拷贝：close_vfd 可能使该指针失效
    pm.close_vfd(p, newfd);          // 关闭旧目标，递减其引用计数
    // 复制 pipe 目标：递增该端引用计数，否则 EOF 判定错误（writers/readers 失真）。
    if (target.pipe_slot >= 0 && (size_t)target.pipe_slot < pm.pipes().size() && pm.pipes()[target.pipe_slot]) {
        auto& pipe = pm.pipes()[target.pipe_slot];
        if (target.kind == FdTarget::PipeRead) pipe->readers++;
        else if (target.kind == FdTarget::PipeWrite) pipe->writers++;
    }
    p.fds[newfd] = target;
    m.set_result(0);
}

static void h_close(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    int vfd = (int)gsysi(m, 0);
    // 0/1/2 若被 dup3 重定向过也在表中，统一走 close_vfd。
    pm.close_vfd(p, vfd);
    m.set_result(0);
}

static void h_read(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    int vfd = (int)gsysi(m, 0);
    GAddr buf = gsys(m, 1);
    size_t len = (size_t)gsys(m, 2);
    if (len == 0) { m.set_result(0); return; }

    // 1) 先查 fd 表：dup3 后 0/1/2 可能是 pipe 读端。
    FdTarget* t = pm.fd_target(p, vfd);
    if (t && t->kind == FdTarget::PipeRead) {
        auto& pipe = pm.pipes()[t->pipe_slot];
        if (!pipe) { m.set_result(-EBADF); return; }
        if (!pipe->buffer.empty()) {
            size_t n = std::min(len, pipe->buffer.size());
            std::vector<uint8_t> tmp(n);
            for (size_t i = 0; i < n; i++) { tmp[i] = pipe->buffer.front(); pipe->buffer.pop_front(); }
            write_guest_bytes(m, buf, tmp.data(), n);
            m.set_result((long)n);
            return;
        }
        if (pipe->writers == 0) { m.set_result(0); return; }   // EOF
        // 管道空但有写端：虚拟阻塞，让出 CPU，写端数据/EOF 到达时被唤醒。
        p.state = PState::WAITING_ON_INPUT;
        m.set_result(-SB_EAGAIN);
        m.stop();
        return;
    }
    // 2) stdio stdin：shell 的主机输入队列。
    if (vfd == 0) {
        if (!p.stdin_queue.empty()) {
            size_t n = std::min(len, p.stdin_queue.size());
            std::vector<char> tmp(n);
            for (size_t i = 0; i < n; i++) { tmp[i] = p.stdin_queue.front(); p.stdin_queue.pop_front(); }
            write_guest_bytes(m, buf, tmp.data(), n);
            m.set_result((long)n);
            return;
        }
        // 无输入：虚拟阻塞，由 feed_shell_input / push_shell_input 唤醒。
        p.state = PState::WAITING_ON_INPUT;
        m.set_result(-SB_EAGAIN);
        m.stop();
        return;
    }
    m.set_result(-SB_EBADF);
}

static void h_write(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    int vfd = (int)gsysi(m, 0);
    GAddr buf = gsys(m, 1);
    size_t len = (size_t)gsys(m, 2);
    if (len == 0) { m.set_result(0); return; }

    // 1) 先查 fd 表：dup3 后 fd 1/2 可能是 pipe 写端，必须优先于 stdio 特例，
    //    否则管道数据会被错误送到打印机。
    FdTarget* t = pm.fd_target(p, vfd);
    if (t && t->kind == FdTarget::PipeWrite) {
        auto& pipe = pm.pipes()[t->pipe_slot];
        if (!pipe) { m.set_result(-EBADF); return; }
        auto view = m.memory.memview(buf, len);
        for (size_t i = 0; i < len; i++) pipe->buffer.push_back(view[i]);
        pm.wake_readers(t->pipe_slot);   // 数据可用：唤醒阻塞的读者
        m.set_result((long)len);
        return;
    }
    // 2) stdout/stderr -> host 打印机（仅当未被重定向到 pipe）。
    if (vfd == 1 || vfd == 2) {
        auto view = m.memory.memview(buf, len);
        m.print(view.data(), view.size());
        m.set_result((long)len);
        return;
    }
    m.set_result(-SB_EBADF);
}

static void h_yield(Machine& m) {
    // 单纯结束当前时间片；保持 RUNNABLE，由调度器继续排。
    m.set_result(0);
    m.stop();
}

static void h_getpid(Machine& m) {
    auto& p = cur_proc(m);
    m.set_result(p.pid);
}

// ================== VFS syscall handlers ==================

static void h_vfs_exists(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string raw = guest_string(m, gsys(m, 0));
    const std::string path = pm.vfs().absolutize(p.cwd, raw);
    m.set_result(pm.vfs().kind(path));
}

static void h_vfs_readdir(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string raw = guest_string(m, gsys(m, 0));
    const std::string path = pm.vfs().absolutize(p.cwd, raw);
    GAddr buf = gsys(m, 1);
    size_t len = (size_t)gsys(m, 2);
    std::string out;
    long n = pm.vfs().readdir(path, out);
    if (n < 0) { m.set_result(-2); return; }
    if ((size_t)n > len) { m.set_result(-SB_ENOMEM); return; } // buffer too small
    write_guest_bytes(m, buf, out.data(), out.size());
    m.set_result(n);
}

static void h_vfs_mkdir(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string raw = guest_string(m, gsys(m, 0));
    const std::string path = pm.vfs().absolutize(p.cwd, raw);
    if (pm.vfs().mkdir_p(path)) m.set_result(0);
    else m.set_result(-1);
}

static void h_vfs_read_file(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string raw = guest_string(m, gsys(m, 0));
    const std::string path = pm.vfs().absolutize(p.cwd, raw);
    GAddr buf = gsys(m, 1);
    size_t len = (size_t)gsys(m, 2);
    size_t offset = (size_t)gsys(m, 3);
    std::string content;
    long n = pm.vfs().read(path, content);
    if (n < 0) { m.set_result(-2); return; }
    if (offset >= (size_t)n) { m.set_result(0); return; }    // EOF
    size_t to_copy = std::min((size_t)n - offset, len);
    write_guest_bytes(m, buf, content.data() + offset, to_copy);
    m.set_result((long)to_copy);
}

static void h_vfs_write_file(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string raw = guest_string(m, gsys(m, 0));
    const std::string path = pm.vfs().absolutize(p.cwd, raw);
    GAddr buf = gsys(m, 1);
    size_t len = (size_t)gsys(m, 2);
    auto view = m.memory.memview(buf, len);
    std::string content((const char*)view.data(), view.size());
    if (pm.vfs().write_file(path, content)) m.set_result((long)len);
    else m.set_result(-1);
}

static void h_vfs_unlink(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string raw = guest_string(m, gsys(m, 0));
    const std::string path = pm.vfs().absolutize(p.cwd, raw);
    if (pm.vfs().remove(path)) m.set_result(0);
    else m.set_result(-2);
}

static void h_vfs_getcwd(Machine& m) {
    auto& p = cur_proc(m);
    GAddr buf = gsys(m, 0);
    size_t len = (size_t)gsys(m, 1);
    if (p.cwd.size() + 1 > len) { m.set_result(-SB_ENOMEM); return; }
    write_guest_bytes(m, buf, p.cwd.data(), p.cwd.size() + 1);
    m.set_result(0);
}

static void h_vfs_chdir(Machine& m) {
    auto& pm = ProcessManager::instance();
    auto& p = cur_proc(m);
    const std::string raw = guest_string(m, gsys(m, 0));
    const std::string path = pm.vfs().absolutize(p.cwd, raw);
    if (pm.vfs().kind(path) == 2) { p.cwd = path; m.set_result(0); }
    else m.set_result(-2);
}

// ================== install ==================

void ProcessManager::install_syscall_handlers() {
    if (m_handlers_installed) return;
    m_handlers_installed = true;

    Machine::install_syscall_handler(SYS_SB_EXIT,   h_exit);
    Machine::install_syscall_handler(SYS_SB_FORK,   h_fork);
    Machine::install_syscall_handler(SYS_SB_EXECVE, h_execve);
    Machine::install_syscall_handler(SYS_SB_WAIT4,  h_wait4);
    Machine::install_syscall_handler(SYS_SB_PIPE2,  h_pipe2);
    Machine::install_syscall_handler(SYS_SB_DUP3,   h_dup3);
    Machine::install_syscall_handler(SYS_SB_CLOSE,  h_close);
    Machine::install_syscall_handler(SYS_SB_READ,   h_read);
    Machine::install_syscall_handler(SYS_SB_WRITE,  h_write);
    Machine::install_syscall_handler(SYS_SB_YIELD,  h_yield);
    Machine::install_syscall_handler(SYS_SB_GETPID, h_getpid);

    Machine::install_syscall_handler(SYS_VFS_EXISTS,     h_vfs_exists);
    Machine::install_syscall_handler(SYS_VFS_READDIR,    h_vfs_readdir);
    Machine::install_syscall_handler(SYS_VFS_MKDIR,      h_vfs_mkdir);
    Machine::install_syscall_handler(SYS_VFS_READ_FILE,  h_vfs_read_file);
    Machine::install_syscall_handler(SYS_VFS_WRITE_FILE, h_vfs_write_file);
    Machine::install_syscall_handler(SYS_VFS_UNLINK,     h_vfs_unlink);
    Machine::install_syscall_handler(SYS_VFS_GETCWD,     h_vfs_getcwd);
    Machine::install_syscall_handler(SYS_VFS_CHDIR,      h_vfs_chdir);
}

// ================== create shell ==================

Machine& ProcessManager::create_shell(const std::vector<uint8_t>& binary) {
    auto opts = riscv::MachineOptions<8>{};
    opts.memory_max = 64ull << 20;
    opts.stack_size = 1u << 20;
    // 不设置 default_exit_function：guest 没有 fast_exit，
    // 退出统一走 SYS_SB_EXIT，由 do_exit 处理。

    auto machine = std::make_unique<Machine>(binary, opts);
    machine->setup_linux({"sandbox-shell"}, {"PATH=/bin"});
    // 只安装自定义 500+ syscalls，不启用任何 libriscv 内置 linux syscall。

    g_instance = this;

    auto proc = std::make_unique<Process>(1, 0, std::move(machine), true);
    proc->machine->template set_userdata<Process>(proc.get());
    Machine& m = *proc->machine;
    m_procs.push_back(std::move(proc));

    // 解析 exec 目标符号。
    m_exec_entry = m.address_of("__sb_exec_entry");
    m_exec_path_addr = m.address_of("__sb_exec_path");
    m_exec_argv_addr = m.address_of("__sb_exec_argv");
    m_exec_argv_storage_addr = m.address_of("__sb_exec_argv_storage");
    if (m_exec_entry == 0 || m_exec_path_addr == 0 ||
        m_exec_argv_addr == 0 || m_exec_argv_storage_addr == 0) {
        fprintf(stderr, "FATAL: sandbox symbols not found in guest ELF\n");
        std::abort();
    }
    return m;
}

// ================== fork ==================

Process& ProcessManager::do_fork(Process& parent) {
    // libriscv CoW fork：复制寄存器（含 PC）与内存。
    // handler 运行时 parent 的 PC = 正在执行的 ecall 地址。
    // 让 child 跳过这条 ecall（pc+4）并以 a0=0 继续，
    // 这样 child 不会重入本 syscall handler（否则会无限 fork）。
    auto child_machine = std::make_unique<Machine>(*parent.machine, riscv::MachineOptions<8>{});
    child_machine->cpu.registers().pc += 4;
    child_machine->set_result(0);   // child 的 fork() 返回 0

    auto proc = std::make_unique<Process>(m_next_pid++, parent.pid, std::move(child_machine), false);
    auto* proc_ptr = proc.get();
    proc->cwd = parent.cwd;
    proc->fds = parent.fds;   // 复制 fd 表；每个 pipe 端的引用计数 +1
    for (auto& [vfd, t] : proc->fds) {
        (void)vfd;
        if (t.kind == FdTarget::PipeRead && t.pipe_slot >= 0 &&
            (size_t)t.pipe_slot < m_pipes.size() && m_pipes[t.pipe_slot])
            m_pipes[t.pipe_slot]->readers++;
        else if (t.kind == FdTarget::PipeWrite && t.pipe_slot >= 0 &&
            (size_t)t.pipe_slot < m_pipes.size() && m_pipes[t.pipe_slot])
            m_pipes[t.pipe_slot]->writers++;
    }
    // 注意：不复制 stdin_queue —— 新程序不应继承 shell 的输入。
    proc->machine->template set_userdata<Process>(proc_ptr);
    proc->state = PState::RUNNABLE;
    m_procs.push_back(std::move(proc));
    return *proc_ptr;
}

// ================== execve ==================

void ProcessManager::do_exec(Process& child, const std::string& path, GAddr argv_addr) {
    (void)path; // guest 端按 argv[0] 重新分派命令

    auto argv = guest_argv(*child.machine, argv_addr);
    auto& m = *child.machine;

    // 写 exec 上下文到 guest 全局变量（child 通过 CoW 写入）。
    std::string name = argv.empty() ? std::string("?") : argv[0];
    auto* path_ptr = m.memory.template memarray<char>(m_exec_path_addr, 128);
    std::memset(path_ptr, 0, 128);
    std::memcpy(path_ptr, name.data(), std::min<size_t>(name.size(), 127));

    auto* storage = m.memory.template memarray<char>(m_exec_argv_storage_addr, 16 * 64);
    std::memset(storage, 0, 16 * 64);
    for (size_t i = 0; i < argv.size() && i < 16; i++)
        std::memcpy(storage + i * 64, argv[i].data(), std::min<size_t>(argv[i].size(), 63));

    // 新程序不继承 shell 的 stdin 输入队列。
    child.stdin_queue.clear();

    // 重置寄存器：新栈、干净调用帧。
    m.cpu.reg(riscv::REG_SP) = m.memory.stack_initial() & ~GAddr(0xF);
    m.cpu.reg(riscv::REG_RA) = 0;   // __sb_exec_entry 是 noreturn，无需返回地址
    m.cpu.reg(riscv::REG_ARG0) = 0; // a0
    m.cpu.reg(riscv::REG_ARG1) = 0; // a1
    m.cpu.reg(8) = 0;               // s0/fp
    m.cpu.reg(9) = 0;               // s1

    // 跳转到 __sb_exec_entry。
    // 默认 switch-based dispatcher 在 syscall handler 修改 registers().pc 后，
    // 从 registers().pc + 4 恢复执行（见 rv32i_syscall 的跳转分支），
    // 因此这里设置 入口-4，实际执行从入口开始。
    // 不重置 instruction counter，这样调度器能继续看到该进程的进度。
    m.cpu.registers().pc = m_exec_entry - 4;
}

// ================== exit ==================

void ProcessManager::do_exit(Process& p, int code) {
    p.exit_code = code;
    p.state = PState::ZOMBIE;
    // 关闭所有 fd：递减 pipe 引用计数；写端归零时唤醒阻塞读者（EOF）。
    while (!p.fds.empty())
        close_vfd(p, p.fds.begin()->first);
    // 唤醒正在 wait4 该进程的父进程。
    for (auto& pp : m_procs) {
        if (pp->pid == p.parent_pid && pp->state == PState::WAITING_ON_CHILD)
            pp->state = PState::RUNNABLE;
    }
    p.machine->stop();
}

// ================== scheduler ==================

bool ProcessManager::execute_slice(Process& p, uint64_t quantum) {
    if (p.state != PState::RUNNABLE) return false;
    auto& m = *p.machine;
    auto before = m.instruction_counter();
    try {
        m.simulate<false>(quantum, before);
    } catch (const riscv::MachineException& e) {
        fprintf(stderr, "[pid %d] machine exception: %s\n", p.pid, e.what());
        do_exit(p, 1);
        return true;   // 崩溃退出也是事件
    }
    if (m.instruction_counter() > before) return true;  // 有执行进度
    if (p.state == PState::ZOMBIE) return true;         // 本 slice 内退出
    return false;                                       // 阻塞或未推进
}

void ProcessManager::run(uint64_t quantum, unsigned max_rounds_without_progress) {
    unsigned idle_rounds = 0;
    while (idle_rounds < max_rounds_without_progress) {
        bool any_progress = false;

        // 每轮调度：用索引遍历 —— handler 内 do_fork 会 push_back 新进程，
        // 迭代器会失效，索引安全。
        for (size_t i = 0; i < m_procs.size(); i++) {
            auto& p = *m_procs[i];
            // 先喂 shell 输入（可能唤醒 WAITING_ON_INPUT 的 shell）。
            if (p.is_shell) feed_shell_input(p);
            if (p.state != PState::RUNNABLE) continue;
            if (execute_slice(p, quantum)) any_progress = true;
        }

        // 清理：REAPED（wait4 已取走状态）；shell 退出 = sandbox 结束。
        for (auto it = m_procs.begin(); it != m_procs.end(); ) {
            Process& p = **it;
            if (p.state == PState::REAPED || (p.is_shell && p.state == PState::ZOMBIE)) {
                bool was_shell = p.is_shell;
                it = m_procs.erase(it);
                any_progress = true;
                if (was_shell) { m_procs.clear(); return; }   // shell 没了
            } else ++it;
        }

        if (!any_progress) idle_rounds++;
        else idle_rounds = 0;
    }
}

} // namespace sandbox
