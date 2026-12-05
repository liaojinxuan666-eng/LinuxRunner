#if defined(GUEST_ARM64) && defined(__aarch64__) && defined(__APPLE__)
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/native_cpu.h"

static _Atomic bool g_native_cpu_enabled = false;
static _Atomic uint64_t g_stat_execs = 0;
static _Atomic uint64_t g_stat_syscalls = 0;
static _Atomic uint64_t g_stat_tls_ops = 0;
static _Atomic uint64_t g_stat_patched_insns = 0;
static _Atomic uint64_t g_stat_fallbacks = 0;

bool native_cpu_enabled(void) {
    return atomic_load_explicit(&g_native_cpu_enabled, memory_order_relaxed);
}

void native_cpu_set_enabled(bool enabled) {
    atomic_store_explicit(&g_native_cpu_enabled, enabled, memory_order_relaxed);
}

void native_cpu_stats(uint64_t *execs, uint64_t *syscalls, uint64_t *tls_ops,
                      uint64_t *patched_insns, uint64_t *fallbacks) {
    if (execs) *execs = atomic_load_explicit(&g_stat_execs, memory_order_relaxed);
    if (syscalls) *syscalls = atomic_load_explicit(&g_stat_syscalls, memory_order_relaxed);
    if (tls_ops) *tls_ops = atomic_load_explicit(&g_stat_tls_ops, memory_order_relaxed);
    if (patched_insns) *patched_insns = atomic_load_explicit(&g_stat_patched_insns, memory_order_relaxed);
    if (fallbacks) *fallbacks = atomic_load_explicit(&g_stat_fallbacks, memory_order_relaxed);
}

#if defined(GUEST_ARM64) && defined(__aarch64__) && defined(__APPLE__)


#include "debug.h"
#include "emu/interrupt.h"
#include "fs/fd.h"
#include "kernel/calls.h"
#include "kernel/elf.h"
#ifndef AX_EXECFN
#define AX_EXECFN 31
#endif
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/futex.h"
#include "kernel/mm.h"
#include "kernel/task.h"
#include "kernel/vdso.h"

// Native ARM64 instruction encodings & BRK immediate tags
#define INSN_SVC_0            0xd4000001u
#define INSN_MRS_TPIDR_MASK   0xffffffe0u
#define INSN_MRS_TPIDR_VAL    0xd53bd040u
#define INSN_MSR_TPIDR_MASK   0xffffffe0u
#define INSN_MSR_TPIDR_VAL    0xd51bd040u

#define BRK_TAG_SVC           0x51c0u
#define BRK_TAG_MRS_TPIDR     0x51e0u  // 0x51e0 .. 0x51ff (low 5 bits = Rd)
#define BRK_TAG_MSR_TPIDR     0x5200u  // 0x5200 .. 0x521f (low 5 bits = Rt)
#define ENCODE_BRK(imm16)     (0xd4200000u | (((uint32_t)(imm16) & 0xffffu) << 5))

#define HOST_PAGE_SIZE        16384ULL
#define HOST_PAGE_MASK        (HOST_PAGE_SIZE - 1ULL)
#define HOST_PAGE_DOWN(x)     ((x) & ~HOST_PAGE_MASK)
#define HOST_PAGE_UP(x)       (((x) + HOST_PAGE_MASK) & ~HOST_PAGE_MASK)

#define NATIVE_VMA_MAX        512
#define NATIVE_STACK_SIZE     (4ULL * 1024ULL * 1024ULL)  // 4 MB native stack
#define NATIVE_BRK_RESERVE    (64ULL * 1024ULL * 1024ULL) // 64 MB contiguous brk arena

struct native_vma {
    uintptr_t rx_base;   // guest-visible address (RX if exec, else RW)
    uintptr_t rw_base;   // writable alias (equals rx_base if non-exec)
    size_t size;         // 16 KB aligned
    int prot;            // Linux PROT_READ/WRITE/EXEC bits
    bool dual_mapped;
};

struct native_cpu_mm {
    pthread_mutex_t lock;
    struct native_vma vmas[NATIVE_VMA_MAX];
    size_t vma_count;
    uintptr_t brk_base;
    uintptr_t brk_limit;
    uintptr_t brk_current;
};

// Must match kernel/native_cpu_trampoline.S offsets exactly.
struct native_cpu_regs {
    uint64_t x[31];          // 0x000..0x0f0
    uint64_t sp;             // 0x0f8
    uint64_t pc;             // 0x100
    uint64_t nzcv;           // 0x108
    __uint128_t v[32];       // 0x110..0x300
} __attribute__((aligned(16)));

extern _Noreturn void native_cpu_enter(struct native_cpu_regs *regs);

static __thread bool tls_native_in_guest = false;
static __thread sigjmp_buf tls_native_resume_env;

static struct sigaction g_prev_sigtrap;
static struct sigaction g_prev_sigsegv;
static struct sigaction g_prev_sigbus;
static struct sigaction g_prev_sigill;
static pthread_once_t g_sig_once = PTHREAD_ONCE_INIT;

static _Atomic int g_support_probe = -1; // -1 unknown, 0 no, 1 yes

bool native_cpu_is_supported(void) {
    int v = atomic_load_explicit(&g_support_probe, memory_order_relaxed);
    if (v >= 0) return v == 1;
    // Probe whether this iOS process can create a dual-mapped RW/RX 16 KB page
    // (succeeds under TrollStore dynamic-codesigning / allow-jit or debugger).
    void *rw = mmap(NULL, HOST_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rw == MAP_FAILED) {
        atomic_store_explicit(&g_support_probe, 0, memory_order_relaxed);
        return false;
    }
    vm_address_t rx = 0;
    vm_prot_t cur = 0, max = 0;
    kern_return_t kr = vm_remap(mach_task_self(), &rx, HOST_PAGE_SIZE, 0, VM_FLAGS_ANYWHERE,
                                mach_task_self(), (vm_address_t)rw, false, &cur, &max, VM_INHERIT_NONE);
    bool ok = false;
    if (kr == KERN_SUCCESS) {
        if (mprotect((void *)rx, HOST_PAGE_SIZE, PROT_READ | PROT_EXEC) == 0) {
            uint32_t *w = (uint32_t *)rw;
            w[0] = 0x52800540u; // mov w0, #42
            w[1] = 0xd65f03c0u; // ret
            sys_icache_invalidate(rw, 8);
            sys_icache_invalidate((void *)rx, 8);
            ok = (((int (*)(void))rx)() == 42);
        }
        munmap((void *)rx, HOST_PAGE_SIZE);
    }
    munmap(rw, HOST_PAGE_SIZE);
    atomic_store_explicit(&g_support_probe, ok ? 1 : 0, memory_order_relaxed);
    return ok;
}

static size_t native_cpu_patch_code(uint32_t *rw_words, void *rx_ptr, size_t byte_len) {
    size_t count = byte_len / 4;
    size_t patched = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t w = rw_words[i];
        if (w == INSN_SVC_0) {
            rw_words[i] = ENCODE_BRK(BRK_TAG_SVC);
            patched++;
        } else if ((w & INSN_MRS_TPIDR_MASK) == INSN_MRS_TPIDR_VAL) {
            uint32_t rd = w & 0x1fu;
            rw_words[i] = ENCODE_BRK(BRK_TAG_MRS_TPIDR | rd);
            patched++;
        } else if ((w & INSN_MSR_TPIDR_MASK) == INSN_MSR_TPIDR_VAL) {
            uint32_t rt = w & 0x1fu;
            rw_words[i] = ENCODE_BRK(BRK_TAG_MSR_TPIDR | rt);
            patched++;
        }
    }
    if (patched > 0) {
        atomic_fetch_add_explicit(&g_stat_patched_insns, patched, memory_order_relaxed);
    }
    sys_icache_invalidate(rw_words, byte_len);
    if (rx_ptr && rx_ptr != (void *)rw_words) {
        sys_icache_invalidate(rx_ptr, byte_len);
    }
    return patched;
}

static void save_ucontext_to_cpu(struct cpu_state *cpu, const ucontext_t *uc, uint64_t next_pc) {
    const _STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
    for (int i = 0; i < 29; i++) cpu->regs[i] = ss->__x[i];
    cpu->regs[29] = (uint64_t)arm_thread_state64_get_fp(*ss);
    cpu->regs[30] = (uint64_t)arm_thread_state64_get_lr(*ss);
    cpu->sp = (uint64_t)arm_thread_state64_get_sp(*ss);
    cpu->pc = next_pc;
    cpu->nzcv = ss->__cpsr & 0xf0000000u;
    cpu->nf = (cpu->nzcv >> 31) & 1;
    cpu->zf = (cpu->nzcv >> 30) & 1;
    cpu->cf = (cpu->nzcv >> 29) & 1;
    cpu->vf = (cpu->nzcv >> 28) & 1;
    const _STRUCT_ARM_NEON_STATE64 *ns = &uc->uc_mcontext->__ns;
    for (int i = 0; i < 32; i++) cpu->fp[i].q = ns->__v[i];
    cpu->fpcr = ns->__fpcr;
    cpu->fpsr = ns->__fpsr;
}

static void native_cpu_sigtrap_handler(int sig, siginfo_t *info, void *ucontext) {
    if (!tls_native_in_guest || current == NULL || current->mm == NULL || current->mm->native_ctx == NULL) {
        if (g_prev_sigtrap.sa_flags & SA_SIGINFO) {
            if (g_prev_sigtrap.sa_sigaction) g_prev_sigtrap.sa_sigaction(sig, info, ucontext);
        } else if (g_prev_sigtrap.sa_handler && g_prev_sigtrap.sa_handler != SIG_DFL && g_prev_sigtrap.sa_handler != SIG_IGN) {
            g_prev_sigtrap.sa_handler(sig);
        } else {
            sigaction(sig, &g_prev_sigtrap, NULL);
            raise(sig);
        }
        return;
    }

    ucontext_t *uc = (ucontext_t *)ucontext;
    uint64_t pc = (uint64_t)arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    uint32_t insn = *(volatile uint32_t *)(uintptr_t)pc;
    if ((insn & 0xffe0001fu) == 0xd4200000u) {
        uint32_t imm = (insn >> 5) & 0xffffu;
        // Fast inline path: mrs xRd, tpidr_el0
        if (imm >= BRK_TAG_MRS_TPIDR && imm <= (BRK_TAG_MRS_TPIDR | 0x1fu)) {
            uint32_t rd = imm & 0x1fu;
            uint64_t tls = current->cpu.tls_ptr;
            if (rd < 29) uc->uc_mcontext->__ss.__x[rd] = tls;
            else if (rd == 29) arm_thread_state64_set_fp(uc->uc_mcontext->__ss, tls);
            else if (rd == 30) arm_thread_state64_set_lr_fptr(uc->uc_mcontext->__ss, (void *)(uintptr_t)tls);
            arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss, (void *)(uintptr_t)(pc + 4));
            atomic_fetch_add_explicit(&g_stat_tls_ops, 1, memory_order_relaxed);
            return;
        }
        // Fast inline path: msr tpidr_el0, xRt
        if (imm >= BRK_TAG_MSR_TPIDR && imm <= (BRK_TAG_MSR_TPIDR | 0x1fu)) {
            uint32_t rt = imm & 0x1fu;
            uint64_t val = 0;
            if (rt < 29) val = uc->uc_mcontext->__ss.__x[rt];
            else if (rt == 29) val = (uint64_t)arm_thread_state64_get_fp(uc->uc_mcontext->__ss);
            else if (rt == 30) val = (uint64_t)arm_thread_state64_get_lr(uc->uc_mcontext->__ss);
            current->cpu.tls_ptr = val;
            arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss, (void *)(uintptr_t)(pc + 4));
            atomic_fetch_add_explicit(&g_stat_tls_ops, 1, memory_order_relaxed);
            return;
        }
        // Linux svc #0 -> jump cleanly out of signal handler to task_run_current()
        if (imm == BRK_TAG_SVC) {
            save_ucontext_to_cpu(&current->cpu, uc, pc + 4);
            tls_native_in_guest = false;
            atomic_fetch_add_explicit(&g_stat_syscalls, 1, memory_order_relaxed);
            siglongjmp(tls_native_resume_env, INT_SYSCALL);
        }
    }

    // Real guest breakpoint / unknown trap -> surface as INT_DEBUG
    save_ucontext_to_cpu(&current->cpu, uc, pc);
    tls_native_in_guest = false;
    siglongjmp(tls_native_resume_env, INT_DEBUG);
}

static void native_cpu_fault_handler(int sig, siginfo_t *info, void *ucontext) {
    struct sigaction *prev = (sig == SIGSEGV) ? &g_prev_sigsegv :
                             (sig == SIGBUS)  ? &g_prev_sigbus  : &g_prev_sigill;
    if (!tls_native_in_guest || current == NULL || current->mm == NULL || current->mm->native_ctx == NULL) {
        if (prev->sa_flags & SA_SIGINFO) {
            if (prev->sa_sigaction) prev->sa_sigaction(sig, info, ucontext);
        } else if (prev->sa_handler && prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
            prev->sa_handler(sig);
        } else {
            sigaction(sig, prev, NULL);
            raise(sig);
        }
        return;
    }
    ucontext_t *uc = (ucontext_t *)ucontext;
    uint64_t pc = (uint64_t)arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    save_ucontext_to_cpu(&current->cpu, uc, pc);
    current->cpu.segfault_addr = (addr_t)(uintptr_t)(info ? info->si_addr : NULL);
    tls_native_in_guest = false;
    siglongjmp(tls_native_resume_env, sig == SIGILL ? INT_UNDEFINED : INT_GPF);
}

static void native_cpu_install_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = native_cpu_sigtrap_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTRAP, &sa, &g_prev_sigtrap);

    sa.sa_sigaction = native_cpu_fault_handler;
    sigaction(SIGSEGV, &sa, &g_prev_sigsegv);
    sigaction(SIGBUS, &sa, &g_prev_sigbus);
    sigaction(SIGILL, &sa, &g_prev_sigill);
}

struct native_cpu_mm *native_cpu_mm_new(void) {
    struct native_cpu_mm *nc = calloc(1, sizeof(*nc));
    if (!nc) return NULL;
    pthread_mutex_init(&nc->lock, NULL);
    return nc;
}

void native_cpu_mm_free(struct native_cpu_mm *nc) {
    if (!nc) return;
    for (size_t i = 0; i < nc->vma_count; i++) {
        if (nc->vmas[i].rx_base) {
            munmap((void *)nc->vmas[i].rx_base, nc->vmas[i].size);
        }
        if (nc->vmas[i].dual_mapped && nc->vmas[i].rw_base && nc->vmas[i].rw_base != nc->vmas[i].rx_base) {
            munmap((void *)nc->vmas[i].rw_base, nc->vmas[i].size);
        }
    }
    if (nc->brk_base && nc->brk_limit > nc->brk_base) {
        munmap((void *)nc->brk_base, nc->brk_limit - nc->brk_base);
    }
    pthread_mutex_destroy(&nc->lock);
    free(nc);
}

static int native_vma_add(struct native_cpu_mm *nc, uintptr_t rx, uintptr_t rw, size_t size, int prot, bool dual) {
    if (nc->vma_count >= NATIVE_VMA_MAX) return _ENOMEM;
    nc->vmas[nc->vma_count++] = (struct native_vma){
        .rx_base = rx,
        .rw_base = rw,
        .size = size,
        .prot = prot,
        .dual_mapped = dual,
    };
    return 0;
}

static int native_alloc_region(size_t size, int prot, uintptr_t *rx_out, uintptr_t *rw_out, bool *dual_out) {
    size_t aligned = (size_t)HOST_PAGE_UP(size);
    if (aligned == 0) aligned = HOST_PAGE_SIZE;
    void *rw = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rw == MAP_FAILED) return _ENOMEM;

    if (prot & PROT_EXEC) {
        vm_address_t rx = 0;
        vm_prot_t cur = 0, max = 0;
        kern_return_t kr = vm_remap(mach_task_self(), &rx, aligned, 0, VM_FLAGS_ANYWHERE,
                                    mach_task_self(), (vm_address_t)rw, false, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS || mprotect((void *)rx, aligned, PROT_READ | PROT_EXEC) != 0) {
            if (kr == KERN_SUCCESS) munmap((void *)rx, aligned);
            munmap(rw, aligned);
            return _EACCES;
        }
        *rx_out = (uintptr_t)rx;
        *rw_out = (uintptr_t)rw;
        *dual_out = true;
        return 0;
    }

    *rx_out = (uintptr_t)rw;
    *rw_out = (uintptr_t)rw;
    *dual_out = false;
    return 0;
}

struct native_cpu_mm *native_cpu_mm_copy(struct native_cpu_mm *src) {
    if (!src) return NULL;
    struct native_cpu_mm *dst = native_cpu_mm_new();
    if (!dst) return NULL;
    pthread_mutex_lock(&src->lock);
    for (size_t i = 0; i < src->vma_count; i++) {
        struct native_vma *v = &src->vmas[i];
        uintptr_t rx = 0, rw = 0;
        bool dual = false;
        if (native_alloc_region(v->size, v->prot, &rx, &rw, &dual) < 0) {
            pthread_mutex_unlock(&src->lock);
            native_cpu_mm_free(dst);
            return NULL;
        }
        memcpy((void *)rw, (const void *)v->rw_base, v->size);
        if (dual) {
            sys_icache_invalidate((void *)rw, v->size);
            sys_icache_invalidate((void *)rx, v->size);
        }
        native_vma_add(dst, rx, rw, v->size, v->prot, dual);
    }
    if (src->brk_base && src->brk_limit > src->brk_base) {
        size_t len = src->brk_limit - src->brk_base;
        void *arena = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (arena != MAP_FAILED) {
            size_t used = src->brk_current > src->brk_base ? (src->brk_current - src->brk_base) : 0;
            if (used > 0) memcpy(arena, (const void *)src->brk_base, used);
            dst->brk_base = (uintptr_t)arena;
            dst->brk_limit = dst->brk_base + len;
            dst->brk_current = dst->brk_base + used;
        }
    }
    pthread_mutex_unlock(&src->lock);
    return dst;
}

static bool native_find_range(struct native_cpu_mm *nc, addr_t addr, size_t count,
                              uintptr_t *host_ptr_out, bool for_write) {
    if (count == 0) { *host_ptr_out = (uintptr_t)addr; return true; }
    if (addr > UINT64_MAX - count) return false;
    uintptr_t start = (uintptr_t)addr;
    uintptr_t end = start + count;
    if (nc->brk_base && start >= nc->brk_base && end <= nc->brk_limit) {
        *host_ptr_out = start;
        return true;
    }
    for (size_t i = 0; i < nc->vma_count; i++) {
        struct native_vma *v = &nc->vmas[i];
        if (start >= v->rx_base && end <= v->rx_base + v->size) {
            size_t off = start - v->rx_base;
            *host_ptr_out = for_write ? (v->rw_base + off) : (v->rx_base + off);
            return true;
        }
    }
    return false;
}

static bool native_find_chunk(struct native_cpu_mm *nc, uintptr_t start, size_t remaining,
                              uintptr_t *host_ptr_out, size_t *chunk_out, bool for_write) {
    if (nc->brk_base && start >= nc->brk_base && start < nc->brk_limit) {
        size_t avail = nc->brk_limit - start;
        *host_ptr_out = start;
        *chunk_out = remaining < avail ? remaining : avail;
        return true;
    }
    for (size_t i = 0; i < nc->vma_count; i++) {
        struct native_vma *v = &nc->vmas[i];
        if (start >= v->rx_base && start < v->rx_base + v->size) {
            size_t off = start - v->rx_base;
            size_t avail = v->size - off;
            *host_ptr_out = for_write ? (v->rw_base + off) : (v->rx_base + off);
            *chunk_out = remaining < avail ? remaining : avail;
            return true;
        }
    }
    return false;
}

int native_cpu_user_read(struct mm *mm, addr_t addr, void *buf, size_t count) {
    struct native_cpu_mm *nc = (struct native_cpu_mm *)mm->native_ctx;
    if (!nc) return 1;
    if (count == 0) return 0;
    pthread_mutex_lock(&nc->lock);
    size_t done = 0;
    while (done < count) {
        uintptr_t src = 0;
        size_t chunk = 0;
        if (!native_find_chunk(nc, (uintptr_t)addr + done, count - done, &src, &chunk, false)) {
            pthread_mutex_unlock(&nc->lock);
            return 1;
        }
        memcpy((char *)buf + done, (const void *)src, chunk);
        done += chunk;
    }
    pthread_mutex_unlock(&nc->lock);
    return 0;
}

int native_cpu_user_write(struct mm *mm, addr_t addr, const void *buf, size_t count) {
    struct native_cpu_mm *nc = (struct native_cpu_mm *)mm->native_ctx;
    if (!nc) return 1;
    if (count == 0) return 0;
    pthread_mutex_lock(&nc->lock);
    size_t done = 0;
    while (done < count) {
        uintptr_t dst = 0;
        size_t chunk = 0;
        if (!native_find_chunk(nc, (uintptr_t)addr + done, count - done, &dst, &chunk, true)) {
            pthread_mutex_unlock(&nc->lock);
            return 1;
        }
        memcpy((void *)dst, (const char *)buf + done, chunk);
        done += chunk;
    }
    pthread_mutex_unlock(&nc->lock);
    return 0;
}

int native_cpu_user_read_string(struct mm *mm, addr_t addr, char *buf, size_t max) {
    struct native_cpu_mm *nc = (struct native_cpu_mm *)mm->native_ctx;
    if (!nc || addr == 0 || max == 0) return 1;
    pthread_mutex_lock(&nc->lock);
    uintptr_t src = 0;
    bool ok = native_find_range(nc, addr, 1, &src, false);
    if (!ok) {
        pthread_mutex_unlock(&nc->lock);
        return 1;
    }
    size_t i = 0;
    const char *p = (const char *)src;
    while (i < max) {
        buf[i] = p[i];
        if (p[i] == '\0') {
            pthread_mutex_unlock(&nc->lock);
            return 0;
        }
        i++;
    }
    pthread_mutex_unlock(&nc->lock);
    return 1;
}

// Check if a 64-bit ARM64 ELF's PT_LOAD segments are 16 KB page-compatible
// (Debian 13 & Fedora 44 ARM64 binaries use 64 KB alignment and pass cleanly).
static bool native_elf_is_16k_clean(const struct elf_header64 *eh, const struct prg_header64 *ph) {
    if (memcmp(&eh->magic, ELF_MAGIC, 4) != 0 || eh->bitness != ELF_64BIT ||
        eh->endian != ELF_LITTLEENDIAN || eh->machine != 183 /* EM_AARCH64 */) {
        return false;
    }
    // Check that no two PT_LOAD segments share a 16 KB page with conflicting PF_X/PF_W.
    for (unsigned i = 0; i < eh->phent_count; i++) {
        if (ph[i].type != PT_LOAD || ph[i].memsize == 0) continue;
        uint64_t a0 = HOST_PAGE_DOWN(ph[i].vaddr);
        uint64_t a1 = HOST_PAGE_UP(ph[i].vaddr + ph[i].memsize);
        for (unsigned j = i + 1; j < eh->phent_count; j++) {
            if (ph[j].type != PT_LOAD || ph[j].memsize == 0) continue;
            uint64_t b0 = HOST_PAGE_DOWN(ph[j].vaddr);
            uint64_t b1 = HOST_PAGE_UP(ph[j].vaddr + ph[j].memsize);
            if (a0 < b1 && b0 < a1) {
                if ((ph[i].flags & PH_X) != (ph[j].flags & PH_X)) {
                    return false; // 4 KB-aligned RX/RW collision on 16 KB host page
                }
            }
        }
    }
    return true;
}

// Load a PIE/static ELF image into a contiguous 16 KB-aligned dual-mapped span.
static int native_load_elf_image(struct native_cpu_mm *nc, struct fd *fd,
                                 const struct elf_header64 *eh, const struct prg_header64 *ph,
                                 uintptr_t *base_out, uintptr_t *load_addr_out) {
    uint64_t min_va = UINT64_MAX, max_va = 0;
    for (unsigned i = 0; i < eh->phent_count; i++) {
        if (ph[i].type != PT_LOAD || ph[i].memsize == 0) continue;
        uint64_t s = HOST_PAGE_DOWN(ph[i].vaddr);
        uint64_t e = HOST_PAGE_UP(ph[i].vaddr + ph[i].memsize);
        if (s < min_va) min_va = s;
        if (e > max_va) max_va = e;
    }
    if (min_va >= max_va) return _ENOEXEC;
    size_t span = (size_t)(max_va - min_va);

    // Reserve a single contiguous host virtual span for the whole image.
    void *base = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) return _ENOMEM;
    uintptr_t bias = (uintptr_t)base - (uintptr_t)min_va;

    bool load_set = false;
    for (unsigned i = 0; i < eh->phent_count; i++) {
        if (ph[i].type != PT_LOAD || ph[i].memsize == 0) continue;
        uintptr_t seg_start = (uintptr_t)HOST_PAGE_DOWN(bias + ph[i].vaddr);
        uintptr_t seg_end = (uintptr_t)HOST_PAGE_UP(bias + ph[i].vaddr + ph[i].memsize);
        size_t seg_len = seg_end - seg_start;
        uintptr_t dst_va = bias + ph[i].vaddr;

        if (!load_set) {
            *load_addr_out = dst_va - ph[i].offset;
            load_set = true;
        }

        if (ph[i].filesize > 0) {
            ssize_t rd = fd->ops->pread(fd, (void *)dst_va, ph[i].filesize, ph[i].offset);
            if (rd < 0 || (size_t)rd != ph[i].filesize) {
                munmap(base, span);
                return _EIO;
            }
        }
        if (ph[i].flags & PH_X) {
            // Create a writable shadow alias for this executable segment and protect the
            // guest-visible view as RX after patching svc #0 and tpidr_el0.
            vm_address_t rw_alias = 0;
            vm_prot_t cur = 0, max = 0;
            kern_return_t kr = vm_remap(mach_task_self(), &rw_alias, seg_len, 0, VM_FLAGS_ANYWHERE,
                                        mach_task_self(), (vm_address_t)seg_start, false, &cur, &max, VM_INHERIT_NONE);
            if (kr != KERN_SUCCESS) {
                munmap(base, span);
                return _EACCES;
            }
            native_cpu_patch_code((uint32_t *)rw_alias, (void *)seg_start, seg_len);
            if (mprotect((void *)seg_start, seg_len, PROT_READ | PROT_EXEC) != 0) {
                munmap((void *)rw_alias, seg_len);
                munmap(base, span);
                return _EACCES;
            }
            native_vma_add(nc, seg_start, (uintptr_t)rw_alias, seg_len, PROT_READ | PROT_EXEC, true);
        } else {
            int p = PROT_READ | ((ph[i].flags & PH_W) ? PROT_WRITE : 0);
            native_vma_add(nc, seg_start, seg_start, seg_len, p, false);
        }
    }
    *base_out = bias;
    return 0;
}

int native_cpu_exec_try(struct fd *fd, const char *file,
                        size_t argc, const char *argv_buf,
                        size_t envc, const char *envp_buf,
                        uint32_t euid, uint32_t egid, bool secure) {
    if (!native_cpu_enabled() || !native_cpu_is_supported()) {
        return NATIVE_CPU_FALLBACK;
    }
    // Keep PID 1 init and fork-heavy shells on Asbestos JIT/interpreter because
    // single-process iOS cannot fork() two native processes at identical virtual addresses.
    if (current && current->pid <= 1) {
        return NATIVE_CPU_FALLBACK;
    }
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    if (!strcmp(base, "sh") || !strcmp(base, "dash") || !strcmp(base, "bash") ||
        !strcmp(base, "ash") || !strcmp(base, "zsh") || !strcmp(base, "su") ||
        !strcmp(base, "login") || !strcmp(base, "sudo") || !strcmp(base, "busybox")) {
        atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
        return NATIVE_CPU_FALLBACK;
    }

    struct elf_header64 eh;
    if (fd->ops->pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh)) {
        return NATIVE_CPU_FALLBACK;
    }
    if (memcmp(&eh.magic, ELF_MAGIC, 4) != 0 || eh.bitness != ELF_64BIT || eh.machine != 183) {
        atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
        return NATIVE_CPU_FALLBACK;
    }
    // Phase 1: only relocate PIE/ET_DYN binaries cleanly on arbitrary host addresses.
    if (eh.type != ELF_DYNAMIC || eh.phent_size != sizeof(struct prg_header64) || eh.phent_count == 0 || eh.phent_count > 64) {
        atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
        return NATIVE_CPU_FALLBACK;
    }
    struct prg_header64 *ph = calloc(eh.phent_count, sizeof(*ph));
    if (!ph) return _ENOMEM;
    size_t ph_bytes = eh.phent_count * sizeof(*ph);
    if (fd->ops->pread(fd, ph, ph_bytes, eh.prghead_off) != (ssize_t)ph_bytes || !native_elf_is_16k_clean(&eh, ph)) {
        free(ph);
        atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
        return NATIVE_CPU_FALLBACK;
    }

    // Check optional PT_INTERP (e.g., Debian/Fedora /lib/ld-linux-aarch64.so.1)
    struct fd *interp_fd = NULL;
    struct elf_header64 interp_eh;
    struct prg_header64 *interp_ph = NULL;
    for (unsigned i = 0; i < eh.phent_count; i++) {
        if (ph[i].type != PT_INTERP) continue;
        if (ph[i].filesize == 0 || ph[i].filesize >= MAX_PATH) { free(ph); return NATIVE_CPU_FALLBACK; }
        char interp_path[MAX_PATH];
        if (fd->ops->pread(fd, interp_path, ph[i].filesize, ph[i].offset) != (ssize_t)ph[i].filesize) {
            free(ph); return NATIVE_CPU_FALLBACK;
        }
        interp_path[ph[i].filesize] = '\0';
        interp_fd = generic_open(interp_path, O_RDONLY_, 0);
        if (IS_ERR(interp_fd)) {
            free(ph); return NATIVE_CPU_FALLBACK;
        }
        if (interp_fd->ops->pread(interp_fd, &interp_eh, sizeof(interp_eh), 0) != (ssize_t)sizeof(interp_eh) ||
            interp_eh.type != ELF_DYNAMIC || interp_eh.phent_size != sizeof(struct prg_header64) ||
            interp_eh.phent_count == 0 || interp_eh.phent_count > 64) {
            fd_close(interp_fd); free(ph);
            atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
            return NATIVE_CPU_FALLBACK;
        }
        interp_ph = calloc(interp_eh.phent_count, sizeof(*interp_ph));
        if (!interp_ph ||
            interp_fd->ops->pread(interp_fd, interp_ph, interp_eh.phent_count * sizeof(*interp_ph), interp_eh.prghead_off) != (ssize_t)(interp_eh.phent_count * sizeof(*interp_ph)) ||
            !native_elf_is_16k_clean(&interp_eh, interp_ph)) {
            free(interp_ph); fd_close(interp_fd); free(ph);
            atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
            return NATIVE_CPU_FALLBACK;
        }
        break;
    }

    pthread_once(&g_sig_once, native_cpu_install_signals);

    // Prepare new native mm & load ELF + interpreter before committing.
    struct native_cpu_mm *nc = native_cpu_mm_new();
    if (!nc) { free(interp_ph); if (interp_fd) fd_close(interp_fd); free(ph); return _ENOMEM; }

    uintptr_t main_bias = 0, load_addr = 0, interp_bias = 0, interp_load = 0;
    int err = native_load_elf_image(nc, fd, &eh, ph, &main_bias, &load_addr);
    if (err < 0) {
        native_cpu_mm_free(nc); free(interp_ph); if (interp_fd) fd_close(interp_fd); free(ph);
        atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
        return NATIVE_CPU_FALLBACK;
    }
    if (interp_fd) {
        err = native_load_elf_image(nc, interp_fd, &interp_eh, interp_ph, &interp_bias, &interp_load);
        if (err < 0) {
            native_cpu_mm_free(nc); free(interp_ph); fd_close(interp_fd); free(ph);
            atomic_fetch_add_explicit(&g_stat_fallbacks, 1, memory_order_relaxed);
            return NATIVE_CPU_FALLBACK;
        }
    }

    // Allocate 4 MB native stack + 64 MB contiguous brk arena.
    uintptr_t stack_rx = 0, stack_rw = 0;
    bool stack_dual = false;
    if (native_alloc_region(NATIVE_STACK_SIZE, PROT_READ | PROT_WRITE, &stack_rx, &stack_rw, &stack_dual) < 0) {
        native_cpu_mm_free(nc); free(interp_ph); if (interp_fd) fd_close(interp_fd); free(ph);
        return _ENOMEM;
    }
    native_vma_add(nc, stack_rx, stack_rw, NATIVE_STACK_SIZE, PROT_READ | PROT_WRITE, false);

    void *brk_arena = mmap(NULL, NATIVE_BRK_RESERVE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (brk_arena != MAP_FAILED) {
        nc->brk_base = (uintptr_t)brk_arena;
        nc->brk_current = nc->brk_base;
        nc->brk_limit = nc->brk_base + NATIVE_BRK_RESERVE;
    }

    // Commit new mm to current task.
    struct mm *new_mm = mm_new();
    if (!new_mm) {
        native_cpu_mm_free(nc); free(interp_ph); if (interp_fd) fd_close(interp_fd); free(ph);
        return _ENOMEM;
    }
    new_mm->native_ctx = nc;
    new_mm->exefile = fd_retain(fd);
    new_mm->start_brk = new_mm->brk = nc->brk_base;

    futex_pi_exit();
    futex_robust_exit();
    current->robust_list = 0;
    lock(&current->general_lock);
    struct mm *old_mm = current->mm;
    task_set_mm(current, new_mm);
    mm_release(old_mm);
    unlock(&current->general_lock);

    // Build initial Linux ARM64 stack (argc, argv[], NULL, envp[], NULL, auxv[]).
    uintptr_t sp = stack_rx + NATIVE_STACK_SIZE - 64;
    // Copy platform & random bytes
    sp -= 16;
    uintptr_t random_addr = sp;
    arc4random_buf((void *)random_addr, 16);

    sp -= 8;
    uintptr_t platform_addr = sp;
    memcpy((void *)platform_addr, "aarch64", 8);

    size_t file_len = strlen(file) + 1;
    sp -= file_len;
    uintptr_t execfn_addr = sp;
    memcpy((void *)execfn_addr, file, file_len);

    // Copy env strings
    uintptr_t *env_ptrs = calloc(envc + 1, sizeof(uintptr_t));
    const char *p = envp_buf;
    for (size_t i = 0; i < envc; i++) {
        size_t n = strlen(p) + 1;
        sp -= n;
        memcpy((void *)sp, p, n);
        env_ptrs[i] = sp;
        p += n;
    }
    new_mm->env_start = sp;
    new_mm->env_end = execfn_addr;

    // Copy argv strings
    uintptr_t *arg_ptrs = calloc(argc + 1, sizeof(uintptr_t));
    p = argv_buf;
    for (size_t i = 0; i < argc; i++) {
        size_t n = strlen(p) + 1;
        sp -= n;
        memcpy((void *)sp, p, n);
        arg_ptrs[i] = sp;
        p += n;
    }
    new_mm->argv_start = sp;
    new_mm->argv_end = new_mm->env_start;

    sp &= ~15ULL;
    // Auxiliary vector (AT_PAGESZ = 16384 so glibc/ld.so respects iOS 16 KB pages!)
    uint64_t auxv[] = {
        AX_PHDR,   load_addr + eh.prghead_off,
        AX_PHENT,  eh.phent_size,
        AX_PHNUM,  eh.phent_count,
        AX_PAGESZ, HOST_PAGE_SIZE,
        AX_BASE,   interp_fd ? interp_bias : 0,
        AX_FLAGS,  0,
        AX_ENTRY,  main_bias + eh.entry_point,
        AX_UID,    current->uid,
        AX_EUID,   euid,
        AX_GID,    current->gid,
        AX_EGID,   egid,
        AX_PLATFORM, platform_addr,
        AX_HWCAP,  0x1fbULL,
        AX_CLKTCK, 100,
        AX_SECURE, secure ? 1 : 0,
        AX_RANDOM, random_addr,
        AX_EXECFN, execfn_addr,
        0, 0
    };
    size_t auxv_words = sizeof(auxv) / sizeof(auxv[0]);
    size_t total_words = 1 + (argc + 1) + (envc + 1) + auxv_words;
    if (total_words & 1) sp -= 8; // keep 16-byte stack alignment at _start

    sp -= auxv_words * 8;
    new_mm->auxv_start = sp;
    new_mm->auxv_end = sp + auxv_words * 8;
    memcpy((void *)sp, auxv, sizeof(auxv));

    sp -= (envc + 1) * 8;
    memcpy((void *)sp, env_ptrs, (envc + 1) * 8);

    sp -= (argc + 1) * 8;
    memcpy((void *)sp, arg_ptrs, (argc + 1) * 8);

    sp -= 8;
    *(uint64_t *)sp = (uint64_t)argc;
    new_mm->stack_start = sp;

    free(env_ptrs);
    free(arg_ptrs);

    // Initialize guest CPU state for native entry (preserve host-owned mmu & poked_ptr!)
    struct mmu *saved_mmu = current->cpu.mmu;
    bool *saved_poked_ptr = current->cpu.poked_ptr ? current->cpu.poked_ptr : &current->cpu._poked;
    memset(&current->cpu, 0, sizeof(current->cpu));
    current->cpu.mmu = saved_mmu;
    current->cpu.poked_ptr = saved_poked_ptr;
    current->cpu.sp = sp;
    current->cpu.pc = interp_fd ? (interp_bias + interp_eh.entry_point) : (main_bias + eh.entry_point);

    free(interp_ph);
    if (interp_fd) fd_close(interp_fd);
    free(ph);

    atomic_fetch_add_explicit(&g_stat_execs, 1, memory_order_relaxed);
    printk("native_cpu: executing %s natively on ARM64 CPU (entry=%#llx sp=%#llx)\n",
           file, (unsigned long long)current->cpu.pc, (unsigned long long)current->cpu.sp);
    return 0;
}

int native_cpu_run_to_interrupt(struct cpu_state *cpu) {
    if (cpu->poked_ptr == NULL)
        cpu->poked_ptr = &cpu->_poked;
    if (__atomic_exchange_n(cpu->poked_ptr, false, __ATOMIC_ACQUIRE))
        return INT_TIMER;
    int interrupt = sigsetjmp(tls_native_resume_env, 1);
    if (interrupt != 0) {
        tls_native_in_guest = false;
        return interrupt;
    }
    struct native_cpu_regs regs;
    for (int i = 0; i < 31; i++) regs.x[i] = cpu->regs[i];
    regs.sp = cpu->sp;
    regs.pc = cpu->pc;
    regs.nzcv = cpu->nzcv;
    for (int i = 0; i < 32; i++) regs.v[i] = cpu->fp[i].q;

    tls_native_in_guest = true;
    native_cpu_enter(&regs);
}

addr_t native_cpu_mmap(struct mm *mm, addr_t addr, uint64_t len,
                       dword_t prot, dword_t flags, sdword_t fd_no, qword_t offset) {
    struct native_cpu_mm *nc = (struct native_cpu_mm *)mm->native_ctx;
    if (!nc || len == 0) return _EINVAL;
    size_t aligned = (size_t)HOST_PAGE_UP(len);

    int host_prot = PROT_READ | ((prot & P_WRITE) ? PROT_WRITE : 0) | ((prot & P_EXEC) ? PROT_EXEC : 0);
    uintptr_t rx = 0, rw = 0;
    bool dual = false;

    pthread_mutex_lock(&nc->lock);
    // Support MAP_FIXED overwriting inside an existing VMA (used by ld-linux-aarch64.so.1)
    if ((flags & MMAP_FIXED) && addr != 0) {
        uintptr_t target = (uintptr_t)HOST_PAGE_DOWN(addr);
        for (size_t i = 0; i < nc->vma_count; i++) {
            struct native_vma *v = &nc->vmas[i];
            if (target >= v->rx_base && target + aligned <= v->rx_base + v->size) {
                uintptr_t rw_dst = v->rw_base + (target - v->rx_base);
                if (!(flags & MMAP_ANONYMOUS)) {
                    struct fd *f = f_get(fd_no);
                    if (!f) { pthread_mutex_unlock(&nc->lock); return _EBADF; }
                    ssize_t n = f->ops->pread(f, (void *)rw_dst, len, offset);
                    if (n < 0) { pthread_mutex_unlock(&nc->lock); return _EIO; }
                    if ((size_t)n < aligned) memset((char *)rw_dst + n, 0, aligned - (size_t)n);
                } else {
                    memset((void *)rw_dst, 0, aligned);
                }
                if (host_prot & PROT_EXEC) {
                    vm_address_t rw_alias = 0;
                    vm_prot_t cur = 0, max = 0;
                    if (!v->dual_mapped &&
                        vm_remap(mach_task_self(), &rw_alias, aligned, 0, VM_FLAGS_ANYWHERE,
                                 mach_task_self(), (vm_address_t)target, false, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS) {
                        native_cpu_patch_code((uint32_t *)rw_alias, (void *)target, aligned);
                        int mp = mprotect((void *)target, aligned, PROT_READ | PROT_EXEC);
                        munmap((void *)rw_alias, aligned);
                        if (mp != 0) { pthread_mutex_unlock(&nc->lock); return _EACCES; }
                    } else {
                        native_cpu_patch_code((uint32_t *)rw_dst, (void *)target, aligned);
                        if (mprotect((void *)target, aligned, PROT_READ | PROT_EXEC) != 0) {
                            pthread_mutex_unlock(&nc->lock);
                            return _EACCES;
                        }
                    }
                }
                pthread_mutex_unlock(&nc->lock);
                return target;
            }
        }
    }

    int err = native_alloc_region(aligned, host_prot, &rx, &rw, &dual);
    if (err < 0) {
        pthread_mutex_unlock(&nc->lock);
        return err;
    }

    if (!(flags & MMAP_ANONYMOUS)) {
        struct fd *f = f_get(fd_no);
        if (!f) {
            munmap((void *)rx, aligned);
            if (dual) munmap((void *)rw, aligned);
            pthread_mutex_unlock(&nc->lock);
            return _EBADF;
        }
        ssize_t n = f->ops->pread(f, (void *)rw, len, offset);
        if (n < 0) {
            munmap((void *)rx, aligned);
            if (dual) munmap((void *)rw, aligned);
            pthread_mutex_unlock(&nc->lock);
            return _EIO;
        }
    }
    if (host_prot & PROT_EXEC) {
        native_cpu_patch_code((uint32_t *)rw, (void *)rx, aligned);
    }
    native_vma_add(nc, rx, rw, aligned, host_prot, dual);
    pthread_mutex_unlock(&nc->lock);
    return (addr_t)rx;
}

int_t native_cpu_munmap(struct mm *mm, addr_t addr, addr_t len) {
    struct native_cpu_mm *nc = (struct native_cpu_mm *)mm->native_ctx;
    if (!nc || len == 0) return _EINVAL;
    uintptr_t start = (uintptr_t)HOST_PAGE_DOWN(addr);
    size_t aligned = (size_t)HOST_PAGE_UP(len);
    pthread_mutex_lock(&nc->lock);
    for (size_t i = 0; i < nc->vma_count; i++) {
        if (nc->vmas[i].rx_base == start && nc->vmas[i].size == aligned) {
            munmap((void *)nc->vmas[i].rx_base, nc->vmas[i].size);
            if (nc->vmas[i].dual_mapped && nc->vmas[i].rw_base != nc->vmas[i].rx_base) {
                munmap((void *)nc->vmas[i].rw_base, nc->vmas[i].size);
            }
            nc->vmas[i] = nc->vmas[--nc->vma_count];
            break;
        }
    }
    pthread_mutex_unlock(&nc->lock);
    return 0;
}

int_t native_cpu_mprotect(struct mm *mm, addr_t addr, addr_t len, int_t prot) {
    struct native_cpu_mm *nc = (struct native_cpu_mm *)mm->native_ctx;
    if (!nc) return _EINVAL;
    uintptr_t start = (uintptr_t)HOST_PAGE_DOWN(addr);
    size_t aligned = (size_t)HOST_PAGE_UP(len);
    int host_prot = ((prot & P_READ) ? PROT_READ : 0) |
                    ((prot & P_WRITE) ? PROT_WRITE : 0) |
                    ((prot & P_EXEC) ? PROT_EXEC : 0);
    pthread_mutex_lock(&nc->lock);
    for (size_t i = 0; i < nc->vma_count; i++) {
        struct native_vma *v = &nc->vmas[i];
        if (start >= v->rx_base && start + aligned <= v->rx_base + v->size) {
            uintptr_t rw_ptr = v->rw_base + (start - v->rx_base);
            if (host_prot & PROT_EXEC) {
                native_cpu_patch_code((uint32_t *)rw_ptr, (void *)start, aligned);
                mprotect((void *)start, aligned, PROT_READ | PROT_EXEC);
            } else {
                mprotect((void *)start, aligned, host_prot & ~PROT_EXEC);
            }
            v->prot = host_prot;
            break;
        }
    }
    pthread_mutex_unlock(&nc->lock);
    return 0;
}

addr_t native_cpu_brk(struct mm *mm, addr_t new_brk) {
    struct native_cpu_mm *nc = (struct native_cpu_mm *)mm->native_ctx;
    if (!nc || !nc->brk_base) return mm->brk;
    pthread_mutex_lock(&nc->lock);
    if (new_brk >= nc->brk_base && new_brk <= nc->brk_limit) {
        nc->brk_current = (uintptr_t)new_brk;
        mm->brk = new_brk;
    }
    addr_t cur = (addr_t)nc->brk_current;
    pthread_mutex_unlock(&nc->lock);
    return cur;
}

#else

bool native_cpu_is_supported(void) {
    return false;
}

#endif
