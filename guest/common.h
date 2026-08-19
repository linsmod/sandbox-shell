#pragma once
// libriscv sandbox guest common definitions
// Freestanding RISC-V 64-bit guest, compiled with zig cc.
// All syscall numbers are custom (400-510), registered only by the host
// ProcessManager. This keeps the guest completely independent of libriscv's
// built-in syscall handlers (zero intrusion).
// NOTE: numbers must stay < 512 (RISCV_SYSCALLS_MAX). 0-399 are the
// libriscv built-in Linux ABI slots; we use 400+ for VFS and 500+ for process.

typedef unsigned long  size_t;
typedef long           ssize_t;
typedef int            pid_t;

/* ---- Sandbox process syscalls (host ProcessManager) ---- */
#define SYS_SB_EXIT      500   /* (code) -> never returns            */
#define SYS_SB_FORK      501   /* () -> child=0, parent=childpid     */
#define SYS_SB_EXECVE    502   /* (path, argv) -> -1 on error        */
#define SYS_SB_WAIT4     503   /* (pid, status*) -> child pid        */
#define SYS_SB_PIPE2     504   /* (int fds[2]) -> 0 ok               */
#define SYS_SB_DUP3      505   /* (oldfd, newfd, flags) -> 0 ok      */
#define SYS_SB_CLOSE     506   /* (fd) -> 0 ok                       */
#define SYS_SB_READ      507   /* (fd, buf, len) -> bytes            */
#define SYS_SB_WRITE     508   /* (fd, buf, len) -> bytes            */
#define SYS_SB_YIELD     509   /* () -> 0 (yield to other processes) */
#define SYS_SB_GETPID    510   /* () -> pid                          */

/* ---- Virtual filesystem syscalls (host VFS) ---- */
#define SYS_VFS_EXISTS     400  /* (path) -> 0=none, 1=file, 2=dir, -1=err */
#define SYS_VFS_READDIR    401  /* (path, buf, size) -> bytes written      */
#define SYS_VFS_MKDIR      402  /* (path) -> 0 ok, -1 err                  */
#define SYS_VFS_READ_FILE  403  /* (path, buf, size, offset) -> bytes, 0=EOF */
#define SYS_VFS_WRITE_FILE 404  /* (path, data, size) -> bytes written     */
#define SYS_VFS_UNLINK     405  /* (path) -> 0 ok, -1 err                  */
#define SYS_VFS_GETCWD     406  /* (buf, size) -> 0 ok                     */
#define SYS_VFS_CHDIR      407  /* (path) -> 0 ok, -1 err                  */

#define EAGAIN 11

/* ---- Raw syscall wrappers (RISC-V ABI, custom numbers) ---- */
static inline long syscall0(long n) {
	register long a0 asm("a0");
	register long a7 asm("a7") = n;
	asm volatile("ecall" : "=r"(a0) : "r"(a7) : "memory");
	return a0;
}
static inline long syscall1(long n, long a0v) {
	register long a0 asm("a0") = a0v;
	register long a7 asm("a7") = n;
	asm volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
	return a0;
}
static inline long syscall2(long n, long a0v, long a1v) {
	register long a0 asm("a0") = a0v;
	register long a1 asm("a1") = a1v;
	register long a7 asm("a7") = n;
	asm volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
	return a0;
}
static inline long syscall3(long n, long a0v, long a1v, long a2v) {
	register long a0 asm("a0") = a0v;
	register long a1 asm("a1") = a1v;
	register long a2 asm("a2") = a2v;
	register long a7 asm("a7") = n;
	asm volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
	return a0;
}
static inline long syscall4(long n, long a0v, long a1v, long a2v, long a3v) {
	register long a0 asm("a0") = a0v;
	register long a1 asm("a1") = a1v;
	register long a2 asm("a2") = a2v;
	register long a3 asm("a3") = a3v;
	register long a7 asm("a7") = n;
	asm volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a3), "r"(a7) : "memory");
	return a0;
}

static inline long sb_fork(void)      { return syscall0(SYS_SB_FORK); }
static inline long sb_execve(const char* path, char* const argv[]) {
	return syscall2(SYS_SB_EXECVE, (long)path, (long)argv);
}
static inline long sb_wait4(pid_t pid, int* status) {
	return syscall2(SYS_SB_WAIT4, pid, (long)status);
}
static inline long sb_pipe2(int fds[2]) { return syscall1(SYS_SB_PIPE2, (long)fds); }
static inline long sb_dup3(int oldfd, int newfd, int flags) {
	return syscall3(SYS_SB_DUP3, oldfd, newfd, flags);
}
static inline long sb_close(int fd)    { return syscall1(SYS_SB_CLOSE, fd); }
static inline long sb_read(int fd, void* buf, unsigned long len) {
	return syscall3(SYS_SB_READ, fd, (long)buf, (long)len);
}
static inline long sb_write(int fd, const void* buf, unsigned long len) {
	return syscall3(SYS_SB_WRITE, fd, (long)buf, (long)len);
}
static inline long sb_exit(int code)   { return syscall1(SYS_SB_EXIT, code); }
static inline long sb_yield(void)      { return syscall0(SYS_SB_YIELD); }
static inline long sb_getpid(void)     { return syscall0(SYS_SB_GETPID); }

static inline long vfs_exists(const char* path) { return syscall1(SYS_VFS_EXISTS, (long)path); }
static inline long vfs_readdir(const char* path, char* buf, unsigned long size) {
	return syscall3(SYS_VFS_READDIR, (long)path, (long)buf, (long)size);
}
static inline long vfs_mkdir(const char* path)  { return syscall1(SYS_VFS_MKDIR, (long)path); }
static inline long vfs_read_file(const char* path, char* buf, unsigned long size, unsigned long offset) {
	return syscall4(SYS_VFS_READ_FILE, (long)path, (long)buf, (long)size, (long)offset);
}
static inline long vfs_write_file(const char* path, const char* data, unsigned long size) {
	return syscall3(SYS_VFS_WRITE_FILE, (long)path, (long)data, (long)size);
}
static inline long vfs_unlink(const char* path) { return syscall1(SYS_VFS_UNLINK, (long)path); }
static inline long vfs_getcwd(char* buf, unsigned long size) {
	return syscall2(SYS_VFS_GETCWD, (long)buf, (long)size);
}
static inline long vfs_chdir(const char* path)  { return syscall1(SYS_VFS_CHDIR, (long)path); }

/* ---- Tiny string helpers (no libc) ---- */
static inline unsigned long str_len(const char* s) {
	unsigned long n = 0;
	while (s[n]) n++;
	return n;
}
static inline int str_eq(const char* a, const char* b) {
	while (*a && *b) {
		if (*a != *b) return 0;
		a++; b++;
	}
	return *a == *b;
}
static inline void str_cpy(char* dst, const char* src) {
	while ((*dst++ = *src++)) ;
}
static inline void str_cat(char* dst, const char* src) {
	while (*dst) dst++;
	str_cpy(dst, src);
}
static inline char* str_chr(char* s, char c) {
	while (*s) {
		if (*s == c) return s;
		s++;
	}
	return 0;
}
static inline char* str_trim(char* s) {
	while (*s == ' ' || *s == '\t') s++;
	return s;
}
static inline void str_rstrip(char* s) {
	unsigned long n = str_len(s);
	while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\n' || s[n-1] == '\t' || s[n-1] == '\r'))
		s[--n] = 0;
}
/* strstr: find needle in haystack, or 0 */
static inline const char* str_find(const char* hay, const char* needle) {
	if (!*needle) return hay;
	for (; *hay; hay++) {
		const char* h = hay;
		const char* n = needle;
		while (*h && *n && *h == *n) { h++; n++; }
		if (!*n) return hay;
	}
	return 0;
}