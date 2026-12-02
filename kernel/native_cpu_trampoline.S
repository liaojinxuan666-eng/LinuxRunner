// Native ARM64 CPU Passthrough entry trampoline for iOS / Apple Silicon.
// Compiles cleanly to an empty unit on non-ARM64 / non-Apple builds (x86_64 safe).
#if defined(GUEST_ARM64) && defined(__aarch64__) && defined(__APPLE__)

// struct native_cpu_regs layout (must match kernel/native_cpu.c):
//   0x000..0x0f0 : uint64_t x[31]   (x0..x30)
//   0x0f8        : uint64_t sp
//   0x100        : uint64_t pc
//   0x108        : uint64_t nzcv
//   0x110..0x300 : __uint128_t v[32] (q0..q31, 16-byte aligned)

.text
.globl _native_cpu_enter
.p2align 4
_native_cpu_enter:
    // x0 holds struct native_cpu_regs *
    mov x16, x0

    // Restore 32 x 128-bit NEON/FP registers (q0..q31)
    add x17, x16, #0x110
    ldp q0,  q1,  [x17, #0x000]
    ldp q2,  q3,  [x17, #0x020]
    ldp q4,  q5,  [x17, #0x040]
    ldp q6,  q7,  [x17, #0x060]
    ldp q8,  q9,  [x17, #0x080]
    ldp q10, q11, [x17, #0x0a0]
    ldp q12, q13, [x17, #0x0c0]
    ldp q14, q15, [x17, #0x0e0]
    ldp q16, q17, [x17, #0x100]
    ldp q18, q19, [x17, #0x120]
    ldp q20, q21, [x17, #0x140]
    ldp q22, q23, [x17, #0x160]
    ldp q24, q25, [x17, #0x180]
    ldp q26, q27, [x17, #0x1a0]
    ldp q28, q29, [x17, #0x1c0]
    ldp q30, q31, [x17, #0x1e0]

    // Restore guest SP and NZCV flags
    ldr x17, [x16, #0x0f8]
    mov sp, x17
    ldr x17, [x16, #0x108]
    msr nzcv, x17

    // Restore general-purpose registers (skip x18: Darwin platform register)
    ldp x0,  x1,  [x16, #0x000]
    ldp x2,  x3,  [x16, #0x010]
    ldp x4,  x5,  [x16, #0x020]
    ldp x6,  x7,  [x16, #0x030]
    ldp x8,  x9,  [x16, #0x040]
    ldp x10, x11, [x16, #0x050]
    ldp x12, x13, [x16, #0x060]
    ldp x14, x15, [x16, #0x070]
    ldr x19,      [x16, #0x098]
    ldp x20, x21, [x16, #0x0a0]
    ldp x22, x23, [x16, #0x0b0]
    ldp x24, x25, [x16, #0x0c0]
    ldp x26, x27, [x16, #0x0d0]
    ldp x28, x29, [x16, #0x0e0]
    ldr x30,      [x16, #0x0f0]

    // Load target PC into x17 and guest x16, then enter native guest code
    ldr x17,      [x16, #0x100]
    ldr x16,      [x16, #0x080]
    br  x17

#endif
