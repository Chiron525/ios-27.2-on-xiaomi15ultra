.text
.global _start
_start:
  // Diagnostic alternative for the single 50 ms device-settling call.
  // Round frequency / 20 upward to retain the full minimum duration.
  mrs x9, cntfrq_el0
  cbz x9, invalid_frequency
  add x9, x9, #19
  mov x10, #20
  udiv x9, x9, x10
  isb
  mrs x10, cntpct_el0
1:
  isb
  mrs x11, cntpct_el0
  sub x11, x11, x10
  cmp x11, x9
  b.lo 1b
  b target
invalid_frequency:
  // A machine without a counter frequency cannot run this experiment.
  movz w0, #9
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
2:
  wfe
  b 2b
