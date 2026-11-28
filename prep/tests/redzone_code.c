/* Code for the red-zone test image (prep/tests/make_fixture.py): leaf functions that keep data
 * below rsp (the SysV red zone) around memory accesses through pointers, PIC jump tables, loops,
 * and an initial-exec TLS load (mov rax, fs:[0], patched to gs by the linker). Compiled with clang
 * -O2 -fPIC into a shared object whose segments become part of the synthetic eboot. */
#include <stdint.h>

#define NOINLINE __attribute__((noinline))

NOINLINE uint64_t tls_base(void) {
    uint64_t v;
    __asm__ volatile("movq %%fs:0, %0" : "=a"(v));
    return v;
}

NOINLINE int sum_copy(const int* src, int* dst, int n) {
    volatile int local[24];
    for (int i = 0; i < 24; i++) local[i] = src[i % (n ? n : 1)];
    int s = 0;
    for (int i = 0; i < n && i < 24; i++) {
        dst[i] = local[i] * 3;
        s += local[i];
    }
    return s;
}

NOINLINE int pick(int k, const int* table, int* out) {
    volatile int keep[8] = {k, k + 1, k + 2, k + 3, 0, 0, 0, 0};
    int r;
    switch (k) {
    case 0: r = table[1] + keep[0]; break;
    case 1: r = table[3] * keep[1]; break;
    case 2: r = table[5] - keep[2]; break;
    case 3: r = table[7] ^ keep[3]; break;
    case 4: r = table[9] + 17; break;
    case 5: r = table[11] - 3; break;
    case 6: r = table[2] * table[4]; break;
    case 7: r = table[6] | keep[1]; break;
    default: r = -1; break;
    }
    out[0] = r;
    out[1] = keep[k & 7];
    return r;
}

NOINLINE double mix(const double* a, double* b, int n) {
    volatile double t[6] = {a[0], a[1], a[2], a[3], a[4], a[5]};
    double acc = 0;
    for (int i = 0; i < n; i++) {
        b[i] = t[i % 6] * a[i];
        acc += b[i];
    }
    return acc + t[2];
}

NOINLINE void scatter(uint8_t* p, const uint8_t* q, uint32_t n) {
    volatile uint8_t tmp[40];
    for (uint32_t i = 0; i < 40; i++) tmp[i] = q[i];
    for (uint32_t i = 0; i < n; i++) p[i * 7 % 61] = tmp[i % 40];
}

NOINLINE uint64_t hash(const uint64_t* v, int n) {
    volatile uint64_t s[4] = {1, 2, 3, 4};
    for (int i = 0; i < n; i++) {
        s[i & 3] ^= v[i] * 0x9E3779B97F4A7C15ull;
        s[(i + 1) & 3] += v[i] >> 7;
    }
    return s[0] ^ s[1] ^ s[2] ^ s[3];
}

uint64_t entry(const int* a, int* b, uint8_t* p, const uint64_t* v) {
    return sum_copy(a, b, 5) + pick(a[0] & 7, a, b) + (uint64_t)mix((const double*)v, (double*)b, 4) + hash(v, 9) +
           tls_base() + (scatter(p, (const uint8_t*)a, 30), 0);
}

/* Hand-written leaf functions (with unwind data) for the paths the compiler does not produce here:
 * a red zone with fixed offsets only (exact liveness), short sites that need neighbours or a
 * relay in the int3 padding, a site that is a branch target, rip-relative operands, a bounded
 * jump table, rsp moves (push/pop, sub/add) and a call. */
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl rz_fixed\n.type rz_fixed,@function\nrz_fixed:\n.cfi_startproc\n"
    "  movq %rdi, -8(%rsp)\n"
    "  movq %rsi, -16(%rsp)\n"
    "  movl (%rdx), %eax\n"            /* faultable, red zone live: 2-byte site */
    "  addl $1, %eax\n"
    "  movl %eax, 4(%rdx)\n"           /* faultable: 3-byte site */
    "  movq -8(%rsp), %rax\n"
    "  addq -16(%rsp), %rax\n"
    "  ret\n"
    ".cfi_endproc\n.size rz_fixed, .-rz_fixed\n"
    ".fill 24,1,0xcc\n"
    ".globl rz_target\n.type rz_target,@function\nrz_target:\n.cfi_startproc\n"
    "  movq %rdi, -8(%rsp)\n"
    "  xorl %ecx, %ecx\n"
    "1:\n"
    "  movb (%rsi,%rcx), %al\n"        /* a branch target and a site */
    "  incl %ecx\n"
    "  cmpl $8, %ecx\n"
    "  jb 1b\n"
    "  movq rz_global(%rip), %rdx\n"   /* rip-relative, faultable */
    "  movq %rdx, (%rsi)\n"
    "  movq -8(%rsp), %rax\n"
    "  ret\n"
    ".cfi_endproc\n.size rz_target, .-rz_target\n"
    ".fill 40,1,0xcc\n"
    ".globl rz_table\n.type rz_table,@function\nrz_table:\n.cfi_startproc\n"
    "  movq %rsi, -24(%rsp)\n"
    "  cmpl $3, %edi\n"
    "  ja 9f\n"
    "  movl %edi, %eax\n"
    "  leaq 8f(%rip), %rcx\n"
    "  movslq (%rcx,%rax,4), %rax\n"
    "  addq %rcx, %rax\n"
    "  jmpq *%rax\n"
    "2: movl (%rdx), %eax\n  jmp 7f\n"
    "3: movl 4(%rdx), %eax\n  jmp 7f\n"
    "4: movl 8(%rdx), %eax\n  jmp 7f\n"
    "5: movl 12(%rdx), %eax\n"
    "7: addq -24(%rsp), %rax\n  ret\n"
    "9: xorl %eax, %eax\n  ret\n"
    ".p2align 2\n"
    "8: .long 2b-8b, 3b-8b, 4b-8b, 5b-8b\n"
    ".cfi_endproc\n.size rz_table, .-rz_table\n"
    ".fill 16,1,0x90\n"
    ".globl rz_stack\n.type rz_stack,@function\nrz_stack:\n.cfi_startproc\n"
    "  pushq %rbx\n"
    ".cfi_def_cfa_offset 16\n"
    "  movq %rdi, -8(%rsp)\n"
    "  subq $32, %rsp\n"
    ".cfi_def_cfa_offset 48\n"
    "  movq 24(%rsp), %rbx\n"          /* the value stored before sub rsp, read above rsp */
    "  movq %rbx, (%rsi)\n"            /* faultable while it is live */
    "  addq $32, %rsp\n"
    ".cfi_def_cfa_offset 16\n"
    "  movq -8(%rsp), %rax\n"
    "  popq %rbx\n"
    ".cfi_def_cfa_offset 8\n"
    "  ret\n"
    ".cfi_endproc\n.size rz_stack, .-rz_stack\n"
    ".fill 16,1,0xcc\n"
    ".globl rz_call\n.type rz_call,@function\nrz_call:\n.cfi_startproc\n"
    "  movq %rdi, -8(%rsp)\n"
    "  movq (%rsi), %rax\n"
    "  vmovups (%rdx), %xmm0\n"        /* VEX */
    "  vmovups %xmm0, -32(%rsp)\n"
    "  movq -8(%rsp), %rax\n"
    "  movl (%rcx), %eax\n"
    "  ret\n"
    ".cfi_endproc\n.size rz_call, .-rz_call\n"
    ".data\n.hidden rz_global\n.globl rz_global\nrz_global: .quad 42\n.text\n");
