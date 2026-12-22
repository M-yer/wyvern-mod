// AArch64 59-slot virtual dispatch thunks for Wyvern GL renderer proxy.
//
// Preserves ALL AAPCS64 argument registers (x0..x7, x8 indirect result ptr,
// q0..q7 SIMD/FP regs), caller FP/LR (x29, x30), and exact caller SP (so any
// stack-passed arguments remain intact), then tail-branches to the real GL
// vtable slot returned by wyvern_proxy_dispatch(slot, &saved_x0_x8).

#if !defined(__aarch64__)
#error "thunks.S requires AArch64"
#endif

.text
.p2align 4
.type wyvern_thunk_common, %function
wyvern_thunk_common:
  // Frame size = 0xE0 (224 bytes, 16-byte aligned):
  //   [sp + 0x00] = x29, x30
  //   [sp + 0x10] = x0,  x1
  //   [sp + 0x20] = x2,  x3
  //   [sp + 0x30] = x4,  x5
  //   [sp + 0x40] = x6,  x7
  //   [sp + 0x50] = x8,  (pad)
  //   [sp + 0x60] = q0,  q1
  //   [sp + 0x80] = q2,  q3
  //   [sp + 0xA0] = q4,  q5
  //   [sp + 0xC0] = q6,  q7
  stp x29, x30, [sp, #-0xE0]!
  mov x29, sp
  stp x0,  x1,  [sp, #0x10]
  stp x2,  x3,  [sp, #0x20]
  stp x4,  x5,  [sp, #0x30]
  stp x6,  x7,  [sp, #0x40]
  str x8,       [sp, #0x50]
  stp q0,  q1,  [sp, #0x60]
  stp q2,  q3,  [sp, #0x80]
  stp q4,  q5,  [sp, #0xA0]
  stp q6,  q7,  [sp, #0xC0]

  // void *wyvern_proxy_dispatch(uint32_t slot, const wyvern::CallArgs *args)
  mov w0, w16
  add x1, sp, #0x10
  bl  wyvern_proxy_dispatch
  mov x16, x0

  // Restore all FP/SIMD and integer argument registers + x8 + FP/LR + SP.
  ldp q6,  q7,  [sp, #0xC0]
  ldp q4,  q5,  [sp, #0xA0]
  ldp q2,  q3,  [sp, #0x80]
  ldp q0,  q1,  [sp, #0x60]
  ldr x8,       [sp, #0x50]
  ldp x6,  x7,  [sp, #0x40]
  ldp x4,  x5,  [sp, #0x30]
  ldp x2,  x3,  [sp, #0x20]
  ldp x0,  x1,  [sp, #0x10]
  ldp x29, x30, [sp], #0xE0

  cbz x16, 1f
  br  x16
1:
  ret
.size wyvern_thunk_common, .-wyvern_thunk_common

#define WYVERN_ALL_SLOTS(M) \
  M(0)  M(1)  M(2)  M(3)  M(4)  M(5)  M(6)  M(7)  M(8)  M(9)  \
  M(10) M(11) M(12) M(13) M(14) M(15) M(16) M(17) M(18) M(19) \
  M(20) M(21) M(22) M(23) M(24) M(25) M(26) M(27) M(28) M(29) \
  M(30) M(31) M(32) M(33) M(34) M(35) M(36) M(37) M(38) M(39) \
  M(40) M(41) M(42) M(43) M(44) M(45) M(46) M(47) M(48) M(49) \
  M(50) M(51) M(52) M(53) M(54) M(55) M(56) M(57) M(58)

#define WYVERN_DEF_THUNK(idx) \
  .p2align 2;                 \
  .type wyvern_thunk_##idx, %function; \
wyvern_thunk_##idx:           \
  mov w16, idx;               \
  b   wyvern_thunk_common;    \
  .size wyvern_thunk_##idx, .-wyvern_thunk_##idx;

WYVERN_ALL_SLOTS(WYVERN_DEF_THUNK)

// Placed in .data.rel.ro (NOT .rodata) so PIE R_AARCH64_RELATIVE relocations
// are clean RELRO with zero text relocations on Android.
.section .data.rel.ro,"aw",@progbits
.p2align 3
.global wyvern_thunk_table
.hidden wyvern_thunk_table
.type wyvern_thunk_table, %object
wyvern_thunk_table:
#define WYVERN_TABLE_ENTRY(idx) .quad wyvern_thunk_##idx;
WYVERN_ALL_SLOTS(WYVERN_TABLE_ENTRY)
.size wyvern_thunk_table, .-wyvern_thunk_table

.section .note.GNU-stack,"",@progbits
