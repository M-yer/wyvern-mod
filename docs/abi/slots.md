# RenderDragon bgfx ABI — 1.26.70.3 (ARM64) & Cross-Build Diff (52/60/66/70)

Static reverse-engineering specification for **Wyvern M1** (`src/abi/rd_1_26_70.h`).
All addresses are hexadecimal ELF virtual addresses relative to `libminecraftpe.so` load bias.
No live execution or phone testing has been performed yet; runtime M0 passthrough logging should confirm dynamic field values.

## Android 1.26.71.1 compatibility

See the [port log](../../progress.md#2026-12-17--featport-71--android-arm64) for both
GNU build IDs, every hook and global RVA, and the instruction pairs used to verify them.
The tables below retain their original 70.3 reference addresses.

Run `scripts/sigscan.sh` with the directory containing the five `mcpe-1.26.*` folders.
It scans the executable load containing the game code and checks factory and destroy
uniqueness across all executable loads. The 70.3 reference windows must each occur
once at the expected VA in both supported images. For pointers in zero-filled
on-disk tables, read the addends in `.rela.dyn`. All 59 GL slots preserve their
offsets relative to the factory. The PLT checks follow the stub's ADRP/LDR into
the GOT and verify the imported symbol name in `.rela.plt`. Boost checks the full
patterns and repeats the two chainable hooks with their first 16 bytes skipped.

The following analysis landmarks were previously constants in the shared ABI
header. They are useful for disassembly and are not runtime hook targets.

| Landmark | 70.3 | 71.1 | Evidence |
|---|---:|---:|---|
| Noop create | 135d57d4 | 135fbaf4 | creator[0] relocation and unique entry |
| Noop destroy | 135d5970 | 135fbc90 | creator[0] destroy relocation |
| Noop vptr | 13fffcd8 | 14026e60 | Noop create +50 ADRP/ADD and 59 relative relocations |
| Context renderFrame | 135adcc0 | 135d3fe0 | unique 32 bytes from +4 |
| Context rendererExecCommands | 135b24bc | 135d87dc | unique 32 bytes from +8 |
| rendererUpdateUniforms | 135b3e9c | 135da1bc | unique 32 bytes from +8 |
| rendererUpdateTexture | 135b4040 | 135da360 | unique 32 bytes from +8 |
| Frame sort | 135ad184 | 135d34a4 | unique first 32 bytes |
| GL blit | 135caf5c | 135f127c | unique 32 bytes from +8 |

## 1. Binary Fingerprints & Landmarks

| Landmark | 1.26.52.3 (`52`) | 1.26.60.4 (`60`) | 1.26.66.1 (`66`) | 1.26.70.3 (`70`) |
|---|---|---|---|---|
| GNU Build ID | `56de9eed077631e03a31f4f58eb2f0e00071d335` | `eb291b883dfd...` | `e96ddd685418...` | `c49cfa3e05869104c8915406b8865945b9d9c8a7` |
| GL factory (`s_rendererCreator[7].create`) | `0x113d6b34` | `0x11d9f74c` | `0x11da02ac` | `0x135c3d00` |
| GL destroy (`s_rendererCreator[7].destroy`) | `0x113d9264` | `0x11da1e7c` | `0x11da29dc` | `0x135c6430` |
| GL vptr (`RendererContextGL`, 59 slots) | `0x131b50d8` | `0x13ed1910` | `0x13ed24a0` | `0x13fffa88` |
| Noop vptr (`RendererContextNoop`, 59 slots) | — | — | — | `0x13fffcd8` |
| `s_rendererCreator` table (11 x `0x28`) | — | — | — | `0x1410c308` |
| `Context::renderFrame` | `0x113c0b74` | `0x11d89a1c` | `0x11d8a57c` | `0x135adcc0` |
| `Context::rendererExecCommands` | `0x113c5284` | `0x11d8e118` | `0x11d8ec78` | `0x135b24bc` |
| `rendererUpdateUniforms` | `0x113c6c64` | `0x11d8faf8` | `0x11d90658` | `0x135b3e9c` |
| `rendererUpdateTexture` | — | — | — | `0x135b4040` |
| `Frame::sort` | — | — | — | `0x135ad184` |
| `RendererContextGL::submit` (slot 51) | `0x113de17c` | `0x11da6d94` | `0x11da78f4` | `0x135cb348` |
| `RendererContextGL::flip` (slot 7) | `0x113e34dc` | `0x11dabd88` | `0x11dac8e8` | `0x135d0564` |

### Closest Upstream bgfx Baseline
- Matches upstream `bkaradzic/bgfx` circa **2018–2020** (specifically the pre-`MipGen` / pre-`RendererType::Agc` era where `RendererType::OpenGLES == 7`, `Attachment` is 6 bytes, `UniformType::End == 1`, `CommandBuffer` has `CreateVertexLayout` / `DestroyVertexLayout`, and `RendererContextI` had 45 vtable entries including the Itanium C++ complete/deleting destructor pair with `submit` at slot 42).
- Mojang's RenderDragon fork adds **14 net vtable slots** (`45 -> 59`), shifting `submit` from slot `42 -> 51` (`+9`):
  - **+2** after `getRendererType`: slots `3` (`getShaderVersion`), `4` (`getMaxShaderVersion`)
  - **+3** after `flip`: slots `8` (`preDeviceCheck`), `9` (`suspendContext`), `10` (`resumeContext`)
  - **+1** after `destroyTexture`: slot `36` (`createTextureFromExternal`)
  - **+3** storage buffers: slots `37` (`createStorageBuffer`), `38` (`updateStorageBuffer`), `39` (`destroyStorageBuffer`)
  - **+5** after `blitRender`: slots `54` (`postFlipFlush`), `55` (`copyOrSkinVertexBuffer`), `56` (`createBottomLevelAS`), `57` (`createOrUpdateTopLevelAS`), `58` (`destroyAccelStruct`)
  - *(Note: `0..58` = 59 slots; `createVertexLayout`/`destroyVertexLayout` occupy slots 13–14, matching upstream's `createVertexDecl`/`destroyVertexDecl`.)*

---

## 2. Complete 59-Slot `RendererContextI` Vtable (`1.26.70.3`, vptr `0x13fffa88`)

Calling convention: **ARM64 AAPCS64** (`x0 = this`, integer/pointer args in `x1..x7`, 16-bit handles passed in low 16 bits of `wN`, remaining args on `[sp + 0]`, `[sp + 8]`, `[sp + 16]`).
Return types cross-checked against `RendererContextNoop` (`0x13fffcd8`) as well as `RendererContextGL` (`0x13fffa88`).

| Slot | Off | 70 GL VA | Size | Upstream Match / Fork Name | Signature (omitting `this`) | Callers (70 VA) | Conf | Evidence / Notes |
|---:|---:|---|---:|---|---|---|---|---|
| 0 | `+0x000` | `0x135d0388` | 260 | `~RendererContextI()` (complete) | `void()` | `0x135d049c` (slot 1) | High | Sets vptr `0x13fffa88`, frees allocator blocks & `m_scratch` |
| 1 | `+0x008` | `0x135d048c` | 36 | `~RendererContextI()` (deleting) | `void()` | `0x135c6430` (GL destroy) | High | Calls slot 0 then `operator delete` (`0x137b4280`) |
| 2 | `+0x010` | `0x135d04b0` | 8 | `getRendererType` | `RendererType()` | `0x135add94`, `0x135aeef0`, `0x135b3d14`, `0x135b3e3c` | High | GL returns `7` (`OpenGLES`); Noop returns `0` |
| 3 | `+0x018` | `0x135d04b8` | 124 | **[Fork]** `getShaderVersion` | `uint64_t()` | `0x135aef08` (`g_caps+0x228`), `0x135cbc00`, `0x135cf4f4` | High | Computes GLSL ES ver: `major<3 ? table[major](0/0/100) : major*100 + minor*10` (`310` for GLES 3.1). Noop returns `0`. |
| 4 | `+0x020` | `0x135d0534` | 12 | **[Fork]** `getMaxShaderVersion` | `uint64_t()` | `0x135aef20` (`g_caps+0x230`) | High | Default impl in both GL & Noop tail-calls slot 3 (`br [vptr+0x18]`). |
| 5 | `+0x028` | `0x135d0540` | 12 | `getRendererName` | `const char*()` | `0x135cf914` | High | GL returns `"OpenGL ES 3.1"` (`0x1fe83da`); Noop returns `"Noop"` (`0x202e042`). |
| 6 | `+0x030` | `0x135d054c` | 24 | `isDeviceRemoved` | `bool()` | `0x135add7c` (`renderFrame`), `0x135cb394` (`submit`) | High | GL returns `*(this + 0x1d6b60) == nullptr` (`m_glctx.m_context == 0`); Noop returns `false`. |
| 7 | `+0x038` | `0x135d0564` | 196 | `flip` | `void()` | `0x135ade38`, `0x135adf88` (`renderFrame`) | High | Swaps secondary swapchain FBs and main surface via `0x135d5638` (`SwappyGL_swap` / `eglSwapBuffers`). |
| 8 | `+0x040` | `0x135d0628` | 4 | **[Fork]** `preDeviceCheck` | `void()` | `0x135add6c` (`renderFrame`, right before `isDeviceRemoved`) | High | `ret` in both GL and Noop; hook point for D3D/Vulkan pre-frame device status check. |
| 9 | `+0x048` | `0x135d062c` | 76 | **[Fork]** `suspendContext` | `void()` | `0x135adfbc` (`renderFrame`, when `frame->resolution.reset & 0x40000`) | High | Tears down EGL surface/current context (`0x135d3f00`, `0x135d3eb8`, `0x135d52f8`), sets `Context::m_suspended = 1`. |
| 10 | `+0x050` | `0x135d0678` | 88 | **[Fork]** `resumeContext` | `void()` | `0x135add38` (`renderFrame`, when `m_suspended != 0`) | High | Recreates EGL surface/context (`0x135d41dc`, `0x135d3940`, `0x135d39a4`), clears `m_suspended`. |
| 11 | `+0x058` | `0x135d06d0` | 204 | `createIndexBuffer` | `void(IndexBufferHandle, const Memory*, uint16_t flags)` | `0x135b2d0c` (cmd `0x03`) | High | `glGenBuffers` + `GL_ELEMENT_ARRAY_BUFFER` (`0x8893`), `GL_STATIC_DRAW`/`GL_DYNAMIC_DRAW`. Array at `this+0x114`, stride `0xc`. |
| 12 | `+0x060` | `0x135d079c` | 120 | `destroyIndexBuffer` | `void(IndexBufferHandle)` | `0x135b2894` (cmd `0x1c`) | High | `glBindBuffer(0x8893, 0)` + `glDeleteBuffers`. |
| 13 | `+0x068` | `0x135d0814` | 32 | `createVertexLayout` | `void(VertexLayoutHandle, const VertexLayout&)` | `0x135b2fd8` (cmd `0x02`) | High | `memcpy` `0x54` bytes into `this + 0x1c4138 + handle*0x54`. |
| 14 | `+0x070` | `0x135d0834` | 4 | `destroyVertexLayout` | `void(VertexLayoutHandle)` | `0x135b266c` (cmd `0x1b`) | High | `ret` (no GL resource). |
| 15 | `+0x078` | `0x135d0838` | 212 | `createVertexBuffer` | `void(VertexBufferHandle, const Memory*, VertexLayoutHandle, uint16_t flags)` | `0x135b2e98` (cmd `0x04`) | High | `GL_ARRAY_BUFFER` (`0x8892`) or `GL_DRAW_INDIRECT_BUFFER` (`0x8f3f`, when `flags & 0x400`). Array at `this+0x30114`, stride `0x10`. |
| 16 | `+0x080` | `0x135d090c` | 120 | `destroyVertexBuffer` | `void(VertexBufferHandle)` | `0x135b262c` (cmd `0x1d`) | High | Unbinds & deletes buffer in `this+0x30114`. |
| 17 | `+0x088` | `0x135d0984` | 168 | `createDynamicIndexBuffer` | `void(IndexBufferHandle, uint32_t size, uint16_t flags)` | `0x135b2a1c -> 0x135b3314` (cmd `0x05`) | High | Allocates `GL_ELEMENT_ARRAY_BUFFER` (`0x8893`) with `GL_DYNAMIC_DRAW` (`0x88e8`). |
| 18 | `+0x090` | `0x135d0a2c` | 184 | `updateDynamicIndexBuffer` | `void(IndexBufferHandle, uint32_t offset, uint32_t size, const Memory*)` | `0x135b318c` (cmd `0x06`) | High | `glBufferSubData(0x8893, offset, min(size, mem->size), mem->data)`. |
| 19 | `+0x098` | `0x135d0ae4` | 120 | `destroyDynamicIndexBuffer` | `void(IndexBufferHandle)` | `0x135b3778` (cmd `0x1e`) | High | Deletes `GL_ELEMENT_ARRAY_BUFFER` in `this+0x114`. |
| 20 | `+0x0a0` | `0x135d0b5c` | 184 | `createDynamicVertexBuffer` | `void(VertexBufferHandle, uint32_t size, uint16_t flags)` | `0x135b3314` (cmd `0x07`) | High | Allocates `GL_ARRAY_BUFFER` (`0x8892`) or `GL_DRAW_INDIRECT_BUFFER` (`0x8f3f`), sets `layoutHandle = 0xffff`. |
| 21 | `+0x0a8` | `0x135d0c14` | 176 | `updateDynamicVertexBuffer` | `void(VertexBufferHandle, uint32_t offset, uint32_t size, const Memory*)` | `0x135b2f58` (cmd `0x08`) | High | `glBufferSubData(vb.target, offset, min(size, mem->size), mem->data)`. |
| 22 | `+0x0b0` | `0x135d0cc4` | 120 | `destroyDynamicVertexBuffer` | `void(VertexBufferHandle)` | `0x135b3834` (cmd `0x1f`) | High | Deletes buffer in `this+0x30114`. |
| 23 | `+0x0b8` | `0x135d0d3c` | 108 | `createShader` | `void(ShaderHandle, const Memory*)` | `0x135b34b4` (cmd `0x0c`) | High | Tail-calls `ShaderGL::create` (`0x135c8da8`) on `this+0x7c114 + handle*0xc`. |
| 24 | `+0x0c0` | `0x135d0da8` | 120 | `destroyShader` | `void(ShaderHandle)` | `0x135b2854` (cmd `0x20`) | High | `glDeleteShader` on `this+0x7c114 + handle*0xc`. |
| 25 | `+0x0c8` | `0x135d0e20` | 432 | `createProgram` | `void(ProgramHandle, ShaderHandle vsh, ShaderHandle fsh)` | `0x135b295c` (cmd `0x0d`) | High | Links GL program (`0x8b82` `GL_LINK_STATUS`) in `this+0x88118 + handle*0x218`. |
| 26 | `+0x0d0` | `0x135d0fd0` | 188 | `destroyProgram` | `void(ProgramHandle)` | `0x135b3738` (cmd `0x21`) | High | Frees program uniform table (`+0x198`) and calls `glDeleteProgram`. |
| 27 | `+0x0d8` | `0x135d108c` | 148 | `createTexture` | `void*(TextureHandle, const Memory*, uint32_t flags, uint8_t skip, const void* external)` | `0x135b397c` (cmd `0x0e`) | High | Calls `TextureGL::create` (`0x135c7828`) on `this+0x194118`. GL ignores `x5` and returns `nullptr`; note 32-bit `flags`. |
| 28 | `+0x0e0` | `0x135d1120` | 4 | `updateTextureBegin` | `void(TextureHandle, uint8_t side, uint8_t mip)` | `0x135b4204` (`rendererUpdateTexture`) | High | `ret` in GL/Noop. |
| 29 | `+0x0e8` | `0x135d1124` | 1092 | `updateTexture` | `void(TextureHandle, uint8_t side, uint8_t mip, const Rect&, uint16_t z, uint16_t depth, uint16_t pitch, const Memory*)` | `0x135b423c` (`rendererUpdateTexture`) | High | Uploads 2D/3D/Cube/2DArray/CubeArray (`0x806f`, `0x8513`, `0x8c1a`, `0x9009`). `mem` passed at `[sp]`. |
| 30 | `+0x0f0` | `0x135d1568` | 4 | `updateTextureEnd` | `void()` | `0x135b41e8`, `0x135b42b0` (`rendererUpdateTexture`) | High | `ret` in GL/Noop. |
| 31 | `+0x0f8` | `0x135d156c` | 704 | `readTexture` | `void(TextureHandle, void* data, uint8_t mip)` | `0x135b2c84` (cmd `0x27`) | High | Attaches to temp FBO (`0x8d40`/`0x8ce0`) and calls `glReadPixels`. |
| 32 | `+0x100` | `0x135d182c` | 592 | `resizeTexture` | `void(TextureHandle, uint16_t width, uint16_t height, uint8_t numMips, uint16_t numLayers)` | `0x135b2dec` (cmd `0x11`) | High | Rebuilds `'TEX\0'` header via `MemoryWriter` and recreates texture. |
| 33 | `+0x108` | `0x135d1a7c` | 160 | `overrideInternal` *(fork +bool)* | `void(TextureHandle, uintptr_t ptr, bool externalOes)` | `0x135aaa58` (`bgfx::overrideInternal`) | High | Replaces `tex.m_id`, sets `m_flags |= 0x40000000`; if `externalOes`, sets target `0x8d65` (`GL_TEXTURE_EXTERNAL_OES`). |
| 34 | `+0x110` | `0x135d1b1c` | 36 | `getInternal` | `uintptr_t(TextureHandle)` | `0x135aa9f4`, `0x135aaa38`, `0x135aaa78` | High | Returns `tex.m_id` (`uint32_t` zero-extended to `uintptr_t`); Noop returns `0`. |
| 35 | `+0x118` | `0x135d1b40` | 172 | `destroyTexture` | `void(TextureHandle)` | `0x135b25a8` (cmd `0x22`) | High | Deletes GL texture & renderbuffer unless borrowed (`m_flags & 0x40000000`). |
| 36 | `+0x120` | `0x135d1bec` | 220 | **[Fork]** `createTextureFromExternal` | `void(TextureHandle, uint32_t flags, const void* res, const void* aux)` | `0x135b2718` (cmd `0x12`) | High | Command-buffer deferred external texture bind: reads `*(uint32_t*)res` into `tex.m_id`, resets metadata, sets `0x40000000`. |
| 37 | `+0x128` | `0x135d1cc8` | 172 | **[Fork]** `createStorageBuffer` | `void(StorageBufferHandle, uint32_t size, uint32_t stride, uint16_t flags)` | `0x135b328c` (cmd `0x0f`) | High | `glGenBuffers` + `GL_SHADER_STORAGE_BUFFER` (`0x90d2`), `GL_DYNAMIC_DRAW`. Array at `this+0x70114`, stride `0xc`. |
| 38 | `+0x130` | `0x135d1d74` | 180 | **[Fork]** `updateStorageBuffer` | `void(StorageBufferHandle, uint32_t offset, const Memory*)` | `0x135b3060` (cmd `0x13`) | High | `glBufferSubData` on `this+0x70114` SSBO. |
| 39 | `+0x138` | `0x135d1e28` | 128 | **[Fork]** `destroyStorageBuffer` | `void(StorageBufferHandle)` | `0x135b3450` (cmd `0x23`) | High | `glDeleteBuffers` on `this+0x70114` SSBO. |
| 40 | `+0x140` | `0x135d1ea8` | 200 | `createFrameBuffer` (attachments) | `void(FrameBufferHandle, uint8_t num, const Attachment*)` | `0x135b3a08` (cmd `0x14`, `isWindow==0`) | High | Creates FBO in `this+0x1c5638 + handle*0x50`, copies `num * 6` bytes of `Attachment`. |
| 41 | `+0x148` | `0x135d1f70` | 184 | `createFrameBuffer` (window) | `void(FrameBufferHandle, void* nwh, uint16_t width, uint16_t height, uint32_t depthFormat)` | `0x135b3410` (cmd `0x14`, `isWindow==1`) | High | Creates secondary EGL swapchain in `this+0x1c5638 + handle*0x50` and appends to swapchain list at `this+0x10`. |
| 42 | `+0x150` | `0x135d2028` | 276 | `destroyFrameBuffer` | `void(FrameBufferHandle)` | `0x135b299c` (cmd `0x24`) | High | Destroys FBO / secondary EGL swapchain. |
| 43 | `+0x158` | `0x135d213c` | 872 | `createUniform` | `void(UniformHandle, UniformType, uint16_t num, const char* name)` | `0x135b38e4` (cmd `0x15`) | High | Allocates uniform storage in `this+0x1c9a40[handle]` and registers MurmurHash2A (`0x5bd1e995`) name. |
| 44 | `+0x160` | `0x135d24a4` | 420 | `destroyUniform` | `void(UniformHandle)` | `0x135b36f8` (cmd `0x25`) | High | Frees `this+0x1c9a40[handle]` and removes registry entry. |
| 45 | `+0x168` | `0x135d2648` | 452 | `requestScreenShot` | `void(FrameBufferHandle, const char* filePath)` | `0x135b3950` (cmd `0x28`) | High | `glReadPixels(GL_RGBA, GL_UNSIGNED_BYTE)` and invokes callback. |
| 46 | `+0x170` | `0x135d280c` | 160 | `updateViewName` | `void(uint16_t id, const char* name)` | `0x135b30e0` (cmd `0x16`) | High | Copies view name into `s_viewName[id]` (`0x143da6b0`, stride `0x100`). |
| 47 | `+0x178` | `0x135d28ac` | 28 | `updateUniform` *(fork +cmdCtx)* | `void(void* cmdCtx, uint16_t loc, const void* data, uint32_t size)` | `0x135b3ff8` (`rendererUpdateUniforms`) | High | GL ignores `x1` (`cmdCtx`), `memcpy(this->m_uniforms[loc], data, size)`. |
| 48 | `+0x180` | `0x135d28c8` | 20 | `setMarker` *(fork +cmdCtx)* | `void(void* cmdCtx, const char* marker, uint16_t len)` | `0x135b3f1c` (`rendererUpdateUniforms`, `type > 4`) | High | GL ignores `x1` (`cmdCtx`), calls `glInsertEventMarkerEXT(len, marker)` (`0x143ee908`). |
| 49 | `+0x188` | `0x135d28dc` | 104 | `invalidateOcclusionQuery` | `void(OcclusionQueryHandle)` | `0x135b31e0` (cmd `0x17`) | High | Scans ring buffer `this+0x1d6294`, marks matching entries `0xffff`. |
| 50 | `+0x190` | `0x135d2944` | 212 | `setName` | `void(TypedHandle handle, const char* name)` | `0x135b37f4` (cmd `0x18`) | High | `glObjectLabel`: type 0=`GL_SHADER`(`0x82e1`), 1=`GL_TEXTURE`(`0x1702`), 2=`GL_BUFFER`(`0x82e0`, SSBO). |
| 51 | `+0x198` | `0x135cb348` | 19652 | `submit` | `void(Frame*, ClearQuad&, TextVideoMemBlitter&)` | `0x135adf10` (`renderFrame`) | High | Main frame executor: updates transient buffers, calls `Frame::sort`, executes draws/computes/blits, updates stats. |
| 52 | `+0x1a0` | `0x135d2a18` | 420 | `blitSetup` | `void(TextVideoMemBlitter&)` | `0x135ab8ec` (`TextVideoMemBlitter::blit`) | High | Sets up debug font overlay GL state & FBO. |
| 53 | `+0x1a8` | `0x135d2bbc` | 424 | `blitRender` | `void(TextVideoMemBlitter&, uint32_t numIndices)` | `0x135ab92c` (`TextVideoMemBlitter::blit`) | High | Draws debug text quads (`GL_UNSIGNED_SHORT`, `0x1403`). |
| 54 | `+0x1b0` | `0x135d2d64` | 4 | **[Fork]** `postFlipFlush` | `void()` | `0x135ade60`, `0x135ae014` (`renderFrame`, when `!(reset & 0x800000)`) | High | Overridden separately in GL (`0x135d2d64`) and Noop (`0x135d5b5c`) as `ret`; D3D/Vulkan post-flip flush/present sync. |
| 55 | `+0x1b8` | `0x135d2d68` | 4 | **[Fork]** `copyOrSkinVertexBuffer` | `void(VertexBufferHandle dst, uint32_t dstOff, VertexBufferHandle src, uint32_t srcOff, uint16_t a5, uint32_t a6, uint64_t a7, const StringView& name)` | `0x135b9f34` (`0x135b9dc8`) | Med | Shared base `ret` in GL & Noop. Caller resolves two `DynamicVertexBufferHandle`s to `VertexBufferHandle`s + offsets + metadata + name string (RTX/compute buffer copy/skinning). Exact semantics of `a5..a7` unverified (no Android caller). |
| 56 | `+0x1c0` | `0x135d2d6c` | 4 | **[Fork]** `createBottomLevelAS` | `void(AccelStructHandle, VertexBufferHandle vb, VertexLayoutHandle layout, uint32_t numVerts, uint32_t startVert, IndexBufferHandle ib, uint32_t numIdx, uint32_t startIdxBytes, uint16_t idxSize, uint16_t flags)` | `0x135b3ca8` (cmd `0x0a`) | High | Shared base `ret` in GL & Noop. Executor resolves dynamic VB/IB handles & index stride (`2`/`4` bytes) for RTX BLAS geometry input. |
| 57 | `+0x1c8` | `0x135d2d70` | 4 | **[Fork]** `createOrUpdateTopLevelAS` | `void(AccelStructHandle, uint32_t countOrFlags, const Memory*)` | `0x135b2c00` (cmd `0x0b`) | Med | Shared base `ret` in GL & Noop. Paired with cmd `0x0a`/`0x26` (RTX TLAS build/update from instance memory). |
| 58 | `+0x1d0` | `0x135d2d74` | 4 | **[Fork]** `destroyAccelStruct` | `void(AccelStructHandle)` | `0x135b28d4` (cmd `0x26`) | High | Shared base `ret` in GL & Noop. Destroys acceleration structure handle created by slot 56/57. |

---

## 3. Command Buffer Opcodes (`Context::rendererExecCommands` `0x135b24bc`)

`CommandBuffer` layout (`sizeof == 0x40008`):
- `+0x00000`: `uint32_t m_pos` (reset to `0` at `0x135b24f8`)
- `+0x00004`: `uint32_t m_size`
- `+0x00008`: `uint8_t m_buffer[262144]` (`256 KiB`)

Wire encoding: every `read<T>()` aligns `m_pos` upward to `alignof(T)` (`(pos + (align-1)) & ~(align-1)`), copies `sizeof(T)` bytes, and advances `m_pos += sizeof(T)`.
Jump table at `0x25b1078` (40 `uint16_t` entries, `target = 0x135b2570 + (entry << 2)`) dispatches opcodes `0x01..0x28` when `m_renderCtx != nullptr`; opcode `0x00` is handled in the uninitialized branch (`0x135b3cb0`).

| Hex | Dec | Name | Payload Fields (in read order) | Target Slot / Action |
|---|---:|---|---|---|
| `0x00` | 0 | `RendererInit` | `Init` (`0x40`B, align 8), `bool` (1B) | `rendererCreate` (`0x135b213c`) when `m_renderCtx == nullptr` |
| `0x01` | 1 | `RendererShutdownBegin` | *(none)* | Clears `m_rendererInitialized` (`0x135b25ec`) |
| `0x02` | 2 | `CreateVertexLayout` | `u16 handle`, `VertexLayout` (`0x54`B, align 4) | Slot 13 (`+0x068`) |
| `0x03` | 3 | `CreateIndexBuffer` | `u16 handle`, `Memory* mem`, `u16 flags` | Slot 11 (`+0x058`) |
| `0x04` | 4 | `CreateVertexBuffer` | `u16 handle`, `Memory* mem`, `u16 layout`, `u16 flags` | Slot 15 (`+0x078`) |
| `0x05` | 5 | `CreateDynamicIndexBuffer` | `u16 handle`, `u32 size`, `u16 flags` | Slot 17 (`+0x088`) |
| `0x06` | 6 | `UpdateDynamicIndexBuffer` | `u16 handle`, `u32 offset`, `u32 size`, `Memory* mem` | Slot 18 (`+0x090`) |
| `0x07` | 7 | `CreateDynamicVertexBuffer` | `u16 handle`, `u32 size`, `u16 flags` | Slot 20 (`+0x0a0`) |
| `0x08` | 8 | `UpdateDynamicVertexBuffer` | `u16 handle`, `u32 offset`, `u32 size`, `Memory* mem` | Slot 21 (`+0x0a8`) |
| `0x09` | 9 | `Noop09` | *(none)* | Jumps back to loop header (`0x135b25ac`) |
| `0x0a` | 10 | `CreateBottomLevelAS` *(fork)* | `u16 h`, `u8 dynVB`, `u16 vb`, `u16 layout`, `u32 nVert`, `u32 sVert`, `u8 dynIB`, `u16 ib`, `u32 nIdx`, `u32 sIdx`, `u16 flags` | Slot 56 (`+0x1c0`) |
| `0x0b` | 11 | `CreateOrUpdateTopLevelAS` *(fork)* | `u16 handle`, `u32 countOrFlags`, `Memory* mem` | Slot 57 (`+0x1c8`) |
| `0x0c` | 12 | `CreateShader` | `u16 handle`, `Memory* mem` | Slot 23 (`+0x0b8`) |
| `0x0d` | 13 | `CreateProgram` | `u16 handle`, `u16 vsh`, `u16 fsh` | Slot 25 (`+0x0c8`) |
| `0x0e` | 14 | `CreateTexture` | `u16 handle`, `Memory* mem`, `u32 flags`, `u8 skip` | Slot 27 (`+0x0d8`), parses `'TEX\0'` header if present |
| `0x0f` | 15 | `CreateStorageBuffer` *(fork)* | `u16 handle`, `u32 stride`, `u32 size`, `u16 flags` | Slot 37 (`+0x128`; passes `w2=size, w3=stride`) |
| `0x10` | 16 | `UpdateTexture` | `u16 handle`, `u8 side`, `u8 mip`, `Rect` (8B), `u16 z`, `u16 depth`, `u16 pitch`, `Memory* mem` | Batched into `m_textureUpdateBatch` -> `rendererUpdateTexture` (slots 28/29/30) |
| `0x11` | 17 | `ResizeTexture` | `u16 handle`, `u16 w`, `u16 h`, `u8 numMips`, `u16 numLayers` | Slot 32 (`+0x100`) |
| `0x12` | 18 | `CreateTextureFromExternal` *(fork)* | `u16 handle`, `u32 flags`, `void* res`, `void* aux` | Slot 36 (`+0x120`) |
| `0x13` | 19 | `UpdateStorageBuffer` *(fork)* | `u16 handle`, `u32 offset`, `Memory* mem` | Slot 38 (`+0x130`) |
| `0x14` | 20 | `CreateFrameBuffer` | `u16 h`, `u8 isWin`; if 0: `u8 num`, `Attachment[num]` (`num*6`B); if 1: `void* nwh`, `u16 w`, `u16 h`, `u32 depthFmt` | Slot 40 (`+0x140`) or Slot 41 (`+0x148`) |
| `0x15` | 21 | `CreateUniform` | `u16 handle`, `u32 type`, `u16 num`, `u8 len`, `char[len]` | Slot 43 (`+0x158`) |
| `0x16` | 22 | `UpdateViewName` | `u16 viewId`, `u16 len`, `char[len]` | Slot 46 (`+0x170`) |
| `0x17` | 23 | `InvalidateOcclusionQuery` | `u16 handle` | Slot 49 (`+0x188`) |
| `0x18` | 24 | `SetName` | `TypedHandle` (4B), `u16 len`, `char[len]` | Slot 50 (`+0x190`) |
| `0x19` | 25 | `End` | *(none)* | Flushes `rendererUpdateTexture` & returns (`0x135b3d3c`) |
| `0x1a` | 26 | `RendererShutdownEnd` | *(none)* | Destroys `m_renderCtx`, sets `m_exit=1`, flushes & returns (`0x135b3d04`) |
| `0x1b` | 27 | `DestroyVertexLayout` | `u16 handle` | Slot 14 (`+0x070`) |
| `0x1c` | 28 | `DestroyIndexBuffer` | `u16 handle` | Slot 12 (`+0x060`) |
| `0x1d` | 29 | `DestroyVertexBuffer` | `u16 handle` | Slot 16 (`+0x080`) |
| `0x1e` | 30 | `DestroyDynamicIndexBuffer` | `u16 handle` | Slot 19 (`+0x098`) |
| `0x1f` | 31 | `DestroyDynamicVertexBuffer` | `u16 handle` | Slot 22 (`+0x0b0`) |
| `0x20` | 32 | `DestroyShader` | `u16 handle` | Slot 24 (`+0x0c0`) |
| `0x21` | 33 | `DestroyProgram` | `u16 handle` | Slot 26 (`+0x0d0`) |
| `0x22` | 34 | `DestroyTexture` | `u16 handle` | Slot 35 (`+0x118`) |
| `0x23` | 35 | `DestroyStorageBuffer` *(fork)* | `u16 handle` | Slot 39 (`+0x138`) |
| `0x24` | 36 | `DestroyFrameBuffer` | `u16 handle` | Slot 42 (`+0x150`) |
| `0x25` | 37 | `DestroyUniform` | `u16 handle` | Slot 44 (`+0x160`) |
| `0x26` | 38 | `DestroyAccelStruct` *(fork)* | `u16 handle` | Slot 58 (`+0x1d0`) |
| `0x27` | 39 | `ReadTexture` | `u16 handle`, `void* data`, `u8 mip` | Slot 31 (`+0x0f8`) |
| `0x28` | 40 | `RequestScreenShot` | `u16 fbHandle`, `u16 len`, `char[len]` | Slot 45 (`+0x168`) |

All 4 builds (`52`, `60`, `66`, `70`) use the exact same 40-entry jump table (`cmp w9, #0x27`) and dispatch the exact same 37 vtable slots.

---

## 4. `UniformBuffer` Encoding (`0x135b3e9c`, identical on 52/60/66/70)

- Header (`8` bytes): `uint32_t m_size` (`+0x00`, default `0x100000` = 1 MiB at `0x135af844`), `uint32_t m_pos` (`+0x04`).
- Payload stream starts at `+0x08` (`0x135b3ef4: add x26, x1, #8`), iterated from `begin` to `end`.
- Each record starts with a 32-bit header `uint32_t op`:
  - If `op == 1` (`UniformType::End`, `0x135b3f40`): stop loop.
  - `copy   = (op >> 0)  & 0x1` (`0x135b3fcc`): `1` = data inline at `pos+4`; `0` = `const void*` pointer stored at `pos+4`.
  - `num    = (op >> 1)  & 0x3ff` (`0x135b3f4c: ubfx w9, w25, #1, #0xa`).
  - `handle = (op >> 11) & 0xffff` (`0x135b3f6c: ubfx x24, x25, #0xb, #0x15` + `uxth`).
  - `type   = (op >> 27) & 0x1f` (`0x135b3f50: ubfx x10, x25, #0x1b, #5`).
- Element size lookup table at `0x25b1108`: `[4, 0, 16, 36, 64, 1]` corresponding to `{Sampler=0, End=1, Vec4=2, Mat3=3, Mat4=4, Count/Marker=5}`.
- `byteSize = table[type] * num` (`0x135b3f64`).
  - If `type > 4` (`0x135b3f5c`): calls **slot 48 (`setMarker`)** with `(ctx, cmdCtx, buf + pos + 4, byteSize)`.
  - If `type <= 4`: calls **slot 47 (`updateUniform`)** with `(ctx, cmdCtx, handle, dataPtr, byteSize)`.
- Advances `pos = pos + 4 + byteSize` (`0x135b3ffc`).

---

## 5. Cross-Build Layout Comparison (`52` / `60` / `66` / `70`)

All offsets are hexadecimal. `60` and `66` have **100% identical struct layouts** (only binary VAs shifted).

| Struct / Field | 1.26.52.3 (`52`) | 1.26.60.4 (`60`) | 1.26.66.1 (`66`) | 1.26.70.3 (`70`) | Notes / Cause of Delta |
|---|---|---|---|---|---|
| `Context -> m_render (Frame*)` | `0x1d2d0c0` | `0x1d150c0` | `0x1d150c0` | `0x1d35040` | Shifts with `Frame` size |
| `Context -> m_renderCtx` | `0x1ff72d0` | `0x1fd32d0` | `0x1fd32d0` | `0x2003250` | `x23 + 0x134` in `renderFrame` |
| `RendererContextI` vtable slots | `59` | `59` | `59` | `59` | Identical slot order across all 4 builds |
| `CommandBuffer` opcodes | `0x00..0x28` | `0x00..0x28` | `0x00..0x28` | `0x00..0x28` | Identical 40-entry jump table across all 4 builds |
| `UniformBuffer` opcode encoding | `End=1, 5/16/10/1` | `End=1, 5/16/10/1` | `End=1, 5/16/10/1` | `End=1, 5/16/10/1` | Identical across all 4 builds |
| `Frame::viewRemap[256]` | `0x000000` | `0x000000` | `0x000000` | `0x000000` | Stable |
| `Frame::colorPalette[16][4]` | `0x000200` | `0x000200` | `0x000200` | `0x000200` | Stable (border colors) |
| `Frame::view[256]` base | `0x000300` | `0x000300` | `0x000300` | `0x000300` | Stable |
| **`View` stride** | **`0x200`** | **`0x140`** | **`0x140`** | **`0x240`** | **52->60**: removed per-view callback/extra (`-0xc0`). **66->70**: inlined `float palette[16][4]` (`+0x100`) into `View::clear`! |
| `View::clear.index[8]` | `+0x000` | `+0x000` | `+0x000` | `+0x000` | Stable |
| `View::clear.palette[16][4]` | *(absent)* | *(absent)* | *(absent)* | **`+0x008`** | Added in `70` (`0x100` bytes) |
| `View::clear.flags` | `+0x00e` | `+0x00e` | `+0x00e` | **`+0x10e`** | Shifted `+0x100` in `70` |
| `View::rect` / `View::scissor` | `+0x010` / `+0x018` | `+0x010` / `+0x018` | `+0x010` / `+0x018` | **`+0x110` / `+0x118`** | Shifted `+0x100` in `70` |
| `View::view[0]` (matrix) | `+0x020` | `+0x020` | `+0x020` | **`+0x120`** | Shifted `+0x100` in `70` |
| `View::fbh` | **`+0x1b0`** | **`+0x130`** | **`+0x130`** | **`+0x230`** | 52 had extra fields before `fbh` + callback at `+0x1b8` |
| `Frame::occlusion[256]` | `0x020300` | `0x014300` | `0x014300` | `0x024300` | `0x300 + 256 * sizeof(View)` |
| `Frame::sortKeys[65536]` | `0x020700` | `0x014700` | `0x014700` | `0x024700` | Follows `occlusion` (`+0x400`) |
| `Frame::sortValues[65536]` | `0x0a0700` | `0x094700` | `0x094700` | `0x0a4700` | Follows `sortKeys` (`+0x80000`) |
| `Frame::renderItem[65536]` | `0x0c0700` | `0x0b4700` | `0x0b4700` | `0x0c4700` | Stride `0x80` across all 4 builds |
| `Frame::renderItemBind` ptr | `0x8c0700` | `0x8b4700` | `0x8b4700` | `0x8c4700` | Follows `renderItem` (`+0x800000`) |
| **`RenderBind` stride / `Binding` stride** | **`0x400` / `0x10`** | **`0x500` / `0x14`** | **`0x500` / `0x14`** | **`0x500` / `0x14`** | **52->60**: inserted `uint32_t stageBitmask` (`+0x0c`) for separated `Sampler` (`type==9`) |
| `Binding::idx` / `Binding::type` | `+0x0a` / **`+0x0f`** | `+0x0a` / **`+0x13`** | `+0x0a` / **`+0x13`** | `+0x0a` / **`+0x13`** | Shifted `+4` when `stageBitmask` added in `60` |
| `Frame::matrixCache` | `0x9517c0` | `0x9457c0` | `0x9457c0` | `0x9557c0` | `-0x4000` (52), `-0x10000` (60/66) vs `70` |
| `Frame::rectCache` | `0xd517d0` | `0xd457d0` | `0xd457d0` | `0xd557d0` | Same delta |
| `Frame::uniformBuffer` | `0xdd17e0` | `0xdc57e0` | `0xdc57e0` | `0xdd57e0` | Same delta |
| `Frame::numRenderItems` | `0xdd17e8` | `0xdc57e8` | `0xdc57e8` | `0xdd57e8` | Same delta |
| `Frame::resolution.reset` | `0xdd1810` | `0xdc5810` | `0xdc5810` | `0xdd5810` | Same delta |
| `Frame::cmdPre` / `cmdPost` | `0xdd1818` / `0xe11820` | `0xdc5818` / `0xe05820` | `0xdc5818` / `0xe05820` | `0xdd5818` / `0xe15820` | Same delta |
| `Frame::perfWaitRender` | `0xe78e40` | `0xe6ce40` | `0xe6ce40` | `0xe7ce40` | Same delta |
| `Frame::viewStatsBase` | `0xe78ec0` | `0xe6cec8` | `0xe6cec8` | `0xe7cec8` | `+8` padding shift between 52 and 60 |
| `Frame::waitSubmit` | `0xe8c6c0` | `0xe806c8` | `0xe806c8` | `0xe906c8` | Same delta |
| `Frame::capture` | `0xe8c981` | `0xe80989` | `0xe80989` | `0xe90979` | `-0x10` in 70 tail |
| `RenderDraw` (all fields, size `0x80`) | `0x80` (`+0x40..+0x78` match) | Identical to `70` | Identical to `70` | `0x80` | `indexSize(+0x48)`, `depthBias(+0x68..+0x70)`, handles (`+0x74..+0x7a`) verified stable across 60/66/70 (and draw/indirect/handles on 52) |
| `RenderCompute` (size `0x80`) | `0x80` (`+0x0c` match) | Identical to `70` | Identical to `70` | `0x80` | Stable across all 4 builds |

### Key Takeaway for Wyvern Porting
Between `1.26.60.4`, `1.26.66.1`, and `1.26.70.3`, **all 59 vtable slots, all 41 command opcodes, UniformBuffer encoding, RenderDraw, RenderCompute, and RenderBind/Binding remained 100% ABI-identical**. The **only** data ABI change in `1.26.70.3` was inserting the 256-byte (`0x100`) clear palette into `View::clear`, which shifted subsequent `View` fields by `+0x100` and all post-`m_view` `Frame` fields by `256 * 0x100 = +0x10000`.
