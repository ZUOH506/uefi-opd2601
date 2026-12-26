// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linux ARM64 Image header + tiny relocation shim for OPPO Pad 6 (MTK LK boot v4).
// Relocates the 64 MiB Mu-Silicium FD from (_payload) to FD_BASE, restores LK's
// original x0 (boot FDT physical pointer) and branches to the FD entry point.
// Deliberately performs NO pstore/ramoops MMIO writes.
.text
.global _start
_start:
  b _entry
  nop
  .quad 0x80000
  .quad FD_SIZE + (_payload - _start)
  .quad 0xA // little-endian, 4 KiB pages, relocatable physical placement
  .quad 0
  .quad 0
  .quad 0
  .ascii "ARM\x64"
  .long 0
_entry:
  msr daifset, #15
  mov x19, x0
  adr x1, _payload
  ldr x2, =FD_BASE
  ldr x3, =FD_SIZE
3:
  ldp x4, x5, [x1], #16
  stp x4, x5, [x2], #16
  subs x3, x3, #16
  b.ne 3b
  dsb sy
  ic iallu
  dsb sy
  isb
  mov x0, x19
  ldr x16, =FD_BASE
  br x16
  .ltorg
.balign 4096
_payload:
