# Pinned bgfx Revision Selection (`eaab1be0`)

## Why `eaab1be0799c8e24f1037c23c0a7f52daa2d5e31` (2020-04-27)

Comparing `../levi-litematica/re/mcpe-1.26.70.3/libminecraftpe.so` (and the anchors in `REPORT-2.md` / `REPORT-3.md`) against upstream `bkaradzic/bgfx` commits from 2019–2026:

| Signal / Anchor | `libminecraftpe.so` 1.26.70.3 | `2020-04-27` (`eaab1be0`) | `2025-01-01` (`7b3e1ebf`) |
|---|---|---|---|
| Backend thread label (`@ 0x20b5214`) | `"bgfx - renderer backend thread"` | Present (`src/bgfx.cpp`) | Present (`src/bgfx.cpp`) |
| Texture render-target assert (`@ 0x1f816ac`) | `"Can't create render target with BGFX_TEXTURE_READ_BACK flag."` | **Present** (`src/bgfx.cpp:4217`) | Removed |
| GLSL ES frag-color rewrite (`@ 0x200c58a`, `@ 0x1fc57c3`) | `"out vec4 bgfx_FragColor;\n"` / `"#define gl_FragColor bgfx_FragColor\n"` | **Present** (`src/renderer_gl.cpp:6273-6274`) | Present |
| `MipGen` parameter / helper | Absent | **Absent** | Absent (`MipGen` added later in `885f53c9`) |
| Shader chunk header versions | `VSH\x05`, `FSH\x05` (present in binary; `VSH\x06..0x0b` absent; `CSH\x03` per REPORT-3 `9afa64–9afa90`) | `isShaderVerLess(magic, 3/5/6)` | `isShaderVerLess(magic, 3/5/6/8/10)` |
| Vulkan baseline in `renderer_vk.cpp` | Target: Vulkan 1.1 (Mali-G57 MC2 1.1.177) | Classic Vulkan 1.0/1.1 render passes, no `vulkan_beta.h`, no dynamic rendering / sync2 / push descriptors required | Larger (9,529 LOC vs 6,621 LOC), requires `vulkan_beta.h` |

## Upstream `RendererContextI` vs RenderDragon 1.26.70.3 Vtable

- Across all checked upstream commits (2020–2025), `bgfx::RendererContextI` has **44 pure virtual methods + virtual destructor = 45 vtable slots** (`flip` = slot 4, `submit` = slot 42).
- RenderDragon 1.26.70.3 adds a net 14 custom virtual slots: **59 vtable slots** (`flip` = slot 7, `submit` = slot 51 at `+0x198`, vptr `0x13fffa88`).
- Therefore, `wyvern_vk_create(...)` returns an object implementing the **exact upstream `bgfx::RendererContextI`** (`vendor/bgfx/include/bgfx/renderer_context_i.h`). It is **not** a raw drop-in pointer for RenderDragon's 59-slot vtable; the ABI bridge in `src/abi` + `src/proxy` translates game vtable calls into upstream `RendererContextI` calls.

## Pinned Upstream Artifacts & Licenses

- **`bgfx`**: `eaab1be0799c8e24f1037c23c0a7f52daa2d5e31` (2020-04-27) — BSD-2-Clause preserved at `vendor/bgfx/LICENSE`.
  - Imported headers: `vendor/bgfx/include/bgfx/{defines.h,bgfx.h,renderer_context_i.h}` and `vendor/bgfx/src/renderer.h`.
  - Imported Vulkan backend reference: `vendor/bgfx/src/renderer_vk.{h,cpp}` with all Windows (`BX_PLATFORM_WINDOWS`), macOS (`BX_PLATFORM_OSX`), and desktop Linux (`BX_PLATFORM_LINUX` / Xlib / XCB / Wayland / Mir) paths stripped (0 remaining desktop references).
- **`bx`**: `39711f53df192ed7bd37ab192226f2d0f4985890` (2020-04-20) — BSD-2-Clause preserved at `vendor/bgfx/bx/LICENSE`.
  - Minimal headers: `vendor/bgfx/bx/include/bx/{hash.h,inline/hash.inl,inline/bx.inl}`.
- **`glslang`**: `15.1.0` (`SHA256=4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc`) — fetched via CMake `FetchContent` (or local `.build/glslang-15.1.0` cache).
