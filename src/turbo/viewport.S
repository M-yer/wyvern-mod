// Pass the caller's View* and return address as extra arguments. No prologue
// before reading x25. The C++ handler checks the call site and frame bounds.
.text
.p2align 4
.global wyvern_viewport
.hidden wyvern_viewport
.type wyvern_viewport,%function
wyvern_viewport:
  hint #34
  mov x4, x25
  mov x5, x30
  b wyvern_viewport_dispatch
.size wyvern_viewport, .-wyvern_viewport
