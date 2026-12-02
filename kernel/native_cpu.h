#ifndef KERNEL_NATIVE_CPU_H
#define KERNEL_NATIVE_CPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "misc.h"

struct mm;
struct fd;
struct cpu_state;
struct native_cpu_mm;

// Enable/disable 1:1 native ARM64 CPU passthrough for 16 KB-compatible
// ARM64 Linux ELF binaries (Debian 13 / Fedora 44 / Ubuntu / Arch ARM64).
// Non-ARM64 (x86_64) or 4 KB-conflicting binaries always fall back cleanly
// to the Asbestos JIT / interpreter.
bool native_cpu_enabled(void);
void native_cpu_set_enabled(bool enabled);
bool native_cpu_is_supported(void);
void native_cpu_stats(uint64_t *execs, uint64_t *syscalls, uint64_t *tls_ops,
                      uint64_t *patched_insns, uint64_t *fallbacks);

#if defined(GUEST_ARM64) && defined(__aarch64__) && defined(__APPLE__)

struct native_cpu_mm *native_cpu_mm_new(void);
void native_cpu_mm_free(struct native_cpu_mm *nc);
struct native_cpu_mm *native_cpu_mm_copy(struct native_cpu_mm *src);

// Returns 0 on native exec commit, -ENOTSUP (positive/negative sentinel) to fall
// back cleanly to emulated elf_exec without mutating current->mm, or a negative
// Linux errno on fatal error.
#define NATIVE_CPU_FALLBACK (-9999)
int native_cpu_exec_try(struct fd *fd, const char *file,
                        size_t argc, const char *argv_buf,
                        size_t envc, const char *envp_buf,
                        uint32_t euid, uint32_t egid, bool secure);

int native_cpu_run_to_interrupt(struct cpu_state *cpu);

int native_cpu_user_read(struct mm *mm, addr_t addr, void *buf, size_t count);
int native_cpu_user_write(struct mm *mm, addr_t addr, const void *buf, size_t count);
int native_cpu_user_read_string(struct mm *mm, addr_t addr, char *buf, size_t max);

addr_t native_cpu_mmap(struct mm *mm, addr_t addr, uint64_t len,
                       dword_t prot, dword_t flags, sdword_t fd_no, qword_t offset);
int_t native_cpu_munmap(struct mm *mm, addr_t addr, addr_t len);
int_t native_cpu_mprotect(struct mm *mm, addr_t addr, addr_t len, int_t prot);
addr_t native_cpu_brk(struct mm *mm, addr_t new_brk);

#else

#define NATIVE_CPU_FALLBACK (-9999)
static inline struct native_cpu_mm *native_cpu_mm_new(void) { return NULL; }
static inline void native_cpu_mm_free(struct native_cpu_mm *nc) { (void)nc; }
static inline struct native_cpu_mm *native_cpu_mm_copy(struct native_cpu_mm *src) { (void)src; return NULL; }
static inline int native_cpu_exec_try(struct fd *fd, const char *file,
                                      size_t argc, const char *argv_buf,
                                      size_t envc, const char *envp_buf,
                                      uint32_t euid, uint32_t egid, bool secure) {
    (void)fd; (void)file; (void)argc; (void)argv_buf; (void)envc; (void)envp_buf;
    (void)euid; (void)egid; (void)secure;
    return NATIVE_CPU_FALLBACK;
}
static inline int native_cpu_run_to_interrupt(struct cpu_state *cpu) { (void)cpu; return 0; }
static inline int native_cpu_user_read(struct mm *mm, addr_t addr, void *buf, size_t count) {
    (void)mm; (void)addr; (void)buf; (void)count; return 1;
}
static inline int native_cpu_user_write(struct mm *mm, addr_t addr, const void *buf, size_t count) {
    (void)mm; (void)addr; (void)buf; (void)count; return 1;
}
static inline int native_cpu_user_read_string(struct mm *mm, addr_t addr, char *buf, size_t max) {
    (void)mm; (void)addr; (void)buf; (void)max; return 1;
}
static inline addr_t native_cpu_mmap(struct mm *mm, addr_t addr, uint64_t len,
                                     dword_t prot, dword_t flags, sdword_t fd_no, qword_t offset) {
    (void)mm; (void)addr; (void)len; (void)prot; (void)flags; (void)fd_no; (void)offset;
    return (addr_t)-38;
}
static inline int_t native_cpu_munmap(struct mm *mm, addr_t addr, addr_t len) {
    (void)mm; (void)addr; (void)len; return -38;
}
static inline int_t native_cpu_mprotect(struct mm *mm, addr_t addr, addr_t len, int_t prot) {
    (void)mm; (void)addr; (void)len; (void)prot; return -38;
}
static inline addr_t native_cpu_brk(struct mm *mm, addr_t new_brk) {
    (void)mm; (void)new_brk; return 0;
}

#endif
#endif
