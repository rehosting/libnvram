#ifndef LIBNVRAM_LIBINJECT_SYSCALL_H
#define LIBNVRAM_LIBINJECT_SYSCALL_H

/*
 * libinject_syscall6: make a system call without the target's libc.
 *
 * lib_inject is preloaded into every program of a firmware, whatever its libc.
 * A libc function that one of those libcs doesn't export stops the program from
 * running, so this file uses none, not even syscall().
 *
 * Always takes six arguments; pass 0 for the unused ones. Returns what the
 * kernel returned, and -errno for an error, on every architecture. It doesn't
 * set errno.
 *
 * Every argument is one register. On 32-bit architectures, the caller has to
 * split a 64-bit argument, in the order (and with the padding) that
 * architecture's kernel wants. Nothing here needs one so far.
 *
 * Each block lists every register the kernel may change. A register missing
 * from that list is a bug that depends on what the compiler keeps in it.
 */

#if defined(__x86_64__)

static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    long ret;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    /* The syscall instruction itself overwrites rcx and r11. */
    __asm__ __volatile__("syscall"
        : "=a"(ret)
        : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "cc", "memory");
    return ret;
}

#elif defined(__i386__)

static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    long ret;
    /* The sixth argument goes in ebp, which can be the frame pointer and so
     * can't be named as an operand. f may be addressed from esp or ebp: read it
     * before changing either. */
    __asm__ __volatile__(
        "pushl %[f]\n\t"
        "pushl %%ebp\n\t"
        "movl 4(%%esp), %%ebp\n\t"
        "int $0x80\n\t"
        "popl %%ebp\n\t"
        "addl $4, %%esp"
        : "=a"(ret)
        : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), [f] "g"(f)
        : "cc", "memory");
    return ret;
}

#elif defined(__aarch64__)

static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ __volatile__("svc 0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
        : "cc", "memory");
    return x0;
}

#elif defined(__arm__)

/* EABI. */
static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r3 __asm__("r3") = d;
    register long r4 __asm__("r4") = e;
    register long r5 __asm__("r5") = f;
    /* The number goes in r7, which is the frame pointer in Thumb code and so
     * can't be named as an operand. (movs, as older Thumb has no mov between
     * low registers.) */
    __asm__ __volatile__(
        "push {r7}\n\t"
        "movs r7, %[n]\n\t"
        "svc 0\n\t"
        "pop {r7}"
        : "+r"(r0)
        : [n] "r"(n), "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5)
        : "cc", "memory");
    return r0;
}

#elif defined(__mips__)

/* The kernel sets $7 for an error, and then $2 is a positive errno. $1, $3,
 * $8-$15, $24, $25, hi and lo aren't preserved. */

#if _MIPS_SIM == _ABIO32

static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    register long r2 __asm__("$2") = n;
    register long r4 __asm__("$4") = a;
    register long r5 __asm__("$5") = b;
    register long r6 __asm__("$6") = c;
    register long r7 __asm__("$7") = d;
    register long r8 __asm__("$8") = e;
    register long r9 __asm__("$9") = f;
    /* o32 passes the fifth and sixth arguments on the stack, above 16 bytes
     * that belong to the callee. */
    __asm__ __volatile__(
        "subu $sp, $sp, 32\n\t"
        "sw $8, 16($sp)\n\t"
        "sw $9, 20($sp)\n\t"
        "syscall\n\t"
        "addu $sp, $sp, 32"
        : "+r"(r2), "+r"(r7), "+r"(r8), "+r"(r9)
        : "r"(r4), "r"(r5), "r"(r6)
        : "$1", "$3", "$10", "$11", "$12", "$13", "$14", "$15", "$24", "$25",
          "hi", "lo", "memory");
    return r7 && r2 > 0 ? -r2 : r2;
}

#else /* n32 and n64 */

static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    /* Registers are 64 bits wide in n32 too, where long is 32. */
    register long long r2 __asm__("$2") = n;
    register long long r4 __asm__("$4") = a;
    register long long r5 __asm__("$5") = b;
    register long long r6 __asm__("$6") = c;
    register long long r7 __asm__("$7") = d;
    register long long r8 __asm__("$8") = e;
    register long long r9 __asm__("$9") = f;
    __asm__ __volatile__("syscall"
        : "+r"(r2), "+r"(r7), "+r"(r8), "+r"(r9)
        : "r"(r4), "r"(r5), "r"(r6)
        : "$1", "$3", "$10", "$11", "$12", "$13", "$14", "$15", "$24", "$25",
          "hi", "lo", "memory");
    return r7 && r2 > 0 ? -r2 : r2;
}

#endif

#elif defined(__powerpc__) || defined(__powerpc64__)

/* 32-bit and 64-bit, both endiannesses. */
static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    register long r0 __asm__("r0") = n;
    register long r3 __asm__("r3") = a;
    register long r4 __asm__("r4") = b;
    register long r5 __asm__("r5") = c;
    register long r6 __asm__("r6") = d;
    register long r7 __asm__("r7") = e;
    register long r8 __asm__("r8") = f;
    /* The kernel sets the SO bit of cr0 for an error, and then r3 is a positive
     * errno. The argument registers aren't preserved. */
    __asm__ __volatile__(
        "sc\n\t"
        "bns+ 1f\n\t"
        "neg 3, 3\n"
        "1:"
        : "+r"(r0), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7), "+r"(r8)
        :
        : "r9", "r10", "r11", "r12", "cr0", "ctr", "xer", "memory");
    return r3;
}

#elif defined(__riscv)

/* 32-bit and 64-bit. */
static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    register long a7 __asm__("a7") = n;
    register long a0 __asm__("a0") = a;
    register long a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    register long a3 __asm__("a3") = d;
    register long a4 __asm__("a4") = e;
    register long a5 __asm__("a5") = f;
    __asm__ __volatile__("ecall"
        : "+r"(a0)
        : "r"(a7), "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5)
        : "memory");
    return a0;
}

#elif defined(__loongarch__)

static inline long libinject_syscall6(long n, long a, long b, long c, long d,
                                      long e, long f)
{
    register long a7 __asm__("$a7") = n;
    register long a0 __asm__("$a0") = a;
    register long a1 __asm__("$a1") = b;
    register long a2 __asm__("$a2") = c;
    register long a3 __asm__("$a3") = d;
    register long a4 __asm__("$a4") = e;
    register long a5 __asm__("$a5") = f;
    __asm__ __volatile__("syscall 0"
        : "+r"(a0)
        : "r"(a7), "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5)
        : "$t0", "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7", "$t8",
          "memory");
    return a0;
}

#else
#error "libinject_syscall6 isn't written for this architecture"
#endif

#endif
